#include "web_server.h"
#include "web_history.h"
#include "loop_stat.h"
#include <map>
#include <memory>
#include <set>
#include "config.h"
#include "display.h"
#include "spoolhard/ota.h"
#include "spoolhard/backup.h"
#include "store.h"
#include "user_filaments_store.h"
#include "stock_filaments_store.h"
#include "bambu_cloud_filaments.h"
#include "spoolhard/ring_log.h"
#include "crash_logger.h"
#include "spoolhard/psram_json_alloc.h"
#include "spoolhard/ws_buffer_pool.h"
#include "spoolhard/auth.h"
#include "spoolhard/deferred_reboot.h"
#include "spoolhard/common_routes.h"
#include "scale_link.h"
#include "nfc_reader.h"
#include "scale_secrets.h"
#include "core_weights.h"
#include "calibration_presets.h"
#include "quick_weights.h"
#include "sdcard.h"
#include "printer_config.h"
#include "pending_ams.h"
#include "bambu_manager.h"
#include "bambu_cloud.h"
#include "bambu_discovery.h"
#include "bambu_signer.h"
#include "scale_discovery.h"
#include <Preferences.h>
#include <ArduinoJson.h>
#include <WiFi.h>
#include <SPIFFS.h>
#include "spoolhard/spiffs_upload.h"
#include <LittleFS.h>
#include <SD.h>
#include <Update.h>
#include "spoolhard/path_route.h"
#include "spoolhard/vector_print.h"
#include "spoolhard/state_rate_gate.h"
#include "spoolhard/serial_mirror.h"

// ── Lifecycle ────────────────────────────────────────────────

// Firmware-version marker bytes. Plant them as a real, non-inline file-scope
// symbol with `used` attribute, AND reference them from begin() below — that
// belt-and-braces guarantees both the compile-time emission and survival
// through --gc-sections, which was eating the previous inline-header version.
namespace {
__attribute__((used))
const char kSpoolHardVersionMarker[] = SPOOLHARD_VERSION_MARKER;
}

// Globals owned by main.cpp; declared up-front so route-registration
// lambdas (which compile inside _setupRoutes below) can reach them.
extern UserFilamentsStore  g_user_filaments;
extern StockFilamentsStore g_stock_filaments;
extern ScaleLink           g_scale;

// ── SD file streaming under the global SD lock ───────────────────
// AsyncWebServer's own `req->send(SD, path, ...)` keeps a File and reads it
// from AsyncTCP's send callback with no lock. This helper opens under the
// SD lock and re-takes it for every chunk read (never across the network
// send), so a concurrent CrashLogger flush / store write can't interleave
// with the FAT driver. Returns false (nothing sent) if the file can't be
// opened; the caller sends the error response.
namespace {
struct SdFileHandle {
    File f;
    ~SdFileHandle() {
        SdLock l(200);
        if (f) f.close();
    }
};
}  // namespace

static bool sendSdFile(AsyncWebServerRequest* req, const char* path,
                       const char* mime, const char* attachName = nullptr) {
    auto h = std::make_shared<SdFileHandle>();
    size_t total = 0;
    {
        SdLock l;
        if (!l) return false;
        h->f = SD.open(path, FILE_READ);
        if (!h->f) return false;
        total = h->f.size();
    }
    auto* resp = req->beginResponse(mime, total,
        [h](uint8_t* buf, size_t maxLen, size_t index) -> size_t {
            SdLock l(200);
            if (!l) return RESPONSE_TRY_AGAIN;
            if (!h->f) return 0;
            if ((size_t)h->f.position() != index) h->f.seek(index);
            return h->f.read(buf, maxLen);
        });
    if (attachName) {
        String cd = String("attachment; filename=\"") + attachName + "\"";
        resp->addHeader("Content-Disposition", cd);
    }
    req->send(resp);
    return true;
}

// True if `path` exists on a mounted card (takes the SD lock briefly).
static bool sdExistsLocked(const char* path) {
    if (!g_sd.isMounted()) return false;
    SdLock l;
    return l && SD.exists(path);
}

// Forward declarations for the static resource-serializer helpers,
// which are defined further down alongside their HTTP-handler peers.
// The push methods near the top of the file need to call them.
class BambuPrinter;
struct PrinterConfig;
static void serializePrinter (JsonObject out, const PrinterConfig& cfg, const BambuPrinter* p);
static void serializeAnalysis(JsonObject doc, BambuPrinter* p);
static void serializeScaleLink(JsonObject doc, ScaleLink* sc);
static void serializeWifiStatus(JsonDocument& doc);
static void serializeOtaStatus(JsonDocument& doc, ScaleLink* sc);
static void serializeFirmwareInfo(JsonDocument& doc);
static void serializeDiscoveryPrinters(JsonDocument& doc);
static void serializeDiscoveryScales(JsonDocument& doc, ScaleLink* sc);

// One-line diagnostic snapshot — heap, PSRAM, WiFi, every printer's MQTT
// link, scale handshake. Pushed through dlog so it's visible via
// `/api/logs` after the fact, even if Serial wasn't attached. Cheap (cached
// state reads only) so safe to call at every entry/exit of a suspect
// handler.
//
// Added to chase a "console loses link to printer + scale during filament
// onboarding" report: the suspect is heap pressure or main-loop starvation
// while a synchronous Bambu Cloud call runs in an AsyncWebServer handler.
// The snapshot at the start vs. end of each cloud handler tells us which
// of free_heap / psram_free / mqtt-last-report-ms / scale-handshake moved.
static void _diagSnapshot(const char* phase) {
    String mqtt;
    uint32_t now = millis();
    for (auto& up : g_bambu.printers()) {
        if (mqtt.length()) mqtt += ",";
        const auto& s = up->state();
        const char* link = "?";
        switch (s.link) {
            case BambuLinkState::Disconnected: link = "disc"; break;
            case BambuLinkState::Connecting:   link = "conn"; break;
            case BambuLinkState::Connected:    link = "ok";   break;
            case BambuLinkState::Failed:       link = "fail"; break;
        }
        long ago = s.last_report_ms ? (long)(now - s.last_report_ms) : -1;
        mqtt += String(up->config().name) + "=" + link
              + "/r" + String(ago) + "ms";
    }
    if (mqtt.isEmpty()) mqtt = "none";
    const char* sc = "?";
    switch (g_scale.handshake()) {
        case ScaleLink::Handshake::Encrypted:    sc = "enc";  break;
        case ScaleLink::Handshake::Unencrypted:  sc = "plain";break;
        case ScaleLink::Handshake::Failed:       sc = "fail"; break;
        case ScaleLink::Handshake::Disconnected: sc = "down"; break;
    }
    dlog("Diag", "%s heap=%u psram=%u rssi=%d scale=%s mqtt=[%s]",
         phase,
         (unsigned)ESP.getFreeHeap(),
         (unsigned)ESP.getFreePsram(),
         (int)WiFi.RSSI(),
         sc,
         mqtt.c_str());
}

// RAII tracer: snapshots at ctor (start) and dtor (end-with-elapsed) so
// every return path of a wrapped handler is captured without sprinkling
// _diagSnapshot calls before each `return`. Uses a tag of the form
// "<op>-start" / "<op>-end <ms>ms".
namespace {
struct _DiagTrace {
    const char* op;
    uint32_t    t0;
    char        startBuf[40];
    char        endBuf[48];
    explicit _DiagTrace(const char* op_) : op(op_), t0(millis()) {
        snprintf(startBuf, sizeof(startBuf), "%s-start", op);
        _diagSnapshot(startBuf);
    }
    ~_DiagTrace() {
        snprintf(endBuf, sizeof(endBuf), "%s-end %lums", op,
                 (unsigned long)(millis() - t0));
        _diagSnapshot(endBuf);
    }
};
}  // namespace

void ConsoleWebServer::begin()  {
    // The %p reference forces the linker to retain kSpoolHardVersionMarker.
    // Without a code-path use, `__attribute__((used))` alone isn't enough —
    // --gc-sections will collect the .rodata.<sym> section if no incoming
    // reference exists.
    Serial.printf("[WebServer] fw=%s  version marker @ %p\n",
                  FW_VERSION, (const void*)kSpoolHardVersionMarker);
    _setupRoutes();
}
void ConsoleWebServer::start()  { _server.begin(); Serial.println("[WebServer] Listening on :80"); }

// ── WS broadcast pipeline ───────────────────────────────────────────
//
// The hot path used to do, per call:
//   1. JsonDocument env;            ArduinoJson node tree (DRAM)
//   2. String type / String out;    realloc 16 → 32 → 64 …
//   3. serializeJson(env, out);     another realloc as body grows
//   4. _ws.textAll(out);            lib's makeSharedBuffer() does
//                                   make_shared<vector<uint8_t>>()
//                                   — one more DRAM alloc + free
// 5–10 broadcasts/sec while a dashboard tab is open. Fragmented
// internal DRAM until a 30 K mbedtls handshake context couldn't
// find contiguous space → panic.
//
// Now: the JsonDocument's node tree lives in PSRAM via
// g_psramJsonAlloc; we serialize *directly into* a pre-allocated
// `AsyncWebSocketSharedBuffer` from g_wsBufPool (4 slots × 8 KB
// pre-reserved at boot). Step 4's per-call alloc/free goes away —
// the lib's `textAll(AsyncWebSocketSharedBuffer)` overload accepts
// our shared_ptr directly. After the broadcast, the lib's clients
// hold copies of the shared_ptr in their queues; when they drain,
// refcount returns to 1 (pool only) and the slot is acquirable
// again. Net per-broadcast internal-DRAM allocation: ZERO under
// steady state.

void ConsoleWebServer::broadcastDebug(const String& type, const JsonDocument& payload) {
    if (_ws.count() == 0) return;
    auto buf = g_wsBufPool.acquire();
    if (!buf) return;   // every slot in flight; drop this push
    JsonDocument env(&g_psramJsonAlloc);
    env["type"] = type;
    env["data"] = payload;
    buf->clear();        // keeps capacity; the next insert reuses it
    VectorPrint sink(buf.get());
    serializeJson(env, sink);
    _ws.textAll(buf);
}

// Per-resource rate-limit table for broadcastState. Producers that fire
// at high rates (analyzer FTPS chunk callbacks at 5–20 Hz, MQTT pushall
// state updates at 1 Hz with bursts) get a min-interval gate so the WS
// queue doesn't flood under load. Edge-only producers (spool upsert,
// scale-link transitions, OTA phase changes) are absent from the table
// and bypass the gate entirely.
namespace {
static StateRateLimit s_stateRates[] = {
    {"printers",          500, 0},     // MQTT pushall ~1 Hz; UI doesn't need >2 Hz
    {"printer_analysis",  250, 0},     // FTPS chunk callbacks 5–20 Hz
    {"wifi_status",     30000, 0},     // RSSI bucket changes only
    {"firmware_info",   30000, 0},     // heap fluctuates continuously
    {"ota",              5000, 0},     // periodic-check completion + edge updates
    {"discovery_printers", 2000, 0},   // SSDP NOTIFY can burst on flap
    {"discovery_scales",   2000, 0},
};
static StateRateGate s_stateGate(s_stateRates, sizeof(s_stateRates) / sizeof(s_stateRates[0]));

}  // namespace

void ConsoleWebServer::broadcastState(const char* resource, const JsonDocument& payload) {
    if (_ws.count() == 0) return;
    if (!s_stateGate.pass(resource)) return;
    auto buf = g_wsBufPool.acquire();
    if (!buf) return;
    char typeBuf[40];
    snprintf(typeBuf, sizeof(typeBuf), "state.%s", resource);
    JsonDocument env(&g_psramJsonAlloc);
    env["type"] = typeBuf;
    env["data"] = payload;
    buf->clear();
    VectorPrint sink(buf.get());
    serializeJson(env, sink);
    _ws.textAll(buf);
}

// Resource push helpers — each serializes via the same static helper
// the matching HTTP handler uses, so the WS-pushed payload is byte-
// identical to what `useQuery`'s `queryFn` would have fetched. The rate
// gate inside `broadcastState` decides whether the actual send happens.
void ConsoleWebServer::pushPrintersList() {
    if (_ws.count() == 0) return;   // skip serialization when nobody's listening
    JsonDocument doc(&g_psramJsonAlloc);
    JsonArray arr = doc.to<JsonArray>();
    for (const auto& cfg : g_printers_cfg.list()) {
        JsonObject row = arr.add<JsonObject>();
        serializePrinter(row, cfg, g_bambu.find(cfg.serial));
    }
    broadcastState("printers", doc);
}

void ConsoleWebServer::pushScaleLink() {
    if (_ws.count() == 0) return;
    // Push helper's local doc — route through the PSRAM allocator so
    // the high-rate state.* envelopes don't pressure-cook internal
    // DRAM. broadcastState() does the same for its outer envelope.
    JsonDocument doc(&g_psramJsonAlloc);
    serializeScaleLink(doc.to<JsonObject>(), _scale);
    broadcastState("scale_link", doc);
}

void ConsoleWebServer::pushPrinterAnalysis(const BambuPrinter& printer) {
    if (_ws.count() == 0) return;
    // Push helper's local doc — route through the PSRAM allocator so
    // the high-rate state.* envelopes don't pressure-cook internal
    // DRAM. broadcastState() does the same for its outer envelope.
    JsonDocument doc(&g_psramJsonAlloc);
    serializeAnalysis(doc.to<JsonObject>(), const_cast<BambuPrinter*>(&printer));
    broadcastState("printer_analysis", doc);
}

void ConsoleWebServer::pushPrinterAnalysisForce(const BambuPrinter& printer) {
    if (_ws.count() == 0) return;
    auto buf = g_wsBufPool.acquire();
    if (!buf) return;
    // Same wire shape as broadcastState("printer_analysis", …) but
    // without the 250 ms rate-limit gate — used for the analyse-end
    // edge so the in_progress=false / valid=true terminal frame
    // always lands.
    JsonDocument doc(&g_psramJsonAlloc);
    serializeAnalysis(doc.to<JsonObject>(), const_cast<BambuPrinter*>(&printer));
    JsonDocument env(&g_psramJsonAlloc);
    env["type"] = "state.printer_analysis";
    env["data"] = doc;
    buf->clear();
    VectorPrint sink(buf.get());
    serializeJson(env, sink);
    _ws.textAll(buf);
}

void ConsoleWebServer::pushSpoolsList() {
    if (_ws.count() == 0) return;
    if (!_store) return;
    // Cap at 200 records — matches the canonical query key the
    // dashboard reads, and keeps a runaway count from blowing the WS
    // payload past the per-client queue's per-frame budget. Beyond 200
    // the UI uses paginated HTTP reads anyway.
    auto rows = _store->list(0, 200, String());
    JsonDocument doc(&g_psramJsonAlloc);
    doc["total"]  = (unsigned)_store->count();
    doc["offset"] = 0;
    doc["limit"]  = 200;
    JsonArray arr = doc["rows"].to<JsonArray>();
    for (auto& r : rows) {
        JsonDocument row(&g_psramJsonAlloc); r.toJson(row);
        arr.add(row);
    }
    broadcastState("spools", doc);
}

void ConsoleWebServer::pushCoreWeights() {
    if (_ws.count() == 0) return;
    // Push helper's local doc — route through the PSRAM allocator so
    // the high-rate state.* envelopes don't pressure-cook internal
    // DRAM. broadcastState() does the same for its outer envelope.
    JsonDocument doc(&g_psramJsonAlloc);
    JsonArray arr = doc.to<JsonArray>();
    for (const auto& e : CoreWeights::list()) {
        JsonObject o = arr.add<JsonObject>();
        o["brand"]      = e.brand;
        o["material"]   = e.material;
        o["advertised"] = e.advertised;
        o["grams"]      = e.grams;
        o["updated_ms"] = e.updated_ms;
    }
    broadcastState("core_weights", doc);
}

void ConsoleWebServer::pushOtaStatus() {
    if (_ws.count() == 0) return;
    // Push helper's local doc — route through the PSRAM allocator so
    // the high-rate state.* envelopes don't pressure-cook internal
    // DRAM. broadcastState() does the same for its outer envelope.
    JsonDocument doc(&g_psramJsonAlloc);
    serializeOtaStatus(doc, _scale);
    broadcastState("ota", doc);
}

void ConsoleWebServer::pushDisplayConfig() {
    if (_ws.count() == 0) return;
    JsonDocument doc;
    doc["sleep_timeout_s"] = (uint32_t)ConsoleDisplay::sleepTimeout();
    broadcastState("display_config", doc);
}

void ConsoleWebServer::pushDiscoveryPrinters() {
    if (_ws.count() == 0) return;
    // Push helper's local doc — route through the PSRAM allocator so
    // the high-rate state.* envelopes don't pressure-cook internal
    // DRAM. broadcastState() does the same for its outer envelope.
    JsonDocument doc(&g_psramJsonAlloc);
    serializeDiscoveryPrinters(doc);
    broadcastState("discovery_printers", doc);
}

void ConsoleWebServer::pushDiscoveryScales() {
    if (_ws.count() == 0) return;
    // Push helper's local doc — route through the PSRAM allocator so
    // the high-rate state.* envelopes don't pressure-cook internal
    // DRAM. broadcastState() does the same for its outer envelope.
    JsonDocument doc(&g_psramJsonAlloc);
    serializeDiscoveryScales(doc, _scale);
    broadcastState("discovery_scales", doc);
}

void ConsoleWebServer::pushWifiStatus() {
    if (_ws.count() == 0) return;
    // Push helper's local doc — route through the PSRAM allocator so
    // the high-rate state.* envelopes don't pressure-cook internal
    // DRAM. broadcastState() does the same for its outer envelope.
    JsonDocument doc(&g_psramJsonAlloc);
    serializeWifiStatus(doc);
    broadcastState("wifi_status", doc);
}

void ConsoleWebServer::pushFirmwareInfo() {
    if (_ws.count() == 0) return;
    // Push helper's local doc — route through the PSRAM allocator so
    // the high-rate state.* envelopes don't pressure-cook internal
    // DRAM. broadcastState() does the same for its outer envelope.
    JsonDocument doc(&g_psramJsonAlloc);
    serializeFirmwareInfo(doc);
    broadcastState("firmware_info", doc);
}

void ConsoleWebServer::pushFilamentsInfo() {
    if (_ws.count() == 0) return;
    // Match the exact shape `/api/filaments/info` returns so React Query's
    // setQueryData lands on the same fields the HTTP queryFn would have.
    JsonDocument doc;
    doc["present"]    = false;
    doc["sd_mounted"] = g_sd.isMounted();
    if (g_sd.isMounted()) {
        SdLock sdl;
        if (sdl && SD.exists(FILAMENTS_PATH)) {
            File f = SD.open(FILAMENTS_PATH, FILE_READ);
            if (f) {
                doc["present"] = true;
                doc["size"]    = (uint32_t)f.size();
                doc["mtime_s"] = (uint32_t)f.getLastWrite();
                f.close();
            }
        }
    }
    broadcastState("filaments_info", doc);
}

void ConsoleWebServer::pushCloudPublicCache() {
    if (_ws.count() == 0) return;
    // Push helper's local doc — route through the PSRAM allocator so
    // the high-rate state.* envelopes don't pressure-cook internal
    // DRAM. broadcastState() does the same for its outer envelope.
    JsonDocument doc(&g_psramJsonAlloc);
    if (g_sd.isMounted()) {
        SdLock sdl;
        File f;
        if (sdl) f = SD.open(CLOUD_PUBLIC_CACHE_PATH);
        if (f) {
            doc["present"]  = true;
            doc["size"]     = (uint32_t)f.size();
            doc["modified"] = (uint32_t)f.getLastWrite();
            f.close();
        } else {
            doc["present"] = false;
        }
    } else {
        doc["present"] = false;
    }
    broadcastState("cloud_public_cache", doc);
}

// ── Auth ─────────────────────────────────────────────────────
//
// Implementation lives in the shared spoolhard_core lib (see
// spoolhard/auth.h). This wrapper exists only to keep callers using
// the short `_requireAuth(req)` form.
bool ConsoleWebServer::_requireAuth(AsyncWebServerRequest* req) {
    return SpoolhardAuth::requireAuth(req);
}

// ── Routes ───────────────────────────────────────────────────

