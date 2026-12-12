#include <utility>
#include "bambu_printer.h"
#include "bambu_report_filter.h"
#include "user_filaments_store.h"
#include "store.h"
#include "printer_ftp.h"
#include "zip_reader.h"
#include "gcode_analyzer.h"
#include "scale_link.h"
#include "pending_ams.h"
#include "ams_slot.h"
#include "printer_config.h"
#include "web_server.h"
#include "ui/ui.h"
#include "spoolhard/ring_log.h"
#include "spoolhard/psram_json_alloc.h"
#include "spoolhard/psram_task.h"   // SPOOLHARD_PSRAM_STACKS_ENABLED
#include "bambu_signer.h"
#include "job_history.h"
#include "locale_config.h"
#include <WiFiClientSecure.h>
// Raw-deflate inflater bundled in ROM. Bambu's slicer started shipping
// some 3MFs with the gcode entry deflate-compressed (method=8) instead
// of stored, so analyseRemote needs to inflate on the fly. We use the
// low-level tinfl_decompress call (rather than tinfl_decompress_mem_to_
// callback, which requires the entire compressed input to be in memory)
// so we can pipe the FTP retrieveRange callback's chunks straight into
// the inflater and keep peak memory bounded by the 32 KiB sliding dict.
#include <miniz.h>   // esp_rom/include on IDF 5 (was rom/miniz.h on IDF 4.4)
#include <PubSubClient.h>
#include <IPAddress.h>
#include <esp_heap_caps.h>   // PSRAM-capable allocator for the analyzer
#include <new>               // placement new
#include <esp_timer.h>
#include <lvgl.h>   // LV_SYMBOL_* — used for the LCD ams-status label

extern ScaleLink g_scale;   // defined in main.cpp

extern SpoolStore g_store;   // defined in main.cpp
// g_printers_cfg is already declared in printer_config.h.

// Bambu publishes 4-byte tag UIDs over MQTT as 16 hex chars padded with
// the constant suffix `00000100` (bytes 00 00 01 00). The console's
// PN532 scans the raw 4-byte UID and stores it as 8 hex chars, so the
// padded form never matches SpoolStore::findByTagId and AMS-slot
// weights silently render as "—". Strip the suffix on ingest so the
// match works end-to-end. 7-byte UIDs (NTAG2xx) are emitted as 14 hex
// chars by both sides and pass through unchanged. True 8-byte UIDs
// (rare) that happen to share the suffix would be misread as 4-byte,
// but we haven't seen any in the wild and the alternative — fuzzy
// prefix lookup in the store — makes the store's contract worse.
static String _normalizeBambuTagUid(const String& raw) {
    if (raw.length() != 16) return raw;
    String tail = raw.substring(8);
    tail.toUpperCase();
    if (tail == "00000100") return raw.substring(0, 8);
    return raw;
}

// Static hook invoked once per successful PendingAms claim.
BambuPrinter::SpoolAssignedCb BambuPrinter::s_onSpoolAssigned;