void ConsoleWebServer::_setupRoutes() {
    // Auth gate on the WS upgrade — shared lib handler.
    _ws.handleHandshake(SpoolhardAuth::wsAuthHandshake);
    _ws.onEvent([](AsyncWebSocket* server, AsyncWebSocketClient* client,
                   AwsEventType type, void*, uint8_t*, size_t) {
        if (type == WS_EVT_CONNECT) {
            // Disconnect a slow client when its 32-slot per-client
            // message queue fills up. Counter-intuitively this is
            // KINDER than the alternative once we're using the WS
            // buffer pool: each queued message holds a shared_ptr ref
            // to one of the pool's pre-allocated buffers, so a single
            // slow client whose queue stays at 32 entries can pin
            // every pool buffer permanently — broadcasts to ALL
            // clients (healthy + slow) start dropping silently
            // because the pool reports 0 free.
            // With close-on-full the slow client gets dropped, its
            // queue destructs, the pool buffers free up, and the
            // browser reconnects within a couple of seconds via the
            // WebSocketProvider's watchdog. Net UX: slow client
            // sees a brief flicker; everyone else stays current.
            client->setCloseClientOnQueueFull(true);
            // Bump AsyncTCP-esphome's ack timeout from its 5 s default
            // to 30 s. AsyncWebSocketClient::_onTimeout unconditionally
            // closes the client when the timeout fires — on a flaky
            // mesh-AP (multi-BSSID roaming, deferred frame delivery)
            // a single missed TCP ACK is enough to tear the WS down.
            // The dashboard's React client reconnects automatically,
            // but the flap masks real state changes for a beat. 30 s
            // gives plenty of room for retransmits + roam events;
            // browser-side liveness is still detected via the lib's
            // own ping/pong cycle.
            if (client->client()) {
                client->client()->setAckTimeout(30000);
            }
            Serial.printf("[WS] Client #%u connected from %s (total=%u)\n",
                          client->id(), client->remoteIP().toString().c_str(),
                          server->count());
        } else if (type == WS_EVT_DISCONNECT) {
            Serial.printf("[WS] Client #%u disconnected (total=%u)\n",
                          client->id(), server->count());
        }
    });
    _server.addHandler(&_ws);

    // Auth + device-name routes — shared lib registrations.
    _server.on(AsyncURIMatcher::exact("/api/auth-status"), HTTP_GET, [](AsyncWebServerRequest* req) {
        SpoolhardAuth::handleAuthStatus(req, "SpoolHardConsole", "console");
    });
    _server.on(AsyncURIMatcher::exact("/api/device-name-config"), HTTP_GET, [](AsyncWebServerRequest* req) {
        SpoolhardAuth::handleDeviceNameGet(req, "SpoolHardConsole");
    });
    _server.on(AsyncURIMatcher::exact("/api/device-name-config"), HTTP_POST,
        [](AsyncWebServerRequest*) {},
        nullptr,
        [](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
            if (!SpoolhardAuth::requireAuth(req)) return;
            SpoolhardAuth::handleDeviceNamePost(req, data, len);
        }
    );

    // /api/restart, /api/logs — shared lib registrations. /api/logs/current
    // stays a console-specific handler because it serves the SD-persisted
    // log file, not the in-RAM ring head.
    SpoolhardCommonRoutes::setHeapExtra(LoopStat::toJson);
    SpoolhardCommonRoutes::registerAll(_server);
    registerHistoryRoutes(_server);   // /api/history*, /api/locale

    _server.on(AsyncURIMatcher::exact("/api/wifi-status"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        _handleWifiStatus(req);
    });

    _server.on(AsyncURIMatcher::exact("/api/ota-config"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        _handleOtaConfigGet(req);
    });
    _server.on(AsyncURIMatcher::exact("/api/ota-config"), HTTP_POST, [](AsyncWebServerRequest*) {}, nullptr,
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
            if (!_requireAuth(req)) return;
            _handleOtaConfigPost(req, data, len);
        }
    );
    _server.on(AsyncURIMatcher::exact("/api/ota-run"), HTTP_POST, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        if (_onOtaRequested) _onOtaRequested();
        req->send(200, "application/json", "{\"ok\":true}");
    });
    // Periodic-check telemetry + manual triggers.
    _server.on(AsyncURIMatcher::exact("/api/ota-status"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        _handleOtaStatus(req);
    });
    _server.on(AsyncURIMatcher::exact("/api/ota-check"), HTTP_POST, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        g_ota_checker.kickNow();
        // Phase 5: also forward to the paired scale so a single "Check now"
        // refreshes both products. No-op if the link is down — the cached
        // OtaPending will be cleared on disconnect anyway.
        if (_scale) _scale->requestScaleOtaCheck();
        req->send(200, "application/json", "{\"ok\":true}");
    });
    // Phase-5 trigger: tell the paired scale to flash itself NOW using its
    // stored OtaConfig. Returns 503 if the link is down so the React UI can
    // surface a clear "scale offline, can't update" message.
    _server.on(AsyncURIMatcher::exact("/api/ota-update-scale"), HTTP_POST, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        if (!_scale || !_scale->isConnected()) {
            req->send(503, "application/json",
                      "{\"ok\":false,\"error\":\"scale not connected\"}");
            return;
        }
        _scale->requestScaleOtaUpdate();
        req->send(200, "application/json", "{\"ok\":true}");
    });

    // /api/logs is registered above by SpoolhardCommonRoutes::registerAll.

    // Crash logs preserved on SD by CrashLogger. List, download a single
    // log, delete one, or delete all. Helps diagnose instability remotely
    // when the ring buffer was wiped by the crash itself.
    // CRITICAL: register the per-id (PathRoute) routes BEFORE the literal
    // `/api/crashes` collection routes. The esp32async ESPAsyncWebServer
    // does PREFIX match on literal `on()` paths — `/api/crashes` would
    // otherwise capture every `/api/crashes/<id>` request and serve the
    // list JSON instead of the requested crash log.
    spoolhard::addPathRoute(_server, HTTP_GET, "/api/crashes/", "", false, true, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        _handleCrashGet(req);
    });
    spoolhard::addPathRoute(_server, HTTP_DELETE, "/api/crashes/", "", false, true, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        _handleCrashDelete(req);
    });
    spoolhard::addPathReject(_server, HTTP_ALL, "/api/crashes/");
    _server.on("/api/crashes", HTTP_GET, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        _handleCrashesList(req);
    });
    _server.on("/api/crashes", HTTP_DELETE, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        _handleCrashesDeleteAll(req);
    });
    _server.on(AsyncURIMatcher::exact("/api/logs/current"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        _handleCurrentLog(req);
    });
    // Rotated tail of the previous (or a very long current) session.
    // current.log is deleted on every clean boot, so after a non-crash
    // wedge + reset this is the only remotely reachable history.
    _server.on(AsyncURIMatcher::exact("/api/logs/previous"), HTTP_GET, [](AsyncWebServerRequest* req) {
        if (!SpoolhardAuth::requireAuth(req)) return;
        if (!CrashLogger::isAvailable()) {
            req->send(503, "application/json",
                      "{\"error\":\"log persistence unavailable (no SD card?)\"}");
            return;
        }
        const char* path = CrashLogger::prevLogPath();
        if (!sdExistsLocked(path)) {
            req->send(204, "text/plain", "");
            return;
        }
        if (!sendSdFile(req, path, "text/plain"))
            req->send(503, "application/json", "{\"error\":\"SD busy\"}");
    });

    // /api/restart is registered above by SpoolhardCommonRoutes::registerAll.
    // Legacy alias for older clients that POST to /api/reset-device.
    _server.on(AsyncURIMatcher::exact("/api/reset-device"), HTTP_POST, [](AsyncWebServerRequest* req) {
        if (!SpoolhardAuth::requireAuth(req)) return;
        req->send(200, "application/json", "{\"status\":\"resetting\"}");
        spoolhardDeferredReboot();
    });

    _server.on(AsyncURIMatcher::exact("/api/test-key"), HTTP_GET, [](AsyncWebServerRequest* req) {
        SpoolhardAuth::handleTestKey(req);
    });
    _server.on(AsyncURIMatcher::exact("/api/fixed-key-config"), HTTP_POST, [](AsyncWebServerRequest*) {}, nullptr,
        [](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
            if (!SpoolhardAuth::requireAuth(req)) return;
            SpoolhardAuth::handleFixedKeyConfigPost(req, data, len);
        }
    );

    _server.on(AsyncURIMatcher::exact("/api/firmware-info"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        _handleFirmwareInfo(req);
    });

    // ── Backup / restore ─────────────────────────────────────
    // The download serializes a single JSON document with every NVS
    // namespace + on-disk file the console owns. The restore endpoint
    // accepts the same shape and writes everything back. Both are
    // gated by _requireAuth: the backup contains every secret the
    // device knows.
    _server.on(AsyncURIMatcher::exact("/api/backup"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        _handleBackupGet(req);
    });
    _server.on(AsyncURIMatcher::exact("/api/restore"), HTTP_POST,
        [this](AsyncWebServerRequest* req) {
            // Final response handler — fires after every body chunk has
            // been delivered. Validation + apply runs here so we can
            // return a real status code instead of a vague "upload
            // accepted" 200. Restore only touches the namespaces + mounts
            // in _backupSource(), so a tampered or sibling-product backup
            // can't poison unrelated state.
            SpoolhardBackup::RestoreReport rep;
            String why;
            int code = _restore.finish(rep, why);
            SpoolhardAuth::invalidateKeyCache();  // restore may have rewritten wifi_cfg/fixed_key
            if (code >= 400 && code < 500) {
                JsonDocument err;
                err["error"] = why;
                String body; serializeJson(err, body);
                req->send(code, "application/json", body);
                return;
            }
            JsonDocument resp;
            resp["ok"]               = code == 200;
            resp["nvs_keys_set"]     = rep.nvs_keys_set;
            resp["nvs_keys_skipped"] = rep.nvs_keys_skipped;
            resp["files_written"]    = rep.files_written;
            resp["files_skipped"]    = rep.files_skipped;
            resp["errors"]           = rep.errors;
            if (!rep.first_error.isEmpty()) resp["first_error"] = rep.first_error;
            String body; serializeJson(resp, body);
            req->send(code, "application/json", body);
            // Reboot out-of-band so the response actually flushes. Skip
            // reboot if nothing landed (e.g. zero-key file) so the user
            // can investigate without losing the console.
            if (code == 200 && (rep.nvs_keys_set || rep.files_written)) {
                spoolhardDeferredReboot();
            }
        },
        nullptr,
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len,
               size_t index, size_t total) {
            (void)req;
            _handleRestorePost(req, data, len, index, total);
        }
    );

    // ── Spool storage backend (LittleFS vs SD) ───────────────
    // Status + toggle for where the spool JSONL lives. Frequent rewrites
    // during prints are the only meaningful flash-wear contributor on the
    // userfs partition, so steering them to SD is worth the option.
    _server.on(AsyncURIMatcher::exact("/api/storage/spools"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        _handleStorageSpoolsStatus(req);
    });
    _server.on(AsyncURIMatcher::exact("/api/storage/spools"), HTTP_POST,
        [](AsyncWebServerRequest*) {}, nullptr,
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
            if (!_requireAuth(req)) return;
            _handleStorageSpoolsSet(req, data, len);
        });

    // ── Spool CRUD ───────────────────────────────────────────
    spoolhard::addPathRoute(_server, HTTP_GET, "/api/spools/", "", true, false, [this](AsyncWebServerRequest* req) {
        _handleSpoolGet(req);
    });
    spoolhard::addPathRoute(_server, HTTP_DELETE, "/api/spools/", "", true, false, [this](AsyncWebServerRequest* req) {
        _handleSpoolDelete(req);
    });
    spoolhard::addPathReject(_server, HTTP_ALL, "/api/spools/");
    _server.on("/api/spools", HTTP_GET, [this](AsyncWebServerRequest* req) {
        _handleSpoolsList(req);
    });
    _server.on("/api/spools", HTTP_POST, [](AsyncWebServerRequest*) {}, nullptr,
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
            if (!_requireAuth(req)) return;
            _handleSpoolPost(req, data, len);
        }
    );

    // ── User filament CRUD + cloud sync ──────────────────────
    //
    // IMPORTANT: register the specific cloud-sync / cloud-push routes
    // FIRST. ESPAsyncWebServer matches in registration order and the
    // generic `/api/user-filaments` POST below is a prefix that
    // swallows `/api/user-filaments/cloud-sync` — its onRequest is an
    // empty lambda (the body parser does the work) so a request sent
    // here without a body would just sit until the connection drops.
    // Same mistake the comment on the printers section warns about.
    _server.on(AsyncURIMatcher::exact("/api/user-filaments/cloud-sync"), HTTP_POST, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        _handleUserFilamentsCloudSync(req);
    });
    _server.on(AsyncURIMatcher::exact("/api/user-filaments/cloud-sync/status"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        _handleUserFilamentsCloudSyncStatus(req);
    });
    spoolhard::addPathRoute(_server, HTTP_POST, "/api/user-filaments/", "/cloud-push", true, false, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        _handleUserFilamentCloudPush(req);
    });
    spoolhard::addPathRoute(_server, HTTP_GET, "/api/user-filaments/", "/cloud-detail", true, false, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        _handleUserFilamentCloudDetail(req);
    });
    _server.on(AsyncURIMatcher::exact("/api/bambu-cloud/filament-by-name"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        _handleCloudFilamentByName(req);
    });
    _server.on(AsyncURIMatcher::exact("/api/bambu-cloud/preset"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        _handleCloudPresetById(req);
    });
    _server.on(AsyncURIMatcher::exact("/api/bambu-cloud/public-cache"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        _handleCloudPublicCacheGet(req);
    });
    _server.on(AsyncURIMatcher::exact("/api/bambu-cloud/public-cache/refresh"), HTTP_POST, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        _handleCloudPublicCacheRefresh(req);
    });
    _server.on(AsyncURIMatcher::exact("/api/bambu-cloud/public-cache"), HTTP_DELETE, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        _handleCloudPublicCacheDelete(req);
    });
    _server.on(AsyncURIMatcher::exact("/api/bambu-cloud/public-cache/upload"), HTTP_POST,
        [this](AsyncWebServerRequest* req) {
            // Final response handler — `_cacheUploadFile` is closed in
            // the chunk handler when `final` lands. If the file's there,
            // this is a success. The frontend re-polls the cache-status
            // endpoint to get entry count + bytes (avoids depending on
            // helpers defined later in the TU).
            if (sdExistsLocked(CLOUD_PUBLIC_CACHE_PATH)) {
                req->send(200, "application/json", "{\"ok\":true}");
            } else {
                req->send(400, "application/json",
                          "{\"error\":\"upload landed nowhere — SD missing or write failed\"}");
            }
        },
        [this](AsyncWebServerRequest* req, const String& filename, size_t index,
               uint8_t* data, size_t len, bool final) {
            _handleCloudPublicCacheUpload(req, filename, index, data, len, final);
        }
    );

    spoolhard::addPathRoute(_server, HTTP_GET, "/api/user-filaments/", "", true, false, [this](AsyncWebServerRequest* req) {
        _handleUserFilamentGet(req);
    });
    spoolhard::addPathRoute(_server, HTTP_PUT, "/api/user-filaments/", "", true, false, [](AsyncWebServerRequest*) {},
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
            if (!_requireAuth(req)) return;
            _handleUserFilamentPost(req, data, len);  // PUT shares the upsert handler
        }
    );
    spoolhard::addPathRoute(_server, HTTP_DELETE, "/api/user-filaments/", "", true, false, [this](AsyncWebServerRequest* req) {
        _handleUserFilamentDelete(req);
    });
    spoolhard::addPathReject(_server, HTTP_ALL, "/api/user-filaments/");
    _server.on("/api/user-filaments", HTTP_GET, [this](AsyncWebServerRequest* req) {
        _handleUserFilamentsList(req);
    });
    _server.on("/api/user-filaments", HTTP_POST, [](AsyncWebServerRequest*) {}, nullptr,
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
            if (!_requireAuth(req)) return;
            _handleUserFilamentPost(req, data, len);
        }
    );

    // ── Printers CRUD ────────────────────────────────────────
    // Register specific sub-routes FIRST — the ESPAsyncWebServer router
    // matches in registration order and the `/api/printers/<(.+)>` route is greedy
    // enough to swallow `/api/printers/<serial>/analysis` as a single capture
    // group, shadowing the /analysis, /analyze, and /ams-mapping handlers.
    spoolhard::addPathRoute(_server, HTTP_POST, "/api/printers/", "/analyze", false, false,
        [](AsyncWebServerRequest*) {},
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
            if (!_requireAuth(req)) return;
            _handlePrinterAnalyzeStart(req, data, len);
        });
    spoolhard::addPathRoute(_server, HTTP_GET, "/api/printers/", "/analysis", false, false,
        [this](AsyncWebServerRequest* req) {
            _handlePrinterAnalysisGet(req);
        });
    spoolhard::addPathRoute(_server, HTTP_POST, "/api/printers/", "/ams-mapping", false, false,
        [](AsyncWebServerRequest*) {},
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
            if (!_requireAuth(req)) return;
            _handlePrinterAmsMappingPost(req, data, len);
        });
    spoolhard::addPathRoute(_server, HTTP_POST, "/api/printers/", "/claim-pending", false, false,
        [](AsyncWebServerRequest*) {},
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
            if (!_requireAuth(req)) return;
            _handlePrinterClaimPending(req, data, len);
        });
    spoolhard::addPathRoute(_server, HTTP_POST, "/api/printers/", "/resync", false, false,
        [this](AsyncWebServerRequest* req) {
            if (!_requireAuth(req)) return;
            BambuPrinter* p = g_bambu.find(spoolhard::pathArg(req, "/api/printers/", "/resync", false));
            if (!p) { req->send(404, "application/json", "{\"error\":\"unknown printer\"}"); return; }
            p->requestResync();
            req->send(202, "application/json", "{\"ok\":true,\"queued\":true}");
        });
    spoolhard::addPathRoute(_server, HTTP_POST, "/api/printers/", "/import-ams-spool", false, false,
        [](AsyncWebServerRequest*) {},
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
            if (!_requireAuth(req)) return;
            _handlePrinterImportAmsSpool(req, data, len);
        });
    // Interactive FTP debug: starts a background task that runs the requested
    // operation (probe / list / download) and streams per-step progress over
    // the WS as ftp_trace + a final ftp_done event. Body is JSON
    // {"op": "probe"|"list"|"download", "path": "/cache"}.
    spoolhard::addPathRoute(_server, HTTP_POST, "/api/printers/", "/ftp-debug", false, false,
        [](AsyncWebServerRequest*) {},
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
            if (!_requireAuth(req)) return;
            _handlePrinterFtpDebug(req, data, len);
        });
    // Wipe the cached FTPS data-channel quirk learned for one printer. Use
    // when a firmware update has flipped the printer's session-reuse
    // behaviour and you want to force re-discovery on the next FTPS open
    // instead of waiting for the self-healing fallback to kick in.
    spoolhard::addPathRoute(_server, HTTP_POST, "/api/printers/", "/ftp-quirks/reset", false, false,
        [this](AsyncWebServerRequest* req) {
            if (!_requireAuth(req)) return;
            String serial = spoolhard::pathArg(req, "/api/printers/", "/ftp-quirks/reset", false);
            if (serial.isEmpty()) {
                req->send(400, "application/json", "{\"error\":\"serial required\"}");
                return;
            }
            // NVS keys are <=15 chars; serials happen to be exactly 15.
            String key = serial.length() <= 15 ? serial : serial.substring(0, 15);
            Preferences p;
            p.begin(NVS_NS_FTP_QUIRKS, /*ro*/false);
            bool existed = p.isKey(key.c_str());
            if (existed) p.remove(key.c_str());
            p.end();
            JsonDocument resp;
            resp["ok"]      = true;
            resp["existed"] = existed;
            resp["serial"]  = serial;
            String out; serializeJson(resp, out);
            req->send(200, "application/json", out);
        });

    // Registered before the `/api/printers/<serial>` GET PathRoute so the
    // exact path doesn't accidentally get swallowed as a serial.
    _server.on(AsyncURIMatcher::exact("/api/printers/refresh"), HTTP_POST, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        _handlePrinterRefresh(req);
    });
    spoolhard::addPathRoute(_server, HTTP_GET, "/api/printers/", "", true, false, [this](AsyncWebServerRequest* req) {
        _handlePrinterGet(req);
    });
    spoolhard::addPathRoute(_server, HTTP_DELETE, "/api/printers/", "", true, false, [this](AsyncWebServerRequest* req) {
        _handlePrinterDelete(req);
    });
    spoolhard::addPathReject(_server, HTTP_ALL, "/api/printers/");
    _server.on("/api/printers", HTTP_GET, [this](AsyncWebServerRequest* req) {
        _handlePrintersList(req);
    });
    _server.on("/api/printers", HTTP_POST, [](AsyncWebServerRequest*) {}, nullptr,
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
            if (!_requireAuth(req)) return;
            _handlePrinterPost(req, data, len);
        }
    );
    // Bambu MQTT command signing identity (bambu_signer.h). The key is
    // write-only: GET never returns PEM material.
    _server.on(AsyncURIMatcher::exact("/api/bambu-signing/test"), HTTP_POST, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        // Signs a fixed, harmless payload (not caller-supplied data, so this
        // is no signing oracle) for verifying the envelope off-device.
        JsonDocument doc;
        JsonObject p = doc["print"].to<JsonObject>();
        p["command"]     = "spoolhard_sign_test";
        p["sequence_id"] = "0";
        p["param"]       = "z";
        p["ams_id"]      = 0;
        JsonObject n = p["filaments"].to<JsonArray>().add<JsonObject>();   // nested: sort at depth
        n["tray_id"] = -1;
        n["k_value"] = "0.020";
        String payload, toSign;
        if (!BambuSigner::wrap("print", doc["print"], payload, &toSign)) {
            req->send(409, "application/json", "{\"error\":\"signing not enabled\"}");
            return;
        }
        JsonDocument out;
        out["to_sign"] = toSign;
        out["payload"] = payload;
        String body; serializeJson(out, body);
        req->send(200, "application/json", body);
    });
    // Live test against a printer: ?serial= (optional with one printer).
    // POST queues a signed no-op ams_filament_setting (BambuPrinter::
    // requestSignTest); GET polls the result until it is no longer "sent".
    auto signTestPrinter = [](AsyncWebServerRequest* req) -> BambuPrinter* {
        if (req->hasParam("serial")) return g_bambu.find(req->getParam("serial")->value());
        return g_bambu.printers().size() == 1 ? g_bambu.printers()[0].get() : nullptr;
    };
    auto sendSignTest = [](AsyncWebServerRequest* req, int code, BambuPrinter* p) {
        static const char* kNames[] = { "idle", "queued", "registering", "sent", "accepted",
                                        "refused", "failed", "timeout" };
        BambuPrinter::SignTestResult r = p->signTest();
        JsonDocument doc;
        doc["serial"]     = p->config().serial;
        doc["state"]      = kNames[(int)r.state];
        doc["slot"]       = r.slot;
        doc["reason"]     = r.reason;
        doc["err"]        = r.err;
        doc["elapsed_ms"] = r.elapsed_ms;
        String out; serializeJson(doc, out);
        req->send(code, "application/json", out);
    };
    _server.on(AsyncURIMatcher::exact("/api/bambu-signing/printer-test"), HTTP_POST,
        [this, signTestPrinter, sendSignTest](AsyncWebServerRequest* req) {
            if (!_requireAuth(req)) return;
            BambuPrinter* p = signTestPrinter(req);
            if (!p) { req->send(404, "application/json", "{\"error\":\"unknown printer\"}"); return; }
            if (!BambuSigner::enabled()) {
                req->send(409, "application/json", "{\"error\":\"signing is not enabled\"}");
                return;
            }
            if (p->state().link != BambuLinkState::Connected) {
                req->send(409, "application/json", "{\"error\":\"printer is not connected\"}");
                return;
            }
            if (!p->requestSignTest()) {
                req->send(409, "application/json", "{\"error\":\"a test is already running\"}");
                return;
            }
            sendSignTest(req, 202, p);
        });
    _server.on(AsyncURIMatcher::exact("/api/bambu-signing/printer-test"), HTTP_GET,
        [this, signTestPrinter, sendSignTest](AsyncWebServerRequest* req) {
            if (!_requireAuth(req)) return;
            BambuPrinter* p = signTestPrinter(req);
            if (!p) { req->send(404, "application/json", "{\"error\":\"unknown printer\"}"); return; }
            sendSignTest(req, 200, p);
        });
    // Fetch the signing identity from the Bambu cloud using a client secret
    // the user supplies ({"secret":"..."}; used once, never stored). The
    // work runs on its own task: POST answers 202, GET polls
    // {state: idle|running|done|failed, message}.
    _server.on(AsyncURIMatcher::exact("/api/bambu-signing/fetch"), HTTP_POST,
        [](AsyncWebServerRequest*) {}, nullptr,
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t index, size_t total) {
            if (index == 0 && !_requireAuth(req)) return;
            if (!_accumulateBody(req, data, len, index, total, 1024)) return;
            // Body {"secret":"…"} uses/stores a new secret; {} (or no secret) re-uses the stored one.
            JsonDocument body;
            if (deserializeJson(body, (const char*)req->_tempObject, total)) {
                req->send(400, "application/json", "{\"error\":\"invalid JSON\"}");
                return;
            }
            String err = BambuSigner::fetchStart(body["secret"] | "");
            if (err.length()) {
                JsonDocument e; e["error"] = err;
                String s; serializeJson(e, s);
                req->send(409, "application/json", s);
                return;
            }
            req->send(202, "application/json", "{\"state\":\"running\",\"message\":\"\"}");
        });
    _server.on(AsyncURIMatcher::exact("/api/bambu-signing/secret"), HTTP_DELETE, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        BambuSigner::forgetSecret();
        _sendSigningStatus(req, 200);
    });
    _server.on(AsyncURIMatcher::exact("/api/bambu-signing/fetch"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        static const char* kNames[] = { "idle", "running", "done", "failed" };
        BambuSigner::FetchStatus f = BambuSigner::fetchStatus();
        JsonDocument doc;
        doc["state"]   = kNames[(int)f.state];
        doc["message"] = f.message;
        String out; serializeJson(doc, out);
        req->send(200, "application/json", out);
    });
    _server.on(AsyncURIMatcher::exact("/api/bambu-signing"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        _sendSigningStatus(req, 200);
    });
    _server.on(AsyncURIMatcher::exact("/api/bambu-signing"), HTTP_DELETE, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        BambuSigner::remove();
        _sendSigningStatus(req, 200);
    });
    // Body: {"cert_pem","key_pem","crl_pem"?} installs (and enables) a new
    // identity; {"enabled":bool} alone toggles the stored one.
    _server.on(AsyncURIMatcher::exact("/api/bambu-signing"), HTTP_POST, [](AsyncWebServerRequest*) {}, nullptr,
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t index, size_t total) {
            if (index == 0 && !_requireAuth(req)) return;
            if (!_accumulateBody(req, data, len, index, total, 32 * 1024)) return;
            JsonDocument body(&g_psramJsonAlloc);
            if (deserializeJson(body, (const char*)req->_tempObject, total)) {
                req->send(400, "application/json", "{\"error\":\"invalid JSON\"}");
                return;
            }
            if (body["cert_pem"].is<const char*>() || body["key_pem"].is<const char*>()) {
                String err = BambuSigner::install(body["cert_pem"] | "", body["key_pem"] | "",
                                                  body["crl_pem"] | "");
                if (err.length()) {
                    JsonDocument e; e["error"] = err;
                    String s; serializeJson(e, s);
                    req->send(400, "application/json", s);
                    return;
                }
            } else if (body["enabled"].is<bool>()) {
                if (!BambuSigner::status().configured) {
                    req->send(409, "application/json", "{\"error\":\"no certificate installed\"}");
                    return;
                }
                BambuSigner::setEnabled(body["enabled"].as<bool>());
            } else {
                req->send(400, "application/json", "{\"error\":\"need cert_pem+key_pem or enabled\"}");
                return;
            }
            _sendSigningStatus(req, 200);
        });
    _server.on(AsyncURIMatcher::exact("/api/discovery/printers"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        _handleDiscoveryPrinters(req);
    });
    // Core-weights DB (auto-learned empty-spool reference values).
    _server.on(AsyncURIMatcher::exact("/api/core-weights"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        _handleCoreWeightsGet(req);
    });
    _server.on(AsyncURIMatcher::exact("/api/core-weights"), HTTP_PUT,
        [](AsyncWebServerRequest*) {}, nullptr,
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
            if (!_requireAuth(req)) return;
            _handleCoreWeightsPut(req, data, len);
        });
    _server.on(AsyncURIMatcher::exact("/api/core-weights"), HTTP_DELETE, [this](AsyncWebServerRequest* req) {
        _handleCoreWeightsDelete(req);
    });

    // Quick-weights shortcut list for the wizard "Full" step.
    // Calibration weight presets (config for the LCD's scale-calibration
    // wizard). PUT replaces the whole list; the firmware normalises
    // (positive, sorted, deduped, capped) before persisting.
    _server.on(AsyncURIMatcher::exact("/api/calibration-presets"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        _handleCalibrationPresetsGet(req);
    });
    _server.on(AsyncURIMatcher::exact("/api/calibration-presets"), HTTP_PUT,
        [](AsyncWebServerRequest*) {}, nullptr,
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
            if (!_requireAuth(req)) return;
            _handleCalibrationPresetsPut(req, data, len);
        });

    _server.on(AsyncURIMatcher::exact("/api/quick-weights"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        _handleQuickWeightsGet(req);
    });
    _server.on(AsyncURIMatcher::exact("/api/quick-weights"), HTTP_POST,
        [](AsyncWebServerRequest*) {}, nullptr,
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
            if (!_requireAuth(req)) return;
            _handleQuickWeightsPost(req, data, len);
        });
    _server.on(AsyncURIMatcher::exact("/api/display-config"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        _handleDisplayConfigGet(req);
    });
    _server.on(AsyncURIMatcher::exact("/api/display-config"), HTTP_POST, [](AsyncWebServerRequest*) {}, nullptr,
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
            if (!_requireAuth(req)) return;
            _handleDisplayConfigPost(req, data, len);
        });

    _server.on(AsyncURIMatcher::exact("/api/discovery/scales"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        _handleDiscoveryScales(req);
    });

    // ── Scale-link forwarding ────────────────────────────────
    _server.on(AsyncURIMatcher::exact("/api/scale-link"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        _handleScaleLinkStatus(req);
    });
    _server.on(AsyncURIMatcher::exact("/api/scale-link/tare"), HTTP_POST, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        if (_scale) _scale->tare();
        req->send(200, "application/json", "{\"ok\":true}");
    });
    _server.on(AsyncURIMatcher::exact("/api/scale-link/calibrate"), HTTP_POST, [](AsyncWebServerRequest*) {}, nullptr,
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
            if (!_requireAuth(req)) return;
            JsonDocument doc;
            if (deserializeJson(doc, data, len)) {
                req->send(400, "application/json", "{\"ok\":false,\"error\":\"invalid JSON\"}");
                return;
            }
            int32_t w = doc["weight"] | 0;
            if (w <= 0) {
                req->send(400, "application/json", "{\"ok\":false,\"error\":\"weight must be > 0\"}");
                return;
            }
            if (_scale) _scale->calibrate(w);
            req->send(200, "application/json", "{\"ok\":true}");
        }
    );
    _server.on(AsyncURIMatcher::exact("/api/scale-link/read-tag"), HTTP_POST, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        if (_scale) _scale->readTag();
        req->send(200, "application/json", "{\"ok\":true}");
    });

    // Shared secret between console and its paired scale (future HMAC use).
    _server.on(AsyncURIMatcher::exact("/api/scale-secret"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        _handleScaleSecretGet(req);
    });
    _server.on(AsyncURIMatcher::exact("/api/scale-secret"), HTTP_POST, [](AsyncWebServerRequest*) {}, nullptr,
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
            _handleScaleSecretPost(req, data, len);
        }
    );

    // ── Bambu Lab cloud auth ────────────────────────────────
    _server.on(AsyncURIMatcher::exact("/api/bambu-cloud"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        _handleBambuCloudGet(req);
    });
    _server.on(AsyncURIMatcher::exact("/api/bambu-cloud"), HTTP_DELETE, [this](AsyncWebServerRequest* req) {
        _handleBambuCloudClear(req);
    });
    _server.on(AsyncURIMatcher::exact("/api/bambu-cloud/login"), HTTP_POST, [](AsyncWebServerRequest*) {}, nullptr,
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
            _handleBambuCloudLogin(req, data, len);
        }
    );
    _server.on(AsyncURIMatcher::exact("/api/bambu-cloud/login-code"), HTTP_POST, [](AsyncWebServerRequest*) {}, nullptr,
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
            _handleBambuCloudLoginCode(req, data, len);
        }
    );
    _server.on(AsyncURIMatcher::exact("/api/bambu-cloud/login-tfa"), HTTP_POST, [](AsyncWebServerRequest*) {}, nullptr,
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
            _handleBambuCloudLoginTfa(req, data, len);
        }
    );
    _server.on(AsyncURIMatcher::exact("/api/bambu-cloud/token"), HTTP_POST, [](AsyncWebServerRequest*) {}, nullptr,
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
            _handleBambuCloudSetToken(req, data, len);
        }
    );
    _server.on(AsyncURIMatcher::exact("/api/bambu-cloud/verify"), HTTP_POST, [this](AsyncWebServerRequest* req) {
        _handleBambuCloudVerify(req);
    });

    // ── Firmware upload (recovery path) ──────────────────────
    _server.on(AsyncURIMatcher::exact("/api/upload/firmware"), HTTP_POST,
        [this](AsyncWebServerRequest* req) {
            if (!_uploadAccepted) {
                const char* reason = _uploadRejectReason ? _uploadRejectReason : "unknown";
                Serial.printf("[Upload] Firmware response 400: %s\n", reason);
                char body[160];
                snprintf(body, sizeof(body),
                         "{\"ok\":false,\"error\":\"upload rejected (%s) — expected "
                         PRODUCT_NAME " firmware\"}", reason);
                req->send(400, "application/json", body);
                return;
            }
            Serial.println("[Upload] Firmware accepted — rebooting");
            req->send(200, "application/json", "{\"ok\":true}");
            spoolhardDeferredReboot();
        },
        [this](AsyncWebServerRequest* req, const String& filename, size_t index,
           uint8_t* data, size_t len, bool final) {
            if (index == 0) {
                if (!_requireAuth(req)) {
                    _uploadAccepted = false;
                    _uploadRejectReason = "unauthorized";
                    Update.abort();
                    return;
                }
                Serial.printf("[Upload] Firmware begin: %s\n", filename.c_str());
                // Default to rejected — only the full-success path below flips
                // this true. Guards against partial uploads, dropped
                // connections, and missing `final` chunks.
                _uploadAccepted = false;
                _uploadRejectReason = "incomplete upload";
                _uploadMatcher.reset();
                _uploadVersion.reset();
                _uploadContentLength = req->contentLength();
                _uploadLastReportedPct = -1;
                // First-pass label: just the filename. Will be replaced with
                // the version string once app_desc is parsed (a handful of
                // chunks later).
                _uploadLabel = filename;
                if (_onUploadStarted) _onUploadStarted("firmware");
                if (_onUploadProgress) _onUploadProgress(0, "firmware", _uploadLabel.c_str());
                if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) {
                    Serial.printf("[Upload] Begin failed: %s\n", Update.errorString());
                    _uploadRejectReason = "Update.begin failed";
                    return;
                }
            }
            _uploadMatcher.feed(data, len);
            // Upgrade the label to "v<version>" as soon as the header is in.
            bool versionWasParsed = _uploadVersion.parsed;
            _uploadVersion.feed(data, len);
            if (!versionWasParsed && _uploadVersion.parsed && _uploadVersion.version[0]) {
                _uploadLabel = String("v") + _uploadVersion.version;
                Serial.printf("[Upload] Firmware version detected: %s\n", _uploadLabel.c_str());
            }
            if (Update.isRunning()) Update.write(data, len);

            // Throttle progress updates to every 5% (or the final chunk).
            if (_onUploadProgress && _uploadContentLength > 0) {
                int pct = (int)((uint64_t)(index + len) * 100 / _uploadContentLength);
                if (pct > 100) pct = 100;
                if (pct - _uploadLastReportedPct >= 5 || final) {
                    _uploadLastReportedPct = pct;
                    _onUploadProgress(pct, "firmware", _uploadLabel.c_str());
                }
            }

            if (final) {
                Serial.printf("[Upload] Firmware final: %u bytes, signature %s\n",
                              (unsigned)(index + len),
                              _uploadMatcher.matched() ? "OK" : "MISSING");
                if (!_uploadMatcher.matched()) {
                    Serial.println("[Upload] Firmware rejected: product signature missing");
                    Update.abort();
                    _uploadRejectReason = "wrong product";
                    return;
                }
                if (!Update.end(true)) {
                    Serial.printf("[Upload] Firmware commit failed: %s\n", Update.errorString());
                    _uploadRejectReason = "commit failed";
                    return;
                }
                _uploadAccepted = true;
            }
        }
    );

    // ── Frontend upload (web UI served from SPIFFS) ──────────
    // Path stays /api/upload/spiffs so older uploaders still work; only the
    // release filename and user-visible labels are renamed.
    // Response contract: 400/409 {"ok":false,"error":..} on rejection/failure
    // (FS formatted), 200 {"ok":true} if already verified, else
    // 202 {"ok":true,"status":"verifying"} — verify (flash readback hash +
    // remount + read every file) runs in a task, never on AsyncTCP; poll
    // GET /api/upload/spiffs/status. Reboots ~2.5 s after phase "ok".
    // Optional ?sha256=<hex> / X-Sha256 header checks the image bytes.
    _server.on(AsyncURIMatcher::exact("/api/upload/spiffs"), HTTP_POST,
        [this](AsyncWebServerRequest* req) {
            if (!_requireAuth(req)) return;
            if (req != _spiffsReq || !SpiffsUpload::isCurrent(_spiffsTok)) {
                const char* e = _spiffsBeginErr ? _spiffsBeginErr : "no upload in progress";
                req->send(_spiffsBeginErr ? 409 : 400, "application/json",
                          String("{\"ok\":false,\"error\":\"") + e + "\"}");
                _spiffsBeginErr = nullptr;
                return;
            }
            if (SpiffsUpload::failed(_spiffsTok)) {
                req->send(400, "application/json", String("{\"ok\":false,\"error\":\"") + SpiffsUpload::error() + "\"}");
                return;
            }
            if (SpiffsUpload::phase() == SpiffsUpload::Phase::Ok) {
                req->send(200, "application/json", "{\"ok\":true}");
            } else {
                req->send(202, "application/json", "{\"ok\":true,\"status\":\"verifying\"}");
            }
        },
        [this](AsyncWebServerRequest* req, const String& filename, size_t index,
           uint8_t* data, size_t len, bool final) {
            if (index == 0) {
                _spiffsBeginErr = nullptr;
                if (!_requireAuth(req)) return;
                Serial.printf("[Upload] Frontend begin: %s\n", filename.c_str());
                _uploadMatcher.reset();
                _uploadVersion.reset();
                _uploadContentLength = req->contentLength();
                _uploadLastReportedPct = -1;
                _uploadLabel = filename;
                if (_onUploadStarted) _onUploadStarted("spiffs");
                if (_onUploadProgress) _onUploadProgress(0, "spiffs", _uploadLabel.c_str());
                const char* berr = nullptr;
                uint32_t tok = SpiffsUpload::begin(&berr, SPOOLHARD_PRODUCT_SIGNATURE);
                if (!tok) {
                    _spiffsBeginErr = berr;
                    if (req == _spiffsReq) _spiffsReq = nullptr;
                    Serial.printf("[Upload] Begin failed: %s\n", berr);
                    return;
                }
                _spiffsReq = req;
                _spiffsTok = tok;
                String sh = req->hasParam("sha256") ? req->getParam("sha256")->value()
                                                    : req->header("X-Sha256");
                if (sh.length()) SpiffsUpload::setExpectedSha256(_spiffsTok, sh.c_str());
            }
            if (req != _spiffsReq || !SpiffsUpload::owns(_spiffsTok)) return;
            _uploadMatcher.feed(data, len);
            // Scan the SPIFFS stream for the same marker we plant in the
            // firmware binary — release.sh writes a plain-text file into
            // the data/ dir so the raw bytes end up in the mkspiffs image.
            bool versionWasParsed = _uploadVersion.parsed;
            _uploadVersion.feed(data, len);
            if (!versionWasParsed && _uploadVersion.parsed && _uploadVersion.version[0]) {
                _uploadLabel = String("v") + _uploadVersion.version;
                Serial.printf("[Upload] Frontend version detected: %s\n", _uploadLabel.c_str());
            }
            SpiffsUpload::write(_spiffsTok, data, len);

            if (_onUploadProgress && _uploadContentLength > 0) {
                int pct = (int)((uint64_t)(index + len) * 100 / _uploadContentLength);
                if (pct > 100) pct = 100;
                if (pct - _uploadLastReportedPct >= 5 || final) {
                    _uploadLastReportedPct = pct;
                    _onUploadProgress(pct, "spiffs", _uploadLabel.c_str());
                }
            }

            if (final) {
                Serial.printf("[Upload] Frontend final: %u bytes, signature %s\n",
                              (unsigned)(index + len),
                              _uploadMatcher.matched() ? "OK" : "MISSING");
                if (!_uploadMatcher.matched()) {
                    Serial.println("[Upload] Frontend rejected: product signature missing");
                    SpiffsUpload::fail(_spiffsTok, "wrong product - expected " PRODUCT_NAME " frontend");
                }
                SpiffsUpload::finish(_spiffsTok, true);
            }
        }
    );

    _server.on("/api/upload/spiffs/status", HTTP_GET, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        using P = SpiffsUpload::Phase;
        P ph = SpiffsUpload::phase();
        const char* n = ph == P::Writing ? "writing" : ph == P::Verifying ? "verifying"
                      : ph == P::Ok ? "ok" : ph == P::Failed ? "failed" : "idle";
        req->send(200, "application/json", String("{\"phase\":\"") + n + "\",\"error\":\""
                  + (ph == P::Failed ? SpiffsUpload::error() : "") + "\"}");
    });

    // ── Filaments library (SD-resident, flat JSONL) ──────────
    // User ships a `filaments.jsonl` generated by the build pipeline
    // (scripts/build_filaments_db.sh — name kept for CI compat). Each
    // line is one resolved filament preset; the firmware parses them
    // into RAM at boot via StockFilamentsStore so the LCD picker can
    // show stock filaments alongside user-created ones, and the React
    // frontend pulls the same file via GET /api/filaments and parses
    // it client-side (no sql.js, no SQLite client on-device).
    //
    // Path is relative to the SD root: Arduino's VFS wrapper prepends
    // the mountpoint (SD_MOUNT = "/sd") internally, so passing
    // "/sd/..." here would collide into "/sd/sd/..." and fail to open.
    static constexpr const char* FILAMENTS_RELPATH = "/filaments.jsonl";

    _server.on(AsyncURIMatcher::exact("/api/upload/filaments"), HTTP_POST,
        [this](AsyncWebServerRequest* req) {
            if (!_filamentsUploadOk) {
                char body[160];
                snprintf(body, sizeof(body),
                         "{\"ok\":false,\"error\":\"%s\"}",
                         _filamentsUploadErr ? _filamentsUploadErr : "unknown");
                req->send(400, "application/json", body);
                return;
            }
            char body[96];
            snprintf(body, sizeof(body),
                     "{\"ok\":true,\"size\":%u}", (unsigned)_filamentsUploadBytes);
            req->send(200, "application/json", body);
        },
        [this](AsyncWebServerRequest* req, const String& filename, size_t index,
               uint8_t* data, size_t len, bool final) {
            // NOTE: intentionally do NOT fire _onUploadStarted /
            // _onUploadProgress here. Those callbacks are wired straight to
            // ui_show_ota_progress() in main.cpp — which takes over the LCD
            // with the "Updating firmware" screen and never transitions
            // back. This is a user-data upload, not a firmware flash; the
            // browser's DropZone already shows its own XHR-driven progress
            // bar, and the LCD stays put on whatever screen was active.
            if (index == 0) {
                _filamentsUploadOk    = false;
                _filamentsUploadErr   = "incomplete upload";
                _filamentsUploadBytes = 0;
                if (!_requireAuth(req)) { _filamentsUploadErr = "unauthorized"; return; }
                if (!g_sd.isMounted()) { _filamentsUploadErr = "SD card not mounted"; return; }
                Serial.printf("[Upload] filaments.db begin: %s\n", filename.c_str());
                SdLock sdl;   // per-chunk lock; the File stays open between chunks
                if (!sdl) { _filamentsUploadErr = "SD busy"; return; }
                if (_filamentsUploadFile) _filamentsUploadFile.close();
                _filamentsUploadFile = SD.open(FILAMENTS_RELPATH, FILE_WRITE);
                if (!_filamentsUploadFile) { _filamentsUploadErr = "SD open for write failed"; return; }
            }
            if (_filamentsUploadFile) {
                SdLock sdl;
                if (!sdl) {
                    _filamentsUploadErr = "SD busy";
                    _filamentsUploadFile.close();
                    return;
                }
                size_t w = _filamentsUploadFile.write(data, len);
                if (w != len) {
                    _filamentsUploadErr = "SD write short -- card full?";
                    _filamentsUploadFile.close();
                    SD.remove(FILAMENTS_RELPATH);
                    return;
                }
                _filamentsUploadBytes += w;
            }
            if (final) {
                if (_filamentsUploadFile) {
                    SdLock sdl;
                    _filamentsUploadFile.flush();
                    _filamentsUploadFile.close();
                }
                Serial.printf("[Upload] filaments.jsonl final: %u bytes\n",
                              (unsigned)_filamentsUploadBytes);
                _filamentsUploadOk = (_filamentsUploadBytes > 0);
                if (!_filamentsUploadOk) {
                    _filamentsUploadErr = "zero-length upload";
                } else {
                    // Reload the in-memory stock-filament cache so the
                    // new file takes effect without a reboot — the LCD
                    // wizard's New Filament picker will see the new
                    // rows on next open.
                    g_stock_filaments.reload();
                    pushFilamentsInfo();
                }
            }
        }
    );

    // IMPORTANT: AsyncWebServer matches routes prefix-style (registered uri
    // + "/" against the incoming url), so `/api/filaments` silently
    // swallows `/api/filaments/info` unless the more-specific route is
    // registered first. Earlier ordering caused the info endpoint to stream
    // the actual .db file instead of JSON, which the frontend parsed as an
    // empty object → "No library uploaded yet" even after a clean upload.
    _server.on(AsyncURIMatcher::exact("/api/filaments/info"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        JsonDocument doc;
        doc["present"]    = false;
        doc["sd_mounted"] = g_sd.isMounted();
        if (g_sd.isMounted()) {
            SdLock sdl;
            if (sdl && SD.exists(FILAMENTS_RELPATH)) {
                File f = SD.open(FILAMENTS_RELPATH, FILE_READ);
                if (f) {
                    doc["present"] = true;
                    doc["size"]    = (uint32_t)f.size();
                    doc["mtime_s"] = (uint32_t)f.getLastWrite();   // FAT mtime, seconds since epoch
                    f.close();
                }
            }
        }
        String out; serializeJson(doc, out);
        req->send(200, "application/json", out);
    });

    _server.on(AsyncURIMatcher::exact("/api/filaments"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        if (!sdExistsLocked(FILAMENTS_RELPATH)) {
            req->send(404, "application/json", "{\"error\":\"no library uploaded\"}");
            return;
        }
        // Content type: JSON Lines per RFC 8259 / IANA convention. Some
        // clients are happier with text/plain; we return JSONL's own
        // type so the React fetch() side can branch on it cleanly.
        if (!sendSdFile(req, FILAMENTS_RELPATH, "application/x-ndjson"))
            req->send(503, "application/json", "{\"error\":\"SD busy\"}");
    });

    // Downloads the blob the most recent FTP debug "download" op wrote
    // to /ftp_dl.bin on the SD card. SD.open paths are bare `/foo` —
    // the wrong-prefix `/sd/...` form silently fails. Auth-gated; sent
    // as attachment so the browser saves rather than rendering bytes.
    _server.on(AsyncURIMatcher::exact("/api/ftp-download"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        if (!sdExistsLocked("/ftp_dl.bin") ||
            !sendSdFile(req, "/ftp_dl.bin", "application/octet-stream", "ftp_dl.bin")) {
            req->send(404, "application/json", "{\"error\":\"no download available\"}");
        }
    });

    _server.on(AsyncURIMatcher::exact("/api/filaments"), HTTP_DELETE, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        if (!g_sd.isMounted()) {
            req->send(503, "application/json", "{\"error\":\"SD card not mounted\"}");
            return;
        }
        {
            SdLock sdl;
            if (!sdl) {
                req->send(503, "application/json", "{\"error\":\"SD busy\"}");
                return;
            }
            if (!SD.exists(FILAMENTS_RELPATH)) {
                req->send(404, "application/json", "{\"error\":\"no library uploaded\"}");
                return;
            }
            if (!SD.remove(FILAMENTS_RELPATH)) {
                req->send(500, "application/json", "{\"error\":\"delete failed\"}");
                return;
            }
        }
        pushFilamentsInfo();
        req->send(200, "application/json", "{\"ok\":true}");
    });

    // ── Debug toggles (session-only) ─────────────────────────
    _server.on(AsyncURIMatcher::exact("/api/debug/config"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        JsonDocument doc;
        doc["log_ams"] = _logAmsRaw;
        doc["lcd_debug"] = _lcdDebug;
        doc["nfc_debug"] = _nfcDebug;
        doc["analysis_debug"] = _analysisDebug;
        doc["inflate_psram"] = g_analysisInflatePsram.load();
        String out; serializeJson(doc, out);
        req->send(200, "application/json", out);
    });
    _server.on(AsyncURIMatcher::exact("/api/debug/config"), HTTP_POST, [](AsyncWebServerRequest*) {}, nullptr,
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t, size_t) {
            if (!_requireAuth(req)) return;
            JsonDocument body;
            if (deserializeJson(body, data, len)) {
                req->send(400, "application/json", "{\"error\":\"invalid JSON\"}");
                return;
            }
            // Only patch keys that are present — leaves other flags alone if
            // we add more later.
            if (body["log_ams"].is<bool>()) _logAmsRaw = body["log_ams"].as<bool>();
            if (body["lcd_debug"].is<bool>()) {
                _lcdDebug = body["lcd_debug"].as<bool>();
                if (!_lcdDebug) ConsoleDisplay::snapshotRelease();
            }
            if (body["nfc_debug"].is<bool>()) _nfcDebug = body["nfc_debug"].as<bool>();
            if (body["analysis_debug"].is<bool>()) _analysisDebug = body["analysis_debug"].as<bool>();
            if (body["inflate_psram"].is<bool>()) g_analysisInflatePsram = body["inflate_psram"].as<bool>();
            JsonDocument resp; resp["log_ams"] = _logAmsRaw; resp["lcd_debug"] = _lcdDebug;
            resp["nfc_debug"] = _nfcDebug;
            resp["analysis_debug"] = _analysisDebug;
            resp["inflate_psram"] = g_analysisInflatePsram.load();
            String out; serializeJson(resp, out);
            req->send(200, "application/json", out);
        }
    );

    // ── Debug LCD access (needs auth AND Config -> Debug "lcd_debug" on) ──
    // GET: 202 while the snapshot task renders (poll again), 200 BMP when
    // ready, 409 if another stream is active, 403 toggle off.
    _server.on(AsyncURIMatcher::exact("/api/debug/lcd.bmp"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        if (!_lcdDebug) { req->send(403, "application/json", "{\"error\":\"lcd_debug off\"}"); return; }
        switch (ConsoleDisplay::snapshotRequest()) {
        case ConsoleDisplay::SNAP_PENDING:
            req->send(202, "application/json", "{\"state\":\"capturing\"}");
            return;
        case ConsoleDisplay::SNAP_BUSY:
            req->send(409, "application/json", "{\"error\":\"snapshot stream busy\"}");
            return;
        case ConsoleDisplay::SNAP_FAILED:
            req->send(500, "application/json", "{\"error\":\"snapshot failed\"}");
            return;
        case ConsoleDisplay::SNAP_READY: break;
        }
        auto st = ConsoleDisplay::snapshotClaim();
        if (!st) { req->send(500, "application/json", "{\"error\":\"snapshot lost\"}"); return; }
        // The lambda's shared_ptr owns the pixel buffer; it is released when
        // the response is destroyed (completion or disconnect).
        auto* resp = req->beginChunkedResponse("image/bmp",
            [st](uint8_t* buf, size_t maxLen, size_t index) -> size_t {
                return ConsoleDisplay::snapshotFill(*st, buf, maxLen, index);
            });
        resp->addHeader("Cache-Control", "no-store");
        req->send(resp);
    });
    _server.on(AsyncURIMatcher::exact("/api/debug/lcd/touch"), HTTP_POST, [](AsyncWebServerRequest*) {}, nullptr,
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t index, size_t total) {
            if (!_requireAuth(req)) return;
            if (!_lcdDebug) { req->send(403, "application/json", "{\"error\":\"lcd_debug off\"}"); return; }
            if (index != 0 || len != total) {
                req->send(400, "application/json", "{\"error\":\"body too fragmented\"}");
                return;
            }
            JsonDocument body;
            if (deserializeJson(body, data, len)) {
                req->send(400, "application/json", "{\"error\":\"invalid JSON\"}");
                return;
            }
            if (!body["x"].is<int>() || !body["y"].is<int>() || !body["action"].is<const char*>()) {
                req->send(400, "application/json", "{\"error\":\"need x,y,action\"}");
                return;
            }
            int x = body["x"].as<int>(), y = body["y"].as<int>();
            const char* a = body["action"].as<const char*>();
            uint8_t act;
            if      (!strcmp(a, "tap"))     act = 0;
            else if (!strcmp(a, "press"))   act = 1;
            else if (!strcmp(a, "release")) act = 2;
            else { req->send(400, "application/json", "{\"error\":\"bad action\"}"); return; }
            if (x < 0 || x > 479 || y < 0 || y > 319) {
                req->send(400, "application/json", "{\"error\":\"x 0..479, y 0..319\"}");
                return;
            }
            if (!ConsoleDisplay::injectTouch((uint16_t)x, (uint16_t)y, act)) {
                req->send(409, "application/json", "{\"error\":\"touch busy\"}");
                return;
            }
            req->send(200, "application/json", "{\"ok\":true}");
        }
    );
    // Fake tag scan for remote UI testing (wizard without a physical tag).
    // Same gate as touch injection. Queued; loopTask runs the normal
    // tag-read path with source "Debug".
    _server.on(AsyncURIMatcher::exact("/api/debug/lcd/tag"), HTTP_POST, [](AsyncWebServerRequest*) {}, nullptr,
        [this](AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t index, size_t total) {
            if (!_requireAuth(req)) return;
            if (!_lcdDebug) { req->send(403, "application/json", "{\"error\":\"lcd_debug off\"}"); return; }
            if (index != 0 || len != total) {
                req->send(400, "application/json", "{\"error\":\"body too fragmented\"}");
                return;
            }
            JsonDocument body;
            if (deserializeJson(body, data, len) || !body["uid"].is<const char*>()) {
                req->send(400, "application/json", "{\"error\":\"need uid\"}");
                return;
            }
            const char* uid = body["uid"].as<const char*>();
            size_t n = strlen(uid);
            bool ok = n >= 8 && n <= 20 && n % 2 == 0;
            for (size_t i = 0; ok && i < n; ++i) ok = isxdigit((unsigned char)uid[i]);
            if (!ok) { req->send(400, "application/json", "{\"error\":\"uid: 8..20 hex chars\"}"); return; }
            if (!_onInjectTag || !_onInjectTag(uid)) {
                req->send(409, "application/json", "{\"error\":\"tag busy\"}");
                return;
            }
            req->send(200, "application/json", "{\"ok\":true}");
        }
    );
    // Inflate-placement timings of each printer's last analysis run. Needs
    // the session-only analysis_debug toggle. Read-only.
    _server.on(AsyncURIMatcher::exact("/api/debug/analysis"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        if (!_analysisDebug) {
            req->send(403, "application/json", "{\"error\":\"analysis_debug is off\"}");
            return;
        }
        JsonDocument doc;
        doc["inflate_psram"] = g_analysisInflatePsram.load();
        doc["free_internal"] = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        JsonArray arr = doc["printers"].to<JsonArray>();
        for (const auto& up : g_bambu.printers()) {
            const InflateStats& st = up->inflateStats();
            JsonObject o = arr.add<JsonObject>();
            o["serial"] = up->config().serial;
            o["in_progress"] = up->analysisInProgress();
            o["valid"] = st.valid; o["ok"] = st.ok; o["deflate"] = st.deflate;
            o["psram"] = st.psram; o["requested_psram"] = st.requested_psram;
            o["fallback"] = st.fallback;
            o["total_ms"] = st.total_ms; o["stream_ms"] = st.stream_ms;
            o["inflate_ms"] = st.inflate_ms; o["feed_ms"] = st.feed_ms;
            o["bytes_in"] = st.bytes_in; o["bytes_out"] = st.bytes_out;
            o["decomp_size"] = st.decomp_size;
            o["free_int_start"] = st.free_int_start; o["free_int_min"] = st.free_int_min;
        }
        String out; serializeJson(doc, out);
        req->send(200, "application/json", out);
    });
    // Read-only dump of the last tag nfc_task detected (seqlock snapshot; the
    // handler never touches the PN532). Requires the session-only nfc_debug
    // toggle (POST /api/debug/config {"nfc_debug":true}).
    _server.on(AsyncURIMatcher::exact("/api/debug/nfc"), HTTP_GET, [this](AsyncWebServerRequest* req) {
        if (!_requireAuth(req)) return;
        NfcReader* n = NfcReader::instance();
        if (!_nfcDebug) {
            req->send(403, "application/json", "{\"error\":\"nfc_debug is off\"}");
            return;
        }
        if (!n) {
            req->send(503, "application/json", "{\"error\":\"nfc reader not started\"}");
            return;
        }
        static NfcReader::DebugSnap sn;   // ~0.7 KB; AsyncTCP handlers are serialised
        if (!n->debugSnapshot(sn)) {
            req->send(503, "application/json", "{\"error\":\"snapshot busy\"}");
            return;
        }
        auto hex = [](const uint8_t* d, size_t len) {
            String o; o.reserve(len * 2);
            char b[3];
            for (size_t i = 0; i < len; i++) { snprintf(b, sizeof(b), "%02X", d[i]); o += b; }
            return o;
        };
        JsonDocument doc(&g_psramJsonAlloc);
        doc["available"]   = n->available();
        doc["now_ms"]      = millis();
        JsonObject c = doc["counters"].to<JsonObject>();
        c["polls"] = n->pollCount(); c["page_reads"] = n->pageReads();
        c["events"] = n->eventCount(); c["dropped"] = n->droppedCount();
        doc["valid"] = sn.valid;
        if (sn.valid) {
            doc["uid"]       = sn.uid;
            doc["uid_len"]   = sn.uidLen;
            char t[8];
            snprintf(t, sizeof(t), "0x%02X", sn.sak);   doc["sak"]  = t;
            char a[8];
            snprintf(a, sizeof(a), "0x%04X", sn.atqa);  doc["atqa"] = a;
            doc["present"]   = sn.present;
            doc["readable"]  = sn.readable;
            static const char* const paths[] = {"none", "batch", "single", "failed"};
            doc["read_path"] = paths[sn.path & 3];
            doc["url"]       = sn.url;
            doc["detect_ms"] = sn.detectMs;
            doc["removed_ms"] = sn.removedMs;
            JsonArray reads = doc["reads"].to<JsonArray>();
            for (uint8_t i = 0; i < sn.nReads; i++) {
                JsonObject r = reads.add<JsonObject>();
                r["page"] = sn.reads[i].page;
                r["ok"]   = (bool)sn.reads[i].ok;
                r["raw"]  = hex(sn.reads[i].raw, sn.reads[i].len);
            }
            doc["raw_pages_4_19"] = hex(sn.raw, sn.rawLen);
            // Tiny decode of the NDEF TLV + first record header at page 4.
            JsonObject nd = doc["ndef"].to<JsonObject>();
            const uint8_t* r = sn.raw;
            size_t L = sn.rawLen;
            nd["tlv_03"] = (L > 2 && r[0] == 0x03);
            if (L > 2 && r[0] == 0x03) {
                size_t i = 1; uint32_t msgLen = r[i++];
                if (msgLen == 0xFF && L > 4) { msgLen = (r[i] << 8) | r[i + 1]; i += 2; }
                nd["message_len"] = msgLen;
                if (msgLen > 0 && i + 3 < L) {
                    uint8_t fl = r[i++];
                    uint8_t typeLen = r[i++];
                    uint32_t payLen = 0;
                    if (fl & 0x10) { payLen = r[i++]; }
                    else if (i + 4 <= L) { payLen = ((uint32_t)r[i] << 24) | (r[i+1] << 16) | (r[i+2] << 8) | r[i+3]; i += 4; }
                    uint8_t idLen = ((fl & 0x08) && i < L) ? r[i++] : 0;
                    static const char* const tnfs[] = {"empty", "well-known", "mime", "absolute-uri", "external", "unknown", "unchanged", "reserved"};
                    nd["tnf"]          = tnfs[fl & 7];
                    nd["tnf_raw"]      = fl & 7;
                    nd["header_flags"] = fl;
                    nd["type_len"]     = typeLen;
                    nd["payload_len"]  = payLen;
                    nd["id_len"]       = idLen;
                    if (i + typeLen <= L) {
                        String ty;
                        for (uint8_t k = 0; k < typeLen; k++)
                            ty += (char)((r[i+k] >= 32 && r[i+k] < 127) ? r[i+k] : '.');
                        nd["type"] = ty;
                    }
                }
            }
        }
        String out; serializeJson(doc, out);
        req->send(200, "application/json", out);
    });

    // ── Static SPA from SPIFFS ───────────────────────────────
    // Root: serve the gzipped SPA index explicitly so we don't depend on
    // serveStatic's auto-gzip variant handling.
    _server.on("/", HTTP_GET, [](AsyncWebServerRequest* req) {
        Serial.printf("[HTTP] GET / from %s\n", req->client()->remoteIP().toString().c_str());
        if (SPIFFS.exists("/index.html.gz")) {
            auto* resp = req->beginResponse(SPIFFS, "/index.html.gz", "text/html");
            resp->addHeader("Content-Encoding", "gzip");
            resp->addHeader("Cache-Control", "no-cache");
            req->send(resp);
        } else if (SPIFFS.exists("/index.html")) {
            req->send(SPIFFS, "/index.html", "text/html");
        } else {
            req->send(200, "text/html",
                "<h1>SpoolHard Console</h1>"
                "<p>Frontend not installed. Upload via /api/upload/spiffs.</p>");
        }
    });

    // Serve static assets. Auto-gzip support: if a `.gz` variant exists in
    // SPIFFS, serveStatic serves it with Content-Encoding: gzip.
    // Cache policy: Vite emits content-hashed files under /a/ (safe to cache
    // forever); everything else (index.html and any other un-hashed entry)
    // must revalidate on every load or a firmware/frontend update stays
    // invisible for up to a day. Hashed dir first: the root handler would
    // otherwise claim those URLs too.
    _server.serveStatic("/a/", SPIFFS, "/a/")
           .setCacheControl("public, max-age=31536000, immutable");
    _server.serveStatic("/", SPIFFS, "/")
           .setDefaultFile("index.html")
           .setCacheControl("no-cache");

    // Log every incoming request that isn't handled by a registered route.
    // Helps diagnose 404s from the SPA or missing assets.
    _server.on(AsyncURIMatcher::exact("/__debug/list"), HTTP_GET, [](AsyncWebServerRequest* req) {
        String out = "SPIFFS files:\n";
        File root = SPIFFS.open("/");
        File f = root.openNextFile();
        while (f) {
            out += String(f.path()) + "  " + String(f.size()) + "\n";
            f = root.openNextFile();
        }
        req->send(200, "text/plain", out);
    });

    _server.onNotFound([](AsyncWebServerRequest* req) {
        Serial.printf("[HTTP] 404-fallback %s %s from %s\n",
                      req->methodToString(), req->url().c_str(),
                      req->client()->remoteIP().toString().c_str());
        if (req->method() == HTTP_GET &&
            !req->url().startsWith("/api/") &&
            !req->url().startsWith("/captive")) {
            if (SPIFFS.exists("/index.html.gz")) {
                auto* resp = req->beginResponse(SPIFFS, "/index.html.gz", "text/html");
                resp->addHeader("Content-Encoding", "gzip");
                req->send(resp);
            } else if (SPIFFS.exists("/index.html")) {
                req->send(SPIFFS, "/index.html", "text/html");
            } else {
                req->send(200, "text/html",
                    "<h1>SpoolHard Console</h1>"
                    "<p>Frontend not installed. Upload via /api/upload/spiffs.</p>");
            }
        } else {
            req->send(404, "text/plain", "Not found");
        }
    });
}

// ── Handlers ─────────────────────────────────────────────────

// Same shape `/api/wifi-status` returns. Shared between the HTTP
// handler and `pushWifiStatus()` so the wire bytes are identical.
static void serializeWifiStatus(JsonDocument& doc) {
    Preferences prefs;
    prefs.begin(NVS_NS_WIFI, true);
    bool configured    = prefs.isKey(NVS_KEY_SSID);
    String ssid        = prefs.getString(NVS_KEY_SSID, "");
    String pinnedBssid = prefs.getString(NVS_KEY_PINNED_BSSID, "");
    prefs.end();

    bool connected = (WiFi.status() == WL_CONNECTED);
    doc["configured"]   = configured && !ssid.isEmpty();
    doc["connected"]    = connected;
    doc["ssid"]         = connected ? WiFi.SSID() : ssid;
    doc["ip"]           = connected ? WiFi.localIP().toString() : "";
    doc["rssi"]         = connected ? WiFi.RSSI() : 0;
    doc["bssid"]        = connected ? WiFi.BSSIDstr() : "";
    doc["channel"]      = connected ? WiFi.channel() : 0;
    doc["pinned_bssid"] = pinnedBssid;
}

void ConsoleWebServer::_handleWifiStatus(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    JsonDocument doc;
    serializeWifiStatus(doc);
    String r; serializeJson(doc, r);
    req->send(200, "application/json", r);
}