// ── PSRAM-backed task spawning ──────────────────────────────────────
//
// The analyse + FTP-debug tasks each want a 16 KiB FreeRTOS stack from
// internal DRAM. Mid-print the contiguous-internal-DRAM budget gets
// tight (Bambu pushall payloads, mbedtls handshake contexts for MQTT
// / FTPS, LVGL frames…) and `xTaskCreatePinnedToCore` returns
// errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY. The kicker: the analyse-task
// itself is mostly TLS + I/O wait, so it doesn't need the speed of
// internal RAM — putting its stack in PSRAM is fine. PSRAM has ~1.9 MB
// free, vs ~40 KiB internal DRAM mid-print.
//
// Strategy: try internal first (fast path; preserves PSRAM for big
// allocs that actually need it), fall back to a static-PSRAM stack on
// failure. One static TCB+stack pair PER task type; concurrency
// inside a type is already gated (analyse: _analysisInProgress;
// ftp-debug: _ftpDebugBusy) so reuse is safe.
//
// For the static-task path, we lazy-allocate the PSRAM stack on first
// fallback and keep it allocated for the lifetime of the firmware —
// next spawn reuses the same buffer. xTaskCreateStatic doesn't auto-
// free memory; reusing the buffer avoids a leak.
namespace {

// Bumped 16K -> 24K once the serial-mirror landed: the FTPS analyzer's
// mbedtls_ssl_handshake already eats ~10 KB on its own, and any
// Serial.printf inside that call chain now adds Print::printf's local
// 64-byte buffer + the wrapper's call frame + RingLog::push String
// alloc. Stack overflow in arduino-esp32 takes the whole chip down
// (panic abort), which was the bootloop trigger after the serial-
// mirror OTA. PSRAM-fallback stack picks this size up too, so the
// slow-path task slot gets the same headroom.
constexpr size_t TASK_STACK_BYTES = 24576;
constexpr size_t TASK_STACK_WORDS = TASK_STACK_BYTES / sizeof(StackType_t);

// Three reusable PSRAM stacks — one each for the analyse, FTP-debug,
// and MQTT-connect task slots. They're orthogonal (each can run
// concurrently with the others). The `busy` flag prevents reuse mid-
// task (e.g. two BambuPrinter instances both falling back to PSRAM
// for connect at the same time): the second caller gets a refusal
// from spawnPSRAMFallbackTask and the standard 5 s retry covers it.
struct PSRAMStackSlot {
    StaticTask_t  tcb;
    StackType_t*  buf = nullptr;
    volatile bool busy = false;   // true while a task owns the buffer
};
PSRAMStackSlot s_analyseSlot;
PSRAMStackSlot s_ftpDebugSlot;
PSRAMStackSlot s_connectSlot;

// Spawn a one-shot task with internal-stack-then-PSRAM-stack fallback.
// Caller's `fn` is responsible for vTaskDelete(NULL) at the end (same
// contract as our existing trampolines) AND, if it ran on the PSRAM
// slot, must clear `slot.busy = false` before vTaskDelete so the
// buffer can be reused. Returns true on success.
bool spawnPSRAMFallbackTask(TaskFunction_t fn, void* arg, const char* name,
                            BaseType_t core_id, UBaseType_t priority,
                            PSRAMStackSlot& slot) {
    // Try internal heap first — fast path, keeps PSRAM free for big
    // analysis allocs (gcode-analyzer's mmAtPct table, etc).
    BaseType_t rc = xTaskCreatePinnedToCore(fn, name, TASK_STACK_BYTES,
                                            arg, priority, nullptr, core_id);
    if (rc == pdPASS) return true;
#if !SPOOLHARD_PSRAM_STACKS_ENABLED
    // PSRAM task stacks are off (opt-in, see spoolhard/psram_task.h);
    // on arduino-esp32 2.x they were outright unsupported:
    // xTaskCreateStatic's portVALID_STACK_MEM assert panics on an
    // external-RAM stack buffer. This fallback was a latent panic that
    // had simply never been exercised (see spoolhard/psram_task.h).
    Serial.printf("[Task %s] internal-heap stack alloc failed (PSRAM "
                  "stacks unsupported by sdkconfig)\n", name);
    return false;
#else
    Serial.printf("[Task %s] internal-heap stack alloc failed; trying PSRAM\n", name);
    if (slot.busy) {
        Serial.printf("[Task %s] PSRAM slot already in use — caller will retry\n", name);
        return false;
    }
    if (!slot.buf) {
        slot.buf = (StackType_t*)heap_caps_malloc(
            TASK_STACK_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!slot.buf) {
        Serial.printf("[Task %s] PSRAM stack alloc also failed\n", name);
        return false;
    }
    slot.busy = true;
    TaskHandle_t h = xTaskCreateStaticPinnedToCore(
        fn, name, TASK_STACK_WORDS, arg, priority,
        slot.buf, &slot.tcb, core_id);
    if (!h) {
        slot.busy = false;
        Serial.printf("[Task %s] xTaskCreateStaticPinnedToCore returned null\n", name);
        return false;
    }
    Serial.printf("[Task %s] running on PSRAM stack\n", name);
    return true;
#endif
}

}  // namespace
// PsramJsonAllocator moved to psram_json_alloc.{h,cpp} so the WS
// broadcast path on the web_server side can share the same instance.

void GcodeAnalysis::reset() {
    valid          = false;
    started_ms     = 0;
    finished_ms    = 0;
    path           = String();
    error          = String();
    total_grams    = 0.f;
    total_mm       = 0.f;
    tool_count     = 0;
    for (auto& t : tools) {
        t.tool_idx = -1;
        t.grams    = 0.f;
        t.mm       = 0.f;
        t.ams_unit = -1;
        t.slot_id  = -1;
        t.spool_id = String();
        t.material = String();
        t.color    = String();
    }
    for (auto& t : tools) t.slicer_g = -1.f;
    plate          = -1;
    est_s          = -1;
    est_g          = -1.f;
    has_pct_table  = false;
    memset(grams_at_pct, 0, sizeof(grams_at_pct));
    progress_bytes       = 0;
    progress_total_bytes = 0;
    running_grams        = 0.f;
    running_mm           = 0.f;
}

namespace {
// Fallback nozzle temps per material. Used when a SpoolRecord has no
// user-entered nozzle_temp_min/max — the printer needs non-zero values or it
// just rejects the ams_filament_setting command. Values are the conservative
// defaults Bambu Studio ships for each filament category.
struct TempDefault { const char* material; uint16_t tmin; uint16_t tmax; };
constexpr TempDefault kTempDefaults[] = {
    {"PLA",     190, 230},
    {"PETG",    220, 260},
    {"ABS",     240, 270},
    {"ASA",     240, 270},
    {"TPU",     210, 240},
    {"PA",      260, 300},
    {"PA-CF",   270, 300},
    {"PC",      250, 280},
    {"PET-CF",  260, 290},
};
void resolveTemps(const String& material, int32_t user_min, int32_t user_max,
                  uint32_t& tmin, uint32_t& tmax) {
    // User-entered temps win.
    uint16_t d_min = 190, d_max = 230;  // PLA fallback
    for (const auto& td : kTempDefaults) {
        if (material.equalsIgnoreCase(td.material)) {
            d_min = td.tmin; d_max = td.tmax; break;
        }
    }
    tmin = (user_min > 0) ? (uint32_t)user_min : d_min;
    tmax = (user_max > 0) ? (uint32_t)user_max : d_max;
    // Never hand the AMS an inverted range (older stock presets carried
    // 250/245 from the print / initial-layer fallback).
    if (tmin > tmax) std::swap(tmin, tmax);
}

// Bambu serial → canonical short model code. The serial's first three
// characters identify the model. Drawn from publicly observed prefixes
// across LAN-mode pushall reports; falls back to "" when unknown so
// variant resolution treats the printer as a wildcard.
String modelFromSerial(const String& serial) {
    if (serial.length() < 3) return "";
    String p = serial.substring(0, 3);
    if (p == "00W") return "X1";
    if (p == "00M") return "X1C";
    if (p == "01S") return "P1S";
    if (p == "01P") return "P1P";
    if (p == "030") return "A1mini";
    if (p == "039") return "A1";
    if (p == "094") return "H2D";
    if (p == "093") return "H2S";   // seen on a real H2S (SSDP model "O1S")
    if (p == "09C") return "H2S";
    return "";
}
}  // namespace

BambuPrinter::BambuPrinter(const PrinterConfig& cfg) : _cfg(cfg) {
    _state.model_code = modelFromSerial(cfg.serial);
    _state.dev_mode   = cfg.dev_mode;
    _wifi = new WiFiClientSecure();
    _wifi->setInsecure();   // Bambu printers use self-signed certs in LAN mode.
    _mqtt = new PubSubClient(*_wifi);
    _mqtt->setBufferSize(MQTT_MAX_PACKET_SIZE);
    _mqtt->setSocketTimeout(5);
    _mqtt->setCallback([this](char* t, uint8_t* p, unsigned int l) {
        _onMessage(t, p, l);
    });
}

BambuPrinter::~BambuPrinter() {
    // Wait out any in-flight connect task before tearing _mqtt/_wifi down —
    // the task is still using them. Worst-case wait is the WiFiClientSecure
    // connect timeout (~30 s); destructors only run on config change so this
    // is rare and not in a hot path.
    while (_connectTaskState == ConnectTaskState::Pending) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (_mqtt) { _mqtt->disconnect(); delete _mqtt; }
    if (_wifi) { delete _wifi; }
}

void BambuPrinter::updateConfig(const PrinterConfig& cfg) {
    bool reconnect = (cfg.ip != _cfg.ip) || (cfg.access_code != _cfg.access_code)
                   || (cfg.serial != _cfg.serial);
    _cfg = cfg;
    // Skip the synchronous disconnect while a background connect task owns
    // _mqtt — the next _ensureConnected() tick after the task drains will
    // see _mqtt->connected() against the new config and reconnect cleanly.
    if (reconnect && _connectTaskState != ConnectTaskState::Pending &&
        _mqtt && _mqtt->connected()) {
        _mqtt->disconnect();
    }
    if (reconnect) {
        _lastConnectAttemptMs = 0;   // bypass the 5 s gate on next loop()
    }
}

void BambuPrinter::forceReconnect() {
    // Don't fight a pending background connect — it owns _mqtt. Just reset
    // the gate so the next harvest tick promptly retries on failure.
    // Clearing the failure counter alongside the gate ensures the
    // user-driven "Reconnect" tap (or an SSDP rediscovery from
    // BambuManager::onAnnounce) cuts through any in-flight backoff —
    // the user just told us the printer's reachable, don't wait 5 min.
    _lastConnectAttemptMs = 0;
    _connectFailureCount  = 0;
    if (_connectTaskState == ConnectTaskState::Pending) return;
    if (_mqtt && _mqtt->connected()) {
        _mqtt->disconnect();
        _state.link = BambuLinkState::Disconnected;
    }
    Serial.printf("[Bambu %s] forceReconnect requested\n", _cfg.serial.c_str());
}

// Runs on its own pinned-to-core-0 task; nobody else touches _mqtt/_wifi
// until _connectTaskState flips to Done. mbedtls' TLS handshake needs both
// significant heap (~30 KB) AND stack (~10 KB) — task stack sized to suit.
void BambuPrinter::_connectTrampoline(void* arg) {
    auto* self = static_cast<BambuPrinter*>(arg);
    String clientId = "SpoolHard-" + self->_cfg.serial;
    bool ok = self->_mqtt->connect(clientId.c_str(), "bblp",
                                   self->_cfg.access_code.c_str());
    self->_connectTaskResult = ok;
    self->_connectTaskState  = ConnectTaskState::Done;
    self->_connectTask       = nullptr;
    // Release the PSRAM stack slot if we ran from there. Safe to do
    // unconditionally — clearing a flag that's already false is a no-
    // op, and we don't track which task path ran (internal-stack
    // tasks just leave the flag false the whole time).
    s_connectSlot.busy = false;
    vTaskDelete(NULL);
}

void BambuPrinter::_ensureConnected() {
    // Harvest a completed background connect — runs in the main loop, so
    // it's safe to do post-connect setup (subscribe, publish) here.
    if (_connectTaskState == ConnectTaskState::Done) {
        _connectTaskState = ConnectTaskState::Idle;
        if (_connectTaskResult && _mqtt->connected()) {
            dlog("Bambu", "%s connected (heap=%u)",
                 _cfg.serial.c_str(), (unsigned)ESP.getFreeHeap());
            _state.link = BambuLinkState::Connected;
            _state.error_message = "";
            _connectFailureCount = 0;   // success → reset backoff
            String topic = "device/" + _cfg.serial + "/report";
            _mqtt->subscribe(topic.c_str());
            requestFullStatus();
            // The probe is an UNSIGNED print command; with Developer Mode
            // off the printer rejects it (84033543) and Bambu Studio shows
            // that as a badly signed command on every console restart.
            // With signing on our commands work either way, so skip it.
            // Every command is then signed and says nothing about Developer
            // Mode, so the mode is unknown: drop any value persisted from
            // before signing (it showed a stale "Developer Mode" banner).
            if (!BambuSigner::enabled()) _sendDevModeProbe();
            else _setDevMode(0, "commands are signed; mode not observable");
            _certStart("connected");
        } else {
            _state.link = BambuLinkState::Failed;
            char err[32];
            snprintf(err, sizeof(err), "mqtt rc=%d", _mqtt->state());
            _state.error_message = err;
            if (_connectFailureCount < 0xFFFF) ++_connectFailureCount;
            dlog("Bambu", "%s connect failed: %s heap=%u (fail=%u)",
                 _cfg.serial.c_str(), err, (unsigned)ESP.getFreeHeap(),
                 (unsigned)_connectFailureCount);
        }
        return;
    }
    if (_connectTaskState == ConnectTaskState::Pending) return;
    if (_mqtt->connected()) return;

    // Surface unexpected MQTT drops (we WERE Connected, link is now down).
    // Includes the PubSubClient internal state code so a -2 / -3 / -4 in the
    // log feed lets us tell heap exhaustion / TLS reset / keepalive timeout
    // apart after the fact.
    if (_state.link == BambuLinkState::Connected) {
        dlog("Bambu", "%s link dropped: rc=%d heap=%u",
             _cfg.serial.c_str(), _mqtt->state(),
             (unsigned)ESP.getFreeHeap());
    }

    // Exponential backoff so a long-offline printer doesn't churn
    // lwIP / mbedtls heap on a tight 5 s cycle. Schedule:
    //   fail #0 → 5 s     (first retry, normal pace)
    //   fail #1 → 10 s
    //   fail #2 → 20 s
    //   fail #3 → 40 s
    //   fail #4 → 80 s
    //   fail #5 → 160 s
    //   fail #6+ → 300 s  (capped at 5 min)
    // Reset on success (in the harvest path above) OR on SSDP
    // rediscovery (`onAnnounce` zeroes _lastConnectAttemptMs +
    // _connectFailureCount), so a printer that just came back online
    // gets a prompt reconnect rather than waiting out the backoff.
    uint32_t now = millis();
    uint32_t backoff = 5000UL;
    if (_connectFailureCount > 0) {
        uint8_t shift = _connectFailureCount;
        if (shift > 6) shift = 6;
        backoff <<= shift;   // 5 s × 2^shift
        if (backoff > 300000UL) backoff = 300000UL;
    }
    if (now - _lastConnectAttemptMs < backoff) return;
    _lastConnectAttemptMs = now;

    if (_cfg.ip.isEmpty() || _cfg.serial.isEmpty() || _cfg.access_code.isEmpty()) {
        _state.link = BambuLinkState::Failed;
        _state.error_message = "missing ip/serial/access_code";
        return;
    }

    _state.link = BambuLinkState::Connecting;
    _mqtt->setServer(_cfg.ip.c_str(), BAMBU_MQTT_PORT);

    // Hand the blocking PubSubClient::connect() to a one-shot task.
    // Pinned to core 0 with low priority so it can't preempt the main
    // loop on core 1; main loop polls _connectTaskState each tick to
    // harvest. spawnPSRAMFallbackTask tries internal heap first
    // (faster, keeps PSRAM free for big allocs) and falls back to
    // a static PSRAM stack when internal DRAM is fragmented — typical
    // mid-print, when a Reconnect tap from the LCD would otherwise
    // silently fail to spawn the connect task and look broken.
    _connectTaskResult = false;
    _connectTaskState  = ConnectTaskState::Pending;
    if (!spawnPSRAMFallbackTask(_connectTrampoline, this, "bambu_conn",
                                /*core*/0, /*priority*/1, s_connectSlot)) {
        // Couldn't spawn even with PSRAM fallback (PSRAM exhausted or
        // slot already in use by another printer's connect attempt).
        // Drop back to Idle so the next 5 s retry tries again.
        _connectTaskState = ConnectTaskState::Idle;
        _state.link       = BambuLinkState::Failed;
        _state.error_message = "task spawn failed";
        Serial.printf("[Bambu %s] connect task spawn failed (internal+PSRAM)\n",
                      _cfg.serial.c_str());
    }
}

void BambuPrinter::requestFullStatus() {
    if (!_mqtt || !_mqtt->connected()) return;
    String topic = "device/" + _cfg.serial + "/request";
    char payload[112];
    snprintf(payload, sizeof(payload),
        "{\"pushing\":{\"sequence_id\":\"%s\",\"command\":\"pushall\",\"version\":1,\"push_target\":1}}",
        _nextSeq().c_str());
    _mqtt->publish(topic.c_str(), payload);
}

void BambuPrinter::loop() {
    _ensureConnected();
    if (_resyncReq.exchange(false)) {
        for (auto& row : _lastSyncedSpoolId) for (auto& s : row) s = "";
        _lastSyncedSpoolIdVt = "";
        Serial.printf("[Bambu %s] resync requested -- next report re-pushes spool settings\n",
                      _cfg.serial.c_str());
    }
    // Explicit "assign scanned spool" request from the web (claim-pending).
    {
        int req = _claimReq.exchange(-1);
        if (req >= 0) {
            bool ok = _maybeAssignPendingSpool(req >> 8, req & 0xFF);
            Serial.printf("[Bambu %s] explicit claim-pending AMS %d slot %d -> %s\n",
                          _cfg.serial.c_str(), req >> 8, req & 0xFF,
                          ok ? "assigned" : "nothing pending");
        }
    }
    _certLoop();
    if (_signTestReq.exchange(false)) _runSignTest();
    if (_signTestAwaitTrust && _state.cert_trust != 1 && _state.cert_trust != 2) {
        _signTestAwaitTrust = false;
        if (_state.cert_trust == 3) _sendSignTest();
        else {
            String why = "certificate registration failed: " +
                         (_state.cert_detail.length() ? _state.cert_detail : String("unknown"));
            _setSignTest(SignTestState::Failed, why.c_str());
        }
    }
    // An ack that never comes (the printer drops what it cannot verify on
    // some firmware) ends the test after 10 s.
    if (_signTestSeq.length() && millis() - _signTestStartMs > 10000) {
        _signTestSeq = "";
        _setSignTest(SignTestState::Timeout, "no reply from the printer within 10 s");
        dlog("Bambu", "%s sign test: no ack (timeout)", _cfg.serial.c_str());
    }
    // Skip _mqtt->loop() while the connect task owns _mqtt; PubSubClient
    // and WiFiClientSecure are not safe to read from the main loop while
    // mbedtls is in the middle of a handshake on the task.
    if (_mqtt && _connectTaskState != ConnectTaskState::Pending) _mqtt->loop();

    // Periodic pushall in case the printer only broadcasts deltas we missed.
    if (_state.link == BambuLinkState::Connected && millis() - _lastPollMs > 30000) {
        _lastPollMs = millis();
        requestFullStatus();
    }

    // Retry a previously-failed analyseRemote when the backoff elapses —
    // body lives near the task trampoline further down in this file so
    // it can reach the static types.
    _maybeRetryAnalysis();

    // Drive the in-progress analysis push from the main loop instead of
    // from inside the FTPS chunk callbacks. The analyzer task on core 0
    // gets pegged by TLS + inflate + gcode parsing, and queueing WS
    // frames from there showed up as visibly stale dashboards. Here the
    // 250 ms gate inside broadcastState pins the actual send rate to
    // 4 Hz; the analyzer task keeps freshening _lastAnalysis fields,
    // and we just read the latest snapshot. Final completion still
    // forces an unconditional push (pushPrinterAnalysisForce in
    // analyseRemote).
    // Push printer_analysis whenever there's something live to show:
    //   * in-flight FTPS fetch — running_grams + running_mm tick up per
    //     chunk, frontend draws the indeterminate progress.
    //   * completed analysis on a still-running print — progress_pct
    //     keeps climbing, and grams_consumed in serializeAnalysis() is
    //     recomputed against the M73 percent table on every read, so
    //     the per-tool consumption tiles need to refresh too.
    // 250 ms rate gate inside broadcastState dedupes either way.
    //
    // Crucially gated on the print actually being active. _lastAnalysis
    // .valid is sticky once the analyzer succeeds and stays true for the
    // life of the firmware — without the gcode_state check below, this
    // call would fire at 4 Hz forever after the first print completes,
    // burning the JsonDocument + String alloc/free cycle in
    // broadcastState() on into idle. Manifested as a visibly creeping
    // free_heap because each cycle fragments the internal DRAM allocator.
    // Active print = RUNNING or PAUSE — same predicate as
    // _isActiveGcodeState() further down. Inlined here because that
    // helper is defined below this method.
    bool print_active = (_state.gcode_state == "RUNNING" ||
                         _state.gcode_state == "PAUSE");
    if (_analysisInProgress || (_lastAnalysis.valid && print_active)) {
        g_web.pushPrinterAnalysis(*this);
    }
}

void BambuPrinter::_onMessage(const char* /*topic*/, uint8_t* payload, unsigned int length) {
    // PSRAM-backed JsonDocument so a 17 KB H2S pushall doesn't fight
    // the FTPS analyzer for internal DRAM during a print analysis.
    JsonDocument doc(&g_psramJsonAlloc);
    // Filtered: only the keys _parseReport & co. read are materialised
    // (bambu_report_filter.h) -- cuts the node tree ~5x on an H2S report.
    DeserializationError err = deserializeJson(
        doc, payload, length,
        DeserializationOption::Filter(bambuReportFilter(&g_psramJsonAlloc)));
    if (err) {
        Serial.printf("[Bambu %s] parse error: %s (len=%u)\n",
                      _cfg.serial.c_str(), err.c_str(), length);
        return;
    }
    _parseReport(doc);
    _state.last_report_ms = millis();
    // Push the freshly-updated printers list to all WS clients. Rate-
    // gated to ≤ 2 Hz inside broadcastState so a fast-pushing H2S can't
    // flood the queue. Whole-list push is simpler than per-printer
    // diff and matches the React Query cache key the dashboard reads.
    g_web.pushPrintersList();
}

void BambuPrinter::_setDevMode(uint8_t v, const char* why) {
    if (_state.dev_mode == v) return;
    _state.dev_mode = v;
    dlog("Bambu", "%s developer_mode -> %s (%s)", _cfg.serial.c_str(),
         v == 2 ? "on" : v == 1 ? "off" : "unknown", why);
    const PrinterConfig* cfg_ro = g_printers_cfg.find(_cfg.serial);
    if (cfg_ro && cfg_ro->dev_mode != v) {
        PrinterConfig cfg_copy = *cfg_ro;
        cfg_copy.dev_mode = v;
        g_printers_cfg.upsert(cfg_copy);
        g_printers_cfg.save();
        _cfg = cfg_copy;
    }
}

// PASSIVE HOOK -- DISABLED. Developer Mode is probably one bit of the hex
// string print.fun (observed "35FF1AFFF9CB3" with Dev Mode OFF). The exact
// bit is NOT known yet; do not guess. Set to the bit index (0 = LSB) once
// confirmed by comparing fun with Dev Mode on vs off, and the code in
// _parseReport will derive developer_mode on every report.
static constexpr int kFunBitDevMode = -1;   // -1 = unset (hook disabled)

void BambuPrinter::_recordCommandAck(JsonObjectConst print) {
    String cmd    = print["command"].as<String>();
    String result = print["result"].as<String>();
    String reason = print["reason"] | "";
    int32_t err   = print["err_code"].as<long>();
    if (_devProbeSeq.length() && _devProbeSeq == (print["sequence_id"] | "")) {
        _devProbeSeq = "";
        if (err == 84033543)                   _setDevMode(1, "probe: printer requires signed commands");
        else if (result.equalsIgnoreCase("success")) _setDevMode(2, "probe: unsigned command accepted");
        dlog("Bambu", "%s dev-mode probe -> %s err=%ld", _cfg.serial.c_str(), result.c_str(), (long)err);
        return;
    }
    // A signed command refused because the cert is not registered (the
    // printer power-cycled since we installed it): register again.
    if (err == 84033545 && _state.last_cmd_signed) {
        _resyncAfterTrust = true;
        _certStart("printer no longer trusts the certificate");
    }
    // Only control commands we issue matter; ignore other result-bearing acks.
    if (cmd != "ams_filament_setting" && cmd != "extrusion_cali_set" &&
        cmd != "extrusion_cali_sel" && cmd != "pushall") return;
    _state.last_cmd        = cmd;
    _state.last_cmd_result = result;
    _state.last_cmd_reason = reason;
    _state.last_cmd_err    = err;
    _state.last_cmd_ms     = millis() ? millis() : 1;
    bool ok = result.equalsIgnoreCase("success");
    // 0x05024007 (84033543) = no signature envelope, 0x05024009 (84033545)
    // = envelope present but refused/malformed.
    bool auth = !ok && (err == 84033543 || err == 84033545 ||
                        reason.indexOf("verify failed") >= 0);
    if (auth) _state.commands_rejected_auth = true;
    else if (ok && cmd != "pushall") _state.commands_rejected_auth = false;
    // Ack-based Developer Mode detection (control commands only, never
    // pushall). A signed command says nothing about Developer Mode: it is
    // accepted with the mode off, and a refusal means the cert was rejected.
    if (cmd != "pushall" && !_state.last_cmd_signed) {
        if (auth)    _setDevMode(1, "control command rejected (verify failed)");
        else if (ok) _setDevMode(2, "control command accepted");
    }
    // Ack for the sign test: same seq, or a seq-less ack of the same command.
    if (_signTestSeq.length() && cmd == "ams_filament_setting") {
        const char* aseq = print["sequence_id"] | "";
        if (!*aseq || _signTestSeq == aseq) {
            _signTestSeq = "";
            _setSignTest(ok ? SignTestState::Accepted : SignTestState::Refused,
                         reason.length() ? reason.c_str() : result.c_str(), err);
        }
    }
    dlog("Bambu", "%s ack %s -> %s reason='%s' err=%ld seq=%s",
         _cfg.serial.c_str(), cmd.c_str(), result.c_str(), reason.c_str(),
         (long)err, print["sequence_id"] | "?");
}

void BambuPrinter::_parseReport(const JsonDocument& doc) {
    JsonObjectConst sec = doc["security"];
    if (sec) _onSecurityReport(sec);
    // Bambu publishes {"print": {...}} or {"info": {...}}; we only care about print.
    JsonObjectConst print = doc["print"];
    if (!print) return;
    if (kFunBitDevMode >= 0 && kFunBitDevMode < 64 && print["fun"].is<const char*>()) {
        unsigned long long fun = strtoull(print["fun"].as<const char*>(), nullptr, 16);
        _setDevMode(((fun >> kFunBitDevMode) & 1ULL) ? 2 : 1, "print.fun bit");
    }
    // Command acks carry print.command + print.result; telemetry doesn't.
    if (print["result"].is<const char*>() && print["command"].is<const char*>()) {
        _recordCommandAck(print);
    }

    String prevGcode = _state.gcode_state;
    if (print["gcode_state"].is<const char*>())  _state.gcode_state  = print["gcode_state"].as<String>();
    if (print["subtask_name"].is<const char*>()) _state.subtask_name = print["subtask_name"].as<String>();
    if (print["gcode_file"].is<const char*>())   _state.gcode_file   = print["gcode_file"].as<String>();
    // task_id is the per-printer monotonic counter we use as a stable
    // job key. Bambu serialises it as a string ("1948") on H2S/H2D and
    // as an int on some older firmwares — accept both shapes.
    if (print["task_id"].is<const char*>())      _state.task_id      = print["task_id"].as<String>();
    else if (print["task_id"].is<int>())         _state.task_id      = String(print["task_id"].as<int>());
    if (_state.gcode_state != prevGcode) {
        _handleGcodeStateTransition(prevGcode, _state.gcode_state);
    }
    if (print["mc_percent"].is<int>()) {
        _state.progress_pct = print["mc_percent"];
        // Live-commit incremental consumption as the printer progresses. A
        // no-op unless we're in an active gcode_state with a valid 3mf
        // analysis and progress has crossed a new 5% boundary.
        _commitIncrementalConsumption();
    }
    if (print["mc_remaining_time"].is<int>())    _state.remaining_min = print["mc_remaining_time"];
    if (print["layer_num"].is<int>())            _state.layer_num    = print["layer_num"];
    if (print["total_layer_num"].is<int>())      _state.total_layers = print["total_layer_num"];
    if (print["bed_temper"].is<float>())         _state.bed_temp     = print["bed_temper"];
    if (print["nozzle_temper"].is<float>())      _state.nozzle_temp  = print["nozzle_temper"];
    if (print["bed_target_temper"].is<float>())  _state.bed_target    = print["bed_target_temper"];
    if (print["nozzle_target_temper"].is<float>()) _state.nozzle_target = print["nozzle_target_temper"];
    if (print["chamber_temper"].is<float>())     _state.chamber_temp  = print["chamber_temper"];
    if (print["spd_lvl"].is<int>())              _state.speed_level   = print["spd_lvl"];
    // Legacy fan levels arrive as "0".."15" strings. H2 airduct (below)
    // overrides them with real percents when present.
    auto fanPct = [](JsonVariantConst v, int& out) {
        if (!v.is<const char*>()) return;
        int lv = atoi(v.as<const char*>());
        if (lv < 0) lv = 0;
        if (lv > 15) lv = 15;
        out = (lv * 100 + 7) / 15;
    };
    fanPct(print["cooling_fan_speed"], _state.fan_part);
    fanPct(print["big_fan1_speed"],    _state.fan_aux);
    fanPct(print["big_fan2_speed"],    _state.fan_chamber);

    // Nozzle inventory (X1/P1 typically one, H2D two). Needed to key K-value
    // storage correctly since Bambu's pressure-advance is per-nozzle-diameter.
    JsonObjectConst device = print["device"];
    if (device) {
        // H2-series chamber: device.ctc.info.temp. Plain degrees on the H2S;
        // keep only the low 16 bits in case a firmware packs target << 16
        // like device.bed / extruder do.
        JsonVariantConst ctc = device["ctc"]["info"]["temp"];
        if (ctc.is<int>()) _state.chamber_temp = (float)(ctc.as<int>() & 0xFFFF);

        for (JsonVariantConst part : device["airduct"]["parts"].as<JsonArrayConst>()) {
            if (!part["func"].is<int>() || !part["state"].is<int>()) continue;
            int v = part["state"].as<int>();
            if (v < 0) v = 0;
            if (v > 100) v = 100;
            switch (part["func"].as<int>()) {
                case 0: _state.fan_part    = v; break;
                case 1: _state.fan_aux     = v; break;
                case 2: _state.fan_chamber = v; break;
                default: break;
            }
        }

        JsonObjectConst nozzleInfo = device["nozzle"];
        if (nozzleInfo) {
            JsonArrayConst info = nozzleInfo["info"];
            _state.nozzle_count = 0;
            for (JsonVariantConst n : info) {
                if (_state.nozzle_count >= 2) break;
                _state.nozzle_diameters[_state.nozzle_count] = n["diameter"] | 0.f;
                ++_state.nozzle_count;
            }
        }

        // H2-series active slot: `device.extruder.info[].snow` packs the
        // feeding (ams_id << 8 | slot) for each extruder; `extruder.state`
        // bits 4..7 name the extruder currently printing. `ams.tray_now`
        // on these printers stays "0" with no AMS attached even while the
        // external spool feeds, so this has to win over it.
        JsonObjectConst extruder = device["extruder"];
        JsonArrayConst  extInfo  = extruder["info"];
        if (extInfo && extInfo.size() > 0) {
            int cur = ((extruder["state"] | 0) >> 4) & 0xF;
            JsonVariantConst e = extInfo[0];
            for (JsonVariantConst cand : extInfo) {
                if ((cand["id"] | -1) == cur) { e = cand; break; }
            }
            if (e["snow"].is<int>()) {
                int snow    = e["snow"].as<int>();
                int ams_id  = (snow >> 8) & 0xFF;
                int slot_id = snow & 0xFF;
                if (ams_id == 254 || ams_id == 255) {
                    // 0xFFFF = nothing loaded; 0xFE00 / 0xFF00 = external.
                    _state.active_tray = (slot_id == 0xFF) ? -1 : 254;
                    if (slot_id != 0xFF) _activeExtWireId = ams_id;
                } else if (ams_id < 4 && slot_id < 4) {
                    _state.active_tray = ams_id * 4 + slot_id;
                } else {
                    // AMS HT (ids 128+) — no flat index for it; leave
                    // active_tray as last reported by tray_now.
                    _state.active_tray = -1;
                }
                _haveExtruderSnow = true;
            }
        }
    }

    JsonObjectConst ams = print["ams"];
    if (ams) {
        // tray_now / tray_tar are stringified ints in Bambu's wire format.
        // Legacy: "254" = external, "255" = nothing loaded. Ignored once the
        // printer has shown us extruder.info[].snow (see device block above).
        if (!_haveExtruderSnow && ams["tray_now"].is<const char*>()) {
            int now = atoi(ams["tray_now"].as<const char*>());
            _state.active_tray = (now == 255) ? -1 : now;
        }

        _parseAms(ams, _state);
        _persistKValues();
        _persistTrayInfoIdx();
        _autoRestoreKValues();

        // Optional raw-AMS broadcast to the debug WebSocket — user-toggled
        // via Config → Debug → "Log AMS messages". Off by default because
        // each message is 1–5 KB and AMS reports land every few seconds.
        if (g_web._logAmsRaw) {
            JsonDocument payload(&g_psramJsonAlloc);
            payload["serial"] = _cfg.serial;
            payload["ams"]    = ams;
            if (print["vt_tray"].is<JsonObjectConst>()) {
                payload["vt_tray"] = print["vt_tray"];
            }
            if (print["vir_slot"].is<JsonArrayConst>()) {
                payload["vir_slot"] = print["vir_slot"];
            }
            g_web.broadcastDebug("ams_raw", payload);
        }
    }

    // External tray. Older firmware: `print.vt_tray`, a single object with
    // the AMS-tray schema. H2-series: `print.vir_slot[]`, same per-entry
    // schema with "id" = "254"/"255" (the H2S reports just one, id 255).
    // We model a single external tray; on a dual-external H2D we follow
    // the one currently feeding, else stick with the last one shown, else
    // the first populated entry.
    JsonObjectConst vt = print["vt_tray"];
    if (vt) {
        _parseExternalTray(vt, 254, /*vir_slot*/ false);
    } else {
        JsonArrayConst vir = print["vir_slot"];
        if (vir && vir.size() > 0) {
            JsonObjectConst active, sticky, populated;
            for (JsonObjectConst e : vir) {
                int id = atoi(e["id"] | "-1");
                if (!active && _state.active_tray == 254 && id == _activeExtWireId) active = e;
                if (!sticky && _state.vt_is_vir_slot && id == _state.vt_wire_id) sticky = e;
                if (!populated && (e["tray_type"] | "")[0] != '\0') populated = e;
            }
            const bool sticky_loaded = sticky && (sticky["tray_type"] | "")[0] != '\0';
            JsonObjectConst pick = active        ? active
                                 : sticky_loaded ? sticky
                                 : populated     ? populated
                                 : sticky        ? sticky
                                 : vir[0].as<JsonObjectConst>();
            int id = atoi(pick["id"] | "255");
            _parseExternalTray(pick, (id == 254 || id == 255) ? id : 255, /*vir_slot*/ true);
        }
    }

    // After active_tray + the tray mappings are up to date for this report.
    _followSingleToolTray();
    _jobTick();
}

void BambuPrinter::_parseExternalTray(const JsonObjectConst& vt, int wire_id, bool vir_slot) {
    _state.vt_wire_id     = wire_id;
    _state.vt_is_vir_slot = vir_slot;
    AmsTray& tr = _state.vt_tray;
    tr.id               = 254;                    // internal external-tray key (see vt_wire_id)
    tr.tray_type        = vt["tray_type"]        | "";
    tr.tray_sub_brands  = vt["tray_sub_brands"]  | "";
    tr.tray_color       = vt["tray_color"]       | "";
    tr.tray_info_idx    = vt["tray_info_idx"]    | "";
    tr.tag_uid          = _normalizeBambuTagUid(vt["tag_uid"] | "");
    if (vt["nozzle_temp_min"].is<const char*>()) tr.nozzle_min_c = atoi(vt["nozzle_temp_min"].as<const char*>());
    if (vt["nozzle_temp_max"].is<const char*>()) tr.nozzle_max_c = atoi(vt["nozzle_temp_max"].as<const char*>());
    if (vt["remain"].is<int>())   tr.remain_pct = vt["remain"];
    if (vt["k"].is<float>())      tr.k          = vt["k"];
    if (vt["cali_idx"].is<int>()) tr.cali_idx   = vt["cali_idx"];

    // Same populated→empty unload detection as AMS slots — drop the
    // override before resolution so a removed spool doesn't keep the
    // tray "pinned" to the old id.
    String vt_sig = tr.tray_type + "|" + tr.tray_info_idx + "|" + tr.tray_color;
    bool vt_now_populated = tr.tray_type.length() ||
                            tr.tray_info_idx.length() ||
                            tr.tray_color.length();
    bool fire_pending = false;
    if (_vtSignatureSeen) {
        bool was_empty = _lastVtSignature.isEmpty() || _lastVtSignature == "||";
        if (vt_now_populated && was_empty) {
            // empty → populated: a spool just went on the external holder.
            // Lets a console tag-scan → "load into printer" flow land on the
            // external tray exactly like it does on an AMS slot.
            fire_pending = true;
        } else if (!vt_now_populated && !was_empty) {
            Serial.printf("[Bambu %s] external tray physically unloaded\n",
                          _cfg.serial.c_str());
            const PrinterConfig* cfg_ro = g_printers_cfg.find(_cfg.serial);
            if (cfg_ro && cfg_ro->findAmsOverride(254, 0).length()) {
                PrinterConfig cfg_copy = *cfg_ro;
                cfg_copy.setAmsOverride(254, 0, "");
                g_printers_cfg.upsert(cfg_copy);
                g_printers_cfg.save();
                _cfg = cfg_copy;
            }
        }
    }
    _lastVtSignature = vt_sig;
    _vtSignatureSeen = true;

    tr.mapped_spool_id     = "";
    tr.mapped_via_override = false;
    String override_id = _cfg.findAmsOverride(/*ams_unit*/ 254, /*slot*/ 0);
    if (override_id.length()) {
        SpoolRecord rec;
        if (g_store.findById(override_id, rec)) {
            tr.mapped_spool_id     = override_id;
            tr.mapped_via_override = true;
        }
    }
    if (tr.mapped_spool_id.isEmpty() && tr.tag_uid.length()) {
        SpoolRecord rec;
        if (g_store.findByTagId(tr.tag_uid, rec)) tr.mapped_spool_id = rec.id;
    }
    _syncSpoolToPrinter(/*ams_unit*/ 254, /*slot*/ 0, tr);
    _state.has_vt_tray = true;

    // Last, so it can record the new mapping into _lastSyncedSpoolIdVt and
    // avoid a double-push on the next report (mirrors _parseAms).
    if (fire_pending) _maybeAssignPendingSpool(/*ams_unit*/ 254, /*slot*/ 0);
}

void BambuPrinter::_autoRestoreKValues() {
    // Edge-triggered: on the tick where a tray's tag_uid changes (spool
    // inserted or swapped), look up our stored K for (this printer, this
    // nozzle diameter, extruder 0) and push it to the printer if it differs
    // from what the printer is currently reporting. Gated on the printer's
    // auto_restore_k flag.
    if (!_cfg.auto_restore_k) return;
    if (_state.nozzle_count == 0) return;
    const float nozzle = _state.nozzle_diameters[0];
    const int   extruder = 0;

    for (int u = 0; u < _state.ams_count && u < 4; ++u) {
        for (int t = 0; t < 4; ++t) {
            const AmsTray& tr = _state.ams[u].trays[t];
            String now_uid = tr.tag_uid;
            String& last_uid = _lastTagUid[u][t];
            if (now_uid == last_uid) continue;
            last_uid = now_uid;

            // Empty → empty transitions never reach here (caught by equality).
            // Empty → something (or swap) is the trigger.
            if (now_uid.isEmpty() || tr.mapped_spool_id.isEmpty()) continue;

            SpoolRecord rec;
            if (!g_store.findById(tr.mapped_spool_id, rec)) continue;
            // Read the ext.k_values[] for a matching (printer, nozzle, extruder).
            JsonDocument ext;
            if (rec.ext_json.length() && deserializeJson(ext, rec.ext_json)) continue;
            JsonArrayConst arr = ext["k_values"].as<JsonArrayConst>();
            if (!arr) continue;
            float stored_k = 0.f;
            for (JsonVariantConst e : arr) {
                if (e["printer"] != _cfg.serial.c_str()) continue;
                float n = e["nozzle"] | 0.f;
                if (fabsf(n - nozzle) > 0.01f) continue;
                if ((e["extruder"] | 0) != extruder) continue;
                stored_k = e["k"] | 0.f;
                break;
            }
            if (stored_k <= 0.f) continue;
            if (fabsf(stored_k - tr.k) < 0.0005f) continue;  // already matches

            _pushKRestore(u, t, tr, nozzle, stored_k);
        }
    }
}

void BambuPrinter::_pushKRestore(int ams_id, int slot_id, const AmsTray& tr, float nozzle, float k) {
    if (!_mqtt || !_mqtt->connected()) return;
    // Bambu wire format mirrors yanshay/SpoolEase bambu_api::ExtrusionCaliSet.
    char nozzleStr[8]; snprintf(nozzleStr, sizeof(nozzleStr), "%.1f", nozzle);
    char kStr[16];      snprintf(kStr,      sizeof(kStr),      "%.3f", k);

    JsonDocument doc;
    JsonObject print = doc["print"].to<JsonObject>();
    print["command"]         = "extrusion_cali_set";
    print["nozzle_diameter"] = nozzleStr;
    print["sequence_id"]     = _nextSeq();
    JsonArray filaments = print["filaments"].to<JsonArray>();
    JsonObject f = filaments.add<JsonObject>();
    f["ams_id"]          = ams_id;
    f["extruder_id"]     = 0;
    f["filament_id"]     = tr.tray_info_idx;
    f["k_value"]         = kStr;
    f["n_coef"]          = "0.000000";
    f["name"]            = "SpoolHard";
    f["nozzle_diameter"] = nozzleStr;
    f["nozzle_id"]       = "";
    f["setting_id"]      = "";
    f["slot_id"]         = slot_id;
    f["tray_id"]         = -1;

    _publishPrint(doc);
    Serial.printf("[Bambu %s] auto-restore K=%.3f to AMS %d/%d (nozzle %.1f)%s\n",
                  _cfg.serial.c_str(), k, ams_id, slot_id, nozzle,
                  _state.last_cmd_signed ? " signed" : "");
}

bool BambuPrinter::_publishPrint(const JsonDocument& doc, size_t* len) {
    String payload;
    _state.last_cmd_signed = BambuSigner::wrap("print", doc["print"], payload);
    if (!_state.last_cmd_signed) serializeJson(doc, payload);
    if (len) *len = payload.length();
    String topic = "device/" + _cfg.serial + "/request";
    return _mqtt->publish(topic.c_str(), payload.c_str());
}

std::vector<String> applyAmsTrayToSpool(const AmsTray& tr, SpoolRecord& rec) {
    std::vector<String> imported;
    // material_type — direct copy when reported.
    if (tr.tray_type.length() && rec.material_type != tr.tray_type) {
        rec.material_type = tr.tray_type;
        imported.push_back("material_type");
    }
    // material_subtype — only when distinct from material_type. Bambu often
    // echoes the family back into tray_sub_brands ("ABS" for ABS), which
    // would just be noise; the interesting case is "Y2", "Silk", etc.
    if (tr.tray_sub_brands.length() &&
        tr.tray_sub_brands != tr.tray_type &&
        rec.material_subtype != tr.tray_sub_brands) {
        rec.material_subtype = tr.tray_sub_brands;
        imported.push_back("material_subtype");
    }
    // color_code — strip the alpha and uppercase to match the rest of the
    // codebase. Skip the all-zero placeholder Bambu emits for empty trays.
    if (tr.tray_color.length() >= 6) {
        String c = tr.tray_color.substring(0, 6);
        c.toUpperCase();
        if (c != "000000" && rec.color_code != c) {
            rec.color_code = c;
            imported.push_back("color_code");
        }
    }
    // slicer_filament — Bambu's tray_info_idx (e.g. "GFB00").
    if (tr.tray_info_idx.length() && rec.slicer_filament != tr.tray_info_idx) {
        rec.slicer_filament = tr.tray_info_idx;
        imported.push_back("slicer_filament");
    }
    // Nozzle temps. 0 / negative means "not set on the printer yet".
    if (tr.nozzle_min_c > 0 && rec.nozzle_temp_min != tr.nozzle_min_c) {
        rec.nozzle_temp_min = tr.nozzle_min_c;
        imported.push_back("nozzle_temp_min");
    }
    if (tr.nozzle_max_c > 0 && rec.nozzle_temp_max != tr.nozzle_max_c) {
        rec.nozzle_temp_max = tr.nozzle_max_c;
        imported.push_back("nozzle_temp_max");
    }
    // Brand — "GF*" tray_info_idx is uniformly Bambu Lab catalog. Only
    // set when the spool's brand is currently empty so a user-curated
    // brand isn't overwritten with our heuristic.
    if (tr.tray_info_idx.startsWith("GF") && rec.brand.isEmpty()) {
        rec.brand = "Bambu Lab";
        imported.push_back("brand");
    }
    return imported;
}

void BambuPrinter::_persistTrayInfoIdx() {
    // For every AMS slot mapped to a spool, if Bambu reports a non-empty
    // tray_info_idx that differs from the spool's stored slicer_filament,
    // adopt the printer's value. The printer treats tray_info_idx as the
    // canonical "what filament is in this slot" identifier — when the
    // user picks a filament from the touchscreen panel after loading a
    // SpoolHard tag, that pick lands here. Without this sync, the spool
    // record would silently disagree with the printer forever.
    //
    // Only writes when the value actually changes — store.upsert is a
    // full-line rewrite on JSONL, no point churning the SD card.
    auto syncTray = [&](const AmsTray& tr, String& seen) {
        const String prev = seen;
        seen = tr.tray_info_idx;
        // Adopt only a printer-side CHANGE. A first sighting or an unchanged
        // stale idx must not overwrite what the user set on the console:
        // _syncSpoolToPrinter pushes the spool's value instead.
        if (prev.isEmpty() || prev == tr.tray_info_idx) return;
        if (tr.mapped_spool_id.isEmpty() || tr.tray_info_idx.isEmpty()) return;
        SpoolRecord rec;
        if (!g_store.findById(tr.mapped_spool_id, rec)) return;
        if (rec.slicer_filament == tr.tray_info_idx) return;
        Serial.printf("[Bambu %s] tray_info_idx sync for spool %s: '%s' → '%s'\n",
                      _cfg.serial.c_str(), rec.id.c_str(),
                      rec.slicer_filament.c_str(), tr.tray_info_idx.c_str());
        rec.slicer_filament = tr.tray_info_idx;
        g_store.upsert(rec);
    };

    for (int u = 0; u < _state.ams_count && u < 4; ++u) {
        for (int t = 0; t < 4; ++t) {
            syncTray(_state.ams[u].trays[t], _seenTrayIdx[u][t]);
        }
    }
    syncTray(_state.vt_tray, _seenTrayIdxVt);
}

void BambuPrinter::_persistKValues() {
    // Bambu broadcasts the current pressure-advance K in every report. We
    // mirror it into the mapped spool whenever it changes so the value is
    // preserved when the spool moves to another printer or AMS slot. This
    // is the "capture" half of M3's K-value handling; auto-restore (M3.2)
    // will consult the same ext.k_values[] when loading a spool.
    if (_state.nozzle_count == 0) return;  // no nozzle info reported yet
    const float nozzle = _state.nozzle_diameters[0];  // extruder 0 for X1/P1
    const int   extruder = 0;

    for (int u = 0; u < _state.ams_count; ++u) {
        for (int t = 0; t < 4; ++t) {
            const AmsTray& tr = _state.ams[u].trays[t];
            if (tr.mapped_spool_id.isEmpty() || tr.k <= 0.f) continue;

            SpoolRecord rec;
            if (!g_store.findById(tr.mapped_spool_id, rec)) continue;
            if (rec.upsertKValue(_cfg.serial, nozzle, extruder, tr.k, tr.cali_idx)) {
                g_store.upsert(rec);
                Serial.printf("[Bambu %s] saved K=%.3f for spool %s (nozzle %.1f)\n",
                              _cfg.serial.c_str(), tr.k,
                              rec.id.c_str(), nozzle);
            }
        }
    }
}

void BambuPrinter::_parseAms(const JsonObjectConst& amsObj, PrinterState& out) {
    // PrintAms.ams is an array of AMS units, each with 4 trays.
    JsonArrayConst units = amsObj["ams"];
    if (!units) return;

    int u = 0;
    for (JsonVariantConst unit : units) {
        if (u >= 4) break;
        AmsUnit& dst = out.ams[u];
        dst.id           = atoi(unit["id"] | "-1");
        dst.humidity     = atoi(unit["humidity"] | "-1");
        dst.humidity_raw = atoi(unit["humidity_raw"] | "-1");
        // `temp` is published as a string ("29.9"); atof on missing -> 0.0,
        // which would falsely look like a real reading, so gate on presence.
        if (unit["temp"].is<const char*>()) {
            const char* t = unit["temp"].as<const char*>();
            if (t && *t) dst.temp_c = (float)atof(t);
        }
        JsonObjectConst dry = unit["dry_setting"];
        if (dry) {
            if (dry["dry_duration"].is<int>())    dst.dry_duration_h    = dry["dry_duration"];
            if (dry["dry_temperature"].is<int>()) dst.dry_temperature_c = dry["dry_temperature"];
            dst.dry_filament = dry["dry_filament"] | "";
        }

        JsonArrayConst trays = unit["tray"];
        int t = 0;
        for (JsonVariantConst tray : trays) {
            if (t >= 4) break;
            AmsTray& tr = dst.trays[t];
            tr.id            = atoi(tray["id"] | "-1");
            tr.tray_type        = tray["tray_type"]        | "";
            tr.tray_sub_brands  = tray["tray_sub_brands"]  | "";
            tr.tray_color       = tray["tray_color"]       | "";
            tr.tray_info_idx    = tray["tray_info_idx"]    | "";
            tr.tag_uid          = _normalizeBambuTagUid(tray["tag_uid"] | "");
            if (tray["nozzle_temp_min"].is<const char*>()) tr.nozzle_min_c = atoi(tray["nozzle_temp_min"].as<const char*>());
            if (tray["nozzle_temp_max"].is<const char*>()) tr.nozzle_max_c = atoi(tray["nozzle_temp_max"].as<const char*>());
            if (tray["remain"].is<int>())   tr.remain_pct = tray["remain"];
            if (tray["k"].is<float>())      tr.k          = tray["k"];
            if (tray["cali_idx"].is<int>()) tr.cali_idx   = tray["cali_idx"];

            // Physical-transition detection has to run BEFORE the mapping
            // resolution so the unload branch can clear the sticky override.
            // Without this, `mapped_spool_id` would stay pinned to the prior
            // spool via the override, `_syncSpoolToPrinter` would see no
            // change, and the slot would masquerade as loaded forever.
            int u_idx = dst.id >= 0 ? dst.id : (int)(&dst - &out.ams[0]);
            if (u_idx < 0 || u_idx >= 4) u_idx = 0;
            String sig = tr.tray_type + "|" + tr.tray_info_idx + "|" + tr.tray_color;
            bool now_populated = tr.tray_type.length() ||
                                 tr.tray_info_idx.length() ||
                                 tr.tray_color.length();
            bool fire_pending = false;
            if (_slotSignatureSeen[u_idx][t]) {
                bool was_empty = _lastSlotSignature[u_idx][t].isEmpty() ||
                                 _lastSlotSignature[u_idx][t] == "||";
                if (sig != _lastSlotSignature[u_idx][t]) {
                    if (now_populated && was_empty) {
                        fire_pending = true;  // empty → populated: PendingAms claim
                    } else if (!now_populated && !was_empty) {
                        // populated → empty: physical unload. Drop the
                        // override so the slot doesn't still claim to hold
                        // the old spool (especially important for overrides
                        // auto-set by PendingAms on the last insertion).
                        Serial.printf("[Bambu %s] slot %d/%d physically unloaded\n",
                                      _cfg.serial.c_str(), u_idx, t);
                        const PrinterConfig* cfg_ro = g_printers_cfg.find(_cfg.serial);
                        if (cfg_ro && cfg_ro->findAmsOverride(u_idx, t).length()) {
                            PrinterConfig cfg_copy = *cfg_ro;
                            cfg_copy.setAmsOverride(u_idx, t, "");
                            g_printers_cfg.upsert(cfg_copy);
                            g_printers_cfg.save();
                            _cfg = cfg_copy;
                        }
                    }
                }
                // Swap (populated → different populated) is intentionally
                // NOT auto-claimed — too easy to mistake an unrelated
                // printer-panel edit for a real reload.
            }
            _lastSlotSignature[u_idx][t] = sig;
            _slotSignatureSeen[u_idx][t] = true;

            // Resolution order:
            //   1. Manual override on the PrinterConfig for this (ams, slot)
            //      — the user explicitly pinned a spool to this slot.
            //   2. Automatic tag_uid lookup against the local spool store —
            //      the Bambu RFID tag matches a spool we've scanned before.
            // If neither hits, mapped_spool_id stays empty and the UI shows
            // the slot as unmapped.
            tr.mapped_spool_id     = "";
            tr.mapped_via_override = false;
            String override_id = _cfg.findAmsOverride(u, t);
            if (override_id.length()) {
                // Only honour the override if the spool still exists.
                SpoolRecord rec;
                if (g_store.findById(override_id, rec)) {
                    tr.mapped_spool_id     = override_id;
                    tr.mapped_via_override = true;
                }
            }
            if (tr.mapped_spool_id.isEmpty() && tr.tag_uid.length()) {
                SpoolRecord rec;
                if (g_store.findByTagId(tr.tag_uid, rec)) tr.mapped_spool_id = rec.id;
            }

            // Sync the printer's tray_color/type/temps to match this spool's
            // definition whenever the mapping lands on a new spool_id (or
            // log an unload when it goes empty).
            int u_sync = dst.id >= 0 ? dst.id : (int)(&dst - &out.ams[0]);
            if (u_sync >= 0 && u_sync < 4) _syncSpoolToPrinter(u_sync, t, tr);

            // Run the PendingAms claim last so it can record the new mapping
            // into _lastSyncedSpoolId and avoid a double-push on the next tick.
            if (fire_pending) {
                _maybeAssignPendingSpool(u_idx, t);
            }

            ++t;
        }
        // Blank any remaining tray slots we didn't see in the payload.
        for (; t < 4; ++t) dst.trays[t] = AmsTray{};
        ++u;
    }
    out.ams_count = u;
    // Blank remaining AMS units.
    for (; u < 4; ++u) out.ams[u] = AmsUnit{};
}

bool BambuPrinter::requestClaimPending(int ams_unit, int slot_id) {
    int expected = -1;
    return _claimReq.compare_exchange_strong(expected, (ams_unit << 8) | (slot_id & 0xFF));
}

BambuPrinter::ClaimResult BambuPrinter::claimPendingExplicit(int& ams_unit, int& slot_id,
                                                             String* spool_id_out) {
    if (!normalizeAmsSlot(ams_unit, slot_id)) return ClaimResult::BadSlot;
    if (_state.link != BambuLinkState::Connected) return ClaimResult::NotConnected;
    if (ams_unit == 254 ? !_state.has_vt_tray : ams_unit >= _state.ams_count)
        return ClaimResult::NoSuchTray;
    String pending = PendingAms::peek();
    if (pending.isEmpty()) return ClaimResult::NothingPending;
    if (!requestClaimPending(ams_unit, slot_id)) return ClaimResult::Busy;
    if (spool_id_out) *spool_id_out = pending;
    return ClaimResult::Queued;
}

bool BambuPrinter::requestSignTest() {
    portENTER_CRITICAL(&_signTestMux);
    bool busy = _signTest.state == SignTestState::Queued ||
                _signTest.state == SignTestState::Registering ||
                _signTest.state == SignTestState::Sent;
    if (!busy) {
        _signTest = SignTestResult{};
        _signTest.state = SignTestState::Queued;
    }
    portEXIT_CRITICAL(&_signTestMux);
    if (!busy) _signTestReq.store(true);
    return !busy;
}

BambuPrinter::SignTestResult BambuPrinter::signTest() const {
    portENTER_CRITICAL(&_signTestMux);
    SignTestResult r = _signTest;
    portEXIT_CRITICAL(&_signTestMux);
    if (r.state == SignTestState::Sent) r.elapsed_ms = millis() - _signTestStartMs;
    return r;
}

void BambuPrinter::_setSignTest(SignTestState st, const char* reason, int32_t err) {
    uint32_t el = millis() - _signTestStartMs;
    portENTER_CRITICAL(&_signTestMux);
    _signTest.state = st;
    _signTest.err   = err;
    strlcpy(_signTest.reason, reason ? reason : "", sizeof(_signTest.reason));
    if (st != SignTestState::Failed) _signTest.elapsed_ms = el;
    portEXIT_CRITICAL(&_signTestMux);
}

void BambuPrinter::_runSignTest() {
    _signTestStartMs = millis();
    if (!BambuSigner::enabled()) {
        _setSignTest(SignTestState::Failed, "signing is not enabled");
        return;
    }
    if (!_mqtt || !_mqtt->connected() || _state.link != BambuLinkState::Connected) {
        _setSignTest(SignTestState::Failed, "printer is not connected");
        return;
    }
    if (_state.cert_trust != 3) {
        _certStart("printer test");
        _signTestAwaitTrust = true;
        _setSignTest(SignTestState::Registering, "registering the certificate with the printer");
        return;
    }
    _sendSignTest();
}

void BambuPrinter::_sendSignTest() {
    // First loaded tray: AMS slots in order, then the external holder.
    const AmsTray* tr = nullptr;
    int unit = -1, slot = -1;
    for (int u = 0; u < _state.ams_count && !tr; ++u)
        for (int t = 0; t < 4 && !tr; ++t)
            if (_state.ams[u].trays[t].tray_type.length()) {
                tr = &_state.ams[u].trays[t]; unit = u; slot = t;
            }
    if (!tr && _state.has_vt_tray && _state.vt_tray.tray_type.length()) {
        tr = &_state.vt_tray; unit = 254; slot = 0;
    }
    if (!tr) {
        _setSignTest(SignTestState::Failed,
                     "no loaded slot to test with: load a spool in the AMS or external holder");
        return;
    }
    char where[24];
    if (unit == 254) strlcpy(where, "External", sizeof(where));
    else snprintf(where, sizeof(where), "AMS %d slot %d", unit + 1, slot + 1);
    portENTER_CRITICAL(&_signTestMux);
    strlcpy(_signTest.slot, where, sizeof(_signTest.slot));
    portEXIT_CRITICAL(&_signTestMux);

    // Echo what the printer reports for the slot, so accepting it is a no-op.
    String color = tr->tray_color.length() ? tr->tray_color : String("FFFFFFFF");
    color.toUpperCase();
    JsonDocument doc;
    JsonObject print = doc["print"].to<JsonObject>();
    print["command"] = "ams_filament_setting";
    if (unit == 254) {
        print["ams_id"]  = _state.vt_is_vir_slot ? _state.vt_wire_id : 255;
        print["tray_id"] = 254;
        print["slot_id"] = 0;
    } else {
        print["ams_id"]  = unit;
        print["tray_id"] = slot;
        print["slot_id"] = slot;
    }
    print["tray_info_idx"]   = tr->tray_info_idx;
    print["tray_color"]      = color;
    print["nozzle_temp_min"] = tr->nozzle_min_c;
    print["nozzle_temp_max"] = tr->nozzle_max_c;
    print["tray_type"]       = tr->tray_type;
    String seq = _nextSeq();
    print["sequence_id"]     = seq;

    size_t len = 0;
    bool ok = _publishPrint(doc, &len);
    if (!_state.last_cmd_signed) {
        _setSignTest(SignTestState::Failed, "could not sign the command (see logs)");
        return;
    }
    if (!ok) {
        _setSignTest(SignTestState::Failed, "MQTT publish failed");
        return;
    }
    _signTestSeq     = seq;
    _signTestStartMs = millis();
    _setSignTest(SignTestState::Sent, "");
    dlog("Bambu", "%s sign test: ams_filament_setting %s (unchanged %s %s) signed len=%u seq=%s",
         _cfg.serial.c_str(), where, tr->tray_type.c_str(), color.c_str(),
         (unsigned)len, seq.c_str());
}

bool BambuPrinter::_maybeAssignPendingSpool(int ams_unit, int slot_id) {
    String spool_id;
    if (!PendingAms::claim(spool_id)) return false;   // nothing armed, or already claimed by another printer

    SpoolRecord rec;
    if (!g_store.findById(spool_id, rec)) {
        Serial.printf("[Bambu %s] pending spool %s vanished -- skip push\n",
                      _cfg.serial.c_str(), spool_id.c_str());
        return false;
    }

    Serial.printf("[Bambu %s] pending spool %s -> AMS %d slot %d\n",
                  _cfg.serial.c_str(), spool_id.c_str(), ams_unit, slot_id);
    _pushAmsFilamentSetting(ams_unit, slot_id, rec);
    // Record the sync so _syncSpoolToPrinter on the next tick (when the
    // override resolves mapped_spool_id) doesn't re-push the same payload.
    if (ams_unit == 254) {
        _lastSyncedSpoolIdVt = spool_id;
    } else if (ams_unit >= 0 && ams_unit < 4 && slot_id >= 0 && slot_id < 4) {
        _lastSyncedSpoolId[ams_unit][slot_id] = spool_id;
    }

    // Persist the mapping so print-consumption accounting routes future prints
    // to this spool even if the printer report clears tag_uid mid-print.
    // PrintersConfig exposes const-find + upsert — read, mutate, write back.
    const PrinterConfig* cfg_ro = g_printers_cfg.find(_cfg.serial);
    if (cfg_ro) {
        PrinterConfig cfg_copy = *cfg_ro;
        cfg_copy.setAmsOverride(ams_unit, slot_id, spool_id);
        g_printers_cfg.upsert(cfg_copy);
        g_printers_cfg.save();
        _cfg = cfg_copy;  // keep our resolver in sync
    }

    // Confirm on the spool screen's AMS chip (green check); the slot is in
    // the log line below and on the dashboard.
    ui_set_spool_ams_state(UI_AMS_LOADED);

    // Notify main.cpp so the LCD's spool-detail screen can dismiss itself
    // shortly after the user sees the confirmation — no second interaction
    // needed once the spool is physically confirmed in an AMS tray.
    if (s_onSpoolAssigned) {
        s_onSpoolAssigned(spool_id,
                          _cfg.name.length() ? _cfg.name : _cfg.serial,
                          ams_unit, slot_id);
    }
    return true;
}

// tray_info_idx for a spool: its linked user filament's CURRENT
// filament_id wins (a re-push can mint a new P-id; the spool's
// slicer_filament is only a copy), else the spool's own value.
static String _effectiveTrayIdx(const SpoolRecord& rec) {
    if (rec.setting_id.length()) {
        FilamentRecord fr;
        if (g_user_filaments.findById(rec.setting_id, fr) && fr.filament_id.length())
            return fr.filament_id;
    }
    return rec.slicer_filament;
}

// FNV-1a over the spool fields _pushAmsFilamentSetting sends.
static uint32_t _spoolPushSig(const SpoolRecord& rec) {
    uint32_t h = 2166136261u;
    auto mix = [&](const String& v) {
        for (size_t i = 0; i < v.length(); ++i) { h ^= (uint8_t)v[i]; h *= 16777619u; }
        h ^= 0x1f; h *= 16777619u;
    };
    mix(_effectiveTrayIdx(rec)); mix(rec.setting_id);
    mix(rec.color_code);      mix(rec.material_type);
    mix(String(rec.nozzle_temp_min)); mix(String(rec.nozzle_temp_max));
    return h ? h : 1;   // 0 = "never synced"
}

void BambuPrinter::_syncSpoolToPrinter(int ams_unit, int slot_id, const AmsTray& tr) {
    // Edge-triggered: fire only when the resolved mapping changes. Two cases:
    //   * non-empty → non-empty (incl. empty → loaded): push ams_filament_setting
    //   * non-empty → empty (unload):                    clear the saved
    //     per-slot override so the slot doesn't keep masquerading as holding
    //     the old spool when a different one gets inserted next. We don't
    //     push anything to the printer on unload — blanking its tray fields
    //     would surprise users who manually set them.
    String& last = (ams_unit == 254)
                 ? _lastSyncedSpoolIdVt
                 : _lastSyncedSpoolId[ams_unit][slot_id];
    uint32_t& lastSig = (ams_unit == 254) ? _lastSyncedSigVt
                                          : _lastSyncedSig[ams_unit][slot_id];
    SpoolRecord rec;
    bool haveRec = tr.mapped_spool_id.length() &&
                   g_store.findById(tr.mapped_spool_id, rec);
    // Same spool AND its push-relevant fields unchanged -> nothing to do.
    // A spool edited while mapped (new filament preset, colour, temps)
    // falls through and is re-pushed.
    if (tr.mapped_spool_id == last &&
        (!haveRec || _spoolPushSig(rec) == lastSig)) return;
    const String prev = last;
    last = tr.mapped_spool_id;

    if (tr.mapped_spool_id.isEmpty()) {
        // Unload: drop the auto-learned override. Leaves the spool record
        // itself untouched (last-known weight, K history etc. survive).
        Serial.printf("[Bambu %s] slot %d/%d unloaded (was spool %s)\n",
                      _cfg.serial.c_str(), ams_unit, slot_id, prev.c_str());
        const PrinterConfig* cfg_ro = g_printers_cfg.find(_cfg.serial);
        if (cfg_ro && cfg_ro->findAmsOverride(ams_unit, slot_id).length()) {
            PrinterConfig cfg_copy = *cfg_ro;
            cfg_copy.setAmsOverride(ams_unit, slot_id, "");
            g_printers_cfg.upsert(cfg_copy);
            g_printers_cfg.save();
            _cfg = cfg_copy;
            Serial.printf("[Bambu %s] cleared ams-override for slot %d/%d\n",
                          _cfg.serial.c_str(), ams_unit, slot_id);
        }
        return;
    }

    if (!haveRec) return;
    lastSig = _spoolPushSig(rec);
    // If the printer already reports exactly the same colour (RGB, ignoring
    // alpha), material, filament id and temps, skip the push. Saves a round-trip on every boot
    // when the printer already remembers what the last session set.
    bool color_matches = false;
    if (rec.color_code.length() >= 6 && tr.tray_color.length() >= 6) {
        color_matches = tr.tray_color.substring(0, 6)
                                     .equalsIgnoreCase(rec.color_code.substring(0, 6));
    }
    bool material_matches = rec.material_type.length() == 0 ||
                            rec.material_type.equalsIgnoreCase(tr.tray_type);
    String idx = _effectiveTrayIdx(rec);
    bool idx_matches = idx.isEmpty() || idx == tr.tray_info_idx;
    uint32_t tmin = 0, tmax = 0;
    resolveTemps(rec.material_type, rec.nozzle_temp_min, rec.nozzle_temp_max, tmin, tmax);
    bool temps_match = (int)tmin == tr.nozzle_min_c && (int)tmax == tr.nozzle_max_c;
    if (color_matches && material_matches && idx_matches && temps_match) {
        Serial.printf("[Bambu %s] slot %d/%d already in sync with spool %s\n",
                      _cfg.serial.c_str(), ams_unit, slot_id, rec.id.c_str());
        return;
    }

    Serial.printf("[Bambu %s] syncing slot %d/%d to spool %s (%s %s)\n",
                  _cfg.serial.c_str(), ams_unit, slot_id, rec.id.c_str(),
                  rec.material_type.c_str(), rec.color_code.c_str());
    _pushAmsFilamentSetting(ams_unit, slot_id, rec);
}

void BambuPrinter::_pushAmsFilamentSetting(int ams_unit, int slot_id, const SpoolRecord& rec) {
    if (ams_unit == 254) _lastSyncedSigVt = _spoolPushSig(rec);
    else if (ams_unit >= 0 && ams_unit < 4 && slot_id >= 0 && slot_id < 4)
        _lastSyncedSig[ams_unit][slot_id] = _spoolPushSig(rec);
    if (!_mqtt || !_mqtt->connected()) {
        Serial.printf("[Bambu %s] ams push skipped — not connected\n", _cfg.serial.c_str());
        return;
    }

    uint32_t tmin = 0, tmax = 0;
    resolveTemps(rec.material_type, rec.nozzle_temp_min, rec.nozzle_temp_max, tmin, tmax);

    // Variant lookup: SpoolRecord -> FilamentRecord -> variant for
    // (this printer's model, this printer's nozzle). The AMS payload's
    // nozzle_temp_min/max are the operational range (shared across
    // variants), so we don't override them here — but we log the match
    // so the user can confirm the right per-(printer,nozzle) profile is
    // being used. Pressure-advance / max-volumetric-speed payloads will
    // hook in here once we plumb their MQTT commands.
    //
    // While we have the linked FilamentRecord in hand, also remember its
    // `filament_id` (Bambu's tray_info_idx, e.g. "Pdb99855") so we can
    // fall back to it when the spool's own `slicer_filament` is empty.
    // The spool's value gets populated lazily by `_importTrayInfoIntoSpool`
    // on first AMS load, but a brand-new spool linked via "Pick from
    // library" doesn't have it yet — and the printer needs an explicit
    // tray_info_idx in the very first publish to load the right preset
    // instead of keeping the slot's stale value.
    String filamentDbFilamentId;
    if (rec.setting_id.length()) {
        FilamentRecord fr;
        if (g_user_filaments.findById(rec.setting_id, fr)) {
            filamentDbFilamentId = fr.filament_id;
            float n = _state.nozzle_count > 0 ? _state.nozzle_diameters[0] : 0.f;
            FilamentVariant fv;
            if (fr.resolveVariant(_state.model_code, n, fv)) {
                float k0 = fv.pressure_advance.empty()    ? 0.f : fv.pressure_advance[0];
                float v0 = fv.max_volumetric_speed.empty() ? 0.f : fv.max_volumetric_speed[0];
                dlog("Bambu", "%s spool %s -> filament '%s' variant %s/%.1fmm "
                              "(K=%.3f, V=%.1f, T=%d/%d, %u extruder slots)",
                     _cfg.serial.c_str(), rec.id.c_str(), fr.name.c_str(),
                     fv.printer_model.length() ? fv.printer_model.c_str() : "*",
                     fv.nozzle_diameter,
                     k0, v0,
                     (int)fv.nozzle_temp_initial_layer, (int)fv.nozzle_temp_print,
                     (unsigned)fv.extruder_variants.size());
            } else {
                dlog("Bambu", "%s spool %s -> filament '%s' (no variant for %s/%.1fmm)",
                     _cfg.serial.c_str(), rec.id.c_str(), fr.name.c_str(),
                     _state.model_code.length() ? _state.model_code.c_str() : "?",
                     n);
            }
        }
    }
    // Push priority: prefer the spool's own slicer_filament (set by the
    // last AMS auto-import for this physical spool), fall back to the
    // linked FilamentRecord's filament_id (set by the user via the
    // dashboard's "Link to filament" affordance on an unmatched AMS
    // slot, or by a future cloud-sync that carries the field). Empty
    // string is allowed — the printer just keeps whatever idx it
    // already has bound to the slot.
    String trayInfoIdx = filamentDbFilamentId.length() ? filamentDbFilamentId
                                                       : rec.slicer_filament;

    // Bambu expects RGBA. Pad RRGGBB → RRGGBBFF (fully opaque) if the
    // record only stored six hex chars, which is the SpoolHard
    // convention. Uppercase the whole string — Bambu's MQTT parser
    // accepts our mixed-case "ffde0aFF" silently but then drops it
    // back to "000000FF" in the next AMS report (we end up sending
    // material+tray_info_idx successfully but the colour reverts to
    // black). Uppercase RGBA matches what Bambu Studio sends and gets
    // honoured in the printer state.
    String color = rec.color_code;
    if (color.length() == 6) color += "FF";
    if (color.isEmpty())     color  = "FFFFFFFF";
    color.toUpperCase();

    JsonDocument doc;
    JsonObject print = doc["print"].to<JsonObject>();
    print["command"]         = "ams_filament_setting";
    if (ams_unit == 254) {
        // External tray, Bambu Studio addressing: ams_id = virtual-tray id
        // (255 main / 254 deputy on vir_slot printers; 255 for legacy
        // vt_tray), tray_id = 254, slot_id = 0.
        print["ams_id"]      = _state.vt_is_vir_slot ? _state.vt_wire_id : 255;
        print["tray_id"]     = 254;
        print["slot_id"]     = 0;
    } else {
        print["ams_id"]      = ams_unit;
        print["tray_id"]     = slot_id;       // within-AMS slot (newer firmware variant)
        print["slot_id"]     = slot_id;
    }
    print["tray_info_idx"]   = trayInfoIdx;  // may be "" — printer keeps old idx
    print["tray_color"]      = color;
    print["nozzle_temp_min"] = tmin;
    print["nozzle_temp_max"] = tmax;
    print["tray_type"]       = rec.material_type;
    print["sequence_id"]     = _nextSeq();

    size_t len = 0;
    bool ok = _publishPrint(doc, &len);
    dlog("Bambu", "%s ams_filament_setting AMS=%d slot=%d %s %s %u-%u°C "
                  "pub=%s%s len=%u heap=%u",
         _cfg.serial.c_str(), ams_unit, slot_id,
         rec.material_type.c_str(), color.c_str(), tmin, tmax,
         ok ? "ok" : "FAIL", _state.last_cmd_signed ? " signed" : "", (unsigned)len,
         (unsigned)ESP.getFreeHeap());
}

// ----------------------------------------------------------------------------
// M3.4/3.5 — FTP + ZIP + gcode analyzer orchestration.
//
// Bambu stores the current print job in /cache/<name>.3mf on the printer's
// FTPS server. We stream just the plate gcode entry into the analyzer
// without landing the full 3MF on flash — the userfs partition is only
// 7 MB and Bambu jobs easily exceed that. The workflow:
//
//   1. FTP connect + SIZE.
//   2. Fetch the last ~64 KB to locate the EOCD → central directory offset.
//   3. Fetch the central directory, find the first *.gcode entry.
//   4. Fetch its local-header to resolve the actual data offset (variable
//      because of extra-field padding).
//   5. Range-read compressed_size bytes; for stored (method=0) entries
//      they go straight to the analyzer, for deflate (method=8) they
//      are piped through ROM-miniz tinfl_decompress with a 32 KiB
//      sliding dict in PSRAM and the inflated bytes feed the analyzer.
// ----------------------------------------------------------------------------

static IPAddress _parseIp(const String& s) {
    IPAddress ip;
    if (!ip.fromString(s)) return IPAddress(0,0,0,0);
    return ip;
}

// Pull the filename out of one BusyBox-style `ls -l` line. Bambu's FTPS
// emits e.g. `-rw-r--r-- 1 root root 12345 Jan 1 00:00 Some Job.3mf`
// — the filename is everything after column 8. Bare-name listings
// (no spaces) just pass through. Returns "" on lines we can't parse.
static String _ftpListName(const String& raw) {
    String line = raw; line.trim();
    if (!line.length()) return "";
    // Heuristic: if the line has no spaces it's already a bare name.
    if (line.indexOf(' ') < 0) return line;
    // Walk past 8 whitespace-separated tokens (perms, links, owner,
    // group, size, mon, day, time/year), then the rest is the name —
    // which may itself contain spaces, so we can't just `lastIndexOf`.
    int idx = 0, tokens = 0;
    while (idx < (int)line.length() && tokens < 8) {
        while (idx < (int)line.length() && line[idx] != ' ') idx++;
        while (idx < (int)line.length() && line[idx] == ' ') idx++;
        tokens++;
    }
    if (idx >= (int)line.length()) {
        // Fallback for non-`-l` formats (NLST returns bare names too).
        int sp = line.lastIndexOf(' ');
        return (sp >= 0) ? line.substring(sp + 1) : line;
    }
    String name = line.substring(idx);
    name.trim();
    return name;
}

// List `dir` and return the most plausible *.3mf match for `hint` — the
// MQTT subtask_name when we have one. Matching is fuzzy: we lowercase
// both sides, treat spaces/underscores/dashes/parens as the same
// character, AND substitute Bambu's filename encoding for filename-
// illegal chars in the hint ("/" → "2f", etc.). The encoding step is
// load-bearing: subtask_name comes from MQTT in raw printable form,
// while the on-disk filename in /cache replaces FAT-illegal chars with
// their two-hex-digit equivalent (no leading "%"). Without it, a
// subtask like "Standard / Large (...)" never matches the on-disk
// "Standard 2f Large (...).gcode.3mf" and the caller silently falls
// back to a wrong file. (The fallback used to pick the listing's last
// *.3mf — that was alphabetic, not chronological, and routinely picked
// a stale, unrelated job. We now refuse to guess when ambiguous.)
static String _normalizeForMatch(const String& s) {
    String out; out.reserve(s.length() + 8);
    for (size_t i = 0; i < s.length(); ++i) {
        char c = s[i];
        if (c >= 'A' && c <= 'Z') c += 32;
        // Bambu encodes FAT-illegal chars as their lowercase hex pair
        // (no "%" prefix) when committing to /cache. Mirror that on
        // the hint side so `indexOf` hits.
        switch (c) {
            case '/':  out += "2f"; continue;
            case '\\': out += "5c"; continue;
            case ':':  out += "3a"; continue;
            case '*':  out += "2a"; continue;
            case '?':  out += "3f"; continue;
            case '"':  out += "22"; continue;
            case '<':  out += "3c"; continue;
            case '>':  out += "3e"; continue;
            case '|':  out += "7c"; continue;
        }
        if (c == ' ' || c == '_' || c == '-' || c == '(' || c == ')') c = '_';
        out += c;
    }
    return out;
}
static String _bestThreeMfIn(PrinterFtp& ftp, const String& dir, const String& hint) {
    std::vector<String> lines;
    if (!ftp.listDir(dir, lines)) {
        dlog("ftp", "listDir(%s) failed: %s", dir.c_str(), ftp.lastError().c_str());
        return "";
    }
    dlog("ftp", "listDir(%s) returned %u entries", dir.c_str(), (unsigned)lines.size());
    String soleThreeMf;       // only meaningful when threeMfCount == 1
    int    threeMfCount = 0;
    String best;
    String hintLower = _normalizeForMatch(hint);
    if (hintLower.endsWith(".3mf")) hintLower = hintLower.substring(0, hintLower.length() - 4);
    for (const String& raw : lines) {
        String name = _ftpListName(raw);
        if (name.length() < 5) continue;
        String lower = name; lower.toLowerCase();
        if (!lower.endsWith(".3mf")) continue;
        ++threeMfCount;
        if (threeMfCount == 1) soleThreeMf = name;
        if (hintLower.length()) {
            String norm = _normalizeForMatch(name);
            if (norm.endsWith(".3mf")) norm = norm.substring(0, norm.length() - 4);
            if (norm == hintLower || norm.indexOf(hintLower) >= 0 ||
                hintLower.indexOf(norm) >= 0) {
                best = name;
                dlog("ftp", "matched %s ~ %s", hint.c_str(), name.c_str());
            }
        }
    }
    // Fallback: with exactly one *.3mf in the listing, no ambiguity is
    // possible — use it. With multiple, refuse to guess: silently
    // picking the alphabetically-last entry routinely billed unrelated
    // prior prints to whichever spool the slicer's filament_id matched.
    if (!best.length() && threeMfCount == 1) {
        dlog("ftp", "no fuzzy match for '%s' — only one *.3mf in %s, using '%s'",
             hint.c_str(), dir.c_str(), soleThreeMf.c_str());
        best = soleThreeMf;
    } else if (!best.length() && threeMfCount > 1) {
        dlog("ftp", "no fuzzy match for '%s' in %s (%d *.3mf candidates) — refusing to guess",
             hint.c_str(), dir.c_str(), threeMfCount);
    }
    if (!best.length()) return "";
    return dir.endsWith("/") ? (dir + best) : (dir + "/" + best);
}

std::atomic<bool> g_analysisInflatePsram{true};

// ---------------------------------------------------------------------------
// 3MF extras for the print history: the plate preview PNGs and the slicer's
// estimates (Metadata/slice_info.config). Small entries only; everything in
// PSRAM; fetched over the analysis' open FTPS session.

// Read one ZIP entry into a PSRAM buffer, inflating method 8. Returns
// nullptr (and logs) on any failure or when the entry exceeds `maxOut`.
// Caller frees with heap_caps_free. The buffer gets a trailing NUL (not
// counted in outLen) so text entries can be parsed in place.
static uint8_t* _fetchZipEntry(PrinterFtp& ftp, const String& path,
                               const ZipReader::Entry& e, size_t maxOut,
                               size_t& outLen) {
    outLen = 0;
    if (e.uncompressed_size == 0 || e.uncompressed_size > maxOut) return nullptr;
    if (e.method != 0 && e.method != 8) return nullptr;
    uint8_t lhdr[64];
    if (!ftp.retrieveInto(path, e.local_header_offset, sizeof(lhdr), lhdr)) return nullptr;
    uint16_t nl = 0, xl = 0;
    if (!ZipReader::parseLocalHeader(lhdr, sizeof(lhdr), nl, xl)) return nullptr;
    const uint32_t off = e.local_header_offset + 30 + nl + xl;
    uint8_t* comp = (uint8_t*)heap_caps_malloc(e.compressed_size + 1,
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!comp) return nullptr;
    if (!ftp.retrieveInto(path, off, e.compressed_size, comp)) {
        heap_caps_free(comp);
        return nullptr;
    }
    if (e.method == 0) {
        comp[e.compressed_size] = 0;
        outLen = e.compressed_size;
        return comp;
    }
    uint8_t* out = (uint8_t*)heap_caps_malloc(e.uncompressed_size + 1,
                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    auto* dec = (tinfl_decompressor*)heap_caps_malloc(sizeof(tinfl_decompressor),
                                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!out || !dec) {
        if (out) heap_caps_free(out);
        if (dec) heap_caps_free(dec);
        heap_caps_free(comp);
        return nullptr;
    }
    tinfl_init(dec);
    size_t inLen = e.compressed_size, outN = e.uncompressed_size;
    tinfl_status st = tinfl_decompress(dec, comp, &inLen, out, out, &outN,
                                       TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    heap_caps_free(dec);
    heap_caps_free(comp);
    if (st != TINFL_STATUS_DONE) {
        heap_caps_free(out);
        return nullptr;
    }
    out[outN] = 0;
    outLen = outN;
    return out;
}

// Value of the XML attribute `attr="..."` within [from, to). Returns false
// when absent.
static bool _xmlAttr(const char* from, const char* to, const char* attr, String& val) {
    char key[24];
    snprintf(key, sizeof(key), " %s=\"", attr);
    const char* p = strstr(from, key);
    if (!p || p >= to) return false;
    p += strlen(key);
    const char* q = strchr(p, '"');
    if (!q || q > to) return false;
    val = String(p).substring(0, q - p);
    return true;
}

// slice_info.config -> est_s / est_g / per-tool used_g. Filament ids are
// 1-based slicer filament numbers, i.e. tool T(id-1).
static void _parseSliceInfo(const char* xml, GcodeAnalysis& a, float slicer_g[16]) {
    String v;
    const char* end = xml + strlen(xml);
    const char* p = strstr(xml, "key=\"prediction\"");
    if (p) {
        const char* eol = strchr(p, '>');
        if (eol && _xmlAttr(p - 1, eol, "value", v)) a.est_s = v.toInt();
    }
    p = strstr(xml, "key=\"weight\"");
    if (p) {
        const char* eol = strchr(p, '>');
        if (eol && _xmlAttr(p - 1, eol, "value", v)) a.est_g = v.toFloat();
    }
    for (p = strstr(xml, "<filament "); p; p = strstr(p + 1, "<filament ")) {
        const char* eol = strchr(p, '>');
        if (!eol) eol = end;
        String id, g;
        if (_xmlAttr(p, eol, "id", id) && _xmlAttr(p, eol, "used_g", g)) {
            int t = id.toInt() - 1;
            if (t >= 0 && t < 16) slicer_g[t] = g.toFloat();
        }
    }
}

bool BambuPrinter::analyseRemote(const String& requestedPath) {
    if (_analysisInProgress) {
        _lastAnalysis.error = "analysis already in progress";
        return false;
    }
    _analysisInProgress = true;

    // Work directly on `_lastAnalysis` rather than a stack-local
    // GcodeAnalysis: the struct now contains a 101×16 float table
    // (~6.4 KiB) and a second local copy would burn the analyse-task's
    // stack twice over (paired with the ~6.4 KiB analyzer struct below).
    // The web /analysis endpoint reads _analysisInProgress first, so it
    // sees "still running" for the whole window we're mutating these
    // fields — no torn reads in practice.
    // reset() zeroes in place so we don't materialise the ~6.5 KiB
    // GcodeAnalysis temporary on this task's stack.
    GcodeAnalysis& result = _lastAnalysis;
    result.reset();
    result.started_ms = millis();
    _inflateStats = InflateStats{};   // small POD (<100 B)
    _inflateStats.requested_psram = g_analysisInflatePsram.load();
    _inflateStats.free_int_start  = _inflateStats.free_int_min =
        (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    const uint32_t statT0 = millis();
    uint32_t streamT0 = 0;
    // Surface the resolved path below; if requestedPath was empty we
    // overwrite this once we know what we're actually fetching.
    result.path       = requestedPath;

    auto fail = [&](const String& why) -> bool {
        result.finished_ms  = millis();
        _inflateStats.valid = true;
        _inflateStats.ok    = false;
        _inflateStats.total_ms = result.finished_ms - statT0;
        dlog("inflate", "%s analysis FAILED after %u ms (%s)", _cfg.serial.c_str(),
             (unsigned)_inflateStats.total_ms, why.c_str());
        result.error        = why;
        result.valid        = false;
        _analysisInProgress = false;
        Serial.printf("[Bambu %s] analysis failed: %s\n",
                      _cfg.serial.c_str(), why.c_str());
        // Memory-pressure failures (TLS context couldn't be allocated)
        // are almost always transient — the print just started and MQTT
        // is still in its post-connect burst. Schedule a retry from the
        // main loop, with backoff, up to a generous cap.
        if (why.indexOf("Memory allocation") >= 0 ||
            why.indexOf("analyzer alloc")    >= 0) {
            if (_analysisAttempts < 8) {
                uint32_t backoff_ms = 8000UL * (1 + _analysisAttempts);
                _analysisNextRetryAt = millis() + backoff_ms;
                Serial.printf("[Bambu %s] scheduling analyse retry #%u in %lus\n",
                              _cfg.serial.c_str(),
                              (unsigned)(_analysisAttempts + 1),
                              (unsigned long)(backoff_ms / 1000));
            }
        }
        return false;
    };

    if (_cfg.ip.isEmpty() || _cfg.access_code.isEmpty()) return fail("no ip/access_code");

    IPAddress ip = _parseIp(_cfg.ip);
    PrinterFtp ftp;
    // Bambu's FTPS server cert has CN=<serial>; without matching SNI it
    // handshakes but silently drops post-banner commands. See printer_ftp.cpp.
    if (!ftp.connect(ip, _cfg.access_code, _cfg.serial)) {
        return fail("ftp connect: " + ftp.lastError());
    }

    // Resolve the actual 3MF path. Two modes:
    //   - Caller supplied a path (web FTP-debug flow): use it verbatim.
    //   - Auto-resolve: walk a candidate ladder built from MQTT
    //     subtask_name + gcode_file with .3mf and .gcode.3mf suffixes,
    //     under both /cache/ (cloud/MakerWorld convention) and / (LAN
    //     convention). SIZE-test each — control-channel only, so this
    //     works even when Bambu's PASV data port refuses connections
    //     (which it sometimes does on H2D — see ha-bambulab #1520 and
    //     the data-channel notes in printer_ftp.cpp). The mapping
    //     here mirrors ha-bambulab's `_attempt_ftp_download` ladder.
    String path = requestedPath;
    int32_t total = -1;
    if (path.length()) {
        total = ftp.size(path);
    } else {
        std::vector<String> candidates;
        // Encode the FAT-illegal chars Bambu rewrites on disk (e.g. "/"
        // → "2f") so subtask_name "Standard / Large (...)" lines up with
        // the on-disk filename "Standard 2f Large (...).gcode.3mf". Names
        // without any illegal chars are unchanged. Mirrors the encoding
        // table in _normalizeForMatch.
        auto encodeFilename = [](const String& in) -> String {
            String out; out.reserve(in.length() + 8);
            for (size_t i = 0; i < in.length(); ++i) {
                char c = in[i];
                switch (c) {
                    case '/':  out += "2f"; continue;
                    case '\\': out += "5c"; continue;
                    case ':':  out += "3a"; continue;
                    case '*':  out += "2a"; continue;
                    case '?':  out += "3f"; continue;
                    case '"':  out += "22"; continue;
                    case '<':  out += "3c"; continue;
                    case '>':  out += "3e"; continue;
                    case '|':  out += "7c"; continue;
                }
                out += c;
            }
            return out;
        };
        auto addCandidates = [&candidates, &encodeFilename](const String& nameRaw) {
            if (!nameRaw.length()) return;
            String name = nameRaw;
            // gcode_file is a ramdisk path on X1 LAN prints — not FTP-
            // reachable, so skip anything containing /data/ or Metadata.
            if (name.indexOf("/data/") >= 0 || name.indexOf("Metadata") >= 0) return;
            // If it already has a path prefix, try it as-is too.
            if (name.startsWith("/")) {
                candidates.push_back(name);
                int slash = name.lastIndexOf('/');
                name = name.substring(slash + 1);
            }
            // Bambu's filename encoding for FAT-illegal chars. If the
            // basename has none, encoded == name (no extra probes).
            String encoded = encodeFilename(name);
            // Two suffix conventions and two search dirs (/cache then /).
            // ha-bambulab finds the LAN-print variant lives under /cache
            // with the ".gcode.3mf" suffix, while cloud/MakerWorld uses
            // ".3mf" only. Try the no-suffix variant when the field
            // already ends in ".3mf" so we don't accidentally double it.
            const char* dirs[] = {"/cache/", "/"};
            // Push (raw, encoded) variants per dir. When name has no
            // illegal chars they're identical and the SIZE probe just
            // hits cache twice; cheap relative to the listing fallback.
            String variants[2] = { name, encoded };
            int variant_count = (encoded == name) ? 1 : 2;
            for (const char* dir : dirs) {
                for (int v = 0; v < variant_count; ++v) {
                    const String& nm = variants[v];
                    if (nm.endsWith(".3mf")) {
                        candidates.push_back(String(dir) + nm);
                    } else if (nm.endsWith(".gcode")) {
                        // Already a raw-gcode filename — try as-is.
                        candidates.push_back(String(dir) + nm);
                    } else {
                        // Some H2D firmwares store the active job as a raw
                        // .gcode (no 3MF wrapper) — `<name>_plate_<N>.gcode`
                        // under /cache. Try those first since they're far
                        // more common in practice on this firmware than
                        // the .3mf variants. Also keep the .3mf candidates
                        // for cloud/MakerWorld jobs.
                        candidates.push_back(String(dir) + nm + "_plate_1.gcode");
                        candidates.push_back(String(dir) + nm + "_plate_2.gcode");
                        candidates.push_back(String(dir) + nm + ".gcode");
                        candidates.push_back(String(dir) + nm + ".3mf");
                        candidates.push_back(String(dir) + nm + ".gcode.3mf");
                    }
                }
            }
        };
        addCandidates(_state.subtask_name);
        if (_state.gcode_file.length() && _state.gcode_file != _state.subtask_name) {
            addCandidates(_state.gcode_file);
        }
        // Two-pass scan: first accept only sz > 0 (the happy case where
        // SIZE reports the real length); then accept sz == 0 (Bambu
        // sometimes under-reports SIZE for in-progress or just-finished
        // prints — the file is there and RETR returns bytes anyway, so
        // we'd rather try than give up early).
        String zeroFallback;
        for (const String& c : candidates) {
            int32_t sz = ftp.size(c);
            dlog("ftp", "SIZE %s -> %ld", c.c_str(), (long)sz);
            if (sz > 0) { path = c; total = sz; break; }
            if (sz == 0 && !zeroFallback.length()) zeroFallback = c;
        }
        if (total <= 0 && zeroFallback.length()) {
            path = zeroFallback;
            total = 0;
            dlog("ftp", "all SIZE>0 attempts missed; trying %s with size=0",
                 path.c_str());
        }
        // Last-ditch: try listing /cache (works on the rare days the
        // PASV data port plays nice). We don't gate the candidate scan
        // behind this because LIST is exactly the operation that's been
        // failing — but if it IS up, picking the best match here beats
        // a confusing "could not find any of N candidates" error.
        if (total < 0) {
            String listed = _bestThreeMfIn(ftp, "/cache", _state.subtask_name);
            if (listed.length()) {
                int32_t sz = ftp.size(listed);
                dlog("ftp", "listing pick SIZE %s -> %ld", listed.c_str(), (long)sz);
                if (sz >= 0) { path = listed; total = sz; }
            }
        }
    }
    result.path = path;
    if (total < 0) {
        ftp.quit();
        if (!path.length()) {
            return fail("no current job: subtask_name+gcode_file both empty, listing failed");
        }
        return fail("SIZE failed for " + path);
    }
    // Pre-compute the byte range we'll feed into the analyzer below.
    // Two cases — Bambu prints can land on disk as either a ZIP-wrapped
    // 3MF (which we have to parse to find the gcode entry) or a raw
    // `.gcode` file (just stream + feed). Detection is purely by the
    // resolved path's extension.
    bool is_raw_gcode = path.endsWith(".gcode");

    uint32_t data_offset      = 0;
    uint32_t data_length      = 0;   // 0 means "stream until EOF" (raw)
    uint16_t data_method      = 0;   // 0=stored, 8=deflate (only set on .3mf path)
    // Print-history extras from the 3MF (see _fetchZipEntry).
    float    sliceG[16];
    for (float& g : sliceG) g = -1.f;
    uint8_t* pvBuf[2] = {nullptr, nullptr};
    size_t   pvLen[2] = {0, 0};
    struct PvGuard {
        uint8_t** b;
        ~PvGuard() { for (int i = 0; i < 2; ++i) if (b[i]) heap_caps_free(b[i]); }
    } pv_guard{pvBuf};

    if (!is_raw_gcode) {
        // ── ZIP-wrapped 3MF path ─────────────────────────────────
        // Grab the trailing EOCD window. ZIP's EOCD record is 22 fixed
        // bytes plus up to 65535 bytes of comment; Bambu's 3mf never
        // sets a ZIP comment, so 4 KiB is ample. Allocate from PSRAM —
        // internal DRAM is the scarce resource (mbedTLS handshake
        // context for the FTPS data channel, transient JsonDocument
        // for concurrent MQTT pushalls), and 4 KiB / cd_size is just
        // raw bytes we'll memscan once.
        uint32_t eocd_window = (total > 0 && (uint32_t)total < 4096) ? (uint32_t)total : 4096;
        uint32_t eocd_start = 0;
        uint8_t* eocdBuf = (uint8_t*)heap_caps_malloc(eocd_window,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!eocdBuf) { ftp.quit(); return fail("eocd buffer alloc failed"); }
        struct PsBufGuard { uint8_t* p; ~PsBufGuard() { if (p) heap_caps_free(p); } };
        PsBufGuard eocd_guard{eocdBuf};
        if (total > 0) {
            eocd_start = total - eocd_window;
            if (!ftp.retrieveInto(path, eocd_start, eocd_window, eocdBuf)) {
                ftp.quit();
                return fail("eocd fetch: " + ftp.lastError());
            }
        } else {
            // SIZE returned 0 but the file exists (Bambu's H2D firmware
            // does this for the active print's 3MF). RETR still streams
            // the real bytes — pull them all and keep the trailing
            // eocd_window for the EOCD parse below.
            uint32_t streamed = 0, tailGot = 0;
            if (!ftp.retrieveTrailing(path, eocd_window, eocdBuf,
                                      &streamed, &tailGot)) {
                ftp.quit();
                return fail("trailing fetch: " + ftp.lastError());
            }
            if (streamed == 0) {
                ftp.quit();
                return fail("file empty for " + path +
                            " (SIZE 0 + RETR returned no bytes); "
                            "cache may have been rotated post-finish — "
                            "retry while gcode_state is RUNNING");
            }
            total       = (int32_t)streamed;
            eocd_window = tailGot;
            eocd_start  = streamed - tailGot;
            dlog("ftp", "trailing-stream got %u bytes; tail %u from offset %u",
                 (unsigned)streamed, (unsigned)tailGot, (unsigned)eocd_start);
        }

        uint32_t cd_offset = 0, cd_size = 0;
        uint16_t entry_count = 0;
        if (!ZipReader::parseEOCD(eocdBuf, eocd_window, cd_offset, cd_size, entry_count)) {
            ftp.quit();
            return fail("EOCD not found");
        }

        uint8_t* cdBuf = (uint8_t*)heap_caps_malloc(cd_size,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!cdBuf) { ftp.quit(); return fail("cd buffer alloc failed"); }
        PsBufGuard cd_guard{cdBuf};
        if (!ftp.retrieveInto(path, cd_offset, cd_size, cdBuf)) {
            ftp.quit();
            return fail("cd fetch: " + ftp.lastError());
        }

        auto entries = ZipReader::parseCentralDirectory(cdBuf, cd_size, entry_count);
        // Pick the first .gcode entry. Bambu's layout puts plate_<n>.gcode under
        // Metadata/ or directly at the root depending on slicer version.
        ZipReader::Entry gcode;
        bool found = false;
        for (auto& e : entries) {
            if (e.name.endsWith(".gcode")) { gcode = e; found = true; break; }
        }
        if (!found) { ftp.quit(); return fail("no .gcode entry"); }
        // Bambu's slicer ships some 3MFs with the gcode entry stored
        // (method=0) and others deflate-compressed (method=8). Both
        // are handled below; anything else (bzip2, etc.) we don't.
        if (gcode.method != 0 && gcode.method != 8) {
            ftp.quit();
            return fail("gcode entry has unsupported compression method=" +
                        String(gcode.method));
        }
        data_method = gcode.method;

        // History extras: plate number from "Metadata/plate_<N>.gcode",
        // the matching preview PNGs and slice_info.config. All optional;
        // a failure here never fails the analysis.
        {
            int pAt = gcode.name.lastIndexOf("plate_");
            int dot = gcode.name.lastIndexOf('.');
            if (pAt >= 0 && dot > pAt + 6) {
                result.plate = gcode.name.substring(pAt + 6, dot).toInt();
            }
            const int plate = result.plate > 0 ? result.plate : 1;
            const String pv[2] = {
                "Metadata/plate_" + String(plate) + ".png",
                "Metadata/plate_" + String(plate) + "_small.png",
            };
            for (auto& e : entries) {
                for (int k = 0; k < 2; ++k) {
                    if (!pvBuf[k] && e.name == pv[k]) {
                        pvBuf[k] = _fetchZipEntry(ftp, path, e, 128 * 1024, pvLen[k]);
                    }
                }
                if (e.name == "Metadata/slice_info.config") {
                    size_t n = 0;
                    uint8_t* xml = _fetchZipEntry(ftp, path, e, 32 * 1024, n);
                    if (xml) {
                        _parseSliceInfo((const char*)xml, result, sliceG);
                        heap_caps_free(xml);
                    }
                }
            }
            dlog("history", "%s 3mf extras: plate %d preview %u/%u B, est %lds %.2fg",
                 _cfg.serial.c_str(), result.plate, (unsigned)pvLen[0],
                 (unsigned)pvLen[1], (long)result.est_s, result.est_g);
        }

        // Resolve local-header → data offset. Bambu often inserts an extra field
        // so compressed data doesn't start at local_header_offset + 30 + name_len.
        uint8_t lhdr[64];
        if (!ftp.retrieveInto(path, gcode.local_header_offset, sizeof(lhdr), lhdr)) {
            ftp.quit();
            return fail("local header fetch: " + ftp.lastError());
        }
        uint16_t name_len = 0, extra_len = 0;
        if (!ZipReader::parseLocalHeader(lhdr, sizeof(lhdr), name_len, extra_len)) {
            ftp.quit();
            return fail("local header parse");
        }
        data_offset = gcode.local_header_offset + 30 + name_len + extra_len;
        data_length = gcode.compressed_size;
    } else {
        // ── Raw .gcode path ─────────────────────────────────────
        // No wrapper — the entire file IS the gcode. data_offset stays
        // at 0; data_length stays at 0 to mean "stream to EOF" since
        // SIZE may be unreliable mid-print on some Bambu firmwares.
        dlog("ftp", "raw gcode path — skipping ZIP walk for %s", path.c_str());
    }

    // Seed per-tool densities so mm → grams conversion uses the right value
    // per slot. Priority:
    //   1. The mapped SpoolRecord's `density` — set by the filaments-library
    //      picker from Bambu's per-preset `filament_density` property, which
    //      distinguishes e.g. PLA Basic (1.24) from PLA-CF (1.28) and PLA
    //      Silk (1.27). Way more accurate than material-family defaults.
    //   2. Material-family fallback table below — covers the common cases
    //      when no library entry (or no spool at all) is mapped to the slot.
    // GCodeAnalyzer carries a 101×16 float `_mmAtPct` table (~6.4 KiB).
    // Allocate it in PSRAM to keep the analyse-task's internal-DRAM
    // footprint small — the mbedTLS handshake context alone wants ~30 KiB
    // of contiguous internal RAM and will fail with SSL - Memory allocation
    // failed if we've already burned the budget on big locals.
    auto* analyzer_mem = heap_caps_malloc(sizeof(GCodeAnalyzer), MALLOC_CAP_SPIRAM);
    if (!analyzer_mem) return fail("analyzer alloc failed");
    GCodeAnalyzer* analyzer_obj = new (analyzer_mem) GCodeAnalyzer();
    struct AnalyzerGuard {
        GCodeAnalyzer* p;
        ~AnalyzerGuard() { if (p) { p->~GCodeAnalyzer(); heap_caps_free(p); } }
    } analyzer_guard{analyzer_obj};
    GCodeAnalyzer& analyzer = *analyzer_obj;
    // GCodeAnalyzer has no user-declared constructor — its `_diameters[]`
    // and `_densities[]` C arrays are left uninitialised by the default
    // ctor on placement-new into PSRAM. reset() seeds them with the
    // 1.75 mm / 1.24 g/cm³ defaults before we override per-tool below.
    analyzer.reset();
    for (int u = 0; u < _state.ams_count; ++u) {
        for (int t = 0; t < 4; ++t) {
            const AmsTray& tr = _state.ams[u].trays[t];
            int idx = u * 4 + t;
            if (idx >= 16) break;

            float density = 0.f;
            if (tr.mapped_spool_id.length()) {
                SpoolRecord rec;
                if (g_store.findById(tr.mapped_spool_id, rec) && rec.density > 0.f) {
                    density = rec.density;
                }
            }
            if (density <= 0.f) {
                // Family fallback. Keep these in sync with Bambu's
                // resolved `filament_density` defaults.
                density = 1.24f;  // PLA
                if      (tr.tray_type == "ABS")   density = 1.04f;
                else if (tr.tray_type == "PETG")  density = 1.27f;
                else if (tr.tray_type == "PET-CF")density = 1.30f;
                else if (tr.tray_type == "PA")    density = 1.14f;
                else if (tr.tray_type == "PC")    density = 1.20f;
                else if (tr.tray_type == "TPU")   density = 1.21f;
                else if (tr.tray_type == "ASA")   density = 1.07f;
            }
            analyzer.setDensity(idx, density);
        }
    }

    // Stream the gcode bytes through the analyzer.
    //   * Raw .gcode files (data_length == 0): no ZIP wrap, full stream
    //     from byte 0 to EOF.
    //   * Stored .3mf entries (method=0): range-read the slice, feed
    //     verbatim to the analyzer.
    //   * Deflated .3mf entries (method=8): range-read the compressed
    //     slice, pipe each chunk through tinfl_decompress (32 KiB
    //     PSRAM sliding dict + ~11 KiB tinfl_decompressor state) and
    //     feed the decompressed bytes to the analyzer. tinfl handles
    //     output wrap-around for us by returning the per-call written
    //     length; we just have to split the feed across the ring's
    //     wrap point when it occurs.
    // Seed the live progress total so the dashboard can show a percentage.
    // For raw streams we don't know it (data_length=0 → leave 0, frontend
    // shows indeterminate); for ZIP entries this is the gcode entry's
    // (compressed) size — gives us a usable progress bar even for the
    // deflate path since 1 byte in ≈ 1 unit of progress.
    result.progress_total_bytes = data_length;
    bool ok;
    streamT0 = millis();
    if (data_length == 0) {
        ok = ftp.retrieveStream(path, [&](const uint8_t* d, size_t n, size_t total) {
            analyzer.feed(d, n);
            // Per-chunk live snapshot. Floats are aligned 32-bit writes
            // — ESP32-S3 makes those atomic for the web reader, no mutex
            // needed. Cost is ~50 ns of extra accessor calls per ~1 KB
            // chunk: lost in the FTPS+TLS noise. WS dispatch is driven
            // from BambuPrinter::loop() at the gate's 4 Hz rate so the
            // analyzer task isn't burning CPU on serializeAnalysis()
            // calls that broadcastState() would just gate-discard.
            result.progress_bytes = (uint32_t)total;
            result.running_grams  = analyzer.totalGrams();
            result.running_mm     = analyzer.totalMm();
            return true;
        });
    } else if (data_method == 0) {
        uint32_t consumed = 0;
        ok = ftp.retrieveRange(path, data_offset, data_length,
                               [&](const uint8_t* d, size_t n) {
            analyzer.feed(d, n);
            consumed += n;
            result.progress_bytes = consumed;
            result.running_grams  = analyzer.totalGrams();
            result.running_mm     = analyzer.totalMm();
            return true;
        });
    } else {
        // Deflate path. The 32 KiB dict is always PSRAM. The ~11 KiB
        // tinfl_decompressor goes to PSRAM (default, shipped) or internal
        // DRAM per g_analysisInflatePsram (see InflateStats). Internal
        // alloc failure falls back to PSRAM.
        _inflateStats.deflate     = true;
        _inflateStats.decomp_size = sizeof(tinfl_decompressor);
        tinfl_decompressor* inflator = nullptr;
        bool inflatorInternal = false;
        if (!_inflateStats.requested_psram) {
            inflator = (tinfl_decompressor*)heap_caps_malloc(
                sizeof(tinfl_decompressor), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            inflatorInternal = inflator != nullptr;
            _inflateStats.fallback = !inflator;
        }
        if (!inflator) {
            inflator = (tinfl_decompressor*)heap_caps_malloc(
                sizeof(tinfl_decompressor), MALLOC_CAP_SPIRAM);
        }
        _inflateStats.psram = !inflatorInternal;
        auto* dict = (uint8_t*)heap_caps_malloc(
            TINFL_LZ_DICT_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!inflator || !dict) {
            if (inflator) heap_caps_free(inflator);
            if (dict)     heap_caps_free(dict);
            ftp.quit();
            return fail("inflate buffer alloc failed");
        }
        tinfl_init(inflator);
        struct InflateState {
            tinfl_decompressor* inflator;
            uint8_t*            dict;
            size_t              dict_pos;     // next-write cursor in the ring (0..32K-1)
            uint32_t            consumed_in;  // bytes fed in so far (vs data_length)
            uint32_t            total_in;     // == data_length, snapshot for HAS_MORE_INPUT flag
            GCodeAnalyzer*      analyzer;
            bool                ok;
            String              err;
            uint64_t            inflate_us, feed_us, bytes_out;
            uint32_t            free_min;
        } st = { inflator, dict, 0, 0, data_length, &analyzer, true, "",
                 0, 0, 0, _inflateStats.free_int_start };

        ok = ftp.retrieveRange(path, data_offset, data_length,
                               [&st, &result, &analyzer, this](const uint8_t* d, size_t n) {
            const uint8_t* in_ptr = d;
            size_t         in_remain = n;
            st.consumed_in += n;
            // Live progress snapshot. progress_bytes tracks compressed-input
            // bytes against progress_total_bytes (also compressed) so the
            // ratio is meaningful for the bar, even if decompressed size
            // is unknown until we hit DONE. running_grams/mm come from
            // the analyzer's running totals so far.
            result.progress_bytes = st.consumed_in;
            result.running_grams  = analyzer.totalGrams();
            result.running_mm     = analyzer.totalMm();
            {
                uint32_t fi = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
                if (fi < st.free_min) st.free_min = fi;
            }
            // Inner loop: a single FTP chunk may contain bytes that
            // produce multiple output windows (e.g. when the
            // decompressed stream is much larger than the compressed
            // chunk), so call tinfl_decompress until either the input
            // is fully consumed or the inflater says it needs more.
            while (in_remain > 0) {
                size_t in_size  = in_remain;
                size_t out_size = TINFL_LZ_DICT_SIZE - st.dict_pos;
                uint32_t flags = (st.consumed_in < st.total_in)
                                ? TINFL_FLAG_HAS_MORE_INPUT : 0;
                int64_t t0 = esp_timer_get_time();
                tinfl_status status = tinfl_decompress(
                    st.inflator,
                    in_ptr, &in_size,
                    st.dict, st.dict + st.dict_pos, &out_size,
                    flags);
                int64_t t1 = esp_timer_get_time();
                st.inflate_us += (uint64_t)(t1 - t0);
                st.bytes_out  += out_size;

                // Feed the freshly-written window to the analyzer.
                // The dict is treated as a ring; if a single tinfl
                // call's output crossed the end of the buffer the
                // bytes are split into two contiguous slices.
                size_t end = st.dict_pos + out_size;
                if (end <= TINFL_LZ_DICT_SIZE) {
                    if (out_size) st.analyzer->feed(st.dict + st.dict_pos, out_size);
                } else {
                    size_t first = TINFL_LZ_DICT_SIZE - st.dict_pos;
                    st.analyzer->feed(st.dict + st.dict_pos, first);
                    st.analyzer->feed(st.dict, out_size - first);
                }
                st.feed_us += (uint64_t)(esp_timer_get_time() - t1);
                st.dict_pos = (st.dict_pos + out_size) & (TINFL_LZ_DICT_SIZE - 1);

                in_ptr    += in_size;
                in_remain -= in_size;

                if (status == TINFL_STATUS_DONE) return true;        // stop reading
                if (status == TINFL_STATUS_NEEDS_MORE_INPUT) break;  // wait for next chunk
                if (status == TINFL_STATUS_HAS_MORE_OUTPUT) continue; // re-call to flush
                if (status < 0) {
                    st.ok = false;
                    st.err = "tinfl status " + String((int)status);
                    return false;
                }
            }
            return true;
        });
        heap_caps_free(inflator);
        heap_caps_free(dict);
        _inflateStats.inflate_ms   = (uint32_t)(st.inflate_us / 1000);
        _inflateStats.feed_ms      = (uint32_t)(st.feed_us / 1000);
        _inflateStats.bytes_in     = st.consumed_in;
        _inflateStats.bytes_out    = (uint32_t)st.bytes_out;
        _inflateStats.free_int_min = st.free_min;
        if (!st.ok) {
            ftp.quit();
            return fail("inflate: " + st.err);
        }
    }
    // Before tearing the FTP session down, try to fetch the print's
    // `.bbl` companion. Bambu stores it next to each gcode in /cache
    // (~400-byte JSON manifest) and it carries the canonical
    // slicer-idx → AMS-tray-id mapping under the "ams mapping" key —
    // saves us guessing via filament_ids/colour for the common case.
    // Path transform:
    //   /cache/<name>_plate_<N>.gcode  →  /cache/<N>_<name>.gcode.bbl
    std::vector<int> bblAmsMapping;
    {
        String bblPath;
        if (path.endsWith(".gcode")) {
            int slash = path.lastIndexOf('/');
            String dir   = (slash >= 0) ? path.substring(0, slash + 1) : "";
            String fname = (slash >= 0) ? path.substring(slash + 1)    : path;
            int plateAt = fname.lastIndexOf("_plate_");
            if (plateAt > 0) {
                String name   = fname.substring(0, plateAt);
                String suffix = fname.substring(plateAt + 7);   // "<N>.gcode"
                int dot = suffix.indexOf('.');
                if (dot > 0) {
                    String plateNum = suffix.substring(0, dot);
                    bblPath = dir + plateNum + "_" + name + ".gcode.bbl";
                }
            }
        }
        if (bblPath.length()) {
            int32_t bblSize = ftp.size(bblPath);
            // .bbl is always tiny (<2 KB in practice). Cap at 8 KB to
            // protect against unexpected blobs.
            if (bblSize > 0 && bblSize <= 8192) {
                std::vector<uint8_t> bblBuf(bblSize + 1);
                if (ftp.retrieveInto(bblPath, 0, (uint32_t)bblSize, bblBuf.data())) {
                    bblBuf[bblSize] = 0;
                    JsonDocument bblDoc;
                    if (!deserializeJson(bblDoc, (const char*)bblBuf.data())) {
                        JsonArrayConst arr = bblDoc["ams mapping"].as<JsonArrayConst>();
                        if (arr) {
                            for (JsonVariantConst v : arr) bblAmsMapping.push_back(v.as<int>());
                            dlog("ftp", "%s parsed: %d entries", bblPath.c_str(),
                                 (int)bblAmsMapping.size());
                        }
                    }
                }
            } else {
                dlog("ftp", ".bbl skipped: SIZE %ld for %s",
                     (long)bblSize, bblPath.c_str());
            }
        }
    }
    ftp.quit();
    if (!ok) return fail("gcode fetch: " + ftp.lastError());

    analyzer.finalise();

    // Single-tool prints: only one slicer tool has mm > 0, so the printer's
    // `tray_now` (i.e. _state.active_tray) is constant for the entire job and
    // is the ground truth — the user may have manually rerouted to a different
    // AMS slot at print start regardless of what the slicer mapping says.
    // For multi-tool prints active_tray switches mid-print, so we keep the
    // slicer-derived per-tool mapping for those.
    int tools_with_grams = 0;
    for (int i = 0; i < GCodeAnalyzer::MAX_TOOLS; ++i) {
        if (analyzer.tool(i).mm > 0.f) ++tools_with_grams;
    }
    const bool single_tool_print = (tools_with_grams == 1);

    // Helper: resolve a slicer tool-idx → physical AMS tray index.
    //   * Returns 0..15 for an AMS slot, 254 for vt_tray, -1 for unknown.
    //   * Priority for single-tool prints: _state.active_tray → slicer-
    //     derived steps as fallback.
    //   * Priority for multi-tool prints: .bbl `ams mapping` (canonical) →
    //     gcode header filament_ids match → header filament_colour match →
    //     _state.active_tray (last-resort fallback).
    auto resolveTray = [&](int tool_idx) -> int {
        // 0. Single-tool print: trust the printer's currently-feeding slot.
        // Two AMS slots can share the same tray_info_idx (e.g. two spools of
        // the same Bambu PLA), in which case step 2 below would deterministically
        // pick the lower-numbered slot even if the user is feeding from a
        // different one — that's exactly the bug this branch prevents.
        if (single_tool_print) {
            if (_state.active_tray >= 0 && _state.active_tray < 16) {
                return _state.active_tray;
            }
            if (_state.active_tray == 254 && _state.has_vt_tray) return 254;
            // active_tray unknown — fall through to slicer-derived steps.
        }
        // 1. .bbl mapping
        if (tool_idx < (int)bblAmsMapping.size()) {
            int v = bblAmsMapping[tool_idx];
            if (v >= 0) return v;   // -1 means "unused"; fall through to fallbacks
        }
        // 2. filament_ids → tray_info_idx
        const auto& slot = analyzer.slicerSlot(tool_idx);
        if (slot.filament_id.length()) {
            for (int u2 = 0; u2 < _state.ams_count; ++u2) {
                for (int s = 0; s < 4; ++s) {
                    if (_state.ams[u2].trays[s].tray_info_idx == slot.filament_id) {
                        return u2 * 4 + s;
                    }
                }
            }
            if (_state.has_vt_tray && _state.vt_tray.tray_info_idx == slot.filament_id) {
                return 254;
            }
        }
        // 3. filament_colour → tray_color (RGBA prefix-match, case-insensitive)
        if (slot.color_rgb != 0) {
            auto trayMatchesColour = [&](const AmsTray& tr) {
                if (tr.tray_color.length() < 6) return false;
                uint32_t c = (uint32_t)strtoul(
                    tr.tray_color.substring(0, 6).c_str(), nullptr, 16);
                return c == slot.color_rgb;
            };
            for (int u2 = 0; u2 < _state.ams_count; ++u2) {
                for (int s = 0; s < 4; ++s) {
                    if (trayMatchesColour(_state.ams[u2].trays[s])) return u2 * 4 + s;
                }
            }
            if (_state.has_vt_tray && trayMatchesColour(_state.vt_tray)) return 254;
        }
        // 4. Single-tool fallback: whatever the printer says is feeding now.
        if (_state.active_tray >= 0 && _state.active_tray < 16) {
            return _state.active_tray;
        }
        if (_state.active_tray == 254 && _state.has_vt_tray) return 254;
        return -1;
    };

    // Pack results + correlate tools with AMS slots and spool ids for the UI.
    int emitted = 0;
    for (int i = 0; i < GCodeAnalyzer::MAX_TOOLS && emitted < 16; ++i) {
        const auto& u = analyzer.tool(i);
        if (u.mm <= 0.f) continue;
        GcodeAnalysisTool out;
        out.tool_idx = i;
        out.mm       = u.mm;
        out.grams    = u.grams;
        int tray = resolveTray(i);
        if (tray == 254 && _state.has_vt_tray) {
            out.ams_unit = 254;
            out.slot_id  = 0;
            out.spool_id = _state.vt_tray.mapped_spool_id;
            out.material = _state.vt_tray.tray_type;
            out.color    = _state.vt_tray.tray_color;
        } else if (tray >= 0 && tray < 16) {
            int u2 = tray / 4, s = tray % 4;
            if (u2 < _state.ams_count) {
                const AmsTray& tr = _state.ams[u2].trays[s];
                out.ams_unit = u2;
                out.slot_id  = s;
                out.spool_id = tr.mapped_spool_id;
                out.material = tr.tray_type;
                out.color    = tr.tray_color;
            }
        }
        out.slicer_g = sliceG[i];
        result.tools[emitted++] = out;
    }
    result.tool_count   = emitted;
    result.total_mm     = analyzer.totalMm();
    result.total_grams  = analyzer.totalGrams();

    // Copy the per-percent grams lookup so live-consume tracking can report
    // exact filament usage at each progress boundary rather than linearly
    // extrapolating from the total. Indexed by the physical tool number so
    // it matches GcodeAnalysisTool::tool_idx.
    if (analyzer.hasPercentTable()) {
        result.has_pct_table = true;
        for (int p = 0; p <= 100; ++p) {
            for (int t = 0; t < 16; ++t) {
                result.grams_at_pct[p][t] = analyzer.gramsAtPct(p, t);
            }
        }
    }
    result.finished_ms  = millis();
    result.valid        = true;
    _inflateStats.stream_ms = result.finished_ms - streamT0;
    _inflateStats.total_ms  = result.finished_ms - statT0;
    _inflateStats.ok        = true;
    _inflateStats.valid     = true;
    dlog("inflate", "%s analysis ok: total=%ums stream=%ums inflate=%ums feed=%ums "
         "in=%u out=%u deflate=%d decomp=%s%s(%uB) free_int start=%u min=%u",
         _cfg.serial.c_str(), (unsigned)_inflateStats.total_ms,
         (unsigned)_inflateStats.stream_ms, (unsigned)_inflateStats.inflate_ms,
         (unsigned)_inflateStats.feed_ms, (unsigned)_inflateStats.bytes_in,
         (unsigned)_inflateStats.bytes_out, (int)_inflateStats.deflate,
         _inflateStats.psram ? "psram" : "internal",
         _inflateStats.fallback ? "(fallback)" : "",
         (unsigned)_inflateStats.decomp_size,
         (unsigned)_inflateStats.free_int_start, (unsigned)_inflateStats.free_int_min);
    // Hand the previews to loopTask (_jobTick writes them to the history
    // directory). Swap under the spinlock, free the displaced ones outside.
    {
        uint8_t* old[2];
        portENTER_CRITICAL(&_pvMux);
        for (int k = 0; k < 2; ++k) {
            old[k]    = _pvBuf[k];
            _pvBuf[k] = pvBuf[k];
            _pvLen[k] = pvLen[k];
            pvBuf[k]  = nullptr;     // ownership moved; PvGuard frees nothing
        }
        portEXIT_CRITICAL(&_pvMux);
        for (int k = 0; k < 2; ++k) if (old[k]) heap_caps_free(old[k]);
    }
    // `result` is already a reference to `_lastAnalysis`, so no copy needed.
    _analysisInProgress = false;
    // Final push — `valid=true` now, in_progress=false. The rate-limit
    // gate could swallow this if a recent in_progress push consumed the
    // 250 ms slot. Use the forced-push variant to guarantee delivery.
    g_web.pushPrinterAnalysisForce(*this);

    Serial.printf("[Bambu %s] analysis ok: %d tools, total %.1fg%s\n",
                  _cfg.serial.c_str(), emitted, result.total_grams,
                  result.has_pct_table ? " [M73 table]" : " [no M73 — linear]");

    // Forward the per-tool breakdown to the scale so it can update its own
    // consumption bookkeeping for trays mapped to local spools. Gated on the
    // per-printer track_print_consume flag.
    if (_cfg.track_print_consume) {
        JsonDocument tools;
        JsonArray arr = tools.to<JsonArray>();
        for (int i = 0; i < result.tool_count; ++i) {
            const auto& t = result.tools[i];
            JsonObject row = arr.add<JsonObject>();
            row["tool_idx"] = t.tool_idx;
            row["grams"]    = t.grams;
            row["spool_id"] = t.spool_id;
            row["material"] = t.material;
        }
        g_scale.pushGcodeAnalysis(_cfg.serial, result.total_grams, tools);
    }
    return true;
}

// ----------------------------------------------------------------------------
// Live print-consume tracking.
//
// Flow:
//   1. gcode_state goes IDLE/PREPARE → RUNNING:
//      - Clear _analysisCommitted so a new print's totals can be committed.
//      - If track_print_consume is on, spawn a background FreeRTOS task that
//        runs analyseRemote(). We can't block MQTT's parsing loop with the
//        FTP+ZIP fetch, so it goes on core 0 just like the manual trigger.
//   2. gcode_state goes RUNNING/PAUSE → FINISH (or IDLE/FAILED):
//      - If a valid analysis exists and we haven't already, commit per-tool
//        grams into each mapped spool's consumed_since_add and
//        consumed_since_weight and persist. weight_current is NOT touched —
//        that field is reserved for actual weighings from the scale.
// ----------------------------------------------------------------------------

static bool _isActiveGcodeState(const String& s) {
    return s == "RUNNING" || s == "PAUSE";
}

static bool _isTerminalGcodeState(const String& s) {
    // "IDLE" on its own isn't terminal (it's the at-rest state), but a
    // transition FROM an active state INTO IDLE means the print ended
    // without hitting FINISH (e.g. user-stopped). Treat those as terminal.
    return s == "FINISH" || s == "FAILED" || s == "IDLE";
}

struct AnalyseTaskCtx {
    BambuPrinter* printer;
    String        path;
};

static void _analyseTaskTrampoline(void* arg) {
    auto* ctx = static_cast<AnalyseTaskCtx*>(arg);
    ctx->printer->analyseRemote(ctx->path);
    delete ctx;
    s_analyseSlot.busy = false;   // safe no-op when running on internal stack
    vTaskDelete(nullptr);
}

// Minimum free INTERNAL DRAM required before launching gcode analysis.
// The analyzer's own big buffers are PSRAM-backed, but the analysis runs
// FTPS (TLS control + data channels) concurrently with the live MQTT-TLS
// link and WS pushes — and lwIP pbufs, mbedtls per-record working memory,
// and transient Strings all need internal DRAM. Mid-print that working set
// has been observed driving free internal DRAM to ~5 KB and OOM-panicking
// (which then triggers a boot rollback). Gating here turns that crash into
// a deferral: the existing 30 s retry loop picks it up once DRAM recovers.
// Idle free internal is ~50 KB; 38 KB leaves room for the analysis working
// set without firing on normal fluctuation.
static constexpr size_t ANALYSIS_MIN_FREE_INTERNAL = 38 * 1024;

bool BambuPrinter::startAnalyseTask(const String& path) {
    size_t freeInternal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    // The decompressor counts against the gate only when it will live in
    // internal DRAM (g_analysisInflatePsram == false).
    const size_t gateNeed = ANALYSIS_MIN_FREE_INTERNAL +
        (g_analysisInflatePsram.load() ? 0 : sizeof(tinfl_decompressor));
    if (freeInternal < gateNeed) {
        // Defer rather than risk an OOM-panic. Arm the retry directly so the
        // RUNNING-edge auto-trigger (which doesn't re-arm on its own) still
        // gets picked up by _maybeRetryAnalysis once memory frees up.
        _analysisNextRetryAt = millis() + 30000;
        dlog("Bambu", "%s analysis deferred — free internal DRAM %u < %u, retry in 30s",
             _cfg.serial.c_str(), (unsigned)freeInternal,
             (unsigned)gateNeed);
        return false;
    }
    auto* ctx = new AnalyseTaskCtx{this, path};
    bool ok = spawnPSRAMFallbackTask(_analyseTaskTrampoline, ctx, "ana",
                                     /*core*/0, /*priority*/1, s_analyseSlot);
    if (!ok) {
        delete ctx;
        Serial.printf("[Bambu %s] startAnalyseTask: both internal + PSRAM "
                      "stack alloc failed\n", _cfg.serial.c_str());
    }
    return ok;
}

void BambuPrinter::_maybeRetryAnalysis() {
    if (_analysisNextRetryAt == 0) return;
    if ((int32_t)(millis() - _analysisNextRetryAt) < 0) return;
    if (_analysisInProgress) return;
    if (_lastAnalysis.valid) { _analysisNextRetryAt = 0; return; }
    if (!_cfg.track_print_consume) { _analysisNextRetryAt = 0; return; }
    if (!_isActiveGcodeState(_state.gcode_state)) { _analysisNextRetryAt = 0; return; }

    _analysisNextRetryAt = 0;
    ++_analysisAttempts;
    Serial.printf("[Bambu %s] retrying analyseRemote (attempt %u)\n",
                  _cfg.serial.c_str(), (unsigned)_analysisAttempts);
    // Empty path → analyseRemote auto-resolves from MQTT subtask_name
    // with an FTP-listing fallback. The old "/cache/.3mf" hardcode was
    // a leftover guess that 550'd as soon as Bambu started naming the
    // job something other than empty.
    if (!startAnalyseTask("")) {
        Serial.printf("[Bambu %s] analyse retry task alloc failed\n",
                      _cfg.serial.c_str());
        // Re-arm a longer retry so we don't spin on task-alloc failures.
        _analysisNextRetryAt = millis() + 30000;
    }
}

// ── Interactive FTP debug ─────────────────────────────────────────
// Pairs with the Debug page on the console web UI. Every protocol step
// (connect, TLS handshake, banner, USER, PASS, PASV, LIST / RETR, each
// data chunk) is serialised as an NDJSON `{"kind":"trace",...}` line
// into a shared FreeRTOS stream buffer; a final `{"kind":"done",...}`
// line carries the overall result. The web handler pipes the stream
// buffer into a chunked HTTP response, so the browser reads events
// progressively via `fetch().body.getReader()` with natural TCP-window
// backpressure — no per-client message-queue limits like the old
// AsyncWebSocket broadcast suffered from (208 LIST entries used to
// silently drop to 1).
//
// Three operations:
//   probe    — connect + auth, no data transfer
//   list     — connect + auth + LIST <path>
//   download — connect + auth + RETR <path> → writes to SD:/ftp_dl.bin;
//              chunk-progress emitted every ~500 ms. UI can then link
//              to GET /api/ftp-download to save the file.
#include <SD.h>
#include "config.h"       // SD_MOUNT
#include "sdcard.h"       // SdLock
#include "spoolhard/serial_mirror.h"

BambuPrinter::FtpStreamCtx::FtpStreamCtx() {
    // 64 KiB so the biggest line we'll ever emit (the `list` done event
    // with the full /cache directory inline — ~25 KiB on a saturated
    // printer) fits in one xStreamBufferSend call. The previous 8 KiB
    // size was short-writing the done line and the frontend's NDJSON
    // parser silently skipped the malformed JSON, leaving the spinner
    // spinning forever. FreeRTOS streams use the system heap (internal
    // DRAM); 64 KiB sits comfortably in the ~100 KiB free pool we hold
    // during a transfer and avoids the retry-loop complexity entirely.
    sb = xStreamBufferCreate(65536, 1);
}
BambuPrinter::FtpStreamCtx::~FtpStreamCtx() {
    if (sb) vStreamBufferDelete(sb);
}
void BambuPrinter::FtpStreamCtx::emit(const JsonDocument& doc) {
    if (!sb) return;
    String out;
    serializeJson(doc, out);
    out += '\n';
    // 5 s timeout — guards against a disappeared client (consumer
    // stops draining) leaving the FTP task blocked. Single-shot is
    // safe with the 64 KiB buffer above: every line we emit fits
    // whole-or-not, never half-written, so the NDJSON stream can't
    // be left in a parseable-prefix-with-malformed-tail state.
    xStreamBufferSend(sb, out.c_str(), out.length(), pdMS_TO_TICKS(5000));
}

struct FtpDebugCtx {
    BambuPrinter* printer;
    String op;
    String path;
    std::shared_ptr<BambuPrinter::FtpStreamCtx> sink;
};

namespace {
void emitTrace(BambuPrinter::FtpStreamCtx& s,
               const String& serial, const String& op, const char* step,
               int code, const String& text, uint32_t elapsed_ms) {
    JsonDocument doc;
    doc["kind"]       = "trace";
    doc["serial"]     = serial;
    doc["op"]         = op;
    doc["step"]       = step;
    doc["code"]       = code;
    doc["text"]       = text;
    doc["elapsed_ms"] = elapsed_ms;
    s.emit(doc);
}
void emitDone(BambuPrinter::FtpStreamCtx& s,
              const String& serial, const String& op, bool ok,
              const String& message) {
    JsonDocument doc;
    doc["kind"]    = "done";
    doc["serial"]  = serial;
    doc["op"]      = op;
    doc["ok"]      = ok;
    doc["message"] = message;
    s.emit(doc);
}
// "Done with extra payload" — caller has already populated `payload`
// (e.g. with a list-entries array or a download-file descriptor) and we
// just merge it into the envelope.
void emitDoneWith(BambuPrinter::FtpStreamCtx& s,
                  const String& serial, const String& op, bool ok,
                  const String& message, const JsonDocument& payload) {
    JsonDocument doc;
    doc["kind"]    = "done";
    doc["serial"]  = serial;
    doc["op"]      = op;
    doc["ok"]      = ok;
    doc["message"] = message;
    doc["payload"] = payload;
    s.emit(doc);
}
}  // namespace

static void _ftpDebugTrampoline(void* arg) {
    auto* ctx = static_cast<FtpDebugCtx*>(arg);
    ctx->printer->_runFtpDebug(ctx->op, ctx->path, ctx->sink);
    delete ctx;
    s_ftpDebugSlot.busy = false;
    vTaskDelete(nullptr);
}

bool BambuPrinter::startFtpDebug(const String& op, const String& path,
                                 std::shared_ptr<FtpStreamCtx> sink) {
    if (_ftpDebugBusy) return false;
    if (!sink || !sink->sb) return false;
    _ftpDebugBusy = true;
    auto* ctx = new FtpDebugCtx{this, op, path, sink};
    bool ok = spawnPSRAMFallbackTask(_ftpDebugTrampoline, ctx, "ftpdbg",
                                     /*core*/0, /*priority*/1, s_ftpDebugSlot);
    if (!ok) {
        delete ctx;
        _ftpDebugBusy = false;
        Serial.printf("[Bambu %s] ftp-debug task alloc failed (internal+PSRAM)\n",
                      _cfg.serial.c_str());
        return false;
    }
    return true;
}

void BambuPrinter::_runFtpDebug(const String& op, const String& path,
                                std::shared_ptr<FtpStreamCtx> sink) {
    const String& serial = _cfg.serial;
    auto& s = *sink;
    emitTrace(s, serial, op, "start", 0, "op=" + op + " path=" + path, 0);

    if (_cfg.ip.isEmpty() || _cfg.access_code.isEmpty()) {
        emitDone(s, serial, op, false, "no ip/access_code configured");
        s.done = true;
        _ftpDebugBusy = false;
        return;
    }
    IPAddress ip = _parseIp(_cfg.ip);
    PrinterFtp ftp;
    // Capture `sink` shared_ptr (not just a raw reference to s) so the
    // trace lambda keeps the ctx alive for its lifetime — PrinterFtp
    // owns this callback until its dtor runs at scope exit.
    ftp.setTraceCb([sink, serial, op](const char* step, int code,
                                      const String& text, uint32_t ms) {
        emitTrace(*sink, serial, op, step, code, text, ms);
    });
    if (!ftp.connect(ip, _cfg.access_code, serial)) {
        emitDone(s, serial, op, false, String("connect failed: ") + ftp.lastError());
        s.done = true;
        _ftpDebugBusy = false;
        return;
    }

    if (op == "probe") {
        emitDone(s, serial, op, true, "login complete");
    } else if (op == "list") {
        std::vector<String> entries;
        String listPath = path.length() ? path : String("/cache");
        bool ok = ftp.listDir(listPath, entries);
        if (!ok) {
            emitDone(s, serial, op, false, String("list failed: ") + ftp.lastError());
        } else {
            JsonDocument payload(&g_psramJsonAlloc);
            JsonArray arr = payload["entries"].to<JsonArray>();
            for (auto& e : entries) arr.add(e);
            emitDoneWith(s, serial, op, true,
                         String(entries.size()) + " entries",
                         payload);
        }
    } else if (op == "download") {
        if (path.isEmpty()) {
            emitDone(s, serial, op, false, "download: path required");
            ftp.quit();
            s.done = true;
            _ftpDebugBusy = false;
            return;
        }
        // SD.open paths are bare `/foo`, NOT `/sd/foo` — the SD library's
        // own VFS mount strips the prefix and a wrong path silently fails
        // on writes (and on exists()/remove(), giving the false "doesn't
        // exist" answer that lets us fall through to open() and 0).
        const char* dest_path = "/ftp_dl.bin";
        File out;
        {
            SdLock sdl(1000);
            if (sdl) {
                if (SD.exists(dest_path)) SD.remove(dest_path);
                out = SD.open(dest_path, FILE_WRITE);
            }
        }
        if (!out) {
            emitDone(s, serial, op, false, String("open ") + dest_path + " failed");
            ftp.quit();
            s.done = true;
            _ftpDebugBusy = false;
            return;
        }
        size_t total_bytes = 0;
        uint32_t last_report_ms = 0;
        bool ok = ftp.retrieveStream(path, [&](const uint8_t* d, size_t n, size_t t) {
            // SD lock per chunk only (never across the FTP network read).
            SdLock sdl(500);
            if (!sdl) return false;
            size_t w = out.write(d, n);
            total_bytes = t;
            if (w != n) return false;
            if (millis() - last_report_ms > 500) {
                last_report_ms = millis();
                emitTrace(s, serial, op, "chunk", (int)total_bytes, "", 0);
            }
            return true;
        });
        { SdLock sdl(1000); out.close(); }
        if (!ok) {
            emitDone(s, serial, op, false, String("download failed: ") + ftp.lastError());
        } else {
            JsonDocument payload;
            payload["path"]  = path;
            payload["bytes"] = (uint32_t)total_bytes;
            payload["url"]   = "/api/ftp-download";
            emitDoneWith(s, serial, op, true,
                         String(total_bytes) + " bytes written to ftp_dl.bin",
                         payload);
        }
    } else {
        emitDone(s, serial, op, false, "unknown op");
    }

    ftp.quit();
    s.done = true;             // signals the HTTP filler to end the response
    _ftpDebugBusy = false;
}

void BambuPrinter::_handleGcodeStateTransition(const String& prev, const String& now) {
    Serial.printf("[Bambu %s] gcode_state %s -> %s\n",
                  _cfg.serial.c_str(),
                  prev.isEmpty() ? "<none>" : prev.c_str(),
                  now.c_str());

    // Print started. Fires on both real IDLE/PREPARE→RUNNING transitions
    // AND the first MQTT report after boot (prev=="") — the latter so a
    // console reboot mid-print still picks up filament tracking on the
    // job in progress instead of waiting for the next print to start.
    // The earlier worry (auto-kick OOM'ing on H2S during boot) was a
    // task-watchdog issue + internal-DRAM contention, both fixed: the
    // FTPS read loops now yield per chunk so IDLE0 stays alive, and
    // the analyzer's eocd/cd buffers + the MQTT JsonDocument both live
    // in PSRAM now.
    if (!_isActiveGcodeState(prev) && _isActiveGcodeState(now)) {
        _analysisCommitted = false;
        _progressCommittedPct = 0;
        _analysisNextRetryAt  = 0;
        _analysisAttempts     = 0;
        // Invalidate the previous job's analysis. Without this, a
        // re-analysis that fails (e.g. path resolution couldn't find
        // the new job's 3mf) leaves _lastAnalysis pointing at the
        // PRIOR print's grams + tray mapping — every incremental and
        // terminal commit then bills the wrong spool with the wrong
        // mass. _runRemoteAnalysis itself resets the struct on entry,
        // but only if it's actually invoked; we want stale data gone
        // even if the spawn or path-resolve never reaches that point.
        // _analysisInProgress check below ensures we don't yank the
        // struct out from under an analysis that's mid-write.
        // reset() zeroes in place — `*this = GcodeAnalysis{}` would
        // build a ~6.5 KiB temporary on this stack frame and overflow
        // the Arduino loopTask (8 KiB) on the first MQTT pushall after
        // a fresh Bambu connect.
        if (!_analysisInProgress) {
            _lastAnalysis.reset();
        }
        if (_cfg.track_print_consume && !_analysisInProgress) {
            Serial.printf("[Bambu %s] print started — queuing background analysis\n",
                          _cfg.serial.c_str());
            // Empty path → analyseRemote auto-resolves from MQTT
            // subtask_name with an FTP-listing fallback. The old
            // "/cache/.3mf" hardcode was a leftover guess that 550'd
            // as soon as Bambu started naming the job something other
            // than empty. startAnalyseTask handles the spawn (internal
            // stack first, PSRAM-static stack on fallback) so the
            // RUNNING-edge auto-trigger doesn't get starved by the
            // contiguous-internal-DRAM crunch we hit mid-print.
            if (!startAnalyseTask("")) {
                Serial.printf("[Bambu %s] analysis task alloc failed\n",
                              _cfg.serial.c_str());
            }
        }
        _jobOpen();
        return;
    }

    // Print ended (terminal transition). Commit consumption once.
    if (_isActiveGcodeState(prev) && _isTerminalGcodeState(now)) {
        if (_analysisCommitted) return;
        _commitPrintConsumption(now == "FINISH");
        _analysisCommitted = true;
        _jobClose(now == "FINISH" ? "finished" : now == "FAILED" ? "failed" : "cancelled",
                  _progressCommittedPct);
        return;
    }

    // First report after a console boot with the printer already idle or
    // done: a history record left "running" (the job ended while the
    // console was off) is closed with what was billed before the reboot.
    if (prev.isEmpty() && !_isActiveGcodeState(now)) {
        JobRecord rec;
        if (g_history.ready() && g_history.findRunning(_cfg.serial, rec)) {
            rec.status   = (now == "FINISH") ? "finished"
                         : (now == "FAILED") ? "failed" : "interrupted";
            rec.ended_at = LocaleConfig::nowEpoch();
            g_history.upsert(rec);
            dlog("history", "%s closed orphan job %s as %s", _cfg.serial.c_str(),
                 rec.id.c_str(), rec.status.c_str());
        }
    }
}

// Compute the grams of tool `t` extruded between pcts `from` and `to`. Uses
// the exact M73 table when the analysis captured one; otherwise falls back
// to a linear fraction of `t.grams`.
static float _deltaGrams(const GcodeAnalysis& a, const GcodeAnalysisTool& t, int from, int to) {
    if (to <= from) return 0.f;
    if (a.has_pct_table && t.tool_idx >= 0 && t.tool_idx < 16) {
        float g0 = a.grams_at_pct[from][t.tool_idx];
        float g1 = a.grams_at_pct[to][t.tool_idx];
        float d  = g1 - g0;
        return d > 0.f ? d : 0.f;
    }
    return (float)(to - from) / 100.f * t.grams;
}

// Idempotent per-spool commit. For each tool's mapped spool, looks up the
// "grams already committed for this job" high-water mark stored on the
// SpoolRecord and adds only the new delta — so reanalysing or rebooting
// mid-print never double-bills. job_key is the printer's gcode_file path
// (stable while a print runs, changes when a new print starts), which
// the spool record carries alongside the high-water mark to detect a
// new job and reset the mark.
//
// to_pct=100 closes out the print regardless of where the live commits
// left off; mid-print calls pass the current progress_pct.
void BambuPrinter::_commitConsumptionTo(int to_pct, const String& job_key,
                                        const char* reason_tag) {
    if (!_lastAnalysis.valid) return;
    if (to_pct < 0)   to_pct = 0;
    if (to_pct > 100) to_pct = 100;
    int committed_count = 0;
    for (int i = 0; i < _lastAnalysis.tool_count; ++i) {
        const auto& t = _lastAnalysis.tools[i];
        if (t.grams <= 0.f) continue;
        if (t.spool_id.isEmpty()) continue;
        SpoolRecord rec;
        if (!g_store.findById(t.spool_id, rec)) continue;

        // Reset the high-water mark on a real job change. Empty stored
        // job = first time we've ever billed this spool, treat as new.
        // Migration tolerance: if the stored value uses the legacy
        // unprefixed format (set by an earlier firmware that keyed by
        // raw gcode_file), adopt the new prefixed key WITHOUT resetting
        // the mark. The print is the same — only our identifier scheme
        // changed — so the grams already committed are still correct.
        if (rec.last_committed_job != job_key) {
            bool legacy_format = rec.last_committed_job.length() > 0
                              && !rec.last_committed_job.startsWith("task=")
                              && !rec.last_committed_job.startsWith("file=");
            if (legacy_format) {
                rec.last_committed_job = job_key;   // re-key, keep mark
            } else {
                rec.last_committed_job   = job_key;
                rec.last_committed_grams = 0.f;
            }
        }
        // Cumulative grams the analyzer says this tool has used by
        // to_pct. has_pct_table → exact (M73), else linear.
        float current_total = _deltaGrams(_lastAnalysis, t, 0, to_pct);
        float add = current_total - rec.last_committed_grams;
        if (add <= 0.f) continue;   // nothing new since last commit
        rec.consumed_since_add    += add;
        rec.consumed_since_weight += add;
        rec.last_committed_grams   = current_total;
        g_store.upsert(rec);
        ++committed_count;
        Serial.printf("[Bambu %s] +%.1fg consumed on spool %s (T%d, %s) "
                      "[%s, mark %.1fg→%.1fg of %.1fg total at %d%%]\n",
                      _cfg.serial.c_str(), add, rec.id.c_str(),
                      t.tool_idx, t.material.c_str(), reason_tag,
                      rec.last_committed_grams - add,
                      rec.last_committed_grams, t.grams, to_pct);
    }
    if (committed_count > 0) {
        Serial.printf("[Bambu %s] commit (%s): %d spool(s) updated at %d%%\n",
                      _cfg.serial.c_str(), reason_tag, committed_count, to_pct);
    }
}

String BambuPrinter::_jobKey() const {
    // Prefer Bambu's monotonic task_id — non-empty and not "0" means a
    // live print on every firmware variant we've seen (X1, H2D, H2S).
    // Fallback to gcode_file when task_id is missing (older P1 firmware,
    // certain LAN-only first-prints) so we still get SOME stable key.
    if (_state.task_id.length() && _state.task_id != "0") {
        return "task=" + _state.task_id;
    }
    if (_state.gcode_file.length()) {
        return "file=" + _state.gcode_file;
    }
    return String();
}

void BambuPrinter::_commitPrintConsumption(bool finished) {
    if (!_lastAnalysis.valid) {
        Serial.printf("[Bambu %s] print ended but no valid analysis — nothing to commit\n",
                      _cfg.serial.c_str());
        return;
    }
    // FINISH bills the whole job. A cancelled / failed print (FAILED or
    // IDLE) only used filament up to the progress it reached: this report's
    // mc_percent is applied after the transition, so progress_pct is still
    // the last value seen while printing.
    int pct = finished ? 100 : _state.progress_pct;
    if (pct < _progressCommittedPct) pct = _progressCommittedPct;
    _commitConsumptionTo(pct, _jobKey(), finished ? "print-end" : "print-stopped");
    _progressCommittedPct = pct;
}

// Single-tool prints bind their one tool to the tray feeding when the
// analysis finishes (resolveTray step 0). On the H2S that is often still
// the PREVIOUS job's filament: the analysis lands ~30 s in, before the
// printer swaps to the job's slot, so the whole print was billed to the
// wrong spool. Follow the live feeding tray instead (loopTask, after every
// report). Before anything is billed (_progressCommittedPct == 0) a plain
// rebind. After that (mid-print switch, e.g. AMS auto-refill to a backup
// slot) the old spool keeps what it was billed and the new spool's job
// mark starts at the grams committed so far, so it only gets the rest.
void BambuPrinter::_followSingleToolTray() {
    if (_analysisInProgress || !_lastAnalysis.valid) return;
    if (_lastAnalysis.tool_count != 1) return;
    if (!_isActiveGcodeState(_state.gcode_state)) return;

    const int at = _state.active_tray;
    int unit, slot;
    const AmsTray* tr;
    if (at == 254 && _state.has_vt_tray) {
        unit = 254; slot = 0; tr = &_state.vt_tray;
    } else if (at >= 0 && at < 16 && at / 4 < _state.ams_count) {
        unit = at / 4; slot = at % 4; tr = &_state.ams[unit].trays[slot];
    } else {
        return;   // nothing loaded / unknown: keep the current binding
    }

    GcodeAnalysisTool& t = _lastAnalysis.tools[0];
    if (t.ams_unit == unit && t.slot_id == slot && t.spool_id == tr->mapped_spool_id) return;

    const String old_spool = t.spool_id;
    const int old_unit = t.ams_unit, old_slot = t.slot_id;
    t.ams_unit = unit;
    t.slot_id  = slot;
    t.spool_id = tr->mapped_spool_id;
    t.material = tr->tray_type;
    t.color    = tr->tray_color;

    float handover_g = 0.f;
    if (_progressCommittedPct > 0 && t.spool_id.length()) {
        const String key = _jobKey();
        SpoolRecord rec;
        if (key.length() && g_store.findById(t.spool_id, rec) &&
            rec.last_committed_job != key) {
            handover_g = _deltaGrams(_lastAnalysis, t, 0, _progressCommittedPct);
            rec.last_committed_job   = key;
            rec.last_committed_grams = handover_g;
            g_store.upsert(rec);
        }
    }
    dlog("consume", "%s single-tool tray %d:%d -> %d:%d, spool %s -> %s (at %d%%, handover %.1fg)",
         _cfg.serial.c_str(), old_unit, old_slot, unit, slot,
         old_spool.length() ? old_spool.c_str() : "-",
         t.spool_id.length() ? t.spool_id.c_str() : "-",
         _progressCommittedPct, handover_g);
}

void BambuPrinter::_commitIncrementalConsumption() {
    if (!_cfg.track_print_consume) return;
    if (!_isActiveGcodeState(_state.gcode_state)) return;
    if (!_lastAnalysis.valid) return;                 // analysis still running
    int pct = _state.progress_pct;
    if (pct < 0 || pct > 100) return;
    // Quantise to 5% steps so we flush the spool store at most 20× per
    // print — LittleFS is wear-sensitive. The high-water-mark inside
    // _commitConsumptionTo additionally guards against a no-op write
    // when the analyzer hasn't caught up yet (e.g. a manual re-kick at
    // the same pct produces add=0).
    int stepTarget = (pct / 5) * 5;
    if (stepTarget <= _progressCommittedPct) return;
    _commitConsumptionTo(stepTarget, _jobKey(),
                         _lastAnalysis.has_pct_table ? "live/M73" : "live/linear");
    _progressCommittedPct = stepTarget;
    // Keep the running history record's grams in step with what the
    // spools were billed (one small SD append per 5%).
    if (_jobId.length() && _jobAttached && g_history.ready()) {
        JobRecord rec;
        if (g_history.get(_jobId, rec) && rec.status == "running") {
            rec.progress = stepTarget;
            _jobFillTools(rec, stepTarget);
            g_history.upsert(rec);
        }
    }
}

// ---------------------------------------------------------------------------
// Signing certificate registration (app_cert_install / app_cert_list) and the
// Developer Mode probe. All on loopTask.

void BambuPrinter::_sendDevModeProbe() {
    if (!_mqtt || !_mqtt->connected()) return;
    char name[40];
    snprintf(name, sizeof(name), "spoolhard_probe_%08lx", (unsigned long)esp_random());
    _devProbeSeq = _nextSeq();
    JsonDocument doc;
    doc["print"]["command"]     = name;
    doc["print"]["sequence_id"] = _devProbeSeq;
    String payload; serializeJson(doc, payload);
    String topic = "device/" + _cfg.serial + "/request";
    _mqtt->publish(topic.c_str(), payload.c_str());   // deliberately unsigned
}

void BambuPrinter::_certStart(const char* why) {
    if (!BambuSigner::enabled()) { _state.cert_trust = 0; _certPhase = CertPhase::Idle; return; }
    if (_certPhase != CertPhase::Idle) return;
    // Don't hammer a printer that keeps refusing: one round per 30 s.
    if (_certLastStart && millis() - _certLastStart < 30000 && _state.cert_trust == 4) return;
    _certLastStart = millis();
    _certInstalled = false;
    _certPolls     = 0;
    _state.cert_trust  = 1;
    _state.cert_detail = "";
    dlog("Sign", "%s registering certificate (%s)", _cfg.serial.c_str(), why);
    _certPhase = CertPhase::Listing;
    _certQueryList();
}

void BambuPrinter::_certQueryList() {
    if (!_mqtt || !_mqtt->connected()) { _certPhase = CertPhase::Idle; return; }
    _certSeq = _nextSeq();
    char payload[160];
    snprintf(payload, sizeof(payload),
        "{\"security\":{\"command\":\"app_cert_list\",\"sequence_id\":\"%s\",\"type\":\"app\"}}",
        _certSeq.c_str());
    String topic = "device/" + _cfg.serial + "/request";
    _mqtt->publish(topic.c_str(), payload);
    _certDeadline = millis() + 5000;
}

void BambuPrinter::_onSecurityReport(JsonObjectConst sec) {
    if (sec["command"] == "app_cert_list" && _certSeq.length() &&
        _certSeq == (sec["sequence_id"] | "")) {
        _certSeq = "";
        _certOnList(sec);
    }
}

void BambuPrinter::_certOnList(JsonObjectConst sec) {
    String mine = BambuSigner::status().cert_id;
    bool listed = false;
    size_t n = 0;
    for (JsonVariantConst id : sec["cert_ids"].as<JsonArrayConst>()) {
        ++n;
        if (mine == (id | "")) listed = true;
    }
    dlog("Sign", "%s app_cert_list: result=%s reason='%s' %u ids%s", _cfg.serial.c_str(),
         sec["result"] | "?", sec["reason"] | "", (unsigned)n, listed ? ", ours listed" : "");
    // Bambu Studio installs its certificate on every connection even when
    // already listed; a listing alone has not been enough (signed commands
    // still came back 84033545), so trust only after our own install.
    if (listed && _certInstalled) {
        _certPhase = CertPhase::Idle;
        _state.cert_trust  = 3;
        _state.cert_detail = "";
        dlog("Sign", "%s certificate trusted by the printer", _cfg.serial.c_str());
        if (_resyncAfterTrust) { _resyncAfterTrust = false; requestResync(); }
        return;
    }
    if (!_certInstalled) {
        String msg, why;
        if (!BambuSigner::buildCertInstall(_nextSeq(), msg, &why)) {
            _certPhase = CertPhase::Idle;
            _state.cert_trust  = 4;
            _state.cert_detail = why;
            dlog("Sign", "%s cannot register: %s", _cfg.serial.c_str(), why.c_str());
            return;
        }
        String topic = "device/" + _cfg.serial + "/request";
        bool ok = _mqtt && _mqtt->publish(topic.c_str(), msg.c_str());
        dlog("Sign", "%s app_cert_install sent (%u bytes) %s", _cfg.serial.c_str(),
             (unsigned)msg.length(), ok ? "ok" : "FAIL");
        _certInstalled = true;
        _state.cert_trust = 2;
    }
    // The printer never answers app_cert_install: poll the list.
    _certPhase    = CertPhase::Polling;
    _certDeadline = millis() + 3000;
    (void)sec;
}

void BambuPrinter::_certLoop() {
    // New / re-enabled / removed certificate: start over.
    uint32_t gen = BambuSigner::generation();
    if (gen != _signerGen) {
        _signerGen = gen;
        _certPhase = CertPhase::Idle;
        _certSeq   = "";
        _certLastStart = 0;
        _state.cert_trust = 0;
        if (_state.link == BambuLinkState::Connected) {
            _certStart("certificate changed");
            // Same rule as on connect: signed -> unknown, unsigned -> probe.
            if (BambuSigner::enabled()) _setDevMode(0, "commands are signed; mode not observable");
            else _sendDevModeProbe();
        }
    }
    if (_certPhase == CertPhase::Idle || (int32_t)(millis() - _certDeadline) < 0) return;
    if (_state.link != BambuLinkState::Connected) { _certPhase = CertPhase::Idle; return; }
    if (_certSeq.length() || _certPhase == CertPhase::Polling) {
        // Reply timed out, or time for the next poll.
        if (++_certPolls > 8) {
            _certPhase = CertPhase::Idle;
            _certSeq   = "";
            _state.cert_trust  = 4;
            _state.cert_detail = _certInstalled
                ? "the printer did not add the certificate to its trusted list"
                : "the printer did not answer app_cert_list";
            dlog("Sign", "%s registration failed: %s", _cfg.serial.c_str(), _state.cert_detail.c_str());
            return;
        }
        _certQueryList();
    }
}

// ---------------------------------------------------------------------------
// Print history (job_history.h). All on loopTask.

// Cost per gram of a spool: price / advertised net weight. -1 = unknown.
static float _spoolRate(const String& spool_id) {
    if (spool_id.isEmpty()) return -1.f;
    SpoolRecord sp;
    if (!g_store.findById(spool_id, sp)) return -1.f;
    if (sp.price < 0.f || sp.weight_advertised <= 0) return -1.f;
    return sp.price / (float)sp.weight_advertised;
}

void BambuPrinter::_jobFillTools(JobRecord& rec, int pct) {
    if (!_lastAnalysis.valid) return;
    // Keep each tool's rate snapshot once taken, so a price edit mid-print
    // or later never re-prices this job.
    std::vector<JobTool> prev = rec.tools;
    rec.tools.clear();
    for (int i = 0; i < _lastAnalysis.tool_count; ++i) {
        const auto& t = _lastAnalysis.tools[i];
        JobTool jt;
        jt.tool     = t.tool_idx;
        jt.spool    = t.spool_id;
        jt.material = t.material;
        jt.color    = t.color;
        jt.ams_unit = t.ams_unit;
        jt.slot     = t.slot_id;
        jt.slicer_g = t.slicer_g;
        jt.grams    = _deltaGrams(_lastAnalysis, t, 0, pct);
        jt.rate     = -1.f;
        for (const auto& p : prev) {
            if (p.tool == jt.tool && p.spool == jt.spool && p.rate >= 0.f) jt.rate = p.rate;
        }
        if (jt.rate < 0.f) jt.rate = _spoolRate(jt.spool);
        jt.cost = jt.rate >= 0.f ? jt.grams * jt.rate : -1.f;
        rec.tools.push_back(jt);
    }
    rec.currency = LocaleConfig::currency();
    rec.recomputeTotals();
}

void BambuPrinter::_jobOpen() {
    _jobId = "";
    _jobAttached = false;
    if (!g_history.ready()) return;
    const String key = _jobKey();
    JobRecord rec;
    // Console rebooted mid-print (prev=="" -> RUNNING): resume its record.
    if (g_history.findRunning(_cfg.serial, rec)) {
        if (key.length() && rec.job_key == key) {
            _jobId = rec.id;
            _jobStartUptime = millis() / 1000;
            dlog("history", "%s resumed job %s (%s)", _cfg.serial.c_str(),
                 rec.id.c_str(), rec.name.c_str());
            return;
        }
        // A different job left open: it ended while the console was away.
        rec.status   = "interrupted";
        rec.ended_at = LocaleConfig::nowEpoch();
        g_history.upsert(rec);
    }
    JobRecord nr;
    nr.printer      = _cfg.serial;
    nr.printer_name = _cfg.name;
    nr.name         = _state.subtask_name;
    if (nr.name.endsWith(".3mf")) nr.name.remove(nr.name.length() - 4);
    nr.task_id      = _state.task_id;
    nr.job_key      = key;
    nr.started_at   = LocaleConfig::nowEpoch();
    nr.status       = "running";
    nr.progress     = _state.progress_pct > 0 ? _state.progress_pct : 0;
    nr.currency     = LocaleConfig::currency();
    _jobStartUptime = millis() / 1000;
    if (g_history.upsert(nr)) {
        _jobId = nr.id;
        dlog("history", "%s opened job %s \"%s\"", _cfg.serial.c_str(),
             nr.id.c_str(), nr.name.c_str());
    }
}

void BambuPrinter::_jobTick() {
    if (_jobId.isEmpty() || !g_history.ready()) return;
    // Attach the analysis once it is valid and not being rewritten.
    bool previewPending;
    portENTER_CRITICAL(&_pvMux);
    previewPending = _pvBuf[0] || _pvBuf[1];
    portEXIT_CRITICAL(&_pvMux);
    const bool attachNow = !_jobAttached && _lastAnalysis.valid && !_analysisInProgress;
    if (!attachNow && !previewPending) return;
    if (_analysisInProgress) return;

    JobRecord rec;
    if (!g_history.get(_jobId, rec)) { _jobId = ""; return; }
    bool dirty = false;

    if (previewPending) {
        uint8_t* b[2]; size_t n[2];
        portENTER_CRITICAL(&_pvMux);
        for (int k = 0; k < 2; ++k) { b[k] = _pvBuf[k]; n[k] = _pvLen[k]; _pvBuf[k] = nullptr; _pvLen[k] = 0; }
        portEXIT_CRITICAL(&_pvMux);
        for (int k = 0; k < 2; ++k) {
            if (!b[k]) continue;
            if (g_history.savePreview(rec.id, k == 1, b[k], n[k])) {
                if (k == 0) rec.preview = true; else rec.preview_small = true;
                dirty = true;
            }
            heap_caps_free(b[k]);
        }
    }
    if (attachNow) {
        rec.plate = _lastAnalysis.plate;
        rec.est_s = _lastAnalysis.est_s;
        rec.est_g = _lastAnalysis.est_g;
        _jobFillTools(rec, _progressCommittedPct);
        _jobAttached = true;
        dirty = true;
    }
    // Started before SNTP answered: back-date from uptime once it has.
    if (rec.started_at == 0 && LocaleConfig::clockSet()) {
        uint32_t up = millis() / 1000;
        rec.started_at = LocaleConfig::nowEpoch() - (up - _jobStartUptime);
        dirty = true;
    }
    if (dirty) g_history.upsert(rec);
}

void BambuPrinter::_jobClose(const char* status, int pct) {
    if (_jobId.isEmpty() || !g_history.ready()) { _jobId = ""; return; }
    // Previews / analysis may still be pending (very short print).
    _jobTick();
    JobRecord rec;
    if (g_history.get(_jobId, rec)) {
        rec.status   = status;
        rec.progress = pct;
        rec.ended_at = LocaleConfig::nowEpoch();
        if (rec.started_at == 0 && rec.ended_at) {
            rec.started_at = rec.ended_at - (millis() / 1000 - _jobStartUptime);
        }
        _jobFillTools(rec, pct);
        g_history.upsert(rec);
        dlog("history", "%s closed job %s: %s at %d%%, %.2fg cost %.2f %s",
             _cfg.serial.c_str(), rec.id.c_str(), status, pct, rec.grams,
             rec.cost, rec.currency.c_str());
        _lastClosedJobId = _jobId;
        _jobCloseSeq++;
    }
    _jobId = "";
    _jobAttached = false;
}

int BambuPrinter::liveJobTools(LiveJobTool* out, int max) const {
    if (!_lastAnalysis.valid) return 0;
    int pct = _state.progress_pct;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    int n = 0;
    for (int i = 0; i < _lastAnalysis.tool_count && n < max; ++i) {
        const auto& t = _lastAnalysis.tools[i];
        LiveJobTool& o = out[n++];
        o.tool     = t.tool_idx;
        o.ams_unit = t.ams_unit;
        o.slot     = t.slot_id;
        o.material = t.material;
        o.color    = t.color;
        o.used_g   = _deltaGrams(_lastAnalysis, t, 0, pct);
        o.total_g  = t.grams;
        o.rate     = _spoolRate(t.spool_id);
        o.spool_left_g = -1.f;
        SpoolRecord sp;
        if (!t.spool_id.isEmpty() && g_store.findById(t.spool_id, sp) && sp.weight_current >= 0)
            o.spool_left_g = std::max(0.f, (float)sp.weight_current - sp.consumed_since_weight);
    }
    return n;
}