void ConsoleWebServer::_handleOtaConfigGet(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    OtaConfig cfg; cfg.load();
    JsonDocument doc;
    doc["url"]               = cfg.url;
    doc["use_ssl"]           = cfg.use_ssl;
    doc["verify_ssl"]        = cfg.verify_ssl;
    doc["check_enabled"]     = cfg.check_enabled;
    doc["check_interval_h"]  = cfg.check_interval_h;
    String r; serializeJson(doc, r);
    req->send(200, "application/json", r);
}

void ConsoleWebServer::_handleOtaConfigPost(AsyncWebServerRequest* req, uint8_t* data, size_t len) {
    if (!_requireAuth(req)) return;
    JsonDocument doc;
    if (deserializeJson(doc, data, len)) {
        req->send(400, "application/json", "{\"error\":\"invalid JSON\"}");
        return;
    }
    OtaConfig cfg; cfg.load();
    if (doc["url"].is<const char*>())     cfg.url        = doc["url"].as<String>();
    if (doc["use_ssl"].is<bool>())        cfg.use_ssl    = doc["use_ssl"];
    if (doc["verify_ssl"].is<bool>())     cfg.verify_ssl = doc["verify_ssl"];
    if (doc["check_enabled"].is<bool>())  cfg.check_enabled    = doc["check_enabled"];
    if (doc["check_interval_h"].is<uint32_t>()) {
        uint32_t h = doc["check_interval_h"];
        if (h < kOtaCheckIntervalMin) h = kOtaCheckIntervalMin;
        if (h > kOtaCheckIntervalMax) h = kOtaCheckIntervalMax;
        cfg.check_interval_h = h;
    }
    if (!cfg.use_ssl) cfg.verify_ssl = false;
    cfg.save();

    JsonDocument r;
    r["url"]              = cfg.url;
    r["use_ssl"]          = cfg.use_ssl;
    r["verify_ssl"]       = cfg.verify_ssl;
    r["check_enabled"]    = cfg.check_enabled;
    r["check_interval_h"] = cfg.check_interval_h;
    String s; serializeJson(r, s);
    req->send(200, "application/json", s);
}

// Same shape `/api/ota-status` returns. Shared between the HTTP
// handler and `pushOtaStatus()`.
static void serializeOtaStatus(JsonDocument& doc, ScaleLink* sc) {
    OtaConfig cfg; cfg.load();
    auto p = g_ota_checker.pending();
    doc["check_enabled"]     = cfg.check_enabled;
    doc["check_interval_h"] = cfg.check_interval_h;
    doc["last_check_ts"]    = g_ota_checker.lastCheckTs();
    doc["last_check_status"] = g_ota_checker.lastStatus();
    doc["check_in_flight"]  = g_ota_checker.checkInFlight();

    JsonObject console = doc["console"].to<JsonObject>();
    console["firmware_current"] = p.firmware_current;
    console["firmware_latest"]  = p.firmware_latest;
    console["frontend_current"] = p.frontend_current;
    console["frontend_latest"]  = p.frontend_latest;
    console["pending"]          = p.firmware || p.frontend;
    if (g_ota_in_flight.valid) {
        JsonObject ip = console["in_progress"].to<JsonObject>();
        ip["kind"]    = g_ota_in_flight.kind;
        ip["percent"] = g_ota_in_flight.percent;
    }

    // Scale block: link state and the cached OtaPending snapshot are
    // reported independently. Earlier code only emitted version fields
    // when (linkUp && sop.valid), which had the awkward effect of
    // showing "unavailable" + "scale waiting" during the brief window
    // between WS reconnect and the scale's first push — and on every
    // link flap. Now: link reflects the live WS state; versions come
    // from the cache whenever it's been seeded at least once. The
    // cache survives disconnects (see ScaleLink::_markDisconnected) so
    // the UI keeps the last-known snapshot until a fresh one arrives.
    JsonObject scale = doc["scale"].to<JsonObject>();
    bool linkUp = sc && sc->isConnected();
    const auto& sop = sc ? sc->scaleOtaPending() : ScaleLink::ScaleOtaPending{};
    String fwFromHandshake = sc ? sc->scaleFirmwareVersion() : String();
    // Three-tier link state: offline (no WS), waiting (WS up but we have
    // no version info at all), online (we have at least the current FW
    // version from the ScaleVersion handshake). The OtaPending push from
    // the scale's own checker may arrive seconds-to-minutes later — in
    // the meantime the user still wants to see what version is running,
    // not a perpetual "waiting" pill.
    bool haveAnyInfo = sop.valid || fwFromHandshake.length() > 0;
    scale["link"] = linkUp ? (haveAnyInfo ? "online" : "waiting") : "offline";
    if (sop.valid) {
        scale["firmware_current"]  = sop.firmware_current;
        scale["firmware_latest"]   = sop.firmware_latest;
        scale["frontend_current"]  = sop.frontend_current;
        scale["frontend_latest"]   = sop.frontend_latest;
        scale["last_check_ts"]     = sop.last_check_ts;
        scale["last_check_status"] = sop.last_check_status;
        scale["pending"]           = sop.firmware_update || sop.frontend_update;
    } else if (fwFromHandshake.length()) {
        // Partial info: the scale told us its current FW on handshake but
        // hasn't pushed an OtaPending yet (its checker may not have
        // completed a manifest fetch). Surface what we know.
        scale["firmware_current"]  = fwFromHandshake;
        scale["pending"]           = false;
    } else {
        scale["pending"] = false;
    }
    if (sc) {
        const auto& sif = sc->scaleOtaInFlight();
        if (sif.valid) {
            JsonObject ip = scale["in_progress"].to<JsonObject>();
            ip["kind"]    = sif.kind;
            ip["percent"] = sif.percent;
        }
    }
}

void ConsoleWebServer::_handleOtaStatus(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    JsonDocument doc;
    serializeOtaStatus(doc, _scale);
    String s; serializeJson(doc, s);
    req->send(200, "application/json", s);
}

// Same shape `/api/firmware-info` returns. Shared.
static void serializeFirmwareInfo(JsonDocument& doc) {
    doc["fw_version"]   = FW_VERSION;
    doc["fe_version"]   = FE_VERSION;
    doc["flash_size"]   = ESP.getFlashChipSize();
    doc["spiffs_total"] = SPIFFS.totalBytes();
    doc["spiffs_used"]  = SPIFFS.usedBytes();
    doc["userfs_total"] = LittleFS.totalBytes();
    doc["userfs_used"]  = LittleFS.usedBytes();
    doc["free_heap"]    = ESP.getFreeHeap();
    doc["psram_free"]   = ESP.getFreePsram();
    // Lifetime-low water marks. Strictly monotonic (never grows) so a
    // declining trend over time = a real leak, distinct from the
    // steady-state alloc/free churn that makes the instantaneous
    // free_heap fluctuate by ~15 KB.
    doc["min_free_heap"]    = ESP.getMinFreeHeap();
    doc["min_free_psram"]   = ESP.getMinFreePsram();
    doc["max_alloc_heap"]   = ESP.getMaxAllocHeap();
    doc["max_alloc_psram"]  = ESP.getMaxAllocPsram();
    doc["uptime_s"]         = (uint32_t)(millis() / 1000);
    // WS buffer pool telemetry — `free` ticking down toward 0 means
    // a slow client is back-pressuring the queues; broadcasts get
    // dropped silently when free hits 0.
    doc["ws_pool_total"]    = (uint32_t)g_wsBufPool.totalSlots();
    doc["ws_pool_free"]     = (uint32_t)g_wsBufPool.freeSlots();
    // High-water + placement instrumentation (lever C / D4 verification).
    doc["ws_pool_max_cap"]  = (uint32_t)g_wsBufPool.maxCapacity();
    doc["ws_pool_grown"]    = (uint32_t)g_wsBufPool.grownSlots();
    doc["ws_pool_psram"]    = (uint32_t)g_wsBufPool.psramSlots();
    doc["sd_mounted"]   = g_sd.isMounted();
    doc["sd_total"]     = (double)g_sd.totalBytes();
    doc["sd_used"]      = (double)g_sd.usedBytes();
}

void ConsoleWebServer::_handleFirmwareInfo(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    JsonDocument doc;
    serializeFirmwareInfo(doc);
    String r; serializeJson(doc, r);
    req->send(200, "application/json", r);
}

// ── Backup / restore ─────────────────────────────────────────

// Collects a (possibly multi-chunk) request body into req->_tempObject
// (PSRAM, NUL-terminated; the request frees it). Returns true once the
// whole body has arrived. Over `cap` -> 413 and false.
bool ConsoleWebServer::_accumulateBody(AsyncWebServerRequest* req, uint8_t* data, size_t len,
                                       size_t index, size_t total, size_t cap) {
    if (index == 0) {
        if (total == 0 || total > cap) {
            req->send(total ? 413 : 400, "application/json",
                      total ? "{\"error\":\"body too large\"}" : "{\"error\":\"empty body\"}");
            return false;
        }
        req->_tempObject = heap_caps_malloc(total + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!req->_tempObject) {
            req->send(507, "application/json", "{\"error\":\"out of memory\"}");
            return false;
        }
    }
    if (!req->_tempObject || index + len > total) return false;
    memcpy((uint8_t*)req->_tempObject + index, data, len);
    if (index + len < total) return false;
    ((char*)req->_tempObject)[total] = 0;
    return true;
}

void ConsoleWebServer::_sendSigningStatus(AsyncWebServerRequest* req, int code) {
    BambuSigner::Status st = BambuSigner::status();
    JsonDocument doc;
    doc["configured"] = st.configured;
    doc["enabled"]    = st.enabled;
    doc["secret_saved"] = BambuSigner::secretSaved();
    if (st.configured) {
        doc["cert_id"]    = st.cert_id;
        doc["subject"]    = st.subject;
        doc["issuer"]     = st.issuer;
        doc["not_before"] = st.not_before;
        doc["not_after"]  = st.not_after;
        doc["crl_present"] = st.crl_present;
        if (st.crl_present) doc["crl_next_update"] = st.crl_next_update;
        doc["revoked"]    = st.revoked;
        doc["chain_certs"] = st.chain_certs;
    }
    if (st.error.length()) doc["error"] = st.error;
    String body; serializeJson(doc, body);
    req->send(code, "application/json", body);
}

const SpoolhardBackup::Source& ConsoleWebServer::_backupSource() {
    // Ownership list — every namespace the console writes to, plus the
    // two filesystems. userfs (LittleFS) and SD each may hold the spool
    // DB (see NVS_KEY_SPOOLS_ON_SD); SD also has user filaments and
    // printer config. Excluded: the stock filaments DB (a release
    // artifact), logs + crash dumps (diagnostics, not config), the
    // re-downloadable Bambu Cloud public cache, the FTP debug download
    // and temp files.
    static const SpoolhardBackup::Source src = [] {
        SpoolhardBackup::Source s;
        s.nvs_namespaces = {
            NVS_NS_WIFI, NVS_NS_SCALE, NVS_NS_PRINTERS, NVS_NS_DISPLAY,
            NVS_NS_CORE_WEIGHTS, NVS_NS_CONSOLE, NVS_NS_STORE,
            NVS_NS_BAMBU_CLOUD, "ota_cfg",
        };
        // /bambu_sign holds the user's Bambu signing key: a secret, never
        // exported (re-upload it after a restore onto new hardware).
        SpoolhardBackup::FsMount lfs{"littlefs", &LittleFS, /*max*/ 0, {"/bambu_sign"}, {".tmp"}};
        SpoolhardBackup::FsMount sdm{"sd", &SD, /*max*/ 0,
            { "/filaments.jsonl", "/filaments.db", "/STORE", "/STATE",
              "/spoolease/logs", "/spoolease/crashes",
              CLOUD_PUBLIC_CACHE_PATH, "/ftp_dl.bin" },
            { ".tmp" }};
        sdm.lock   = &sdLock;     // global SD mutex (sdcard.h), per-chunk
        sdm.unlock = &sdUnlock;
        s.fs_mounts = { lfs, sdm };
        return s;
    }();
    return src;
}

void ConsoleWebServer::_handleBackupGet(AsyncWebServerRequest* req) {
    // Read the device name once for the metadata header. Same source the
    // OTA + WiFi UI reads from.
    Preferences prefs;
    prefs.begin(NVS_NS_WIFI, true);
    String device = prefs.getString(NVS_KEY_DEVICE_NAME, "SpoolHardConsole");
    prefs.end();

    SpoolhardBackup::sendTarBackup(req, _backupSource(), "console", device, FW_VERSION,
                                   "spoolhard-console-" + device + "-backup.tar");
}

void ConsoleWebServer::_handleRestorePost(AsyncWebServerRequest* req,
                                          uint8_t* data, size_t len,
                                          size_t index, size_t total) {
    if (index == 0) {
        _restore.begin(&_backupSource(), "console");
        if (!_requireAuth(req)) {
            _restore.reject("unauthorized", 401);
            return;
        }
    }
    _restore.feed(data, len, index, total);
}

// ── Crash logs ───────────────────────────────────────────────

void ConsoleWebServer::_handleCrashesList(AsyncWebServerRequest* req) {
    JsonDocument doc(&g_psramJsonAlloc);
    doc["available"] = CrashLogger::isAvailable();
    JsonArray arr = doc["crashes"].to<JsonArray>();
    if (CrashLogger::isAvailable()) {
        auto entries = CrashLogger::list();
        for (const auto& e : entries) {
            JsonObject o = arr.add<JsonObject>();
            o["seq"]    = e.seq;
            o["reason"] = e.reason;
            o["bytes"]  = e.size_bytes;
            o["mtime"]  = e.mtime_unix;
        }
    }
    String out;
    serializeJson(doc, out);
    req->send(200, "application/json", out);
}

void ConsoleWebServer::_handleCrashGet(AsyncWebServerRequest* req) {
    if (!CrashLogger::isAvailable()) {
        req->send(503, "application/json",
                  "{\"error\":\"crash logging unavailable (no SD card?)\"}");
        return;
    }
    if (spoolhard::pathArg(req, "/api/crashes/", "", false).isEmpty()) {
        req->send(400, "application/json", "{\"error\":\"missing seq\"}");
        return;
    }
    uint32_t seq = (uint32_t)spoolhard::pathArg(req, "/api/crashes/", "", false).toInt();
    String path  = CrashLogger::pathFor(seq);
    if (path.isEmpty()) {
        req->send(404, "application/json", "{\"error\":\"crash not found\"}");
        return;
    }
    // AsyncWebServer streams from the FS object — internal allocator
    // handles buffer reuse, no big String materialisation here.
    if (!sendSdFile(req, path.c_str(), "text/plain"))
        req->send(503, "application/json", "{\"error\":\"SD busy\"}");
}

void ConsoleWebServer::_handleCrashDelete(AsyncWebServerRequest* req) {
    if (!CrashLogger::isAvailable()) {
        req->send(503, "application/json",
                  "{\"error\":\"crash logging unavailable\"}");
        return;
    }
    uint32_t seq = (uint32_t)spoolhard::pathArg(req, "/api/crashes/", "", false).toInt();
    bool ok = CrashLogger::remove(seq);
    if (!ok) {
        req->send(404, "application/json", "{\"error\":\"crash not found\"}");
        return;
    }
    req->send(200, "application/json", "{\"ok\":true}");
}

void ConsoleWebServer::_handleCrashesDeleteAll(AsyncWebServerRequest* req) {
    if (!CrashLogger::isAvailable()) {
        req->send(503, "application/json",
                  "{\"error\":\"crash logging unavailable\"}");
        return;
    }
    size_t n = CrashLogger::removeAll();
    JsonDocument doc;
    doc["ok"]      = true;
    doc["removed"] = (uint32_t)n;
    String out;
    serializeJson(doc, out);
    req->send(200, "application/json", out);
}

void ConsoleWebServer::_handleCurrentLog(AsyncWebServerRequest* req) {
    if (!CrashLogger::isAvailable()) {
        req->send(503, "application/json",
                  "{\"error\":\"log persistence unavailable (no SD card?)\"}");
        return;
    }
    // Force a flush before serving so the user sees the latest in-RAM
    // entries on disk too — otherwise the file lags up to ~3 s behind.
    CrashLogger::flush();
    const char* path = CrashLogger::currentLogPath();
    if (!sdExistsLocked(path)) {
        req->send(204, "text/plain", "");
        return;
    }
    if (!sendSdFile(req, path, "text/plain"))
        req->send(503, "application/json", "{\"error\":\"SD busy\"}");
}

// ── Spool CRUD ───────────────────────────────────────────────

void ConsoleWebServer::_handleSpoolsList(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    if (!_store) { req->send(503, "application/json", "{\"error\":\"store unavailable\"}"); return; }
    int offset = 0, limit = 50;
    String material;
    if (req->hasParam("offset"))   offset = req->getParam("offset")->value().toInt();
    if (req->hasParam("limit"))    limit  = req->getParam("limit")->value().toInt();
    if (req->hasParam("material")) material = req->getParam("material")->value();
    if (limit <= 0 || limit > 200) limit = 50;

    auto rows = _store->list(offset, limit, material);

    JsonDocument doc(&g_psramJsonAlloc);
    doc["total"]  = (unsigned)_store->count();
    doc["offset"] = offset;
    doc["limit"]  = limit;
    JsonArray arr = doc["rows"].to<JsonArray>();
    for (auto& r : rows) {
        JsonDocument row(&g_psramJsonAlloc); r.toJson(row);
        arr.add(row);
    }
    String out; serializeJson(doc, out);
    req->send(200, "application/json", out);
}

void ConsoleWebServer::_handleSpoolGet(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    if (!_store) { req->send(503, "application/json", "{\"error\":\"store unavailable\"}"); return; }
    String id = spoolhard::pathArg(req, "/api/spools/", "", true);
    SpoolRecord rec;
    if (!_store->findById(id, rec)) {
        req->send(404, "application/json", "{\"error\":\"not found\"}");
        return;
    }
    JsonDocument doc(&g_psramJsonAlloc); rec.toJson(doc);
    String out; serializeJson(doc, out);
    req->send(200, "application/json", out);
}

void ConsoleWebServer::_handleSpoolPost(AsyncWebServerRequest* req, uint8_t* data, size_t len) {
    _DiagTrace _trace("spool-post");
    if (!_requireAuth(req)) return;
    if (!_store) { req->send(503, "application/json", "{\"error\":\"store unavailable\"}"); return; }
    JsonDocument doc(&g_psramJsonAlloc);
    if (deserializeJson(doc, data, len)) {
        req->send(400, "application/json", "{\"error\":\"invalid JSON\"}");
        return;
    }
    const char* id_in = doc["id"] | "";
    if (!*id_in) {
        req->send(400, "application/json", "{\"error\":\"id required\"}");
        return;
    }
    // Merge: load existing (if any), then overlay incoming JSON fields.
    // Without this, partial payloads like the frontend's captureWeight
    // (id + weight_current + consumed_since_weight only) wipe every other
    // field back to defaults — losing nozzle_temp_min/max, slicer_filament,
    // note, etc. fromJson's overlay semantics do the right thing here.
    SpoolRecord rec;
    _store->findById(String(id_in), rec);   // ok if it returns false — new record
    if (!rec.fromJson(doc)) {
        req->send(400, "application/json", "{\"error\":\"id required\"}");
        return;
    }
    if (!_store->upsert(rec)) {
        req->send(500, "application/json", "{\"error\":\"upsert failed\"}");
        return;
    }
    if (!rec.brand.isEmpty() && !rec.material_type.isEmpty() &&
        rec.weight_advertised > 0 && rec.weight_core >= 0) {
        CoreWeights::set(rec.brand, rec.material_type, rec.weight_advertised, rec.weight_core);
    }
    req->send(200, "application/json", "{\"ok\":true}");
}

void ConsoleWebServer::_handleSpoolDelete(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    if (!_store) { req->send(503, "application/json", "{\"error\":\"store unavailable\"}"); return; }
    String id = spoolhard::pathArg(req, "/api/spools/", "", true);
    if (!_store->remove(id)) {
        req->send(404, "application/json", "{\"error\":\"not found\"}");
        return;
    }
    req->send(200, "application/json", "{\"ok\":true}");
}

// ── Spool storage backend (LittleFS vs SD) ──────────────────────────
// Surfaces:
//   * Where the JSONL is right now (`backend`: "sd" | "internal" | "none")
//   * The user's persisted preference (`configured`: "sd" | "internal")
//   * SD presence (`sd_mounted`)
//   * Live store readiness + any startup error to surface in the UI.
void ConsoleWebServer::_handleStorageSpoolsStatus(AsyncWebServerRequest* req) {
    Preferences sp;
    sp.begin(NVS_NS_STORAGE, /*ro*/true);
    bool configured_sd = sp.getBool(NVS_KEY_SPOOLS_ON_SD, false);
    bool has_setting   = sp.isKey(NVS_KEY_SPOOLS_ON_SD);
    sp.end();

    JsonDocument doc;
    doc["configured"] = !has_setting ? "auto" : (configured_sd ? "sd" : "internal");
    doc["sd_mounted"] = g_sd.isMounted();
    if (!_store) {
        doc["backend"]    = "none";
        doc["ready"]      = false;
        doc["error"]      = "store handle missing";
    } else {
        doc["backend"]    = _store->ready()
                            ? (_store->backendIsSd() ? "sd" : "internal")
                            : "none";
        doc["path"]       = _store->path();
        doc["ready"]      = _store->ready();
        doc["error"]      = _store->lastError();
        doc["count"]      = (uint32_t)_store->count();
    }
    String out; serializeJson(doc, out);
    req->send(200, "application/json", out);
}

// POST /api/storage/spools  body = {"target": "sd"|"internal", "migrate": bool}
//
// Behaviour:
//   * Always persists the target to NVS so the next boot honours the choice.
//   * If `migrate` is true and the store is currently ready, copies the
//     JSONL from the current backend to the target before re-binding.
//   * If `migrate` is false the store keeps using its current backend
//     until the next reboot — useful for "I'll move the SD card and
//     reboot" workflows.
//   * Refuses to migrate-to-sd when SD isn't mounted.
void ConsoleWebServer::_handleStorageSpoolsSet(AsyncWebServerRequest* req,
                                               uint8_t* data, size_t len) {
    JsonDocument req_doc;
    if (deserializeJson(req_doc, data, len)) {
        req->send(400, "application/json", "{\"error\":\"invalid JSON\"}");
        return;
    }
    String target  = req_doc["target"]  | "";
    bool   migrate = req_doc["migrate"] | false;
    if (target != "sd" && target != "internal") {
        req->send(400, "application/json",
                  "{\"error\":\"target must be \\\"sd\\\" or \\\"internal\\\"\"}");
        return;
    }
    bool want_sd = (target == "sd");
    if (want_sd && !g_sd.isMounted()) {
        req->send(409, "application/json",
                  "{\"error\":\"SD card is not mounted — can't switch to SD\"}");
        return;
    }
    // Persist the choice first so a crash mid-migration leaves the next
    // boot in the user's intended state.
    {
        Preferences sw;
        sw.begin(NVS_NS_STORAGE, /*ro*/false);
        sw.putBool(NVS_KEY_SPOOLS_ON_SD, want_sd);
        sw.end();
    }

    JsonDocument resp;
    resp["ok"]         = true;
    resp["configured"] = target;

    if (migrate && _store && _store->ready()) {
        bool already_on_target = (_store->backendIsSd() == want_sd);
        if (already_on_target) {
            resp["migrated"] = false;
            resp["message"]  = "already on requested backend";
        } else {
            String dst_path;
            fs::FS* dst_fs = nullptr;
            if (want_sd) {
                {
                    SdLock sdl;
                    if (sdl && !SD.exists(SPOOLEASE_SD_DIR)) SD.mkdir(SPOOLEASE_SD_DIR);
                }
                dst_fs   = &SD;
                dst_path = SPOOLS_PATH_SD;
            } else {
                dst_fs   = &LittleFS;
                dst_path = SPOOLS_PATH_INTERNAL;
            }
            // Snapshot the source path before migrate() rebinds the store
            // so we can clean it up after a successful copy.
            String src_path = _store->path();
            bool   src_was_sd = _store->backendIsSd();
            fs::FS& src_fs   = src_was_sd ? (fs::FS&)SD : (fs::FS&)LittleFS;

            if (!_store->migrateTo(*dst_fs, dst_path)) {
                resp["ok"]      = false;
                resp["error"]   = "migration failed: " + _store->lastError();
                String out; serializeJson(resp, out);
                req->send(500, "application/json", out);
                return;
            }
            _store->markBackendIsSd(want_sd);
            // Drop the old copy now that the new one is live + indexed.
            {
                SdLock sdl;
                src_fs.remove(src_path.c_str());
            }
            resp["migrated"] = true;
            resp["message"]  = "moved to " + target;
        }
    } else {
        resp["migrated"] = false;
        resp["message"]  = "preference saved; restart to apply";
    }
    String out; serializeJson(resp, out);
    req->send(200, "application/json", out);
}

// ── User filament CRUD ────────────────────────────────────────
//
// Storage backed by g_user_filaments (JSONL on SD). The frontend merges
// these with the read-only stock filaments.jsonl into a unified picker
// — there's no combined-server-side view.

void ConsoleWebServer::_handleUserFilamentsList(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    int offset = 0, limit = 200;
    String material;
    if (req->hasParam("offset"))   offset = req->getParam("offset")->value().toInt();
    if (req->hasParam("limit"))    limit  = req->getParam("limit")->value().toInt();
    if (req->hasParam("material")) material = req->getParam("material")->value();
    if (limit <= 0 || limit > 500) limit = 200;

    auto rows = g_user_filaments.list(offset, limit, material);
    JsonDocument doc(&g_psramJsonAlloc);
    doc["total"]  = (unsigned)g_user_filaments.count();
    doc["offset"] = offset;
    doc["limit"]  = limit;
    JsonArray arr = doc["rows"].to<JsonArray>();
    for (auto& r : rows) {
        JsonDocument row(&g_psramJsonAlloc); r.toJson(row);
        arr.add(row);
    }
    String out; serializeJson(doc, out);
    req->send(200, "application/json", out);
}

void ConsoleWebServer::_handleUserFilamentGet(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    String id = spoolhard::pathArg(req, "/api/user-filaments/", "", true);
    FilamentRecord rec;
    if (!g_user_filaments.findById(id, rec)) {
        req->send(404, "application/json", "{\"error\":\"not found\"}");
        return;
    }
    JsonDocument doc(&g_psramJsonAlloc); rec.toJson(doc);
    String out; serializeJson(doc, out);
    req->send(200, "application/json", out);
}

void ConsoleWebServer::_handleUserFilamentPost(AsyncWebServerRequest* req,
                                               uint8_t* data, size_t len) {
    _DiagTrace _trace("user-filament-write");
    if (!_requireAuth(req)) return;
    JsonDocument doc(&g_psramJsonAlloc);
    if (deserializeJson(doc, data, len)) {
        req->send(400, "application/json", "{\"error\":\"invalid JSON\"}");
        return;
    }
    // Two paths:
    //   POST /api/user-filaments — create. setting_id is server-generated
    //     (PFUL<hash>). Caller can omit it; if they include one we accept
    //     it (lets a sync flow recreate a known id).
    //   PUT  /api/user-filaments/{id} — update. id from the URL takes
    //     precedence; body's setting_id (if any) is ignored.
    String pathId = (req->method() == HTTP_PUT ? spoolhard::pathArg(req, "/api/user-filaments/", "", true) : String());   // "" for POST, id for PUT
    String bodyId = doc["setting_id"] | "";

    FilamentRecord rec;
    String targetId = pathId.length() ? pathId : bodyId;
    if (targetId.length()) {
        // Load existing (if any) so a partial PUT doesn't wipe untouched
        // fields. Mirrors the spool POST overlay semantics.
        g_user_filaments.findById(targetId, rec);
    }
    // Ensure setting_id is set BEFORE fromJson runs — the validator
    // requires a non-empty id, but for fresh POSTs we generate it
    // server-side (the body doesn't include one). Without this seeding,
    // every "create new filament" POST 400'd with "invalid filament JSON"
    // because rec was default-constructed with an empty id and the body
    // had nothing to overlay.
    if (rec.setting_id.isEmpty()) {
        rec.setting_id = pathId.length() ? pathId
                       : bodyId.length() ? bodyId
                       :                   UserFilamentsStore::newLocalId();
    }
    if (!rec.fromJson(doc)) {
        req->send(400, "application/json", "{\"error\":\"invalid filament JSON\"}");
        return;
    }
    if (pathId.length()) rec.setting_id = pathId;
    if (rec.updated_at == 0) rec.updated_at = (uint32_t)time(nullptr);

    if (!g_user_filaments.upsert(rec)) {
        req->send(500, "application/json", "{\"error\":\"upsert failed\"}");
        return;
    }
    JsonDocument resp(&g_psramJsonAlloc); rec.toJson(resp);
    String out; serializeJson(resp, out);
    req->send(200, "application/json", out);
}

void ConsoleWebServer::_handleUserFilamentDelete(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    String id = spoolhard::pathArg(req, "/api/user-filaments/", "", true);
    FilamentRecord rec;
    if (!g_user_filaments.findById(id, rec)) {
        req->send(404, "application/json", "{\"error\":\"not found\"}");
        return;
    }
    // Cascade deletes to Bambu Cloud when this record was ever synced.
    // Each variant we own is a separate cloud preset, so we walk the
    // sibling-id list (`cloud_variant_ids` is the canonical set; older
    // records only carry `cloud_setting_id` so fall back to that).
    // ?keep_cloud=1 lets the user opt out and only delete locally.
    bool keepCloud = false;
    if (req->hasParam("keep_cloud"))
        keepCloud = req->getParam("keep_cloud")->value() == "1";
    std::vector<String> cloudIds;
    if (!keepCloud) {
        if (rec.cloud_variant_ids_json.length()) {
            JsonDocument idDoc;
            if (!deserializeJson(idDoc, rec.cloud_variant_ids_json)) {
                for (JsonVariantConst v : idDoc.as<JsonArrayConst>()) {
                    const char* s = v | "";
                    if (*s) cloudIds.push_back(String(s));
                }
            }
        }
        if (cloudIds.empty() && rec.cloud_setting_id.length())
            cloudIds.push_back(rec.cloud_setting_id);
    }

    JsonDocument resp;
    resp["ok"] = true;

    // Synchronous cloud deletes — same pattern as the cloud-push handler.
    // Failures don't block the local delete; the user explicitly asked
    // to remove this filament. We surface the diagnostics so they can
    // see why a sibling remained on the cloud.
    if (!cloudIds.empty() && g_bambu_cloud.haveToken()) {
        BambuCloudFilaments::Diag diag;
        int deleted = 0, failed = 0;
        for (const auto& cid : cloudIds) {
            auto dr = BambuCloudFilaments::deleteOne(g_bambu_cloud.token(),
                                                    g_bambu_cloud.region(),
                                                    cid, &diag);
            if (dr == BambuCloudFilaments::Result::Ok) ++deleted;
            else ++failed;
        }
        resp["cloud_deleted"] = deleted;
        if (failed > 0) {
            resp["cloud_failed"] = failed;
            JsonObject d = resp["diagnostics"].to<JsonObject>();
            d["stage"]         = diag.stage;
            d["request_url"]   = diag.url;
            d["http_status"]   = diag.httpStatus;
            d["cf_blocked"]    = diag.cfBlocked;
            d["response_body"] = diag.body;
        }
    }

    if (!g_user_filaments.remove(id)) {
        req->send(500, "application/json", "{\"error\":\"local remove failed\"}");
        return;
    }
    String out; serializeJson(resp, out);
    req->send(200, "application/json", out);
}

// ── Cloud sync (Phase C) ───────────────────────────────────────
//
// Both handlers degrade gracefully when Cloudflare blocks the device's
// TLS handshake against api.bambulab.com (which is the typical case
// today — the same WAF that blocks login). Status string conventions
// match the BambuCloudFilaments::Result enum so the React UI has one
// switch to render: "ok" / "rejected" / "unreachable".

static const char* _cloudResultStr(BambuCloudFilaments::Result r) {
    switch (r) {
        case BambuCloudFilaments::Result::Ok:          return "ok";
        case BambuCloudFilaments::Result::Rejected:    return "rejected";
        case BambuCloudFilaments::Result::Unreachable: return "unreachable";
    }
    return "rejected";
}

// ── Async cloud-sync state ────────────────────────────────────
//
// AsyncWebServer's request handlers run on the AsyncTCP task. Doing
// many sequential mbedtls handshakes (fetchAll loops one TLS GET per
// preset) inside that task wedges the entire HTTP server until the
// peer gives up + closes the socket.
//
// Fix: launch a one-shot FreeRTOS task that does the fetchAll work,
// store progress + result in a shared struct, and have the HTTP
// handler return immediately. The frontend polls
// `GET /api/user-filaments/cloud-sync/status` for the final result.
struct CloudSyncState {
    enum class Phase { Idle, Running, Done };
    Phase           phase     = Phase::Idle;
    uint32_t        started_at = 0;     // epoch s
    uint32_t        finished_at = 0;
    String          result_status;      // "ok" | "rejected" | "unreachable" (Done only)
    int             added = 0;
    int             updated = 0;
    int             removed = 0;
    BambuCloudFilaments::Diag diag;
};
static CloudSyncState  s_cloudSync;
static SemaphoreHandle_t s_cloudSyncMtx = nullptr;

static void _cloudSyncTask(void* /*arg*/) {
    dlog("CloudSync", "task started, free heap=%u", (unsigned)ESP.getFreeHeap());
    std::vector<FilamentRecord> cloudList;
    BambuCloudFilaments::Diag diag;
    auto r = BambuCloudFilaments::fetchAll(g_bambu_cloud.token(),
                                           g_bambu_cloud.region(),
                                           cloudList, &diag);
    dlog("CloudSync", "fetchAll returned status=%s entries=%u",
         _cloudResultStr(r), (unsigned)cloudList.size());

    int added = 0, updated = 0, failed = 0, removed = 0;
    if (r == BambuCloudFilaments::Result::Ok) {
        // Build the set of cloud preset IDs that came back in this
        // sync. We need the FULL sibling-id set (not just the anchor
        // cloud_setting_id) — a single local record now maps to many
        // cloud presets via cloud_variant_ids.
        std::map<String, size_t> existingByCloud;          // anchor id → index in locals
        std::vector<FilamentRecord> locals = g_user_filaments.list(0, 1000, "");
        for (size_t i = 0; i < locals.size(); ++i) {
            if (locals[i].cloud_setting_id.length()) {
                existingByCloud[locals[i].cloud_setting_id] = i;
            }
        }
        std::set<String> cloudIdSet;
        for (auto& cf : cloudList) {
            cloudIdSet.insert(cf.cloud_setting_id);
            if (cf.cloud_variant_ids_json.length()) {
                JsonDocument d;
                if (!deserializeJson(d, cf.cloud_variant_ids_json)) {
                    for (JsonVariantConst v : d.as<JsonArrayConst>()) {
                        const char* s = v | "";
                        if (*s) cloudIdSet.insert(String(s));
                    }
                }
            }
        }
        for (auto& cf : cloudList) {
            auto it = existingByCloud.find(cf.cloud_setting_id);
            bool found = (it != existingByCloud.end());
            if (found) {
                const FilamentRecord& local = locals[it->second];
                cf.setting_id = local.setting_id;
                // The pushed preset is standalone (inherits ""), so the
                // cloud copy never carries the local parent: keep it.
                if (cf.parent_setting_id.isEmpty()) cf.parent_setting_id = local.parent_setting_id;
                if (cf.base_id.isEmpty())           cf.base_id           = local.base_id;
            } else {
                cf.setting_id = cf.cloud_setting_id;
            }
            cf.updated_at = (uint32_t)time(nullptr);
            bool ok = g_user_filaments.upsert(cf);
            if (!ok) {
                ++failed;
                dlog("CloudSync", "upsert FAILED for %s (%s)",
                     cf.setting_id.c_str(), cf.name.c_str());
            } else if (found) {
                ++updated;
            } else {
                ++added;
            }
        }
        // Reconcile deletes: drop any local cloud-synced record whose
        // entire cloud-id set has vanished from this sync's response.
        // A record is considered cloud-only if it has cloud_setting_id
        // (locals without sync metadata are user-created and untouched).
        for (auto& local : locals) {
            if (local.cloud_setting_id.isEmpty()) continue;
            std::vector<String> ids;
            ids.push_back(local.cloud_setting_id);
            if (local.cloud_variant_ids_json.length()) {
                JsonDocument d;
                if (!deserializeJson(d, local.cloud_variant_ids_json)) {
                    for (JsonVariantConst v : d.as<JsonArrayConst>()) {
                        const char* s = v | "";
                        if (*s) ids.push_back(String(s));
                    }
                }
            }
            bool anyAlive = false;
            for (auto& id : ids) {
                if (cloudIdSet.count(id)) { anyAlive = true; break; }
            }
            if (!anyAlive) {
                if (g_user_filaments.remove(local.setting_id)) {
                    ++removed;
                    dlog("CloudSync", "removed orphaned local %s (%s) — gone from cloud",
                         local.setting_id.c_str(), local.name.c_str());
                }
            }
        }
    }
    dlog("CloudSync", "reconcile: added=%d updated=%d removed=%d failed=%d",
         added, updated, removed, failed);

    if (xSemaphoreTake(s_cloudSyncMtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_cloudSync.phase         = CloudSyncState::Phase::Done;
        s_cloudSync.finished_at   = (uint32_t)time(nullptr);
        s_cloudSync.result_status = _cloudResultStr(r);
        s_cloudSync.added         = added;
        s_cloudSync.updated       = updated;
        s_cloudSync.removed       = removed;
        s_cloudSync.diag          = diag;
        xSemaphoreGive(s_cloudSyncMtx);
    }
    dlog("CloudSync", "task done added=%d updated=%d removed=%d", added, updated, removed);
    vTaskDelete(nullptr);
}

void ConsoleWebServer::_handleUserFilamentsCloudSync(AsyncWebServerRequest* req) {
    if (!s_cloudSyncMtx) s_cloudSyncMtx = xSemaphoreCreateMutex();
    if (!g_bambu_cloud.haveToken()) {
        req->send(400, "application/json",
                  "{\"error\":\"no Bambu Cloud token configured\"}");
        return;
    }

    bool already_running = false;
    if (xSemaphoreTake(s_cloudSyncMtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (s_cloudSync.phase == CloudSyncState::Phase::Running) {
            already_running = true;
        } else {
            s_cloudSync.phase       = CloudSyncState::Phase::Running;
            s_cloudSync.started_at  = (uint32_t)time(nullptr);
            s_cloudSync.finished_at = 0;
            s_cloudSync.result_status = "";
            s_cloudSync.added = 0;
            s_cloudSync.updated = 0;
            s_cloudSync.diag = BambuCloudFilaments::Diag{};
        }
        xSemaphoreGive(s_cloudSyncMtx);
    }
    if (already_running) {
        req->send(200, "application/json",
                  "{\"status\":\"running\",\"message\":\"already in progress\"}");
        return;
    }

    // 8 KB stack — fetchAll + per-preset GET + JSON parsing fit
    // comfortably; mbedtls handshake heap is global, not per-task.
    BaseType_t ok = xTaskCreatePinnedToCore(
        _cloudSyncTask, "cloudSync", 8192, nullptr,
        1 /* low prio */, nullptr, APP_CPU_NUM);
    if (ok != pdPASS) {
        if (xSemaphoreTake(s_cloudSyncMtx, pdMS_TO_TICKS(50)) == pdTRUE) {
            s_cloudSync.phase = CloudSyncState::Phase::Idle;
            xSemaphoreGive(s_cloudSyncMtx);
        }
        req->send(500, "application/json",
                  "{\"error\":\"failed to spawn cloud-sync task\"}");
        return;
    }
    req->send(202, "application/json",
              "{\"status\":\"running\",\"message\":\"started — poll /api/user-filaments/cloud-sync/status\"}");
}

void ConsoleWebServer::_handleUserFilamentsCloudSyncStatus(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    if (!s_cloudSyncMtx) s_cloudSyncMtx = xSemaphoreCreateMutex();
    JsonDocument resp;
    if (xSemaphoreTake(s_cloudSyncMtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        const char* phase = "idle";
        if (s_cloudSync.phase == CloudSyncState::Phase::Running) phase = "running";
        if (s_cloudSync.phase == CloudSyncState::Phase::Done)    phase = "done";
        resp["phase"]       = phase;
        resp["started_at"]  = s_cloudSync.started_at;
        resp["finished_at"] = s_cloudSync.finished_at;
        if (s_cloudSync.phase == CloudSyncState::Phase::Done) {
            resp["status"]  = s_cloudSync.result_status;
            resp["added"]   = s_cloudSync.added;
            resp["updated"] = s_cloudSync.updated;
            resp["removed"] = s_cloudSync.removed;
            if (s_cloudSync.result_status != "ok") {
                JsonObject d = resp["diagnostics"].to<JsonObject>();
                d["stage"]         = s_cloudSync.diag.stage;
                d["request_url"]   = s_cloudSync.diag.url;
                d["http_status"]   = s_cloudSync.diag.httpStatus;
                d["cf_blocked"]    = s_cloudSync.diag.cfBlocked;
                d["response_body"] = s_cloudSync.diag.body;
            }
        }
        xSemaphoreGive(s_cloudSyncMtx);
    }
    String out; serializeJson(resp, out);
    req->send(200, "application/json", out);
}

void ConsoleWebServer::_handleUserFilamentCloudPush(AsyncWebServerRequest* req) {
    _DiagTrace _trace("cloud-push");
    if (!g_bambu_cloud.haveToken()) {
        req->send(400, "application/json",
                  "{\"error\":\"no Bambu Cloud token configured\"}");
        return;
    }
    String id = spoolhard::pathArg(req, "/api/user-filaments/", "/cloud-push", true);
    FilamentRecord rec;
    if (!g_user_filaments.findById(id, rec)) {
        req->send(404, "application/json", "{\"error\":\"not found\"}");
        return;
    }

    // The cloud has no PUT/PATCH AND enforces a uniqueness constraint
    // on (account, preset_name). To "update" an existing cloud preset
    // we MUST delete the old one first — otherwise the create lands as
    // HTTP 409 "setting name conflict" and nothing changes. Order is:
    //   1. DELETE old (only if cloud_setting_id is set)
    //   2. CREATE new
    //   3. Persist new cloud_setting_id locally
    // If step 1 fails (transport / 5xx) we abort — pushing on top would
    // 409 again. If step 2 fails after step 1 succeeded we surface the
    // diagnostics; the local record's cloud_setting_id is cleared so
    // the next push attempts a fresh create instead of trying to delete
    // a now-dead id.
    BambuCloudFilaments::Diag diag;
    JsonDocument resp;

    // Each variant on this filament is its own cloud preset (Bambu's
    // catalog stores per-(printer,nozzle) presets). On update we have to
    // delete every sibling, not just the anchor — the create cycle
    // emits one new preset per variant.
    std::vector<String> oldIds;
    if (rec.cloud_variant_ids_json.length()) {
        JsonDocument idDoc;
        if (!deserializeJson(idDoc, rec.cloud_variant_ids_json)) {
            for (JsonVariantConst v : idDoc.as<JsonArrayConst>()) {
                const char* s = v | "";
                if (*s) oldIds.push_back(String(s));
            }
        }
    }
    if (oldIds.empty() && rec.cloud_setting_id.length()) {
        oldIds.push_back(rec.cloud_setting_id);
    }
    for (const auto& cid : oldIds) {
        auto dr = BambuCloudFilaments::deleteOne(g_bambu_cloud.token(),
                                                  g_bambu_cloud.region(),
                                                  cid, &diag);
        if (dr != BambuCloudFilaments::Result::Ok) {
            resp["status"] = _cloudResultStr(dr);
            JsonObject d = resp["diagnostics"].to<JsonObject>();
            d["stage"]         = diag.stage;
            d["request_url"]   = diag.url;
            d["http_status"]   = diag.httpStatus;
            d["cf_blocked"]    = diag.cfBlocked;
            d["response_body"] = diag.body;
            String out; serializeJson(resp, out);
            req->send(200, "application/json", out);
            return;
        }
    }
    // Cloud-side ids are gone — optimistically clear before the create
    // cycle so we don't try to delete dead ids on a retry.
    rec.cloud_setting_id        = "";
    rec.cloud_variant_ids_json  = "";
    // The pushed preset is standalone, so values this record inherits
    // (unset temps / density / identity) are filled from its local parent
    // chain (user or stock). Only the pushed copy gets them; the record
    // keeps inheriting.
    FilamentRecord pushRec = rec;
    String parentFid;
    String pid = rec.parent_setting_id;
    for (int depth = 0; depth < 4 && pid.length() && pid != rec.setting_id; ++depth) {
        FilamentRecord par;
        if (!g_user_filaments.findById(pid, par) && !g_stock_filaments.findById(pid, par)) break;
        if (depth == 0) parentFid = par.filament_id;
        if (pushRec.nozzle_temp_min <= 0 && par.nozzle_temp_min > 0) pushRec.nozzle_temp_min = par.nozzle_temp_min;
        if (pushRec.nozzle_temp_max <= 0 && par.nozzle_temp_max > 0) pushRec.nozzle_temp_max = par.nozzle_temp_max;
        if (pushRec.density <= 0.f && par.density > 0.f)              pushRec.density = par.density;
        if (pushRec.filament_type.isEmpty())    pushRec.filament_type    = par.filament_type;
        if (pushRec.filament_subtype.isEmpty()) pushRec.filament_subtype = par.filament_subtype;
        if (pushRec.filament_vendor.isEmpty())  pushRec.filament_vendor  = par.filament_vendor;
        if (pushRec.variants_json.isEmpty())    pushRec.variants_json    = par.variants_json;
        pid = par.parent_setting_id;
    }
    // The filament_id is the AMS tray_info_idx: one copied from the parent
    // (older "Base on" picks did that) would make the printer and Studio
    // show the parent. Locally created presets have none. Either way assign
    // one like Studio does for user presets: "P" + 7 hex chars.
    if (rec.filament_id.isEmpty() || rec.filament_id == parentFid) {
        char fid[9];
        snprintf(fid, sizeof(fid), "P%07lx", (unsigned long)(esp_random() & 0x0fffffff));
        rec.filament_id = fid;
    }
    pushRec.filament_id = rec.filament_id;
    g_user_filaments.upsert(rec);

    // Default printer/nozzle for variants that don't name one: the first
    // printer that has reported its model + nozzle, connected ones first.
    String defModel; float defNozzle = 0.f;
    for (int pass = 0; pass < 2 && defModel.isEmpty(); ++pass) {
        for (const auto& p : g_bambu.printers()) {
            const auto& st = p->state();
            if (pass == 0 && st.link != BambuLinkState::Connected) continue;
            if (st.model_code.isEmpty() || st.nozzle_count <= 0) continue;
            defModel  = st.model_code;
            defNozzle = st.nozzle_diameters[0];
            break;
        }
    }
    String newCloudId;
    auto cr = BambuCloudFilaments::createOne(g_bambu_cloud.token(),
                                              g_bambu_cloud.region(),
                                              pushRec, newCloudId, &diag,
                                              defModel, defNozzle);
    resp["status"] = _cloudResultStr(cr);
    if (cr != BambuCloudFilaments::Result::Ok) {
        JsonObject d = resp["diagnostics"].to<JsonObject>();
        d["stage"]         = diag.stage;
        d["request_url"]   = diag.url;
        d["http_status"]   = diag.httpStatus;
        d["cf_blocked"]    = diag.cfBlocked;
        d["response_body"] = diag.body;
    } else {
        rec.cloud_setting_id = newCloudId;
        // createOne stashes the JSON-array of sibling cloud ids in
        // diag.body on success so we can persist the full set.
        rec.cloud_variant_ids_json = diag.body;
        rec.cloud_synced_at  = (uint32_t)time(nullptr);
        g_user_filaments.upsert(rec);
        resp["cloud_setting_id"] = newCloudId;
    }
    String out; serializeJson(resp, out);
    req->send(200, "application/json", out);
}

void ConsoleWebServer::_handleUserFilamentCloudDetail(AsyncWebServerRequest* req) {
    _DiagTrace _trace("cloud-detail");
    if (!g_bambu_cloud.haveToken()) {
        req->send(400, "application/json",
                  "{\"error\":\"no Bambu Cloud token configured\"}");
        return;
    }
    String id = spoolhard::pathArg(req, "/api/user-filaments/", "/cloud-detail", true);
    FilamentRecord rec;
    if (!g_user_filaments.findById(id, rec)) {
        req->send(404, "application/json", "{\"error\":\"not found\"}");
        return;
    }
    // The cloud's "setting" blob is keyed by the cloud's own preset id,
    // not our local one. For PFUS-prefixed records that's the same id;
    // for PFUL-prefixed (local-only) records there's no cloud copy yet.
    String cloudId = rec.cloud_setting_id.length() ? rec.cloud_setting_id : rec.setting_id;
    if (!cloudId.startsWith("PFUS")) {
        req->send(404, "application/json",
                  "{\"error\":\"this filament has no cloud copy (push it first)\"}");
        return;
    }

    String path = "/v1/iot-service/api/slicer/setting/" + cloudId;
    String url  = String(BambuCloudAuth::regionBaseUrl(g_bambu_cloud.region())) + path;
    auto r = g_bambu_cloud.apiGet(g_bambu_cloud.region(), path.c_str(), g_bambu_cloud.token());
    dlog("CloudFil", "cloud-detail %s -> HTTP %d (%u bytes)",
         cloudId.c_str(), r.httpStatus, (unsigned)r.body.length());

    // Tri-state envelope mirrors the rest of the cloud surface — frontend
    // already knows how to render `unreachable` / `rejected` with
    // diagnostics, so the detail panel reuses the same shape.
    if (r.cfBlocked || r.httpStatus <= 0) {
        JsonDocument resp(&g_psramJsonAlloc);
        resp["status"] = "unreachable";
        JsonObject d = resp["diagnostics"].to<JsonObject>();
        d["stage"]         = "cloud-detail " + cloudId;
        d["request_url"]   = url;
        d["http_status"]   = r.httpStatus;
        d["cf_blocked"]    = r.cfBlocked;
        d["response_body"] = r.body.length() > 512 ? r.body.substring(0, 512) + "...[truncated]" : r.body;
        String body; serializeJson(resp, body);
        req->send(200, "application/json", body);
        return;
    }
    if (r.httpStatus >= 400) {
        JsonDocument resp(&g_psramJsonAlloc);
        resp["status"] = "rejected";
        JsonObject d = resp["diagnostics"].to<JsonObject>();
        d["stage"]         = "cloud-detail " + cloudId;
        d["request_url"]   = url;
        d["http_status"]   = r.httpStatus;
        d["cf_blocked"]    = false;
        d["response_body"] = r.body.length() > 512 ? r.body.substring(0, 512) + "...[truncated]" : r.body;
        String body; serializeJson(resp, body);
        req->send(200, "application/json", body);
        return;
    }
    // Wrap the cloud body so the frontend always sees a status field —
    // makes the success/failure branching uniform.
    JsonDocument resp(&g_psramJsonAlloc);
    resp["status"] = "ok";
    JsonDocument inner(&g_psramJsonAlloc);
    if (deserializeJson(inner, r.body)) {
        // Cloud said 200 but body wasn't JSON — surface the raw text.
        resp["status"]      = "rejected";
        JsonObject d = resp["diagnostics"].to<JsonObject>();
        d["stage"]         = "cloud-detail " + cloudId + " (JSON parse failed)";
        d["request_url"]   = url;
        d["http_status"]   = r.httpStatus;
        d["response_body"] = r.body.length() > 512 ? r.body.substring(0, 512) + "...[truncated]" : r.body;
    } else {
        resp["body"] = inner;
    }
    String body; serializeJson(resp, body);
    req->send(200, "application/json", body);
}

// ── Public-catalog cache ───────────────────────────────────────
//
// Bambu's edge unreliably filters the public-catalog response for the
// device's request signature, so once we get a working response we
// persist a slim {name, setting_id} JSONL on SD and serve all
// subsequent name lookups from there. Refresh is user-initiated.
namespace {

struct PublicCacheStats {
    bool     present  = false;
    size_t   bytes    = 0;
    uint32_t mtime_s  = 0;
    int      entries  = -1;   // -1 = not counted
};

PublicCacheStats statCache() {
    PublicCacheStats s;
    if (!g_sd.isMounted()) return s;
    File f;
    {
        SdLock l;
        if (!l) return s;
        f = SD.open(CLOUD_PUBLIC_CACHE_PATH, FILE_READ);
        if (!f) return s;
        s.present = true;
        s.bytes   = f.size();
        s.mtime_s = f.getLastWrite();
    }
    int n = 0;
    for (;;) {
        SdLock l(200);               // lock per line: bounded hold time
        if (!l || !f.available()) break;
        String line = f.readStringUntil('\n');
        if (line.length() > 1) ++n;
    }
    s.entries = n;
    { SdLock l(200); f.close(); }
    return s;
}

// Streaming line scan — avoids loading 85 KB of names into RAM. Returns
// true and fills `settingIdOut` on first match.
bool scanCacheForName(const String& name, String& settingIdOut) {
    if (!g_sd.isMounted()) return false;
    File f;
    {
        SdLock l;
        if (!l) return false;
        f = SD.open(CLOUD_PUBLIC_CACHE_PATH, FILE_READ);
        if (!f) return false;
    }
    bool found = false;
    for (;;) {
        String line;
        {
            SdLock l(200);           // lock per line: bounded hold time
            if (!l || !f.available()) break;
            line = f.readStringUntil('\n');
        }
        if (line.length() < 5) continue;
        // Cheap pre-filter: only deserialise lines that contain the
        // exact name substring. Saves ~98% of the JSON parses on misses.
        if (line.indexOf(name) < 0) continue;
        JsonDocument row;
        if (deserializeJson(row, line)) continue;
        const char* n = row["name"] | "";
        if (name.equals(n)) {
            settingIdOut = row["setting_id"].as<String>();
            found = true;
            break;
        }
    }
    { SdLock l(200); f.close(); }
    return found;
}

enum class RefreshResult { Ok, Empty, Unreachable, Rejected, IoError };

// Pull the public list, filter-parse, write the slim {name, setting_id}
// JSONL to SD. On `Empty` (cloud returned `public:[]`, the typical
// edge-filter case) the existing cache file is preserved — we never
// wipe a working catalog with a known-bad response.
RefreshResult refreshPublicCache(int& entriesOut, String& errMsgOut) {
    entriesOut = 0;
    String listPath = "/v1/iot-service/api/slicer/setting?version=02.04.00.70&public=true";
    dlog("CloudFil", "public-cache refresh: fetching (psram_free=%u)",
         (unsigned)ESP.getFreePsram());
    auto resp = g_bambu_cloud.apiGet(g_bambu_cloud.region(), listPath.c_str(),
                                      g_bambu_cloud.token());
    dlog("CloudFil", "public-cache refresh: HTTP=%d, body=%u bytes",
         resp.httpStatus, (unsigned)resp.body.length());
    if (resp.cfBlocked) { errMsgOut = "cloudflare blocked the request"; return RefreshResult::Unreachable; }
    if (resp.httpStatus <= 0) { errMsgOut = "transport failure"; return RefreshResult::Unreachable; }
    if (resp.httpStatus >= 400) { errMsgOut = String("HTTP ") + resp.httpStatus; return RefreshResult::Rejected; }

    JsonDocument filter;
    filter["filament"]["public"][0]["name"]       = true;
    filter["filament"]["public"][0]["setting_id"] = true;
    JsonDocument doc(&g_psramJsonAlloc);
    DeserializationError jerr = deserializeJson(doc, resp.body,
                                                 DeserializationOption::Filter(filter));
    resp.body = String();
    if (jerr) { errMsgOut = String("JSON parse: ") + jerr.c_str(); return RefreshResult::Rejected; }

    JsonArrayConst arr = doc["filament"]["public"].as<JsonArrayConst>();
    if (arr.size() == 0) {
        // Edge filtered us — keep the existing cache untouched.
        errMsgOut = "cloud returned empty public catalog (Bambu's edge "
                    "filters this for the device's request signature)";
        return RefreshResult::Empty;
    }

    if (!g_sd.isMounted()) { errMsgOut = "SD not mounted"; return RefreshResult::IoError; }
    // Write to a temp file and rename, so a partial write doesn't corrupt
    // an existing cache.
    const char* tmpPath = CLOUD_PUBLIC_CACHE_PATH ".tmp";
    // The network fetch is done; the rest is local JSON -> SD only, so
    // holding the SD lock for the (bounded, ~100 KB) write is fine.
    SdLock sdl(2000);
    if (!sdl) { errMsgOut = "SD busy"; return RefreshResult::IoError; }
    File out = SD.open(tmpPath, FILE_WRITE);
    if (!out) { errMsgOut = "SD open .tmp failed"; return RefreshResult::IoError; }
    int n = 0;
    for (JsonObjectConst e : arr) {
        const char* nm = e["name"]       | "";
        const char* sd_ = e["setting_id"] | "";
        if (!*nm || !*sd_) continue;
        JsonDocument row;
        row["name"]       = nm;
        row["setting_id"] = sd_;
        String line; serializeJson(row, line);
        out.print(line); out.print('\n');
        ++n;
    }
    out.close();
    SD.remove(CLOUD_PUBLIC_CACHE_PATH);
    SD.rename(tmpPath, CLOUD_PUBLIC_CACHE_PATH);
    entriesOut = n;
    dlog("CloudFil", "public-cache refresh: wrote %d entries to %s", n, CLOUD_PUBLIC_CACHE_PATH);
    return RefreshResult::Ok;
}

}  // namespace

void ConsoleWebServer::_handleCloudFilamentByName(AsyncWebServerRequest* req) {
    _DiagTrace _trace("cloud-by-name");
    if (!g_bambu_cloud.haveToken()) {
        req->send(400, "application/json",
                  "{\"error\":\"no Bambu Cloud token configured\"}");
        return;
    }
    if (!req->hasParam("name")) {
        req->send(400, "application/json",
                  "{\"error\":\"missing ?name=<preset name>\"}");
        return;
    }
    String name = req->getParam("name")->value();

    auto envelopeError = [&](const char* status, const String& stage,
                             const String& url, int httpStatus,
                             bool cfBlocked, const String& body) {
        JsonDocument resp(&g_psramJsonAlloc);
        resp["status"] = status;
        JsonObject d = resp["diagnostics"].to<JsonObject>();
        d["stage"]         = stage;
        d["request_url"]   = url;
        d["http_status"]   = httpStatus;
        d["cf_blocked"]    = cfBlocked;
        d["response_body"] = body.length() > 512 ? body.substring(0, 512) + "...[truncated]" : body;
        String out; serializeJson(resp, out);
        req->send(200, "application/json", out);
    };

    // ── 1. Cache lookup. Most calls land here without a cloud round-trip
    //      after the user's first successful refresh.
    String matchedId;
    PublicCacheStats stats = statCache();
    if (stats.present) {
        if (scanCacheForName(name, matchedId)) {
            dlog("CloudFil", "filament-by-name: cache hit '%s' -> %s",
                 name.c_str(), matchedId.c_str());
        }
    }

    // ── 2. Cache miss (or no cache yet) — try a one-shot refresh from
    //      the cloud. If Bambu's edge filters us, the existing cache (if
    //      any) is preserved and we surface a clear rejection.
    String listUrl = String(BambuCloudAuth::regionBaseUrl(g_bambu_cloud.region())) +
                     "/v1/iot-service/api/slicer/setting?version=02.04.00.70&public=true";
    if (matchedId.isEmpty()) {
        int n; String why;
        RefreshResult rr = refreshPublicCache(n, why);
        if (rr == RefreshResult::Unreachable) {
            envelopeError("unreachable", "list public — " + why, listUrl, 0, false, "");
            return;
        }
        if (rr == RefreshResult::Rejected) {
            envelopeError("rejected", "list public — " + why, listUrl, 200, false, "");
            return;
        }
        if (rr == RefreshResult::Empty) {
            envelopeError("rejected",
                          "list public — " + why,
                          listUrl, 200, false, "");
            return;
        }
        if (rr == RefreshResult::IoError) {
            envelopeError("rejected", "cache write — " + why, listUrl, 200, false, "");
            return;
        }
        // Fresh cache landed — try the lookup again.
        if (!scanCacheForName(name, matchedId)) {
            dlog("CloudFil", "filament-by-name: refreshed cache (%d entries) but no name match for '%s'",
                 n, name.c_str());
            req->send(404, "application/json",
                      "{\"error\":\"no preset matches that name\"}");
            return;
        }
    }
    dlog("CloudFil", "filament-by-name: matched '%s' -> %s",
         name.c_str(), matchedId.c_str());

    // ── 4. Fetch the matched preset's detail. Reuses the same path the
    //      cloud-detail handler uses, so the wire shape is identical.
    String detailPath = "/v1/iot-service/api/slicer/setting/" + matchedId;
    String detailUrl  = String(BambuCloudAuth::regionBaseUrl(g_bambu_cloud.region())) + detailPath;
    auto detailResp = g_bambu_cloud.apiGet(g_bambu_cloud.region(), detailPath.c_str(),
                                            g_bambu_cloud.token());
    if (detailResp.cfBlocked || detailResp.httpStatus <= 0) {
        envelopeError("unreachable", "detail " + matchedId, detailUrl,
                      detailResp.httpStatus, detailResp.cfBlocked, detailResp.body);
        return;
    }
    if (detailResp.httpStatus >= 400) {
        envelopeError("rejected", "detail " + matchedId, detailUrl,
                      detailResp.httpStatus, false, detailResp.body);
        return;
    }

    JsonDocument resp(&g_psramJsonAlloc);
    resp["status"] = "ok";
    resp["resolved_setting_id"] = matchedId;
    JsonDocument inner(&g_psramJsonAlloc);
    if (deserializeJson(inner, detailResp.body)) {
        resp["status"] = "rejected";
        JsonObject d = resp["diagnostics"].to<JsonObject>();
        d["stage"]         = "detail " + matchedId + " (JSON parse failed)";
        d["request_url"]   = detailUrl;
        d["http_status"]   = detailResp.httpStatus;
        d["response_body"] = detailResp.body.length() > 512
                             ? detailResp.body.substring(0, 512) + "...[truncated]"
                             : detailResp.body;
    } else {
        resp["body"] = inner;
    }
    String body; serializeJson(resp, body);
    req->send(200, "application/json", body);
}

void ConsoleWebServer::_handleCloudPresetById(AsyncWebServerRequest* req) {
    _DiagTrace _trace("cloud-preset");
    if (!g_bambu_cloud.haveToken()) {
        req->send(400, "application/json",
                  "{\"error\":\"no Bambu Cloud token configured\"}");
        return;
    }
    if (!req->hasParam("id")) {
        req->send(400, "application/json",
                  "{\"error\":\"missing ?id=<cloud setting_id>\"}");
        return;
    }
    String id = req->getParam("id")->value();
    String path = "/v1/iot-service/api/slicer/setting/" + id;
    String url  = String(BambuCloudAuth::regionBaseUrl(g_bambu_cloud.region())) + path;
    auto r = g_bambu_cloud.apiGet(g_bambu_cloud.region(), path.c_str(), g_bambu_cloud.token());
    dlog("CloudFil", "preset-by-id %s -> HTTP %d (%u bytes)",
         id.c_str(), r.httpStatus, (unsigned)r.body.length());

    auto envelopeError = [&](const char* status, const String& stage,
                             int httpStatus, bool cfBlocked, const String& body) {
        JsonDocument resp(&g_psramJsonAlloc);
        resp["status"] = status;
        JsonObject d = resp["diagnostics"].to<JsonObject>();
        d["stage"]         = stage;
        d["request_url"]   = url;
        d["http_status"]   = httpStatus;
        d["cf_blocked"]    = cfBlocked;
        d["response_body"] = body.length() > 512 ? body.substring(0, 512) + "...[truncated]" : body;
        String out; serializeJson(resp, out);
        req->send(200, "application/json", out);
    };
    if (r.cfBlocked || r.httpStatus <= 0) {
        envelopeError("unreachable", "preset-by-id " + id, r.httpStatus, r.cfBlocked, r.body);
        return;
    }
    if (r.httpStatus >= 400) {
        envelopeError("rejected", "preset-by-id " + id, r.httpStatus, false, r.body);
        return;
    }
    JsonDocument resp(&g_psramJsonAlloc);
    resp["status"] = "ok";
    resp["resolved_setting_id"] = id;
    JsonDocument inner(&g_psramJsonAlloc);
    if (deserializeJson(inner, r.body)) {
        resp["status"] = "rejected";
        JsonObject d = resp["diagnostics"].to<JsonObject>();
        d["stage"]         = "preset-by-id " + id + " (JSON parse failed)";
        d["request_url"]   = url;
        d["http_status"]   = r.httpStatus;
        d["response_body"] = r.body.length() > 512 ? r.body.substring(0, 512) + "...[truncated]" : r.body;
    } else {
        resp["body"] = inner;
    }
    String body; serializeJson(resp, body);
    req->send(200, "application/json", body);
}

void ConsoleWebServer::_handleCloudPublicCacheGet(AsyncWebServerRequest* req) {
    PublicCacheStats s = statCache();
    JsonDocument doc;
    doc["present"] = s.present;
    if (s.present) {
        doc["bytes"]   = (uint32_t)s.bytes;
        doc["mtime_s"] = s.mtime_s;
        doc["entries"] = s.entries;
    }
    doc["path"] = CLOUD_PUBLIC_CACHE_PATH;
    String out; serializeJson(doc, out);
    req->send(200, "application/json", out);
}

void ConsoleWebServer::_handleCloudPublicCacheRefresh(AsyncWebServerRequest* req) {
    _DiagTrace _trace("cloud-cache-refresh");
    if (!g_bambu_cloud.haveToken()) {
        req->send(400, "application/json",
                  "{\"error\":\"no Bambu Cloud token configured\"}");
        return;
    }
    int n = 0;
    String why;
    RefreshResult rr = refreshPublicCache(n, why);
    JsonDocument doc;
    switch (rr) {
        case RefreshResult::Ok:
            doc["status"]  = "ok";
            doc["entries"] = n;
            break;
        case RefreshResult::Empty:
            doc["status"]  = "empty";
            doc["error"]   = why;
            doc["preserved_existing_cache"] = statCache().present;
            break;
        case RefreshResult::Unreachable:
            doc["status"] = "unreachable";
            doc["error"]  = why;
            break;
        case RefreshResult::Rejected:
            doc["status"] = "rejected";
            doc["error"]  = why;
            break;
        case RefreshResult::IoError:
            doc["status"] = "io_error";
            doc["error"]  = why;
            break;
    }
    if (rr == RefreshResult::Ok) pushCloudPublicCache();
    String out; serializeJson(doc, out);
    int code = (rr == RefreshResult::Ok) ? 200 : 200; // always 200 — frontend reads `status`
    req->send(code, "application/json", out);
}

void ConsoleWebServer::_handleCloudPublicCacheUpload(AsyncWebServerRequest* req,
                                                     const String& filename, size_t index,
                                                     uint8_t* data, size_t len, bool final) {
    (void)req; (void)filename;
    if (index == 0) {
        if (!g_sd.isMounted()) return;
        // Stage to .tmp; rename on `final` so a partial upload doesn't
        // wipe the existing cache. Same atomic-swap pattern as
        // refreshPublicCache().
        const char* tmpPath = CLOUD_PUBLIC_CACHE_PATH ".tmp";
        SdLock sdl;
        if (!sdl) return;
        SD.remove(tmpPath);
        _cacheUploadFile = SD.open(tmpPath, FILE_WRITE);
    }
    if (_cacheUploadFile && len) {
        SdLock sdl;                    // per-chunk; File stays open between chunks
        if (sdl) _cacheUploadFile.write(data, len);
        else dlog("CloudFil", "public-cache upload: SD busy, chunk dropped");
    }
    if (final) {
        if (_cacheUploadFile) {
            {
                SdLock sdl(2000);
                _cacheUploadFile.close();
                const char* tmpPath = CLOUD_PUBLIC_CACHE_PATH ".tmp";
                SD.remove(CLOUD_PUBLIC_CACHE_PATH);
                SD.rename(tmpPath, CLOUD_PUBLIC_CACHE_PATH);
            }
            dlog("CloudFil", "public-cache upload: %s", CLOUD_PUBLIC_CACHE_PATH);
            pushCloudPublicCache();
        }
    }
}

void ConsoleWebServer::_handleCloudPublicCacheDelete(AsyncWebServerRequest* req) {
    bool removed = false;
    if (g_sd.isMounted()) {
        SdLock sdl;
        if (sdl && SD.exists(CLOUD_PUBLIC_CACHE_PATH))
            removed = SD.remove(CLOUD_PUBLIC_CACHE_PATH);
    }
    if (removed) pushCloudPublicCache();
    JsonDocument doc;
    doc["ok"]      = true;
    doc["removed"] = removed;
    String out; serializeJson(doc, out);
    req->send(200, "application/json", out);
}

// ── Printer CRUD + state ────────────────────────────────────

// One per-printer control mode: "secured" (slicer cert + key installed, all
// commands signed), else from the unsigned probe: "developer" (accepted),
// "limited" (refused: no Developer Mode, no keys), "unknown" (not probed yet).
static const char* controlMode(uint8_t dev_mode) {
    if (BambuSigner::enabled()) return "secured";
    return dev_mode == 2 ? "developer" : dev_mode == 1 ? "limited" : "unknown";
}

static void serializePrinter(JsonObject out, const PrinterConfig& cfg, const BambuPrinter* p) {
    JsonDocument doc;
    cfg.toJson(doc, /*include_secret*/ false);
    for (JsonPair kv : doc.as<JsonObject>()) out[kv.key()] = kv.value();

    JsonObject st = out["state"].to<JsonObject>();
    if (!p) {
        st["link"] = "disconnected";
        st["developer_mode"] = cfg.dev_mode == 2 ? "on" : cfg.dev_mode == 1 ? "off" : "unknown";
        st["control_mode"]   = controlMode(cfg.dev_mode);
        return;
    }
    const PrinterState& s = p->state();
    switch (s.link) {
        case BambuLinkState::Connected:    st["link"] = "connected"; break;
        case BambuLinkState::Connecting:   st["link"] = "connecting"; break;
        case BambuLinkState::Failed:       st["link"] = "failed"; break;
        default:                           st["link"] = "disconnected"; break;
    }
    st["gcode_state"]   = s.gcode_state;
    st["subtask_name"]  = s.subtask_name;
    st["gcode_file"]    = s.gcode_file;
    st["progress_pct"]  = s.progress_pct;
    st["remaining_min"] = s.remaining_min;
    if (p->currentJobId().length()) st["job_id"] = p->currentJobId();
    st["layer_num"]     = s.layer_num;
    st["total_layers"]  = s.total_layers;
    st["bed_temp"]      = s.bed_temp;
    st["nozzle_temp"]   = s.nozzle_temp;
    if (s.bed_target >= 0.f)    st["bed_target"]    = s.bed_target;
    if (s.nozzle_target >= 0.f) st["nozzle_target"] = s.nozzle_target;
    if (s.chamber_temp > -999.f) st["chamber_temp"] = s.chamber_temp;
    if (s.speed_level > 0)      st["speed_level"]   = s.speed_level;
    if (s.fan_part >= 0)        st["fan_part"]      = s.fan_part;
    if (s.fan_aux >= 0)         st["fan_aux"]       = s.fan_aux;
    if (s.fan_chamber >= 0)     st["fan_chamber"]   = s.fan_chamber;
    st["active_tray"]   = s.active_tray;
    st["last_report_ms_ago"] =
        s.last_report_ms ? (int)(millis() - s.last_report_ms) : -1;
    if (s.error_message.length()) st["error"] = s.error_message;
    st["commands_rejected_auth"] = s.commands_rejected_auth;
    st["developer_mode"] = s.dev_mode == 2 ? "on" : s.dev_mode == 1 ? "off" : "unknown";
    st["control_mode"]   = controlMode(s.dev_mode);
    {
        static const char* kTrust[] = { "off", "checking", "installing", "trusted", "failed" };
        st["signing_cert"] = kTrust[s.cert_trust < 5 ? s.cert_trust : 0];
        if (s.cert_detail.length()) st["signing_cert_detail"] = s.cert_detail;
    }
    if (s.last_cmd_ms) {
        JsonObject lc = st["last_command"].to<JsonObject>();
        lc["command"] = s.last_cmd;
        lc["result"]  = s.last_cmd_result;
        lc["reason"]  = s.last_cmd_reason;
        lc["err_code"] = s.last_cmd_err;
        lc["ms_ago"]  = (uint32_t)(millis() - s.last_cmd_ms);
        lc["signed"]  = s.last_cmd_signed;
    }

    auto writeTray = [](JsonObject j, const AmsTray& tr) {
        j["id"]             = tr.id;
        j["material"]       = tr.tray_type;
        j["color"]          = tr.tray_color;
        j["tray_info_idx"]  = tr.tray_info_idx;
        j["tag_uid"]        = tr.tag_uid;
        j["spool_id"]       = tr.mapped_spool_id;
        j["spool_override"] = tr.mapped_via_override;
        j["remain_pct"]     = tr.remain_pct;
        j["nozzle_min_c"]   = tr.nozzle_min_c;
        j["nozzle_max_c"]   = tr.nozzle_max_c;
        j["k"]              = tr.k;
        j["cali_idx"]       = tr.cali_idx;
    };

    JsonArray ams = st["ams"].to<JsonArray>();
    for (int u = 0; u < s.ams_count; ++u) {
        JsonObject unit = ams.add<JsonObject>();
        unit["id"]       = s.ams[u].id;
        unit["humidity"] = s.ams[u].humidity;
        if (s.ams[u].humidity_raw >= 0)  unit["humidity_raw"] = s.ams[u].humidity_raw;
        if (s.ams[u].temp_c > -100.f)    unit["temp_c"]       = s.ams[u].temp_c;
        // Drying block only when the AMS is actually running a dry cycle.
        // duration_h == -1 means inactive; the printer also reports
        // temperature == -1 in that case.
        if (s.ams[u].dry_duration_h > 0 || s.ams[u].dry_temperature_c > 0) {
            JsonObject dry = unit["drying"].to<JsonObject>();
            if (s.ams[u].dry_duration_h    > 0) dry["duration_h"]    = s.ams[u].dry_duration_h;
            if (s.ams[u].dry_temperature_c > 0) dry["temperature_c"] = s.ams[u].dry_temperature_c;
            if (s.ams[u].dry_filament.length()) dry["filament"]      = s.ams[u].dry_filament;
        }
        JsonArray trays = unit["trays"].to<JsonArray>();
        for (int t = 0; t < 4; ++t) {
            const AmsTray& tr = s.ams[u].trays[t];
            if (tr.id < 0) continue;
            writeTray(trays.add<JsonObject>(), tr);
        }
    }
    if (s.has_vt_tray) {
        // External spool holder — sibling of `ams`, not an extra AMS unit.
        writeTray(st["vt_tray"].to<JsonObject>(), s.vt_tray);
    }
    // A scanned spool is armed and waiting for a destination (see
    // POST /api/printers/<serial>/claim-pending). Only meaningful while the
    // printer link is up -- the claim publishes over MQTT.
    if (s.link == BambuLinkState::Connected) {
        String pend = PendingAms::peek();
        if (pend.length()) out["pending_spool_id"] = pend;
    }
}

void ConsoleWebServer::_handlePrintersList(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    JsonDocument doc(&g_psramJsonAlloc);
    JsonArray arr = doc.to<JsonArray>();
    for (const auto& cfg : g_printers_cfg.list()) {
        JsonObject row = arr.add<JsonObject>();
        serializePrinter(row, cfg, g_bambu.find(cfg.serial));
    }
    String out; serializeJson(doc, out);
    req->send(200, "application/json", out);
}

void ConsoleWebServer::_handlePrinterGet(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    String serial = spoolhard::pathArg(req, "/api/printers/", "", true);
    const PrinterConfig* cfg = g_printers_cfg.find(serial);
    if (!cfg) { req->send(404, "application/json", "{\"error\":\"not found\"}"); return; }
    JsonDocument doc;
    JsonObject row = doc.to<JsonObject>();
    serializePrinter(row, *cfg, g_bambu.find(serial));
    String out; serializeJson(doc, out);
    req->send(200, "application/json", out);
}

void ConsoleWebServer::_handlePrinterPost(AsyncWebServerRequest* req, uint8_t* data, size_t len) {
    if (!_requireAuth(req)) return;
    JsonDocument doc;
    if (deserializeJson(doc, data, len)) {
        req->send(400, "application/json", "{\"error\":\"invalid JSON\"}");
        return;
    }
    // MERGE onto the stored record (by serial): the Config page posts only
    // name/serial/ip/access_code and must not wipe ams_overrides, dev_mode,
    // auto_restore_k, track_print_consume. Fields present in the body win.
    PrinterConfig p;
    if (doc["serial"].is<const char*>()) {
        if (const PrinterConfig* ex = g_printers_cfg.find(doc["serial"].as<String>())) p = *ex;
    }
    if (!p.fromJson(doc)) {
        req->send(400, "application/json", "{\"error\":\"serial + access_code required\"}");
        return;
    }
    // ?dry=1: return the would-be merged record (secrets masked), save nothing.
    if (req->hasParam("dry")) {
        JsonDocument out;
        p.toJson(out, /*include_secret*/ false);
        String s; serializeJson(out, s);
        req->send(200, "application/json", s);
        return;
    }
    if (g_printers_cfg.list().size() >= BAMBU_MAX_PRINTERS && !g_printers_cfg.find(p.serial)) {
        req->send(400, "application/json", "{\"error\":\"max printers reached\"}");
        return;
    }
    g_printers_cfg.upsert(p);
    g_bambu.reload();
    req->send(200, "application/json", "{\"ok\":true}");
}

void ConsoleWebServer::_handlePrinterDelete(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    String serial = spoolhard::pathArg(req, "/api/printers/", "", true);
    if (!g_printers_cfg.remove(serial)) {
        req->send(404, "application/json", "{\"error\":\"not found\"}");
        return;
    }
    g_bambu.reload();
    req->send(200, "application/json", "{\"ok\":true}");
}

// Kick off an FTP+gcode analysis for a printer. The fetch can take seconds so
// we dispatch it to a short-lived FreeRTOS task on core 0 (network core) and
// return 202 immediately. Progress is then read via GET /analysis. Spawning
// goes through BambuPrinter::startAnalyseTask which falls back to a
// PSRAM-static stack when internal DRAM is fragmented (typical mid-print).
void ConsoleWebServer::_handlePrinterAnalyzeStart(AsyncWebServerRequest* req,
                                                  uint8_t* data, size_t len) {
    String serial = spoolhard::pathArg(req, "/api/printers/", "/analyze", false);
    BambuPrinter* p = g_bambu.find(serial);
    if (!p) { req->send(404, "application/json", "{\"error\":\"unknown printer\"}"); return; }
    if (p->analysisInProgress()) {
        req->send(409, "application/json", "{\"error\":\"analysis already running\"}");
        return;
    }
    // Reject when the printer isn't actively running. Bambu starts
    // tearing the FTPS session down within seconds of FINISH (the
    // peer sends `connection going to close` mid-fetch), so there's
    // no point spawning the task — it'd just race the teardown and
    // fail with an opaque mbedtls error. The auto-trigger on the
    // IDLE→RUNNING edge is the canonical entry point; this manual
    // route is for re-trying mid-print after a transient failure.
    const char* gs = p->state().gcode_state.c_str();
    bool active = !strcmp(gs, "RUNNING") || !strcmp(gs, "PAUSE");
    if (!active) {
        req->send(409, "application/json",
                  "{\"error\":\"printer not in RUNNING/PAUSE — Bambu closes the "
                  "cached 3MF after FINISH; analysis can only run during a print\"}");
        return;
    }
    // Empty path → analyseRemote() auto-resolves from MQTT subtask_name
    // with an FTP-listing fallback. The web FTP-debug flow can still
    // override with a specific path in the request body.
    String path = "";
    if (len > 0) {
        JsonDocument doc;
        if (!deserializeJson(doc, data, len)) {
            String requested = doc["path"] | "";
            if (requested.length()) path = requested;
        }
    }
    if (!p->startAnalyseTask(path)) {
        req->send(500, "application/json",
                  "{\"error\":\"task alloc failed (internal+PSRAM)\"}");
        return;
    }
    req->send(202, "application/json", "{\"ok\":true}");
}

// Same shape `/api/printers/<serial>/analysis` returns. Factored so both
// the HTTP handler and the WS push helper produce bytes-identical
// payloads — the React Query cache `setQueryData` lands on the same
// shape `useQuery`'s `queryFn` would have produced.
static void serializeAnalysis(JsonObject doc, BambuPrinter* p) {
    if (!p) return;
    const auto& a = p->lastAnalysis();
    const PrinterState& s = p->state();
    int pct = s.progress_pct;
    if (pct < 0)   pct = 0;
    if (pct > 100) pct = 100;
    doc["serial"]        = p->config().serial;   // for per-key dispatch on the WS side
    doc["in_progress"]   = p->analysisInProgress();
    doc["valid"]         = a.valid;
    doc["path"]          = a.path;
    doc["error"]         = a.error;
    doc["started_ms"]    = a.started_ms;
    doc["finished_ms"]   = a.finished_ms;
    doc["total_grams"]   = a.total_grams;
    doc["total_mm"]      = a.total_mm;
    doc["has_pct_table"] = a.has_pct_table;
    doc["progress_pct"]  = pct;
    doc["gcode_state"]   = s.gcode_state;
    doc["progress_bytes"]       = (uint32_t)a.progress_bytes;
    doc["progress_total_bytes"] = (uint32_t)a.progress_total_bytes;
    doc["running_grams"]        = (float)a.running_grams;
    doc["running_mm"]           = (float)a.running_mm;
    JsonArray tools = doc["tools"].to<JsonArray>();
    for (int i = 0; i < a.tool_count; ++i) {
        const auto& t = a.tools[i];
        JsonObject row = tools.add<JsonObject>();
        row["tool_idx"] = t.tool_idx;
        row["grams"]    = t.grams;
        row["mm"]       = t.mm;
        row["ams_unit"] = t.ams_unit;
        row["slot_id"]  = t.slot_id;
        row["spool_id"] = t.spool_id;
        row["material"] = t.material;
        row["color"]    = t.color;
        float consumed = 0.f;
        if (a.valid && t.tool_idx >= 0 && t.tool_idx < 16) {
            if (a.has_pct_table) {
                consumed = a.grams_at_pct[pct][t.tool_idx];
            } else {
                consumed = (float)pct / 100.f * t.grams;
            }
        }
        row["grams_consumed"] = consumed;
    }
}

void ConsoleWebServer::_handlePrinterAnalysisGet(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    String serial = spoolhard::pathArg(req, "/api/printers/", "/analysis", false);
    BambuPrinter* p = g_bambu.find(serial);
    if (!p) { req->send(404, "application/json", "{\"error\":\"unknown printer\"}"); return; }
    JsonDocument doc(&g_psramJsonAlloc);
    serializeAnalysis(doc.to<JsonObject>(), p);
    String out; serializeJson(doc, out);
    req->send(200, "application/json", out);
}

void ConsoleWebServer::_handlePrinterAmsMappingPost(AsyncWebServerRequest* req,
                                                    uint8_t* data, size_t len) {
    String serial = spoolhard::pathArg(req, "/api/printers/", "/ams-mapping", false);
    PrinterConfig* cfg = const_cast<PrinterConfig*>(g_printers_cfg.find(serial));
    if (!cfg) {
        req->send(404, "application/json", "{\"error\":\"unknown printer\"}");
        return;
    }

    JsonDocument doc;
    if (deserializeJson(doc, data, len)) {
        req->send(400, "application/json", "{\"error\":\"invalid JSON\"}");
        return;
    }
    if (!doc["ams_unit"].is<int>() || !doc["slot_id"].is<int>()) {
        req->send(400, "application/json", "{\"error\":\"ams_unit and slot_id (int) required\"}");
        return;
    }
    int ams_unit = doc["ams_unit"];
    int slot_id  = doc["slot_id"];
    // External holder -> (254, 0) whatever slot the client sent (legacy
    // dashboards sent slot_id = 254); anything else out of range is a 400.
    if (!normalizeAmsSlot(ams_unit, slot_id)) {
        req->send(400, "application/json",
                  "{\"error\":\"ams_unit 0..3 with slot_id 0..3, or ams_unit 254 (external, slot 0)\"}");
        return;
    }
    // spool_id: empty string (or missing / null) clears the override for
    // that slot; any other value sets it.
    String spool_id = doc["spool_id"] | "";

    // Validate that the spool exists when setting (empty = clear). This
    // keeps us from pinning a slot to a ghost id the user can't fix from
    // the UI.
    if (spool_id.length() && _store) {
        SpoolRecord rec;
        if (!_store->findByTagId(spool_id, rec) && !_store->findById(spool_id, rec)) {
            req->send(400, "application/json", "{\"error\":\"unknown spool id\"}");
            return;
        }
    }

    cfg->setAmsOverride(ams_unit, slot_id, spool_id);
    g_printers_cfg.save();

    // Nudge the live BambuPrinter (if any) so the next AMS report resolves
    // with the new override. The simplest way is to re-copy the config onto
    // the running instance via updateConfig().
    if (BambuPrinter* live = g_bambu.find(serial)) {
        live->updateConfig(*cfg);
    }

    req->send(200, "application/json", "{\"ok\":true}");
}

// Explicitly assign the scanned ("pending") spool to a chosen slot, for
// printers (H2S external holder) whose tray never goes empty -> populated so
// the auto-claim can't fire. Body: {"ams_unit": 0..3|254, "slot_id": 0..3|0}.
// Only validates + queues; BambuPrinter::loop() (loopTask) runs the exact
// same _maybeAssignPendingSpool path as the auto-claim, so the MQTT publish
// never happens from the AsyncTCP task.
void ConsoleWebServer::_handlePrinterClaimPending(AsyncWebServerRequest* req,
                                                  uint8_t* data, size_t len) {
    String serial = spoolhard::pathArg(req, "/api/printers/", "/claim-pending", false);
    BambuPrinter* p = g_bambu.find(serial);
    if (!p) { req->send(404, "application/json", "{\"error\":\"unknown printer\"}"); return; }
    JsonDocument doc;
    if (deserializeJson(doc, data, len)) {
        req->send(400, "application/json", "{\"error\":\"invalid JSON\"}");
        return;
    }
    if (!doc["ams_unit"].is<int>() || !doc["slot_id"].is<int>()) {
        req->send(400, "application/json", "{\"error\":\"ams_unit and slot_id (int) required\"}");
        return;
    }
    int ams_unit = doc["ams_unit"];
    int slot_id  = doc["slot_id"];
    String pending;
    switch (p->claimPendingExplicit(ams_unit, slot_id, &pending)) {
    case BambuPrinter::ClaimResult::Queued: break;
    case BambuPrinter::ClaimResult::BadSlot:
        req->send(400, "application/json",
                  "{\"error\":\"ams_unit 0..3 with slot_id 0..3, or ams_unit 254 (external, slot 0)\"}");
        return;
    case BambuPrinter::ClaimResult::NotConnected:
        req->send(409, "application/json", "{\"error\":\"printer not connected\"}");
        return;
    case BambuPrinter::ClaimResult::NoSuchTray:
        req->send(404, "application/json", "{\"error\":\"no such tray on this printer\"}");
        return;
    case BambuPrinter::ClaimResult::NothingPending:
        req->send(409, "application/json",
                  "{\"error\":\"no scanned spool pending -- scan a tag first\"}");
        return;
    case BambuPrinter::ClaimResult::Busy:
        req->send(409, "application/json", "{\"error\":\"another claim is already queued\"}");
        return;
    }
    JsonDocument resp;
    resp["ok"]       = true;
    resp["queued"]   = true;
    resp["spool_id"] = pending;
    String out; serializeJson(resp, out);
    req->send(202, "application/json", out);
}

// Adopt the AMS-reported filament info onto the SpoolRecord currently
// mapped to a given slot. The flow assumes the user has already set up
// the filament on the printer's panel (or a Bambu RFID tag pre-loaded
// it) and wants the local spool entry to match. Only fields that differ
// from the current record get touched, so the response can tell the UI
// exactly what changed.
//
// Body: {"ams_unit": <0..3 | 254 for vt_tray>, "slot_id": <0..3 | 0 for vt_tray>}
// Response on success: {"ok": true, "spool_id": "...", "imported": ["...", ...]}
//                      "imported": [] means the record was already in sync.
void ConsoleWebServer::_handlePrinterImportAmsSpool(AsyncWebServerRequest* req,
                                                    uint8_t* data, size_t len) {
    String serial = spoolhard::pathArg(req, "/api/printers/", "/import-ams-spool", false);
    BambuPrinter* p = g_bambu.find(serial);
    if (!p) { req->send(404, "application/json", "{\"error\":\"unknown printer\"}"); return; }

    JsonDocument doc;
    if (deserializeJson(doc, data, len)) {
        req->send(400, "application/json", "{\"error\":\"invalid JSON\"}");
        return;
    }
    if (!doc["ams_unit"].is<int>() || !doc["slot_id"].is<int>()) {
        req->send(400, "application/json", "{\"error\":\"ams_unit and slot_id (int) required\"}");
        return;
    }
    int ams_unit = doc["ams_unit"];
    int slot_id  = doc["slot_id"];
    // External holder -> (254, 0) whatever slot the client sent (legacy
    // dashboards sent slot_id = 254); anything else out of range is a 400.
    if (!normalizeAmsSlot(ams_unit, slot_id)) {
        req->send(400, "application/json",
                  "{\"error\":\"ams_unit 0..3 with slot_id 0..3, or ams_unit 254 (external, slot 0)\"}");
        return;
    }

    const PrinterState& s = p->state();
    const AmsTray* tr = nullptr;
    if (ams_unit == 254) {
        if (!s.has_vt_tray) {
            req->send(404, "application/json", "{\"error\":\"external tray not present\"}");
            return;
        }
        tr = &s.vt_tray;
    } else if (ams_unit >= 0 && ams_unit < 4 && slot_id >= 0 && slot_id < 4 &&
               ams_unit < s.ams_count) {
        tr = &s.ams[ams_unit].trays[slot_id];
        if (tr->id < 0) {
            req->send(404, "application/json", "{\"error\":\"slot empty\"}");
            return;
        }
    } else {
        req->send(400, "application/json", "{\"error\":\"invalid ams_unit / slot_id\"}");
        return;
    }

    if (tr->mapped_spool_id.isEmpty()) {
        req->send(409, "application/json",
                  "{\"error\":\"no spool mapped to this slot — assign one first\"}");
        return;
    }
    if (!_store) {
        req->send(503, "application/json", "{\"error\":\"spool store unavailable\"}");
        return;
    }

    SpoolRecord rec;
    if (!_store->findById(tr->mapped_spool_id, rec)) {
        req->send(404, "application/json", "{\"error\":\"mapped spool not found in store\"}");
        return;
    }

    std::vector<String> changed = applyAmsTrayToSpool(*tr, rec);

    JsonDocument resp;
    resp["ok"]       = true;
    resp["spool_id"] = rec.id;
    JsonArray imported = resp["imported"].to<JsonArray>();
    for (const auto& f : changed) imported.add(f);

    if (changed.empty()) {
        resp["unchanged"] = true;
    } else if (!_store->upsert(rec)) {
        req->send(500, "application/json", "{\"error\":\"spool upsert failed\"}");
        return;
    }

    String out; serializeJson(resp, out);
    req->send(200, "application/json", out);
}

void ConsoleWebServer::_handlePrinterFtpDebug(AsyncWebServerRequest* req,
                                              uint8_t* data, size_t len) {
    String serial = spoolhard::pathArg(req, "/api/printers/", "/ftp-debug", false);
    BambuPrinter* p = g_bambu.find(serial);
    if (!p) { req->send(404, "application/json", "{\"error\":\"unknown printer\"}"); return; }
    JsonDocument doc;
    if (len && deserializeJson(doc, data, len)) {
        req->send(400, "application/json", "{\"error\":\"invalid JSON\"}");
        return;
    }
    String op   = doc["op"]   | "probe";
    String path = doc["path"] | "";
    if (op != "probe" && op != "list" && op != "download") {
        req->send(400, "application/json", "{\"error\":\"op must be probe|list|download\"}");
        return;
    }
    auto sink = std::make_shared<BambuPrinter::FtpStreamCtx>();
    if (!sink->sb) {
        req->send(503, "application/json", "{\"error\":\"stream buffer alloc failed\"}");
        return;
    }
    if (!p->startFtpDebug(op, path, sink)) {
        req->send(409, "application/json",
                  "{\"error\":\"FTP debug already running\"}");
        return;
    }
    // Chunked NDJSON response: the filler drains the FTP task's stream
    // buffer on the AsyncTCP thread. RESPONSE_TRY_AGAIN asks the server
    // to call us back later — gives us TCP backpressure without polling.
    auto* resp = req->beginChunkedResponse(
        "application/x-ndjson",
        [sink](uint8_t* buf, size_t maxLen, size_t /*index*/) -> size_t {
            if (!sink->sb) return 0;
            size_t got = xStreamBufferReceive(sink->sb, buf, maxLen, 0);
            if (got > 0) return got;
            if (sink->done) return 0;   // FTP task finished + buffer empty → end
            return RESPONSE_TRY_AGAIN;
        }
    );
    resp->addHeader("Cache-Control", "no-cache");
    resp->addHeader("X-Content-Type-Options", "nosniff");
    req->send(resp);
}

void ConsoleWebServer::_handlePrinterRefresh(AsyncWebServerRequest* req) {
    g_bambu_discovery.probe();
    g_bambu.reconnectAll();
    int n = (int)g_bambu.printers().size();
    char body[64];
    snprintf(body, sizeof(body), "{\"ok\":true,\"reconnecting\":%d}", n);
    req->send(200, "application/json", body);
}

// Same shape `/api/discovery/printers` returns. Shared.
static void serializeDiscoveryPrinters(JsonDocument& doc) {
    JsonArray arr = doc.to<JsonArray>();
    uint32_t now = millis();
    for (const auto& e : g_bambu_discovery.entries()) {
        JsonObject row = arr.add<JsonObject>();
        row["serial"]        = e.serial;
        row["ip"]            = e.ip.toString();
        row["model"]         = e.model;
        row["name"]          = e.name;
        row["last_seen_ago"] = (int)(now - e.last_seen_ms);
        row["configured"]    = g_printers_cfg.find(e.serial) != nullptr;
    }
}

void ConsoleWebServer::_handleDiscoveryPrinters(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    JsonDocument doc;
    serializeDiscoveryPrinters(doc);
    String out; serializeJson(doc, out);
    req->send(200, "application/json", out);
}

static const char* handshakeStr(ScaleLink::Handshake h) {
    switch (h) {
        case ScaleLink::Handshake::Encrypted:   return "encrypted";
        case ScaleLink::Handshake::Unencrypted: return "unencrypted";
        case ScaleLink::Handshake::Failed:      return "failed";
        default:                                return "disconnected";
    }
}

// Same shape `/api/discovery/scales` returns. Shared.
static void serializeDiscoveryScales(JsonDocument& doc, ScaleLink* sc) {
    JsonArray arr = doc.to<JsonArray>();
    uint32_t now = millis();
    String pairedIp    = sc ? sc->scaleIp()   : "";
    String pairedName  = sc ? sc->scaleName() : "";
    bool   pairedConn  = sc ? sc->isConnected() : false;
    const char* pairedHandshake = sc ? handshakeStr(sc->handshake()) : "disconnected";
    for (const auto& e : g_scale_discovery.entries()) {
        JsonObject row = arr.add<JsonObject>();
        row["name"]          = e.name;
        row["ip"]            = e.ip.toString();
        row["last_seen_ago"] = (int)(now - e.last_seen_ms);
        bool paired = (e.name == pairedName) || (e.ip.toString() == pairedIp);
        row["paired"]        = paired;
        row["connected"]     = paired && pairedConn;
        row["handshake"]     = paired ? pairedHandshake : "disconnected";
    }
}

void ConsoleWebServer::_handleDiscoveryScales(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    JsonDocument doc;
    serializeDiscoveryScales(doc, _scale);
    String out; serializeJson(doc, out);
    req->send(200, "application/json", out);
}

void ConsoleWebServer::_handleDisplayConfigGet(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    JsonDocument doc;
    doc["sleep_timeout_s"] = (uint32_t)ConsoleDisplay::sleepTimeout();
    String out; serializeJson(doc, out);
    req->send(200, "application/json", out);
}

void ConsoleWebServer::_handleDisplayConfigPost(AsyncWebServerRequest* req, uint8_t* data, size_t len) {
    JsonDocument doc;
    if (deserializeJson(doc, data, len)) {
        req->send(400, "application/json", "{\"error\":\"invalid JSON\"}");
        return;
    }
    if (!doc["sleep_timeout_s"].is<uint32_t>()) {
        req->send(400, "application/json", "{\"error\":\"sleep_timeout_s required\"}");
        return;
    }
    uint32_t s = doc["sleep_timeout_s"].as<uint32_t>();
    // Clamp + NVS-write + apply all happen in the shared helper so the
    // on-device config screen and this handler can't drift.
    ConsoleDisplay::setAndPersistSleepTimeout(s);
    s = ConsoleDisplay::sleepTimeout();   // read back the clamped value

    // Push the new value so any other open client (and a future LCD config
    // screen) reflects the change without a manual refetch.
    pushDisplayConfig();

    JsonDocument resp;
    resp["ok"] = true;
    resp["sleep_timeout_s"] = s;
    String out; serializeJson(resp, out);
    req->send(200, "application/json", out);
}

// Per-scale secret API. The secret is keyed by scale name (what the scale
// announces over SSDP as its USN) so the console can pair with multiple
// scales, each with its own shared secret. The `ScaleSecrets` helper owns
// the NVS JSON map; the legacy `NVS_KEY_SCALE_SECRET` single-secret key is
// no longer consulted — it was the source of the "reboot wipes my secret"
// bug because these handlers wrote there while `_refreshHandshakeState()`
// read from the map instead.

void ConsoleWebServer::_handleScaleSecretGet(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    String name = req->hasParam("name") ? req->getParam("name")->value() : "";
    if (name.isEmpty()) {
        req->send(400, "application/json", "{\"error\":\"name query param required\"}");
        return;
    }
    JsonDocument doc;
    doc["name"]       = name;
    doc["configured"] = ScaleSecrets::configured(name);
    doc["preview"]    = ScaleSecrets::preview(name);
    String out; serializeJson(doc, out);
    req->send(200, "application/json", out);
}

void ConsoleWebServer::_handleScaleSecretPost(AsyncWebServerRequest* req, uint8_t* data, size_t len) {
    if (!_requireAuth(req)) return;
    JsonDocument doc;
    if (deserializeJson(doc, data, len)) {
        req->send(400, "application/json", "{\"error\":\"invalid JSON\"}");
        return;
    }
    String name   = doc["name"]   | "";
    String secret = doc["secret"] | "";
    if (name.isEmpty()) {
        req->send(400, "application/json", "{\"error\":\"name required\"}");
        return;
    }
    // Empty secret clears the entry — same helper handles both cases.
    ScaleSecrets::set(name, secret);
    // Ping the link state so the UI's handshake indicator updates immediately
    // without waiting for a reconnect event.
    if (_scale) {
        _scale->pokeHandshake();
        // Force a fresh WS handshake — the open socket (if any) was
        // authenticated under the old secret. The scale's
        // wsAuthHandshake will reject the next upgrade if we don't
        // include the freshly-stored key.
        _scale->forceReconnect();
    }
    req->send(200, "application/json", "{\"ok\":true}");
}

// ── Bambu Lab cloud auth ─────────────────────────────────────

// Map a step result onto an HTTP response. Same shape regardless of
// which step triggered it, so the React side has one parser to write.
//
// On any non-Ok outcome (including the multi-step branches) the response
// also carries a `diagnostics` block — request URL, HTTP status, raw
// response body, collected response headers — so the UI's collapsible
// "show details" panel can reveal exactly what came back. Skipped on
// Ok because the response body there contains the access token.
static void _sendBambuStepResult(AsyncWebServerRequest* req,
                                 BambuCloudAuth::StepResult res,
                                 BambuCloudAuth::Region region,
                                 const String& accountForSave = "") {
    using S = BambuCloudAuth::StepStatus;
    JsonDocument doc;
    int code = 200;
    switch (res.status) {
        case S::Ok:
            doc["status"]  = "ok";
            doc["message"] = res.message;
            // Persist on success — the frontend doesn't need to round-trip
            // the token through itself; if it ever does want to display it
            // a separate `show_token` flow is gated by auth.
            g_bambu_cloud.saveToken(res.token, region, accountForSave);
            break;
        case S::NeedEmailCode:
            doc["status"]  = "need_email_code";
            doc["message"] = res.message;
            break;
        case S::NeedTfa:
            doc["status"]  = "need_tfa";
            doc["tfa_key"] = res.tfaKey;
            doc["message"] = res.message;
            break;
        case S::InvalidCreds:
            code = 401;
            doc["status"]  = "invalid_credentials";
            doc["message"] = res.message;
            break;
        case S::NetworkError:
            code = 502;
            doc["status"]  = "network_error";
            doc["message"] = res.message;
            break;
        case S::ServerError:
        default:
            code = 502;
            doc["status"]  = "server_error";
            doc["message"] = res.message;
            break;
    }
    if (res.status != S::Ok) {
        JsonObject diag = doc["diagnostics"].to<JsonObject>();
        diag["request_url"]      = res.requestUrl;
        diag["http_status"]      = res.httpStatus;
        diag["response_headers"] = res.responseHeaders;
        diag["response_body"]    = res.responseBody;
    }
    String out; serializeJson(doc, out);
    req->send(code, "application/json", out);
}

void ConsoleWebServer::_handleBambuCloudGet(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    JsonDocument doc;
    bool configured = g_bambu_cloud.haveToken();
    doc["configured"] = configured;
    doc["region"]     = BambuCloudAuth::regionToString(g_bambu_cloud.region());
    doc["email"]      = g_bambu_cloud.email();
    if (configured) {
        const String& tok = g_bambu_cloud.token();
        // Surface the token to the UI so the user can copy it. Auth on
        // this endpoint is the device's fixed key; if the device is in
        // open-key (Change-Me!) mode, the token is effectively
        // accessible to anyone on the LAN — same blast radius as the
        // OrcaSlicer token file the user would otherwise have on disk.
        doc["token"]      = tok;
        // Also pre-compute a short preview for the masked default view.
        doc["token_preview"] = tok.length() > 12
            ? tok.substring(0, 6) + "…" + tok.substring(tok.length() - 4)
            : tok;
        uint32_t exp = BambuCloudAuth::decodeExpiry(tok);
        doc["expires_at"] = exp;     // Unix timestamp; 0 = unknown
    }
    String out; serializeJson(doc, out);
    req->send(200, "application/json", out);
}

void ConsoleWebServer::_handleBambuCloudLogin(AsyncWebServerRequest* req,
                                              uint8_t* data, size_t len) {
    if (!_requireAuth(req)) return;
    JsonDocument body;
    if (deserializeJson(body, data, len)) {
        req->send(400, "application/json", "{\"error\":\"invalid JSON\"}");
        return;
    }
    String account  = body["account"]  | "";
    String password = body["password"] | "";
    auto region = BambuCloudAuth::regionFromString(body["region"] | "global");
    if (account.isEmpty() || password.isEmpty()) {
        req->send(400, "application/json", "{\"error\":\"account+password required\"}");
        return;
    }
    auto res = g_bambu_cloud.loginPassword(account, password, region);
    _sendBambuStepResult(req, res, region, account);
}

void ConsoleWebServer::_handleBambuCloudLoginCode(AsyncWebServerRequest* req,
                                                  uint8_t* data, size_t len) {
    if (!_requireAuth(req)) return;
    JsonDocument body;
    if (deserializeJson(body, data, len)) {
        req->send(400, "application/json", "{\"error\":\"invalid JSON\"}");
        return;
    }
    String account = body["account"] | "";
    String code    = body["code"]    | "";
    auto region = BambuCloudAuth::regionFromString(body["region"] | "global");
    if (account.isEmpty() || code.isEmpty()) {
        req->send(400, "application/json", "{\"error\":\"account+code required\"}");
        return;
    }
    auto res = g_bambu_cloud.loginEmailCode(account, code, region);
    _sendBambuStepResult(req, res, region, account);
}

void ConsoleWebServer::_handleBambuCloudLoginTfa(AsyncWebServerRequest* req,
                                                 uint8_t* data, size_t len) {
    if (!_requireAuth(req)) return;
    JsonDocument body;
    if (deserializeJson(body, data, len)) {
        req->send(400, "application/json", "{\"error\":\"invalid JSON\"}");
        return;
    }
    String tfaKey  = body["tfa_key"]  | "";
    String tfaCode = body["tfa_code"] | "";
    String account = body["account"]  | "";
    auto region = BambuCloudAuth::regionFromString(body["region"] | "global");
    if (tfaKey.isEmpty() || tfaCode.isEmpty()) {
        req->send(400, "application/json", "{\"error\":\"tfa_key+tfa_code required\"}");
        return;
    }
    auto res = g_bambu_cloud.loginTfa(tfaKey, tfaCode, region);
    _sendBambuStepResult(req, res, region, account);
}

void ConsoleWebServer::_handleBambuCloudSetToken(AsyncWebServerRequest* req,
                                                 uint8_t* data, size_t len) {
    if (!_requireAuth(req)) return;
    JsonDocument body;
    if (deserializeJson(body, data, len)) {
        req->send(400, "application/json", "{\"error\":\"invalid JSON\"}");
        return;
    }
    String pasted = body["token"] | "";
    String token, region_str, email;
    bool   blob = false;
    if (BambuCloudAuth::unpackTokenBlob(pasted, token, region_str, email)) {
        // SPOOLHARD-TOKEN: blob from tools/bambu_login.py — token /
        // region / email all come from the blob and override anything
        // the user typed in the per-field UI inputs.
        blob = true;
    } else if (pasted.startsWith("SPOOLHARD-TOKEN:")) {
        // Has the prefix but failed to decode → user pasted a corrupted
        // blob. Don't fall through to "raw JWT" treatment, that would
        // hide the real failure.
        req->send(400, "application/json",
                  "{\"error\":\"corrupted SPOOLHARD-TOKEN blob — "
                  "re-run tools/bambu_login.py and copy the whole line\"}");
        return;
    } else {
        token      = pasted;
        region_str = body["region"] | "global";
        email      = body["email"]  | "";
    }
    if (token.isEmpty()) {
        req->send(400, "application/json", "{\"error\":\"token required\"}");
        return;
    }
    auto region = BambuCloudAuth::regionFromString(region_str);

    // Soft verify. The verify endpoint sits behind the same Cloudflare
    // wall that blocks the login endpoint, so a perfectly valid token
    // can come back as Unreachable from a CF-blocked WAN. Save anyway
    // in that case + tell the UI so it can warn the user that cloud
    // features won't work until network/fingerprint changes.
    auto vr = g_bambu_cloud.verifyToken(token, region);
    using V = BambuCloudAuth::VerifyResult;
    JsonDocument resp;
    if (vr == V::Rejected) {
        resp["status"]  = "invalid_credentials";
        resp["message"] = "token rejected by /v1/user-service/my/profile";
        String out; serializeJson(resp, out);
        req->send(401, "application/json", out);
        return;
    }
    g_bambu_cloud.saveToken(token, region, email);
    resp["status"]   = "ok";
    resp["verified"] = (vr == V::Verified);
    resp["blob"]     = blob;
    if (vr == V::Unreachable) {
        resp["message"] = "saved, but couldn't reach Bambu Cloud to verify "
                          "(api.bambulab.com unreachable from this device); "
                          "cloud-dependent features may not work";
    }
    String out; serializeJson(resp, out);
    req->send(200, "application/json", out);
}

void ConsoleWebServer::_handleBambuCloudVerify(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    if (!g_bambu_cloud.haveToken()) {
        req->send(404, "application/json", "{\"error\":\"no token stored\"}");
        return;
    }
    auto vr = g_bambu_cloud.verifyToken(g_bambu_cloud.token(), g_bambu_cloud.region());
    using V = BambuCloudAuth::VerifyResult;
    JsonDocument doc;
    doc["valid"] = (vr == V::Verified);
    if (vr == V::Unreachable) {
        doc["unreachable"] = true;
    }
    String out; serializeJson(doc, out);
    req->send(200, "application/json", out);
}

void ConsoleWebServer::_handleBambuCloudClear(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    g_bambu_cloud.clearToken();
    req->send(200, "application/json", "{\"ok\":true}");
}

// Same shape `/api/scale-link` returns. Factored so the HTTP handler
// and the WS push helper produce identical payloads.
static void serializeScaleLink(JsonObject doc, ScaleLink* sc) {
    if (!sc) {
        doc["connected"] = false;
        return;
    }
    doc["connected"] = sc->isConnected();
    doc["handshake"] = handshakeStr(sc->handshake());
    doc["ip"]        = sc->scaleIp();
    doc["name"]      = sc->scaleName();

    JsonObject ev = doc["last_event"].to<JsonObject>();
    if (sc->lastEventMs() > 0) {
        ev["kind"]       = sc->lastEventKind();
        ev["detail"]     = sc->lastEventDetail();
        ev["scale_name"] = sc->lastEventScale();
        ev["ago_ms"]     = (int)(millis() - sc->lastEventMs());
    } else {
        ev["kind"]       = "";
        ev["detail"]     = "";
        ev["scale_name"] = "";
        ev["ago_ms"]     = -1;
    }

    JsonObject w = doc["weight"].to<JsonObject>();
    w["precision"] = sc->scalePrecision();
    if (sc->lastWeightMs() > 0) {
        w["grams"]  = sc->lastWeightG();
        w["state"]  = sc->lastWeightState();
        w["ago_ms"] = (int)(millis() - sc->lastWeightMs());
    } else {
        w["grams"]  = 0;
        w["state"]  = "";
        w["ago_ms"] = -1;
    }

    // Scale-side telemetry from the periodic Heartbeat message. 0
    // values until the first heartbeat lands. heartbeat_ago_ms lets
    // the dashboard fade the panel if heartbeats stop arriving.
    JsonObject t = doc["telemetry"].to<JsonObject>();
    t["uptime_s"]      = sc->scaleUptimeS();
    t["free_heap"]     = sc->scaleFreeHeap();
    t["min_free_heap"] = sc->scaleMinFreeHeap();
    t["fw_version"]    = sc->scaleFirmwareVersion();
    if (sc->scaleHeartbeatRxMs() > 0) {
        t["heartbeat_ago_ms"] = (int)(millis() - sc->scaleHeartbeatRxMs());
    } else {
        t["heartbeat_ago_ms"] = -1;
    }
}

void ConsoleWebServer::_handleScaleLinkStatus(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    JsonDocument doc;
    serializeScaleLink(doc.to<JsonObject>(), _scale);
    String r; serializeJson(doc, r);
    req->send(200, "application/json", r);
}

// ── Core weights DB ────────────────────────────────────────────
// Auto-populated by the on-device wizard; editable from the web UI.

void ConsoleWebServer::_handleCoreWeightsGet(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    JsonDocument doc;
    JsonArray arr = doc.to<JsonArray>();
    for (const auto& e : CoreWeights::list()) {
        JsonObject o = arr.add<JsonObject>();
        o["brand"]      = e.brand;
        o["material"]   = e.material;
        o["advertised"] = e.advertised;
        o["grams"]      = e.grams;
        o["updated_ms"] = e.updated_ms;
    }
    String out; serializeJson(doc, out);
    req->send(200, "application/json", out);
}

void ConsoleWebServer::_handleCoreWeightsPut(AsyncWebServerRequest* req, uint8_t* data, size_t len) {
    JsonDocument doc;
    if (deserializeJson(doc, data, len)) {
        req->send(400, "application/json", "{\"error\":\"invalid JSON\"}");
        return;
    }
    String brand    = doc["brand"]    | "";
    String material = doc["material"] | "";
    int advertised  = doc["advertised"] | 0;
    int grams       = doc["grams"]      | -1;
    if (brand.isEmpty() || material.isEmpty() || advertised <= 0 || grams < 0) {
        req->send(400, "application/json",
            "{\"error\":\"brand, material, advertised (>0) and grams (>=0) required\"}");
        return;
    }
    // Push fires automatically via CoreWeights::onChange — see main.cpp
    // setup. Same for the DELETE path below and the wizard / capture
    // sites that mutate via CoreWeights::set.
    CoreWeights::set(brand, material, advertised, grams);
    req->send(200, "application/json", "{\"ok\":true}");
}

void ConsoleWebServer::_handleCoreWeightsDelete(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    if (!req->hasParam("key")) {
        req->send(400, "application/json", "{\"error\":\"key query param required\"}");
        return;
    }
    String key = req->getParam("key")->value();
    bool ok = CoreWeights::removeKey(key);
    req->send(ok ? 200 : 404, "application/json",
              ok ? "{\"ok\":true}" : "{\"error\":\"not found\"}");
}

// ── Quick-weights ──────────────────────────────────────────────

void ConsoleWebServer::_handleQuickWeightsGet(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    JsonDocument doc;
    JsonArray arr = doc["grams"].to<JsonArray>();
    for (int g : QuickWeights::get()) arr.add(g);
    String out; serializeJson(doc, out);
    req->send(200, "application/json", out);
}

void ConsoleWebServer::_handleCalibrationPresetsGet(AsyncWebServerRequest* req) {
    if (!_requireAuth(req)) return;
    JsonDocument doc;
    JsonArray arr = doc["presets"].to<JsonArray>();
    for (int g : CalibrationPresets::list()) arr.add(g);
    String out; serializeJson(doc, out);
    req->send(200, "application/json", out);
}

void ConsoleWebServer::_handleCalibrationPresetsPut(AsyncWebServerRequest* req, uint8_t* data, size_t len) {
    JsonDocument doc;
    if (deserializeJson(doc, data, len)) {
        req->send(400, "application/json", "{\"error\":\"invalid JSON\"}");
        return;
    }
    if (!doc["presets"].is<JsonArrayConst>()) {
        req->send(400, "application/json", "{\"error\":\"presets (array) required\"}");
        return;
    }
    std::vector<int> v;
    for (JsonVariantConst x : doc["presets"].as<JsonArrayConst>()) {
        int g = x | 0;
        if (g > 0) v.push_back(g);
    }
    CalibrationPresets::set(v);   // dedupes, sorts, persists
    // Echo the canonical (post-normalisation) list so the UI can
    // refresh its state without a follow-up GET.
    JsonDocument out_doc;
    JsonArray arr = out_doc["presets"].to<JsonArray>();
    for (int g : CalibrationPresets::list()) arr.add(g);
    String out; serializeJson(out_doc, out);
    req->send(200, "application/json", out);
}

void ConsoleWebServer::_handleQuickWeightsPost(AsyncWebServerRequest* req, uint8_t* data, size_t len) {
    JsonDocument doc;
    if (deserializeJson(doc, data, len)) {
        req->send(400, "application/json", "{\"error\":\"invalid JSON\"}");
        return;
    }
    if (!doc["grams"].is<JsonArrayConst>()) {
        req->send(400, "application/json", "{\"error\":\"grams (array) required\"}");
        return;
    }
    std::vector<int> v;
    for (JsonVariantConst x : doc["grams"].as<JsonArrayConst>()) {
        int g = x | 0;
        if (g > 0) v.push_back(g);
    }
    QuickWeights::set(v);
    req->send(200, "application/json", "{\"ok\":true}");
}
