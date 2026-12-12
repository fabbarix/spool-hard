#include <Arduino.h>
#include <LittleFS.h>
#include <SPIFFS.h>
#include <SD.h>
#include <WiFi.h>
#include <Preferences.h>

#include "config.h"
#include "display.h"
#include "wifi_provisioning.h"
#include "web_server.h"
#include "scale_link.h"
#include "nfc_reader.h"
#include "store.h"
#include "user_filaments_store.h"
#include "stock_filaments_store.h"
#include "ui/ui.h"
#include "ui/ui_wizard.h"
#include "protocol.h"
#include "spoolhard/ota.h"
#include "sdcard.h"
#include "housekeeping.h"
#include <lvgl.h>
#include <freertos/semphr.h>
#include <atomic>
#include "bambu_manager.h"
#include "bambu_signer.h"
#include "bambu_cloud.h"
#include "bambu_discovery.h"
#include "mbedtls_psram_alloc.h"
#include "core_weights.h"
#include "calibration_presets.h"
#include "spoolhard/ring_log.h"
#include "crash_logger.h"
#include "spoolhard/ws_buffer_pool.h"
#include "pending_ams.h"
#include <lvgl.h>   // LV_SYMBOL_* FontAwesome glyphs baked into Montserrat
#include "scale_discovery.h"
#include "ssdp_hub.h"
#include "loop_stat.h"
#include "job_history.h"
#include "locale_config.h"
#include <atomic>
#include <esp_heap_caps.h>
#include "spoolhard/serial_mirror.h"

// ── Globals ──────────────────────────────────────────────────
static ConsoleDisplay    g_display;
static WifiProvisioning  g_wifi;
ConsoleWebServer         g_web;   // extern-visible so bambu_printer.cpp can broadcast debug frames
ScaleLink                g_scale;   // extern-visible for bambu_printer.cpp (pushGcodeAnalysis)
static NfcReader         g_nfc;
SpoolStore               g_store;   // extern-visible for bambu_printer.cpp (AMS → spool lookup)
UserFilamentsStore       g_user_filaments;   // extern-visible for web_server.cpp
StockFilamentsStore      g_stock_filaments;  // extern-visible for web_server + LCD wizard

static bool    g_pendingOta = false;
static bool    g_showedHome = false;
// Armed when the user taps "Apply scale update" on the device-config
// screen. While set, loop() mirrors the scale's self-flash progress onto
// the s_ota screen and, once the scale reconnects on the new version,
// routes back to device-config's Info tab. The console-side apply path
// reuses g_pendingOta (the console just reboots, so it needs no routing).
static bool    g_scaleOtaActive = false;
// Banner tap with BOTH devices pending: the scale goes first and the console
// follows once the scale is back (or gave up), so the two never flash at
// once and fight over the progress screen. The console goes last because
// its own reboot ends the sequence.
static bool    g_consoleOtaAfterScale = false;

// Spool-detail screen state. Set when a known tag is scanned on either the
// on-device PN532 or via the scale. Used by:
//   • scale-button handler — to know which spool to apply "capture current
//     weight" to when the user presses the scale button with a stable load.
//   • AMS-assigned callback — to auto-dismiss the LCD spool-detail screen
//     a couple seconds after the scanned spool is confirmed in a tray.
// Cleared when the user leaves the spool screen (any button) or when the
// active window expires (SPOOL_CTX_TIMEOUT_MS). Tracked as a plain String
// because SpoolRecord ids are short.
static String   g_activeSpoolId;
static uint32_t g_activeSpoolOpenedMs  = 0;
static uint32_t g_activeSpoolExpiresAt = 0;  // millis: AMS-load timeout deadline
static void _homeUiBegin();   // defined with the home-UI snapshot below
// Debug tag injection state (see onInjectTag in setup()).
static void (*s_handleTagRead)(const SpoolTag&, const char*) = nullptr;
static char              s_injTagUid[24];
static std::atomic<bool> s_injTagPending{false};
static uint32_t g_spoolAutoCloseAt     = 0;  // millis: loop() should ui_show_home() when crossed
static constexpr uint32_t SPOOL_AUTOCLOSE_MS = 2500;  // confirmation dwell after AMS assign

// Last (printer, slot) opened on the slot-detail LCD screen. Captured by
// the slot-tap callback so the separate "Import from printer" callback
// can resolve which AmsTray to read without UI plumbing the context
// pointer through. Empty serial = nothing currently shown.
static String g_lastSlotPrinterSerial;
static int    g_lastSlotIdx = -1;

// Render the spool-detail LCD screen from a SpoolRecord. Pure UI — doesn't
// touch PendingAms or the active-spool context trackers, so callers can use
// this both to open the screen after a tag scan AND to refresh it after a
// weight capture without reshuffling state.
static int _resolveCoreWeight(const SpoolRecord& rec);   // below
static void showSpoolDetail(const SpoolRecord& rec) {
    String title = rec.brand.length() ? rec.brand : String("Unknown");
    if (rec.material_type.length()) title += " " + rec.material_type;
    // Colour only: the tag id is in the screen's info strip.
    String subtitle = rec.color_name;
    ui_show_spool(rec.id.c_str(),
                  title.c_str(),
                  subtitle.c_str(),
                  rec.color_code.c_str(),
                  rec.weight_current,
                  rec.weight_advertised,
                  _resolveCoreWeight(rec),   // what Save subtracts
                  rec.weight_new,
                  (int)rec.consumed_since_weight,
                  rec.tag_id.c_str());
    // Seed the live-weight strip from the cached scale reading so the user
    // doesn't see a stale "--" until the next scale state change.
    if (g_scale.lastWeightMs() > 0) {
        ui_set_spool_live_weight(g_scale.lastWeightG(),
                                 g_scale.lastWeightState().c_str());
    } else {
        ui_set_spool_live_weight(0.f, nullptr);
    }
}

// Choose-destination screen support. The printer the screen was opened for
// (first connected printer, same pick as the home AMS panel).
static String g_destPrinterSerial;

// Fill the 5-slot destination layout (AMS unit 0 trays 0..3 + external) from a
// printer state. Only occupied/material/colour matter to the destination UI.
static void _buildDestSlots(const PrinterState& s, UiAmsSlot out[5]) {
    auto fill = [](UiAmsSlot& d, const AmsTray& tr) {
        snprintf(d.material, sizeof(d.material), "%s", tr.tray_type.c_str());
        d.occupied = tr.tray_type.length() || tr.tray_color.length() || tr.tag_uid.length();
        if (tr.tray_color.length() >= 6)
            d.color_rgb = (uint32_t)strtoul(tr.tray_color.substring(0, 6).c_str(), nullptr, 16);
    };
    if (s.ams_count > 0)
        for (int t = 0; t < 4; ++t) fill(out[t], s.ams[0].trays[t]);
    if (s.has_vt_tray) fill(out[4], s.vt_tray);
}

// Apply "capture current weight" to a known spool, mirroring the LCD button
// path: subtract the known/learned core weight, reset consumed_since_weight,
// persist. Returns false when we can't determine a valid net weight (no
// stable reading / unknown spool). No-op when the state isn't right.
static bool captureCurrentWeightForSpool(const String& spool_id) {
    if (spool_id.isEmpty()) return false;
    SpoolRecord rec;
    if (!g_store.findById(spool_id, rec)) {
        Serial.printf("[Spool] capture: unknown id %s\n", spool_id.c_str());
        return false;
    }
    if (!g_scale.hasStableWeight()) {
        Serial.println("[Spool] capture: no stable scale reading");
        return false;
    }
    int g = (int)g_scale.lastWeightG();
    if (g <= 0) {
        Serial.printf("[Spool] capture: invalid weight %dg\n", g);
        return false;
    }
    int core = rec.weight_core;
    if (core <= 0) {
        int learned = CoreWeights::get(rec.brand, rec.material_type,
                                       rec.weight_advertised);
        if (learned > 0) core = learned;
    }
    int net = g;
    if (core > 0) {
        net = g - core;
        if (net < 0) net = 0;
        Serial.printf("[Spool] capture: scale=%dg - core=%dg → %dg\n",
                      g, core, net);
    } else {
        Serial.printf("[Spool] capture: no core weight known, "
                      "storing raw scale=%dg (capture empty first!)\n", g);
    }
    rec.weight_current        = net;
    rec.consumed_since_weight = 0;
    g_store.upsert(rec);
    Serial.printf("[Spool] captured weight_current=%dg for %s\n",
                  net, rec.id.c_str());
    return true;
}

// Forward-declared — setup() registers the banner tap callback before
// the helper is defined further down (next to _refreshOtaBanner).
static void _onOtaBannerTap();

// ── Filament-weight capture flow (LCD path) ─────────────────────
//
// The old flow on the LCD was: tap "Capture weight" → record the new
// value → return to home. Two problems:
//   1. When no empty-spool weight was on file, the persisted value was
//      the raw scale reading (spool + core + filament), not filament-
//      only as the spool record's weight_current is supposed to be.
//      The dashboard then showed the gross weight, throwing off
//      consume tracking forever.
//   2. The user wanted to keep the spool screen open after capture so
//      the AMS-waiting latch could finish its dance — bouncing back
//      to home cleared the context.
//
// The new flow inserts a confirmation step (ui_show_weight_confirm)
// that displays the existing filament-only weight side-by-side with
// the freshly-computed one, and only commits on Accept. After either
// outcome the spool screen is restored — never home — so the user
// can finish loading the spool into the AMS.

// Snapshot of the proposed capture. Set when the user taps "Capture
// weight" on the spool screen; cleared on the confirm screen's Accept
// or Cancel callback. Stable across the brief window between the two
// screens regardless of whether the scale reading shifts.
static int g_pendingNewFilamentG = -1;

// Resolve a spool's empty-core weight in grams, falling back to the
// learned per-(brand,material,advertised) value if the record itself
// has no explicit core. Returns 0 when neither is known — caller is
// expected to surface the no-core warning to the user.
static int _resolveCoreWeight(const SpoolRecord& rec) {
    if (rec.weight_core > 0) return rec.weight_core;
    int learned = CoreWeights::get(rec.brand, rec.material_type,
                                   rec.weight_advertised);
    return learned > 0 ? learned : 0;
}

// ── Setup ────────────────────────────────────────────────────
void setup() {
    Serial.begin(DEBUG_BAUD);
    delay(200);
    Serial.printf("\n[Main] SpoolHardConsole fw %s starting\n", FW_VERSION);

    // Route mbedtls allocations to PSRAM before anything TLS-touching runs
    // (MQTT to Bambu printers, OTA HTTPS, Bambu Cloud REST, FTPS analyzer).
    // Without this, internal DRAM exhausts on the first onboarding cloud
    // fetch that piles on top of the always-on MQTT connection — AsyncTCP
    // and PubSubClient both lose their connections.
    mbedtls_install_psram_alloc();

    // Lower the plain-malloc PSRAM spill threshold from the framework
    // default of 16 KB to 4 KB: any malloc/new of ≥4 KB (HTTPClient
    // bodies, large Strings, parser scratch) goes to PSRAM instead of
    // internal DRAM. Allocations that genuinely need internal/DMA memory
    // request it explicitly via heap_caps_* and are unaffected.
    heap_caps_malloc_extmem_enable(4096);

    // Filesystems
    if (!SPIFFS.begin(true)) {
        Serial.println("[Main] SPIFFS mount failed");
    }
    if (!LittleFS.begin(true, USERFS_MOUNT, 10, USERFS_LABEL)) {
        Serial.println("[Main] LittleFS (userfs) mount failed");
    }
    BambuSigner::begin();   // reads /bambu_sign on userfs
    g_sd.begin();
    // Crash-log persistence depends on SD being mounted; if a card is
    // present and the previous boot ended in a panic / watchdog reset,
    // begin() also archives the prior session's log under crashes/.
    CrashLogger::begin();
    housekeepingBegin();   // SdCard::update + CrashLogger::update off loopTask
    g_bambu.begin();
    g_bambu_cloud.begin();
    // SNTP + time zone (LocaleConfig). Gives the OTA checker and the
    // print history a real wall clock. time() stays near 0 until WiFi is
    // up and the first sync lands; LocaleConfig::clockSet() tells.
    LocaleConfig::begin();
    g_ota_checker.begin();
    // g_bambu_discovery starts after WiFi is initialised (see below).

    // Display + LVGL (task is pinned to Core 1 inside begin()).
    g_display.begin();
    ui_init();
    _homeUiBegin();   // lv_timer on the lvgl task applies the home-tile snapshot
    ui_show_splash();

    // Apply the persisted screen-sleep timeout (NVS, seconds). 0 = off.
    {
        Preferences p;
        p.begin(NVS_NS_DISPLAY, true);
        uint32_t s = p.getUInt(NVS_KEY_DISP_SLEEP_S, DEFAULT_DISP_SLEEP_S);
        p.end();
        ConsoleDisplay::setSleepTimeout(s);
    }

    // Load spool DB. Backend (SD or internal LittleFS) picked from NVS:
    //   * spools_on_sd unset → first boot. Use SD if mounted, else internal.
    //   * spools_on_sd = "1" → user wants SD. Refuse to start if SD missing
    //                          (UI surfaces the error and offers an
    //                          "override to internal" toggle).
    //   * spools_on_sd = "0" → forced internal.
    {
        Preferences sp;
        sp.begin(NVS_NS_STORAGE, /*ro*/true);
        bool has_setting = sp.isKey(NVS_KEY_SPOOLS_ON_SD);
        bool want_sd     = sp.getBool(NVS_KEY_SPOOLS_ON_SD, false);
        sp.end();

        if (!has_setting) {
            // Auto-detect on first boot. Prefer SD when present so we don't
            // wear internal flash by default. If LittleFS already has a
            // spools.jsonl (= upgrade from older firmware), copy it to SD
            // first so the user keeps their data without manual action.
            want_sd = g_sd.isMounted();
            if (want_sd) {
                SdLock sdl(5000);   // boot-time migration; scope = this block
                bool have_internal_data = LittleFS.exists(SPOOLS_PATH_INTERNAL);
                bool have_sd_data       = SD.exists(SPOOLS_PATH_SD);
                if (have_internal_data && !have_sd_data) {
                    if (!SD.exists(SPOOLEASE_SD_DIR)) SD.mkdir(SPOOLEASE_SD_DIR);
                    File in  = LittleFS.open(SPOOLS_PATH_INTERNAL, "r");
                    File out = SD.open(SPOOLS_PATH_SD, "w");
                    if (in && out) {
                        uint8_t buf[512];
                        size_t total = 0;
                        while (in.available()) {
                            size_t n = in.read(buf, sizeof(buf));
                            if (n == 0) break;
                            out.write(buf, n);
                            total += n;
                        }
                        in.close(); out.close();
                        Serial.printf("[Store] First-boot migration: copied %u "
                                      "bytes %s → %s. Original kept as backup.\n",
                                      (unsigned)total,
                                      SPOOLS_PATH_INTERNAL, SPOOLS_PATH_SD);
                    } else {
                        if (in)  in.close();
                        if (out) out.close();
                        Serial.println("[Store] First-boot migration failed — "
                                       "falling back to internal flash");
                        want_sd = false;
                    }
                }
            }
            Preferences sw;
            sw.begin(NVS_NS_STORAGE, /*ro*/false);
            sw.putBool(NVS_KEY_SPOOLS_ON_SD, want_sd);
            sw.end();
            Serial.printf("[Store] First boot — selected backend: %s\n",
                          want_sd ? "SD" : "internal");
        }

        if (want_sd) {
            if (!g_sd.isMounted()) {
                g_store.beginUnavailable(
                    "Spool store is set to SD but no SD card is mounted. "
                    "Insert the card or override to internal flash.");
            } else {
                {
                    SdLock sdl(5000);
                    if (!SD.exists(SPOOLEASE_SD_DIR)) SD.mkdir(SPOOLEASE_SD_DIR);
                }
                g_store.begin(SD, SPOOLS_PATH_SD);
                g_store.markBackendIsSd(true);
            }
        } else {
            g_store.begin(LittleFS, SPOOLS_PATH_INTERNAL);
            g_store.markBackendIsSd(false);
        }
    }
    // Print history: SD when a card is mounted (previews add up), else
    // internal LittleFS. Independent of the spool-store backend choice.
    if (g_sd.isMounted()) {
        {
            SdLock sdl(5000);
            if (!SD.exists(SPOOLEASE_SD_DIR)) SD.mkdir(SPOOLEASE_SD_DIR);
        }
        g_history.begin(SD, HISTORY_DIR_SD, true);
    } else {
        g_history.begin(LittleFS, HISTORY_DIR_INTERNAL, false);
    }
    // Wire push-model observers so any spool / core-weights mutation
    // fans out to all connected WS clients via state.* messages,
    // regardless of which call site (web POST, wizard, AMS auto-bind,
    // BambuPrinter::_commitConsumptionTo, etc.) caused it. See
    // /home/mrwho/.claude/plans/the-web-interface-is-iridescent-acorn.md.
    g_store.onChange([]() { g_web.pushSpoolsList(); });
    CoreWeights::onChange([]() { g_web.pushCoreWeights(); });
    // User-managed filament presets (SD-backed; no-op if SD didn't mount).
    g_user_filaments.begin();
    // Stock filament library — read-only JSONL on SD, RAM-cached.
    g_stock_filaments.begin();

    // Pre-allocate the WS broadcast buffer pool BEFORE g_web.begin()
    // so any push helper firing during route-registration order
    // (unlikely but defensive) finds the pool ready. 4 slots × 8 KB =
    // 32 KB pinned in internal DRAM forever — replaces ~5–10 ad-hoc
    // make_shared<vector<uint8_t>> per second under load. The
    // capacity is sized to fit every state.* envelope we send today
    // (state.printers tops out around 1.5 KB, state.printer_analysis
    // around 4 KB during analyse) so the per-broadcast vector::insert
    // never grows past the pre-reserved buffer.
    // 8 slots: enough that a fast client cycling broadcasts at 5-10 Hz
    // never starves on its own, and that a brief multi-client burst
    // (e.g. 2 tabs both refreshing) doesn't even momentarily block.
    // 8 × 8 KB = 64 KB pinned forever; we have 80 K typical free heap
    // headroom so the cost is acceptable.
    g_wsBufPool.begin(/*count*/ 8, /*initial_capacity*/ 8192);

    // Bring up HTTP server + WiFi provisioning.
    g_web.setStore(&g_store);
    g_web.setScaleLink(&g_scale);
    // Map the upload-handler's lower-case `type` ("firmware" / "spiffs") to
    // the title shown on the LCD. Kept inline here rather than in the web
    // handler so the device-vs-network vocabulary stays separate.
    auto _otaTitleFor = [](const char* type) -> const char* {
        if (type && !strcmp(type, "spiffs")) return "Updating Frontend";
        return "Updating Firmware";
    };
    g_web.onUploadStarted([_otaTitleFor](const char* type) {
        ConsoleDisplay::wake();     // make sure the user sees the progress
        ui_show_ota_progress(0, _otaTitleFor(type), type);
    });
    g_web.onUploadProgress([_otaTitleFor](int percent, const char* type, const char* label) {
        // `label` starts as the filename and switches to "v<version>" once
        // the version marker is parsed; passing it each tick means the
        // screen text updates from "firmware.bin" to "v0.1.0.alpha-N"
        // mid-upload without any extra plumbing.
        ConsoleDisplay::wake();
        ui_show_ota_progress(percent, _otaTitleFor(type), label);
    });
    g_web.onOtaRequested([]() { g_pendingOta = true; });
    ui_set_ota_banner_callback(_onOtaBannerTap);

    // ── Device-config screen (tap home footer) ───────────────
    // Open: gather current identity and hand it to the screen (opens on
    // Settings). Live fields are pushed ~1 Hz from loop() while visible.
    ui_set_devcfg_open_callback([]() {
        String host = g_wifi.getDeviceName();
        host.toLowerCase(); host.replace(' ', '-');
        if (host.length()) host += ".local";
        String ip = (WiFi.status() == WL_CONNECTED) ? WiFi.localIP().toString()
                                                     : String("—");
        ui_show_device_config(host.c_str(), ip.c_str(), FW_VERSION, FE_VERSION,
                              /*startOnInfo=*/false);
    });

    // Sleep-preset tap → shared persist helper + push so an open web client
    // reflects it too.
    ui_set_devcfg_sleep_callback([](uint32_t seconds) {
        ConsoleDisplay::setAndPersistSleepTimeout(seconds);
        g_web.pushDisplayConfig();
    });

    // Settings-tab actions. Check kicks BOTH devices; the two apply paths
    // route through ui_show_confirm; restart confirms then reboots.
    ui_set_devcfg_action_callback([](devcfg_btn_t action) {
        switch (action) {
            case DEVCFG_BTN_CHECK_UPDATES:
                g_ota_checker.kickNow();
                if (g_scale.isConnected()) g_scale.requestScaleOtaCheck();
                break;
            case DEVCFG_BTN_APPLY_CONSOLE: {
                auto cp = g_ota_checker.pending();
                String body = "Flash console to " + cp.firmware_latest +
                              " and restart?";
                ui_show_confirm("Update console", body.c_str(), "Update", []() {
                    g_pendingOta = true;   // loop() runs the console OTA → reboot
                });
                break;
            }
            case DEVCFG_BTN_APPLY_SCALE: {
                const auto& sp = g_scale.scaleOtaPending();
                String body = "Flash scale to " + sp.firmware_latest +
                              "? The scale will restart.";
                ui_show_confirm("Update scale", body.c_str(), "Update", []() {
                    g_scale.requestScaleOtaUpdate();
                    g_scaleOtaActive = true;   // arm progress mirror + routing
                });
                break;
            }
            case DEVCFG_BTN_RESTART:
                ui_show_confirm("Restart", "Restart the console now?",
                                "Restart", []() { delay(200); ESP.restart(); });
                break;
        }
    });

    // After the new-spool wizard saves a record, mirror the existing-tag
    // rescan flow: open the spool-detail screen + arm PendingAms so the
    // next AMS-load auto-assigns to the just-created spool.
    ui_wizard_set_save_callback([](const String& spool_id) {
        dlog("Wizard", "save id=%s heap=%u psram=%u",
             spool_id.c_str(),
             (unsigned)ESP.getFreeHeap(),
             (unsigned)ESP.getFreePsram());
        SpoolRecord rec;
        if (!g_store.findById(spool_id, rec)) {
            ui_show_home();
            return;
        }
        showSpoolDetail(rec);
        g_scale.requestCurrentWeight();
        PendingAms::arm(rec.id);
        ui_set_spool_ams_state(UI_AMS_WAITING);
        // Mirror the active-spool context the existing-tag path sets up
        // so the scale button + auto-close timers behave identically for
        // a freshly-created spool as for a rescanned one.
        g_activeSpoolId         = rec.id;
        g_activeSpoolOpenedMs   = millis();
        g_activeSpoolExpiresAt  = millis() + PendingAms::kDefaultExpiryMs;
    });
    g_web.begin();
    g_wifi.begin(g_web.server());
    g_web.start();

    // Populate onboarding screen with the values we know at boot.
    ui_set_onboarding(g_wifi.getApSsid().c_str(),
                      g_wifi.getSecurityKey().c_str(),
                      "192.168.4.1");

    // Shared SSDP hub: one socket per port, many subscribers. Has to happen
    // after WiFi.begin() — AsyncUDP.listenMulticast silently fails without
    // an interface.
    ssdp_hub_begin();
    g_bambu_discovery.begin();
    g_scale_discovery.begin();

    // Bridge SSDP hits to BambuManager so a configured printer that comes
    // back on a fresh DHCP lease (or simply powers on after the console)
    // gets its IP refreshed and a reconnect kicked, instead of sitting on
    // the stale config and the slow 5 s × 30 s TLS retry cycle.
    g_bambu_discovery.setOnSeen([](const BambuDiscovery::Entry& e) {
        g_bambu.onAnnounce(e.serial, e.ip);
        // Push the discovery list — frontend uses it for the
        // "Add printer" picker. Rate-gated 2 s to absorb NOTIFY bursts.
        g_web.pushDiscoveryPrinters();
    });

    // Kick one active probe so we don't have to wait the full ~30 s for
    // the printer's next periodic NOTIFY when the console boots after
    // the printer is already on.
    g_bambu_discovery.probe();

    // Scale link: SSDP-discovered, WebSocket client.
    g_scale.begin();
    g_scale.onConnect([]() {
        dlog("Scale", "WS connected (heap=%u)", (unsigned)ESP.getFreeHeap());
        JsonDocument d; d["connected"] = true;
        g_web.broadcastDebug("scale_link", d);
        // Pull the scale's current weight immediately. The scale only
        // emits LoadChanged* frames on state transitions, so if the scale
        // has been sitting stable with a load on it since before we
        // connected, we'd never hear about that load otherwise — both the
        // home-screen weight card and the spool-detail live readout would
        // be frozen at "0.0 g" until the user disturbed the scale.
        g_scale.requestCurrentWeight();
    });
    g_scale.onDisconnect([]() {
        dlog("Scale", "WS disconnected (heap=%u)", (unsigned)ESP.getFreeHeap());
        JsonDocument d; d["connected"] = false;
        g_web.broadcastDebug("scale_link", d);
    });
    // Drive the LCD scale-status widget from the richer handshake state so
    // "offline", "no key", and "online" all render distinctly — the old
    // binary connected/disconnected was silently showing "Scale online"
    // whenever a WS had ever connected, even after the link dropped.
    // Map the link-layer handshake into the UI's four-colour LED. The
    // "disconnected / failed" cases split further by whether we have a
    // paired scale name: with a name it's "discovering" (orange — we know
    // which scale to reach, just haven't right now), without a name it's
    // "missing" (red — nothing paired at all).
    auto mapScaleState = [](ScaleLink::Handshake h, const String& name) {
        switch (h) {
            case ScaleLink::Handshake::Encrypted:   return SCALE_LCD_ENCRYPTED;
            case ScaleLink::Handshake::Unencrypted: return SCALE_LCD_UNENCRYPTED;
            case ScaleLink::Handshake::Failed:
            default:
                return name.length() ? SCALE_LCD_DISCOVERING : SCALE_LCD_MISSING;
        }
    };
    g_scale.onHandshakeChanged([=](ScaleLink::Handshake h, const String& name) {
        ui_set_scale_state(mapScaleState(h, name), name.c_str());
    });
    // Seed the LCD so the widget isn't stuck on its placeholder between
    // boot and the first WS event. "Missing" (red) if nothing paired yet,
    // "Discovering" (orange) if a pairing exists but we haven't reached
    // the scale yet.
    ui_set_scale_state(mapScaleState(g_scale.handshake(), g_scale.scaleName()),
                       g_scale.scaleName().c_str());
    g_scale.onWeight([](float grams, const char* state) {
        // Only a freshly placed load wakes the screen. Every other weight
        // frame is skipped: the 1 Hz GetCurrentWeight poll (any open
        // dashboard tab) replies through here too, and waking on those
        // turned the backlight back on within a second of every sleep.
        // A load that stays on the scale keeps the screen on via
        // _keepScreenAwake() in loop().
        if (!strcmp(state, "new")) ConsoleDisplay::wakeIfAsleep();
        int precision = g_scale.scalePrecision();
        ui_set_weight(grams, state, precision);
        // Also drive the spool screen's live readout when it's the active
        // screen — user can watch the reading settle before tapping capture.
        ui_set_spool_live_weight(grams, state);
        // Same goes for the registration wizard's Full/Used/Empty screens.
        ui_wizard_on_weight(grams, state);
        // …and the scale-settings screen / calibration wizard, when
        // they're the visible screen. Both run the live readout off
        // the same weight pipe so the user can watch a tare or a
        // capture settle in real time.
        if (ui_scale_settings_visible()) {
            ui_set_scale_settings_live_weight(grams, state, precision);
        }
        if (ui_calibration_wizard_visible()) {
            ui_calibration_wizard_on_weight(grams, state, precision);
        }
        JsonDocument d;
        d["weight_g"]  = grams;
        d["state"]     = state;
        d["precision"] = precision;
        g_web.broadcastDebug("weight", d);
    });
    // CalibrationStatus events from the scale → keep the LCD's
    // status line up-to-date and seed it on console-connect so the
    // first time the user opens the screen it shows the real point
    // count, not "—".
    g_scale.onCalibrationStatus([](int num_points, int32_t tare_raw) {
        ui_set_scale_settings_status(num_points, tare_raw != 0);
    });
    // Shared entry point for tags read either from the console's own PN532
    // or forwarded from the scale's NFC reader over the WebSocket. Behaviour
    // is identical from the user's perspective: known tag → spool-detail
    // screen, unknown tag → (today) minimal stub + detail screen; (future,
    // task 37) → registration wizard.
    auto handleTagRead = [](const SpoolTag& tag, const char* source) {
        ConsoleDisplay::wake();
        Serial.printf("[%s] tag %s format=%s url=%s\n",
                      source, tag.uid_hex.c_str(), tag.format.c_str(), tag.ndef_url.c_str());
        ui_set_last_tag(tag.uid_hex.c_str(), tag.ndef_url.c_str());

        // Known tag → straight to the detail screen (no regression).
        // Unknown tag → registration wizard (new). The wizard itself handles
        // the "drop second scan while active" case.
        SpoolRecord rec;
        bool is_new = !g_store.findByTagId(tag.uid_hex, rec);

        if (is_new) {
            // The wizard takes the screen: drop the previous spool's
            // AMS-wait / auto-close timers, else their ui_show_home()
            // yanks the wizard away mid-flow.
            if (ui_wizard_start(tag)) {
                g_activeSpoolId = "";
                g_activeSpoolExpiresAt = 0;
                g_spoolAutoCloseAt = 0;
            }
        } else {
            showSpoolDetail(rec);
            g_scale.requestCurrentWeight();

            // Arm the AMS auto-assignment latch. BambuPrinter::_parseAms will
            // consume it the next time it sees any connected printer's tray
            // transition from empty → populated within the 2-minute window,
            // push this spool's tray metadata there, and persist the slot
            // mapping in the per-printer override table.
            PendingAms::arm(rec.id);
            ui_set_spool_ams_state(UI_AMS_WAITING);

            // Active-spool context: the scale button can now "capture current
            // weight" on this spool, and the screen stays open until EITHER
            // a Bambu AMS tray load triggers the assigned callback OR the
            // PendingAms expiry window elapses with no load. Mirror the
            // PendingAms timeout locally so we close the screen on timeout
            // without racing the PendingAms claim path.
            g_activeSpoolId        = rec.id;
            g_activeSpoolOpenedMs  = millis();
            g_activeSpoolExpiresAt = millis() + PendingAms::kDefaultExpiryMs;
            g_spoolAutoCloseAt     = 0;
        }

        JsonDocument d;
        d["uid"]    = tag.uid_hex;
        d["url"]    = tag.ndef_url;
        d["format"] = tag.format;
        d["source"] = source;
        d["new"]    = is_new;
        g_web.broadcastDebug("nfc", d);
    };
    // Debug tag injection (POST /api/debug/lcd/tag, AsyncTCP): copy the uid,
    // publish the flag; loop() runs handleTagRead on loopTask.
    s_handleTagRead = handleTagRead;
    g_web.onInjectTag([](const char* uid) {
        bool expected = false;
        if (s_injTagPending.load()) return false;
        strlcpy(s_injTagUid, uid, sizeof(s_injTagUid));
        for (char* c = s_injTagUid; *c; ++c) *c = toupper((unsigned char)*c);
        return s_injTagPending.compare_exchange_strong(expected, true);
    });
    // Capture the helper into both callback lambdas via [=] — it holds no
    // non-capturable state and is cheap to copy.
    g_scale.onTag([handleTagRead](const char* uid, const char* url, bool bambu) {
        // Scale forwards raw UID + URL + a "looks-like-Bambu" flag. We
        // manufacture a SpoolTag locally so the rest of the flow doesn't
        // care which reader produced it.
        SpoolTag tag;
        tag.uid_hex  = uid ? uid : "";
        tag.ndef_url = url ? url : "";
        tag.format   = bambu ? "BambuLab" : "Unknown";
        SpoolTag::parseUrl(tag.ndef_url, tag);   // refines format + parsed_*
        handleTagRead(tag, "Scale");
    });

    // Scale physical button → "capture current weight" for the spool the
    // user just scanned on the scale. Requires an active spool context and
    // a stable scale reading; mirrors the LCD's CAPTURE_CURRENT button
    // path so there's one source of truth (captureCurrentWeightForSpool).
    g_scale.onButton([]() {
        if (g_activeSpoolId.isEmpty()) {
            Serial.println("[ScaleBtn] pressed — no active spool, ignored");
            g_scale.sendButtonResponse(false);
            return;
        }
        // If the AMS-load context has already expired, the spool-detail
        // screen is about to be dismissed by the loop() timeout check;
        // don't start a fresh capture right at the deadline.
        if ((int32_t)(millis() - g_activeSpoolExpiresAt) >= 0) {
            Serial.println("[ScaleBtn] pressed — spool context expired, ignored");
            g_scale.sendButtonResponse(false);
            return;
        }
        Serial.printf("[ScaleBtn] pressed — capture on %s\n",
                      g_activeSpoolId.c_str());
        if (captureCurrentWeightForSpool(g_activeSpoolId)) {
            // Refresh the on-screen values from the updated record — the
            // user sees the new weight_current immediately — and leave the
            // screen open so they can keep watching for the AMS load.
            // The screen will close on either the AMS-assigned callback
            // (2.5 s after claim) or the PendingAms expiry (handled in
            // loop()), whichever comes first.
            SpoolRecord rec;
            if (g_store.findById(g_activeSpoolId, rec)) {
                showSpoolDetail(rec);
                // showSpoolDetail calls ui_show_spool which resets the
                // AMS status line; restore the "waiting for load…" hint
                // so the user doesn't think the latch got cleared.
                ui_set_spool_ams_state(UI_AMS_WAITING);
                // Briefly flash the freshly-captured weight so the user's
                // eye is drawn to the number that just changed.
                ui_flash_spool_current();
            }
            // ACK the scale so its RGB LED plays the "capture ok" pattern.
            g_scale.sendButtonResponse(true);
        } else {
            // No stable reading / unknown record / zero weight — tell the
            // scale so it plays the "capture fail" pattern instead.
            g_scale.sendButtonResponse(false);
        }
    });

    // BambuPrinter notifies us when a scanned spool has just been auto-
    // assigned to an AMS tray. Schedule an auto-close of the spool-detail
    // screen so the user sees the confirmation banner briefly (already
    // applied in ui_set_spool_ams_state) before returning home.
    BambuPrinter::setOnSpoolAssigned([](const String& spool_id,
                                        const String& printer,
                                        int ams_unit, int slot_id) {
        Serial.printf("[Spool] %s assigned to %s AMS %d slot %d\n",
                      spool_id.c_str(), printer.c_str(), ams_unit, slot_id);
        if (g_activeSpoolId.isEmpty() || g_activeSpoolId != spool_id) return;
        g_spoolAutoCloseAt = millis() + SPOOL_AUTOCLOSE_MS;
    });

    // On-device PN532.
    g_nfc.begin();
    g_nfc.onTag([handleTagRead](const SpoolTag& tag) {
        handleTagRead(tag, "NFC");
    });

    // Confirm-screen callback. Fires from the weight-confirm screen
    // (ui_show_weight_confirm) after the user taps Accept or Cancel.
    // Common pattern in both branches: rehydrate the spool record and
    // re-show the spool detail screen so the AMS-waiting latch keeps
    // running — leaving the staging context intact is the entire
    // point of routing through a confirmation rather than going home.
    ui_set_weight_confirm_callback([](weight_confirm_action_t action) {
        SpoolRecord rec;
        bool found = !g_activeSpoolId.isEmpty() &&
                     g_store.findById(g_activeSpoolId, rec);
        if (action == WEIGHT_CONFIRM_ACCEPT && found &&
            g_pendingNewFilamentG >= 0) {
            rec.weight_current        = g_pendingNewFilamentG;
            rec.consumed_since_weight = 0;
            g_store.upsert(rec);
            Serial.printf("[Spool] accepted weight_current=%dg for %s\n",
                          g_pendingNewFilamentG, rec.id.c_str());
            g_store.findById(g_activeSpoolId, rec);   // refresh after upsert
        }
        g_pendingNewFilamentG = -1;
        if (found) {
            // Stay on the spool screen and re-arm the AMS-waiting hint
            // so the user knows the latch is still active. The original
            // active-spool deadline (g_activeSpoolExpiresAt) is
            // unchanged — the confirm flow doesn't extend nor
            // shrink the load window.
            showSpoolDetail(rec);
            ui_set_spool_ams_state(UI_AMS_WAITING);
        } else {
            g_activeSpoolId = "";
            g_spoolAutoCloseAt = 0;
            ui_show_home();
        }
    });

    // Button callback from the spool screen.
    //   CAPTURE_CURRENT — opens the weight-confirm screen with the
    //                     existing filament-only weight vs the
    //                     proposed (scale - core) one. Persistence
    //                     happens on Accept inside the confirm
    //                     callback above. The spool screen stays in
    //                     context throughout (g_activeSpoolId / AMS
    //                     latch unchanged).
    //   CAPTURE_EMPTY   — stamps weight_core (no confirm, no go-home;
    //                     the value just lands and the spool screen
    //                     refreshes so the next CAPTURE_CURRENT has
    //                     a real core to subtract).
    //   CLOSE           — explicit user dismiss → home.
    ui_set_spool_callback([](spool_btn_t action, const char* spool_id) {
        if (action == SPOOL_BTN_CLOSE) {
            g_activeSpoolId = "";
            g_spoolAutoCloseAt = 0;
            ui_show_home();
            return;
        }

        SpoolRecord rec;
        if (!g_store.findById(String(spool_id), rec)) {
            // Spool deleted out from under us (web UI race) — nothing
            // sensible to do, return to home.
            g_activeSpoolId = "";
            g_spoolAutoCloseAt = 0;
            ui_show_home();
            return;
        }

        if (action == SPOOL_BTN_LOAD_INTO) {
            // Explicit destination step. Works even for the H2S external
            // holder, which never produces the empty->populated edge the
            // auto-claim needs. Pick the first connected printer (same as
            // the home AMS panel).
            const BambuPrinter* bp = nullptr;
            for (const auto& pp : g_bambu.printers()) {
                if (pp && pp->state().link == BambuLinkState::Connected) { bp = pp.get(); break; }
            }
            if (!bp) {
                ui_set_spool_ams_state(UI_AMS_FAILED);
                return;
            }
            if (PendingAms::peek().isEmpty()) {
                ui_set_spool_ams_state(UI_AMS_FAILED);
                return;
            }
            g_destPrinterSerial = bp->config().serial;
            UiAmsSlot slots[5] = {};   // 5 * ~64 B, fine on the lvgl task stack
            _buildDestSlots(bp->state(), slots);
            const char* nm = bp->config().name.length() ? bp->config().name.c_str()
                                                        : bp->config().serial.c_str();
            ui_show_destination(nm, slots);
            return;
        }

        if (action == SPOOL_BTN_CAPTURE_CURRENT) {
            if (!g_scale.hasStableWeight()) {
                Serial.println("[Spool] capture: no stable reading — stay on screen");
                return;
            }
            int g = (int)g_scale.lastWeightG();
            int core = _resolveCoreWeight(rec);
            int proposed = -1;
            if (core > 0 && g > 0) {
                proposed = g - core;
                if (proposed < 0) proposed = 0;
            }
            // Build a friendly title for the confirm header.
            String title = rec.brand.length() ? rec.brand : String("Spool");
            if (rec.material_type.length()) title += " " + rec.material_type;
            // Stash for the accept handler.
            g_pendingNewFilamentG = proposed;
            ui_show_weight_confirm(title.c_str(),
                                   rec.weight_current,
                                   proposed);
            return;
        }

        if (action == SPOOL_BTN_CAPTURE_EMPTY) {
            if (!g_scale.hasStableWeight()) {
                Serial.println("[Spool] capture-empty aborted: no stable reading");
                return;
            }
            int g = (int)g_scale.lastWeightG();
            rec.weight_core = g;
            if (!rec.brand.isEmpty() && !rec.material_type.isEmpty() &&
                rec.weight_advertised > 0) {
                CoreWeights::set(rec.brand, rec.material_type, rec.weight_advertised, g);
            }
            g_store.upsert(rec);
            Serial.printf("[Spool] captured weight_core=%dg for %s\n", g, rec.id.c_str());
            // Refresh the spool screen so the user sees the new core
            // value immediately. AMS latch stays armed.
            g_store.findById(String(spool_id), rec);
            showSpoolDetail(rec);
            ui_set_spool_ams_state(UI_AMS_WAITING);
            ui_flash_spool_current();
        }
    });

    // Choose-destination callback (lvgl task; non-blocking: claimPendingExplicit
    // only validates + queues, BambuPrinter::loop() on loopTask does the MQTT
    // publish -- identical to POST /api/printers/<serial>/claim-pending).
    //   -1 = Cancel -> back to the spool screen (latch stays armed).
    ui_set_destination_callback([](int idx) {
        SpoolRecord rec;
        bool have = !g_activeSpoolId.isEmpty() && g_store.findById(g_activeSpoolId, rec);
        if (idx < 0) {
            if (have) {
                showSpoolDetail(rec);
                ui_set_spool_ams_state(UI_AMS_WAITING);
            } else {
                ui_show_home();
            }
            return;
        }
        BambuPrinter* p = g_bambu.find(g_destPrinterSerial);
        if (!p) { ui_destination_set_notice("Printer not found"); return; }
        int unit = idx < 4 ? 0 : 254;
        int slot = idx < 4 ? idx : 0;
        String spool_id;
        switch (p->claimPendingExplicit(unit, slot, &spool_id)) {
        case BambuPrinter::ClaimResult::Queued:
            dlog("ui", "dest: claim queued spool=%s unit=%d slot=%d",
                 spool_id.c_str(), unit, slot);
            if (have) showSpoolDetail(rec); else ui_show_home();
            // BambuPrinter publishes the AMS setting from loopTask, then
            // ui_set_spool_ams_state + the onSpoolAssigned hook (auto-close
            // after 2.5 s) take over.
            if (have) ui_set_spool_ams_state(UI_AMS_SENDING);
            break;
        case BambuPrinter::ClaimResult::NothingPending:
            ui_destination_set_notice("Scan expired - rescan the tag"); break;
        case BambuPrinter::ClaimResult::NotConnected:
            ui_destination_set_notice("Printer not connected"); break;
        case BambuPrinter::ClaimResult::NoSuchTray:
            ui_destination_set_notice("Printer has no such slot"); break;
        case BambuPrinter::ClaimResult::Busy:
            ui_destination_set_notice("Busy - try again"); break;
        default:
            ui_destination_set_notice("Cannot assign"); break;
        }
    });

    // Initial screen
    if (g_wifi.getState() == WifiState::Unconfigured ||
        g_wifi.getState() == WifiState::Failed) {
        ui_show_onboarding();
    } else {
        ui_show_home();
        g_showedHome = true;
    }

    // Tap-on-tile → slot detail screen. We build the UiSlotDetail from
    // live state here (rather than caching it in the UI layer) so the
    // user always sees fresh data when opening the screen. Looks at AMS
    // unit 0's trays for slots 0..3 and the external vt_tray for slot 4.
    // Refresh button on the printer card → re-probe SSDP and force a
    // reconnect on every configured printer. Same payload as the web
    // POST /api/printers/refresh — keeps the LCD and the web in sync.
    // Also tagged into the dlog ring so a "the button does nothing"
    // bug report can be verified remotely via /api/logs?tag=ui.
    ui_set_printer_refresh_callback([]() {
        Serial.println("[UI] Printer refresh tapped");
        dlog("ui", "reconnect tapped: probe + reconnectAll");
        g_bambu_discovery.probe();
        g_bambu.reconnectAll();
    });

    // ── Scale settings + calibration wizard wiring ───────────
    // Tap on the home-screen Scale card opens the settings screen.
    // Seed it with whatever CalibrationStatus snapshot ScaleLink has
    // already received (cached across link drops, refreshed on every
    // reconnect from the scale's onConnected handler).
    ui_set_scale_settings_tap_callback([]() {
        Serial.println("[UI] Scale card tapped");
        ui_set_scale_settings_status(g_scale.calNumPoints(),
                                     g_scale.calTareRaw() != 0);
        if (g_scale.lastWeightMs() > 0) {
            ui_set_scale_settings_live_weight(g_scale.lastWeightG(),
                                              g_scale.lastWeightState().c_str(),
                                              g_scale.scalePrecision());
        }
        ui_show_scale_settings();
        // Pull a fresh weight from the scale so the readout settles
        // quickly without waiting for the next state-change event.
        g_scale.requestCurrentWeight();
    });
    // Buttons on the scale-settings screen → ScaleLink commands.
    // The CalibrationStatus push from the scale handles UI feedback,
    // so these are pure fire-and-forget actions here.
    ui_set_scale_settings_callback([](scale_btn_t action) {
        switch (action) {
            case SCALE_BTN_TARE:
                Serial.println("[UI] Scale tare");
                g_scale.tare();
                break;
            case SCALE_BTN_ADD_POINT: {
                auto presets = CalibrationPresets::list();
                Serial.printf("[UI] Calibration wizard: %u presets\n",
                              (unsigned)presets.size());
                ui_start_calibration_wizard(presets.data(), presets.size());
                // Force a refresh so the wizard's step-2 readout has
                // the latest reading instantly when the user picks.
                g_scale.requestCurrentWeight();
                break;
            }
            case SCALE_BTN_CLEAR:
                Serial.println("[UI] Scale clear calibration");
                g_scale.clearCalPoints();
                break;
            case SCALE_BTN_CLOSE:
                Serial.println("[UI] Scale settings close");
                ui_show_home();
                break;
        }
    });
    // Wizard's Capture button → addCalPoint. The scale will push back
    // CalibrationStatus once the new point is persisted, which tickles
    // the status line on the next return to scale settings.
    ui_set_calibration_capture_callback([](int weight) {
        Serial.printf("[UI] Calibration capture %d g\n", weight);
        g_scale.addCalPoint((int32_t)weight);
    });
    // When the wizard transitions from "pick" to "capture", refresh
    // the scale's last known state so the Capture-button gating runs
    // against current data — particularly important right after a
    // Clear, when the scale stays in Uncalibrated and never re-emits
    // a state event on its own.
    ui_set_calibration_capture_enter_callback([]() {
        g_scale.requestCurrentWeight();
    });

    ui_set_slot_tap_callback([](int slot_idx) {
        UiSlotDetail d = {};
        const BambuPrinter* bp = nullptr;
        for (const auto& pp : g_bambu.printers()) {
            if (pp && pp->state().link == BambuLinkState::Connected) { bp = pp.get(); break; }
        }
        if (!bp) {
            // Nothing to show — stay on home.
            return;
        }
        // Stash the (printer, slot) the user is currently viewing so the
        // separate "Import from printer" callback below can resolve it
        // without needing UI plumbing to round-trip a context pointer.
        g_lastSlotPrinterSerial = bp->config().serial;
        g_lastSlotIdx = slot_idx;
        const PrinterState& s = bp->state();
        const char* name = bp->config().name.length() ? bp->config().name.c_str()
                                                      : bp->config().serial.c_str();
        snprintf(d.printer_name, sizeof(d.printer_name), "%s", name);

        // Resolve the AmsTray this slot refers to. Slots 0..3 map to AMS
        // unit 0's trays; slot 4 is the external spool holder (vt_tray).
        const AmsTray* tr = nullptr;
        if (slot_idx >= 0 && slot_idx < 4) {
            if (s.ams_count > 0) tr = &s.ams[0].trays[slot_idx];
            snprintf(d.slot_label, sizeof(d.slot_label), "AMS 1.%d", slot_idx + 1);
        } else if (slot_idx == 4) {
            if (s.has_vt_tray) tr = &s.vt_tray;
            snprintf(d.slot_label, sizeof(d.slot_label), "Ext");
        } else {
            return;
        }

        if (tr) {
            d.active = (s.active_tray == tr->id);
            snprintf(d.material, sizeof(d.material), "%s", tr->tray_type.c_str());
            if (tr->tray_color.length() >= 6) {
                d.color_rgb = (uint32_t)strtoul(
                    tr->tray_color.substring(0, 6).c_str(), nullptr, 16);
            }
            d.remain_pct          = tr->remain_pct;
            d.k                   = tr->k;
            d.cali_idx            = tr->cali_idx;
            d.mapped_via_override = tr->mapped_via_override;
            d.ams_nozzle_min_c    = tr->nozzle_min_c;
            d.ams_nozzle_max_c    = tr->nozzle_max_c;
            snprintf(d.ams_tray_info_idx, sizeof(d.ams_tray_info_idx), "%s",
                     tr->tray_info_idx.c_str());
            snprintf(d.tag_uid, sizeof(d.tag_uid), "%s", tr->tag_uid.c_str());

            if (tr->mapped_spool_id.length()) {
                SpoolRecord rec;
                if (g_store.findById(tr->mapped_spool_id, rec)) {
                    d.has_spool = true;
                    snprintf(d.spool_id,         sizeof(d.spool_id),         "%s", rec.id.c_str());
                    snprintf(d.spool_tag_id,     sizeof(d.spool_tag_id),     "%s", rec.tag_id.c_str());
                    snprintf(d.brand,            sizeof(d.brand),            "%s", rec.brand.c_str());
                    snprintf(d.material_subtype, sizeof(d.material_subtype), "%s", rec.material_subtype.c_str());
                    snprintf(d.color_name,       sizeof(d.color_name),       "%s", rec.color_name.c_str());
                    // Mirror the material onto the record's type if the AMS
                    // didn't report one (SpoolHard-tagged spools often don't).
                    if (!d.material[0] && rec.material_type.length()) {
                        snprintf(d.material, sizeof(d.material), "%s", rec.material_type.c_str());
                    }
                    // color_code: store just the 6-hex RRGGBB — strtoul handles
                    // that in the UI layer.
                    snprintf(d.color_code, sizeof(d.color_code), "%s",
                             rec.color_code.length() >= 6
                                 ? rec.color_code.substring(0, 6).c_str()
                                 : "");
                    d.weight_current_g        = rec.weight_current;
                    d.weight_advertised_g     = rec.weight_advertised;
                    d.weight_core_g           = rec.weight_core;
                    d.weight_new_g            = rec.weight_new;
                    d.consumed_since_weight_g = rec.consumed_since_weight;
                    d.nozzle_temp_min         = rec.nozzle_temp_min;
                    d.nozzle_temp_max         = rec.nozzle_temp_max;
                    d.density                 = rec.density;
                    snprintf(d.slicer_filament, sizeof(d.slicer_filament), "%s", rec.slicer_filament.c_str());
                    snprintf(d.note,            sizeof(d.note),            "%s", rec.note.c_str());
                }
            }
        } else {
            // Slot not reported (e.g. AMS 0 missing, or external tray not
            // present on this printer). Keep label + printer_name; the UI
            // will render "Empty slot".
        }

        ui_show_slot_detail(&d);
    });

    // "Import from printer" tap on the slot-detail screen. Mirrors the web
    // POST /api/printers/<serial>/import-ams-spool flow: resolves the
    // tray the user is looking at, runs applyAmsTrayToSpool(), persists,
    // and surfaces the outcome in the on-screen notice line.
    ui_set_slot_import_callback([]() {
        if (g_lastSlotPrinterSerial.isEmpty() || g_lastSlotIdx < 0) {
            ui_slot_detail_set_import_notice("No slot in context.");
            return;
        }
        BambuPrinter* bp = g_bambu.find(g_lastSlotPrinterSerial);
        if (!bp) {
            ui_slot_detail_set_import_notice("Printer disconnected.");
            return;
        }
        const PrinterState& s = bp->state();
        const AmsTray* tr = nullptr;
        if (g_lastSlotIdx >= 0 && g_lastSlotIdx < 4 && s.ams_count > 0) {
            tr = &s.ams[0].trays[g_lastSlotIdx];
        } else if (g_lastSlotIdx == 4 && s.has_vt_tray) {
            tr = &s.vt_tray;
        }
        if (!tr || tr->id < 0) {
            ui_slot_detail_set_import_notice("Slot empty.");
            return;
        }
        if (tr->mapped_spool_id.isEmpty()) {
            ui_slot_detail_set_import_notice("No spool mapped.");
            return;
        }
        SpoolRecord rec;
        if (!g_store.findById(tr->mapped_spool_id, rec)) {
            ui_slot_detail_set_import_notice("Spool not found.");
            return;
        }
        std::vector<String> changed = applyAmsTrayToSpool(*tr, rec);
        if (changed.empty()) {
            ui_slot_detail_set_import_notice("Already in sync.");
            return;
        }
        if (!g_store.upsert(rec)) {
            ui_slot_detail_set_import_notice("Save failed.");
            return;
        }
        // Build a compact summary — the slot-detail screen only has ~2
        // lines of room for it, so prefer "N fields: a, b, c" over the
        // dump-everything format. Truncated by the label's wrap mode.
        String msg = "Imported ";
        msg += changed.size();
        msg += changed.size() == 1 ? " field: " : " fields: ";
        for (size_t i = 0; i < changed.size(); ++i) {
            if (i) msg += ", ";
            msg += changed[i];
        }
        ui_slot_detail_set_import_notice(msg.c_str());
    });

    // Spawn the scale_link task so _ws.loop() runs independently of the
    // main loop's bambu/FTPS/MQTT work. Pre-task split the WS link
    // would silent-flap every ~17-19 s on this build because main loop
    // blocked the lib's heartbeat servicing. Must happen AFTER
    // g_scale.begin() (which loads NVS state + registers callbacks)
    // and AFTER WiFi is up enough that the first connect attempt has
    // a chance — but begin()/connect() are gated on WiFi.status()
    // anyway, so spawning here is safe.
    g_scale.beginTask();

    Serial.println("[Main] Init complete");
}

// Refresh the home-screen footer strip (hostname + IP). Needed as a
// periodic tick rather than a one-shot setup() call because the device
// boots into `ui_show_home()` directly when WiFi credentials are already
// stored — the onboarding → home transition block in loop() below never
// fires, so the footer labels would otherwise stay on their "—"
// placeholders forever.
// Screen-sleep exceptions, checked from the 1 Hz block: the idle timer is
// held (and a sleeping screen woken) while any printer is printing or
// paused, or a spool sits on the scale. Otherwise sleep_timeout_s applies.
static constexpr float kScaleSpoolMinG = 50.f;  // above empty-platform drift
static bool _keepScreenAwake() {
    for (const auto& p : g_bambu.printers()) {
        const auto& st = p->state();
        if (st.link == BambuLinkState::Connected &&
            (st.gcode_state == "RUNNING" || st.gcode_state == "PAUSE")) return true;
    }
    if (g_scale.isConnected()) {
        const String& ws = g_scale.lastWeightState();
        if ((ws == "new" || ws == "stable" || ws == "unstable") &&
            g_scale.lastWeightG() >= kScaleSpoolMinG) return true;
    }
    return false;
}

// ── Change-detection helpers for the 1 Hz LCD refresh (loopTask only) ──
// FNV-1a over the displayed values. Hashing happens on loopTask, which is
// also the only writer of PrinterState (g_bambu.update()), so no cross-task
// reads. A skipped refresh is always re-forced after kLcdSafetyMs.
static constexpr uint32_t kLcdSafetyMs = 5000;
static inline void _fnv(uint32_t& h, const void* p, size_t n) {
    const uint8_t* b = (const uint8_t*)p;
    for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 16777619u; }
}
static inline void _fnvS(uint32_t& h, const String& s) {
    _fnv(h, s.c_str(), s.length()); uint8_t z = 0xff; _fnv(h, &z, 1);
}
template <typename T> static inline void _fnvV(uint32_t& h, T v) { _fnv(h, &v, sizeof(v)); }

// ── Home-UI snapshot (loopTask -> lvgl task) ──────────────────────────
// loopTask still hashes state, decides WHEN a tile needs repainting and builds
// the display values (it owns PrinterState / Strings / store lookups). It no
// longer calls ui_set_* (which block on lv_lock while the lvgl task renders):
// it publishes a fixed-size POD section here and an lv_timer on the lvgl task
// applies it. Sections are independent (own seq) so a later publish of one
// never clobbers an unapplied other. No Strings cross the task boundary.
//
// LOCKING: lv_timer callbacks run inside lv_timer_handler() with lv_lock held
// (LV_USE_OS=FREERTOS -> recursive mutex), and every ui_set_* does its own
// lv_lock()/lv_unlock() -> recursive re-entry, no deadlock. Order is
// lv_lock -> s_homeMtx (leaf, memcpy only, never held across a ui_* call);
// loopTask takes only s_homeMtx and never lv_lock here.
struct HomeSnap {
    char     host[64];      uint8_t wifiState;
    char     ip[20];
    bool     amsHas;        char status[48];
    bool     prnShow;       // show the printer card (connected OR offline-with-name)
    UiAmsSlot slots[5];     UiPrinterSnapshot psnap;
    bool     otaShow;       char otaText[96];
    UiJobSnapshot job;      // job view (HS_JOB)
    UiJobReceipt  rcpt;     // end-of-print receipt request (HS_RCPT)
};
// HS_JOBOPEN carries no data: each bump asks the lvgl task to open the job
// view (print start, once per job) if Home/job/receipt is on screen.
enum { HS_FOOT, HS_IP, HS_AMS, HS_OTA, HS_JOB, HS_JOBOPEN, HS_RCPT, HS_N };
static HomeSnap                  s_hs = {};
static std::atomic<uint32_t>     s_hsSeq[HS_N];       // bumped by loopTask
static uint32_t                  s_hsApplied[HS_N];   // lvgl task only
static SemaphoreHandle_t         s_homeMtx = nullptr;

static inline void _hsPublishBegin() { xSemaphoreTake(s_homeMtx, portMAX_DELAY); }
static inline void _hsPublishEnd(int sec) {
    s_hsSeq[sec].fetch_add(1);
    xSemaphoreGive(s_homeMtx);
}

// lv_timer callback (lvgl task, lv_lock already held).
static void _homeUiTimerCb(lv_timer_t*) {
    if (s_hsSeq[HS_FOOT].load() != s_hsApplied[HS_FOOT]) {
        char host[sizeof(s_hs.host)]; uint8_t ws;
        xSemaphoreTake(s_homeMtx, portMAX_DELAY);
        s_hsApplied[HS_FOOT] = s_hsSeq[HS_FOOT].load();
        memcpy(host, s_hs.host, sizeof(host)); ws = s_hs.wifiState;
        xSemaphoreGive(s_homeMtx);
        ui_set_hostname(host, (wifi_lcd_state_t)ws);
    }
    if (s_hsSeq[HS_IP].load() != s_hsApplied[HS_IP]) {
        char ip[sizeof(s_hs.ip)];
        xSemaphoreTake(s_homeMtx, portMAX_DELAY);
        s_hsApplied[HS_IP] = s_hsSeq[HS_IP].load();
        memcpy(ip, s_hs.ip, sizeof(ip));
        xSemaphoreGive(s_homeMtx);
        ui_set_ip(ip);
    }
    if (s_hsSeq[HS_AMS].load() != s_hsApplied[HS_AMS]) {
        bool has, prn; char status[sizeof(s_hs.status)];
        UiAmsSlot slots[5]; UiPrinterSnapshot ps;
        xSemaphoreTake(s_homeMtx, portMAX_DELAY);
        s_hsApplied[HS_AMS] = s_hsSeq[HS_AMS].load();
        has = s_hs.amsHas; prn = s_hs.prnShow;
        memcpy(status, s_hs.status, sizeof(status));
        memcpy(slots, s_hs.slots, sizeof(slots));
        ps = s_hs.psnap;
        xSemaphoreGive(s_homeMtx);
        // AMS tiles only when a connected printer reports them; the printer
        // card shows whenever a printer is configured (its own `connected`
        // flag picks "online" vs the offline/retry card). A null card is the
        // only "No printer" (nothing configured) state.
        if (has) ui_set_ams_panel(status, slots);
        else     ui_set_ams_panel(nullptr, nullptr);
        if (prn) ui_set_printer_panel(&ps);
        else     ui_set_printer_panel(nullptr);
    }
    if (s_hsSeq[HS_OTA].load() != s_hsApplied[HS_OTA]) {
        char text[sizeof(s_hs.otaText)]; bool show;
        xSemaphoreTake(s_homeMtx, portMAX_DELAY);
        s_hsApplied[HS_OTA] = s_hsSeq[HS_OTA].load();
        memcpy(text, s_hs.otaText, sizeof(text)); show = s_hs.otaShow;
        xSemaphoreGive(s_homeMtx);
        ui_set_ota_banner(show, show ? text : nullptr);
    }
    if (s_hsSeq[HS_JOB].load() != s_hsApplied[HS_JOB]) {
        static UiJobSnapshot js;   // lvgl task only; ~400 B kept off its stack
        xSemaphoreTake(s_homeMtx, portMAX_DELAY);
        s_hsApplied[HS_JOB] = s_hsSeq[HS_JOB].load();
        js = s_hs.job;
        xSemaphoreGive(s_homeMtx);
        ui_set_job_view(&js);
        // The job ended while its view was open and no receipt follows
        // (e.g. printer went offline): don't leave a stale screen up.
        if (!js.active && ui_job_view_visible()) ui_show_home();
    }
    if (s_hsSeq[HS_RCPT].load() != s_hsApplied[HS_RCPT]) {
        static UiJobReceipt rc;
        xSemaphoreTake(s_homeMtx, portMAX_DELAY);
        s_hsApplied[HS_RCPT] = s_hsSeq[HS_RCPT].load();
        rc = s_hs.rcpt;
        xSemaphoreGive(s_homeMtx);
        if (ui_job_may_take_screen()) ui_show_job_receipt(&rc);
    }
    if (s_hsSeq[HS_JOBOPEN].load() != s_hsApplied[HS_JOBOPEN]) {
        s_hsApplied[HS_JOBOPEN] = s_hsSeq[HS_JOBOPEN].load();
        if (ui_job_may_take_screen()) ui_show_job_view();
    }
}
// Call once after ui_init() (setup, loopTask).
static void _homeUiBegin() {
    s_homeMtx = xSemaphoreCreateMutex();
    lv_lock();
    lv_timer_create(_homeUiTimerCb, 100, nullptr);
    lv_unlock();
}

static void _refreshHomeFooterImpl();
static void _refreshHomeFooter() {
    static uint32_t s_lastHash = 0, s_lastMs = 0;
    static bool s_valid = false;
    uint32_t h = 2166136261u;
    _fnvV(h, (int)g_wifi.getState());
    _fnvV(h, (int)WiFi.status());
    _fnvS(h, g_wifi.getDeviceName());
    uint32_t now = millis();
    if (s_valid && h == s_lastHash && (now - s_lastMs) < kLcdSafetyMs) return;
    s_valid = true; s_lastHash = h; s_lastMs = now;
    _refreshHomeFooterImpl();
}
static void _refreshHomeFooterImpl() {
    // Map the firmware-facing WifiState into the UI's four-state enum.
    // Unconfigured/Failed both drive the provisioning SoftAP (orange);
    // Connecting is yellow; Connected is green; anything else renders
    // muted grey.
    wifi_lcd_state_t wifi_state = WIFI_LCD_DISCONNECTED;
    switch (g_wifi.getState()) {
        case WifiState::Connected:    wifi_state = WIFI_LCD_CONNECTED;   break;
        case WifiState::Connecting:   wifi_state = WIFI_LCD_CONNECTING;  break;
        case WifiState::Unconfigured:
        case WifiState::Failed:       wifi_state = WIFI_LCD_AP;          break;
    }

    // Hostname tracks the device name regardless of link state — it's
    // still useful info (next boot it'll be reachable at that name).
    // mDNS normalisation: lowercase, spaces→dashes, + ".local".
    String host = g_wifi.getDeviceName();
    host.toLowerCase();
    host.replace(' ', '-');
    if (host.length()) host += ".local";
    _hsPublishBegin();
    snprintf(s_hs.host, sizeof(s_hs.host), "%s", host.c_str());
    s_hs.wifiState = (uint8_t)wifi_state;
    _hsPublishEnd(HS_FOOT);

    // IP only makes sense when the STA interface is up.
    if (WiFi.status() == WL_CONNECTED) {
        static String s_last_ip;
        String ip = WiFi.localIP().toString();
        if (ip != s_last_ip) {
            _hsPublishBegin();
            snprintf(s_hs.ip, sizeof(s_hs.ip), "%s", ip.c_str());
            _hsPublishEnd(HS_IP);
            s_last_ip = ip;
        }
    }
}

// Refresh the home-screen AMS panel from the first connected Bambu printer.
// Called once per second from loop(). Kept deliberately simple: walk the
// printer list, pick the first one whose link is Connected, snapshot slots
// 0..3 of AMS unit 0 + the external tray, and hand the array to the UI.
//
// Multi-printer setups see only the first connected printer here — the web
// dashboard shows all of them. The LCD is a glance-value aimed at "what's in
// front of me right now"; cycling between printers on the LCD is a future
// nicety.
static void _refreshHomeAmsPanelImpl();
static void _hashTray(uint32_t& h, const AmsTray& t) {
    _fnvV(h, t.id); _fnvS(h, t.tray_type); _fnvS(h, t.tray_color);
    _fnvS(h, t.tag_uid); _fnvV(h, t.remain_pct); _fnvV(h, t.k);
    _fnvS(h, t.mapped_spool_id);
}
static void _refreshHomeAmsPanel() {
    // Nothing visible while the LCD is asleep; the next 1 s tick after wake
    // repaints (ui_set_*_panel also skip identical snapshots). Invalidate
    // the change-hash so the first awake tick always repaints.
    static uint32_t s_lastHash = 0, s_lastMs = 0;
    static bool s_valid = false;
    if (ConsoleDisplay::isAsleep()) { s_valid = false; return; }

    // Hash everything the panel/printer card displays (plus the spool-store
    // generation, which covers weight/colour/material fallbacks).
    uint32_t h = 2166136261u;
    _fnvV(h, g_store.generation());
    for (const auto& pp : g_bambu.printers()) {
        if (!pp) continue;
        const PrinterState& s = pp->state();
        _fnvV(h, (int)s.link);
        if (s.link != BambuLinkState::Connected) continue;
        _fnvS(h, pp->config().name); _fnvS(h, pp->config().serial);
        _fnvS(h, s.gcode_state);
        _fnvV(h, s.progress_pct); _fnvV(h, s.layer_num); _fnvV(h, s.total_layers);
        _fnvV(h, (int)(s.nozzle_temp * 10.f)); _fnvV(h, (int)(s.bed_temp * 10.f));
        _fnvV(h, s.active_tray); _fnvV(h, s.ams_count); _fnvV(h, s.has_vt_tray);
        if (s.ams_count > 0)
            for (int t = 0; t < 4; ++t) _hashTray(h, s.ams[0].trays[t]);
        if (s.has_vt_tray) _hashTray(h, s.vt_tray);
        break;   // LCD shows the first connected printer only
    }
    uint32_t now = millis();
    if (s_valid && h == s_lastHash && (now - s_lastMs) < kLcdSafetyMs) return;
    s_valid = true; s_lastHash = h; s_lastMs = now;
    _refreshHomeAmsPanelImpl();
}
static void _refreshHomeAmsPanelImpl() {
    for (const auto& pp : g_bambu.printers()) {
        if (!pp) continue;
        const PrinterState& s = pp->state();
        if (s.link != BambuLinkState::Connected) continue;

        // The printer card above the AMS panel now carries the name/state
        // line. We still pass a non-empty `status` into ui_set_ams_panel so
        // it un-hides the AMS card — the label itself is hidden internally.
        const char* name = pp->config().name.length() ? pp->config().name.c_str()
                                                       : pp->config().serial.c_str();
        const char* status = name;

        auto fillSlot = [&](UiAmsSlot& dst, const AmsTray& tr, const char* label) {
            snprintf(dst.label,    sizeof(dst.label),    "%s", label);
            snprintf(dst.material, sizeof(dst.material), "%s", tr.tray_type.c_str());
            dst.remain_pct = tr.remain_pct;
            dst.k          = tr.k;
            dst.active     = (s.active_tray == tr.id);

            // Colour source priority: AMS-reported tray_color wins when it's
            // known and non-zero — it's the ground truth of what's
            // physically loaded RIGHT NOW (the printer's RFID read, or what
            // the user set on its panel). The mapped SpoolRecord is only
            // the fallback, for the SpoolHard-tagged case before our
            // auto-push lands and for slots the printer hasn't identified.
            // Treat "000000..." as "unknown" rather than real black —
            // Bambu reports all zeros for empty/unset trays.
            SpoolRecord rec;
            bool have_rec = tr.mapped_spool_id.length() &&
                            g_store.findById(tr.mapped_spool_id, rec);
            uint32_t ams_rgb = 0;
            if (tr.tray_color.length() >= 6) {
                ams_rgb = (uint32_t)strtoul(
                    tr.tray_color.substring(0, 6).c_str(), nullptr, 16);
            }
            if (ams_rgb != 0) {
                dst.color_rgb = ams_rgb;
            } else if (have_rec && rec.color_code.length() >= 6) {
                dst.color_rgb = (uint32_t)strtoul(
                    rec.color_code.substring(0, 6).c_str(), nullptr, 16);
            } else {
                dst.color_rgb = 0;
            }

            // "Occupied" = printer has *some* metadata, OR we have a mapped
            // spool record (covers SpoolHard-tagged spools that report no
            // tag_uid/tray_type to the printer yet).
            dst.occupied = tr.tray_type.length() || tr.tray_color.length() ||
                           tr.tag_uid.length()   || have_rec;
            // The tile shows the *current estimated* remaining — the
            // last weighed value minus what live print-consumption has
            // forecast since. Clamped at 0 so a slightly-over-budget
            // print doesn't render as a negative number. The richer
            // breakdown (weighed value + "− N g since last weigh")
            // stays on the slot-detail screen for transparency.
            if (have_rec && rec.weight_current >= 0) {
                int est = rec.weight_current - (int)rec.consumed_since_weight;
                if (est < 0) est = 0;
                dst.weight_g = est;
            } else {
                dst.weight_g = -1;
            }
            // When we're sourcing from the spool record, backfill the
            // material name so the tile labels "PLA" rather than "" for a
            // SpoolHard spool the printer doesn't have tray_type for yet.
            if (have_rec && dst.material[0] == '\0' && rec.material_type.length()) {
                snprintf(dst.material, sizeof(dst.material), "%s", rec.material_type.c_str());
            }
        };

        UiAmsSlot slots[5] = {};
        // AMS unit 0 first four trays (covers X1/P1/A1/P1S — H2D owners see
        // only their first AMS unit here, by design). Labels are rendered
        // 1-indexed for humans ("1.1".."1.4"); internal array indexing
        // stays 0-based.
        char lbl[8];
        if (s.ams_count > 0) {
            for (int t = 0; t < 4; ++t) {
                const AmsTray& tr = s.ams[0].trays[t];
                snprintf(lbl, sizeof(lbl), "1.%d", t + 1);
                fillSlot(slots[t], tr, lbl);
            }
        } else {
            for (int t = 0; t < 4; ++t) {
                snprintf(lbl, sizeof(lbl), "1.%d", t + 1);
                snprintf(slots[t].label, sizeof(slots[t].label), "%s", lbl);
            }
        }
        // External (vt_tray).
        if (s.has_vt_tray) {
            fillSlot(slots[4], s.vt_tray, "Ext");
        } else {
            snprintf(slots[4].label, sizeof(slots[4].label), "Ext");
        }

        // Published below together with the printer-card snapshot.

        // Build + push the printer-card snapshot so the LCD's new strip
        // above the AMS tiles shows link state, gcode state, progress bar,
        // layer count and live temps for the same printer. We show only
        // one printer at a time on the LCD by design.
        UiPrinterSnapshot snap = {};
        snap.connected = true;
        snprintf(snap.name, sizeof(snap.name), "%s", name);
        snprintf(snap.gcode_state, sizeof(snap.gcode_state), "%s", s.gcode_state.c_str());
        snap.progress_pct = s.progress_pct;
        snap.layer_num    = s.layer_num;
        snap.total_layers = s.total_layers;
        snap.nozzle_temp  = s.nozzle_temp;
        snap.bed_temp     = s.bed_temp;
        // has_temps = true once we've seen any reading. The first MQTT
        // report populates both, so "either is positive" is a reliable
        // "we have real data" proxy.
        snap.has_temps    = (s.nozzle_temp > 0.f) || (s.bed_temp > 0.f);
        _hsPublishBegin();
        s_hs.amsHas = true;
        s_hs.prnShow = true;
        snprintf(s_hs.status, sizeof(s_hs.status), "%s", status);
        memcpy(s_hs.slots, slots, sizeof(slots));
        s_hs.psnap = snap;
        _hsPublishEnd(HS_AMS);
        return;
    }
    // No *connected* printer. If one is configured, still show the printer
    // card as offline (name + "Offline - reconnecting…") so the user sees
    // their printer, not a bare "No printer". Only a truly empty config
    // falls through to the null-card "No printer" state.
    const char* offName = nullptr;
    for (const auto& pp : g_bambu.printers()) {
        if (!pp) continue;
        offName = pp->config().name.length() ? pp->config().name.c_str()
                                             : pp->config().serial.c_str();
        break;   // LCD shows the first printer only
    }
    _hsPublishBegin();
    s_hs.amsHas = false;
    if (offName) {
        UiPrinterSnapshot off = {};
        off.connected    = false;
        off.progress_pct = -1;
        off.layer_num    = -1;
        off.total_layers = -1;
        snprintf(off.name, sizeof(off.name), "%s", offName);
        s_hs.psnap = off;
        s_hs.prnShow = true;
    } else {
        s_hs.prnShow = false;
    }
    _hsPublishEnd(HS_AMS);
}

// ── Print job view + receipt (loopTask) ────────────────────────────
// Same printer as the Home card (first connected). Builds the POD snapshot
// for the job view, asks for the view once per job at print start (A1), and
// for the receipt when that printer closes a history record (E1).
// Symbols the LCD fonts carry ($ is ASCII; build_fonts.sh adds £ ¥ €);
// any other currency is written as "0.29 CHF".
static void _fmtMoney(char* buf, size_t n, float v, const String& cur) {
    const char* sym = cur == "EUR" ? "\xE2\x82\xAC" : cur == "USD" ? "$"
                    : cur == "GBP" ? "\xC2\xA3"     : cur == "JPY" ? "\xC2\xA5" : nullptr;
    const int dec = cur == "JPY" ? 0 : 2;
    if (sym) snprintf(buf, n, "%s%.*f", sym, dec, v);
    else     snprintf(buf, n, "%.*f %s", dec, v, cur.c_str());
}
static uint32_t _rgbOf(const String& hex) {
    if (hex.length() < 6) return 0;
    return (uint32_t)strtoul(hex.substring(0, 6).c_str(), nullptr, 16);
}
static void _toolLabel(char* buf, size_t n, int tool, const String& mat, int unit, int slot) {
    char where[12] = "";
    if (unit == 254) snprintf(where, sizeof(where), " Ext");
    else if (unit >= 0 && slot >= 0) snprintf(where, sizeof(where), " %d.%d", unit + 1, slot + 1);
    snprintf(buf, n, "T%d %s%s", tool, mat.length() ? mat.c_str() : "?", where);
}
static void _publishReceipt(const String& jobId) {
    JobRecord r;
    if (!g_history.get(jobId, r)) return;
    UiJobReceipt rc = {};
    snprintf(rc.status, sizeof(rc.status), "%s", r.status.c_str());
    rc.progress_pct = r.progress;
    snprintf(rc.name, sizeof(rc.name), "%s", r.name.length() ? r.name.c_str() : "Untitled");
    char dur[24] = "", g[24], cost[32] = "";
    uint32_t secs = (r.ended_at > r.started_at && r.started_at) ? r.ended_at - r.started_at : 0;
    if (secs >= 3600) snprintf(dur, sizeof(dur), "%lu h %02lu m \xE2\x80\xA2 ", (unsigned long)(secs / 3600), (unsigned long)((secs % 3600) / 60));
    else if (secs)    snprintf(dur, sizeof(dur), "%lu m \xE2\x80\xA2 ", (unsigned long)((secs + 30) / 60));
    snprintf(g, sizeof(g), "%.1f g", r.grams);
    if (r.cost >= 0.f) {
        char m[24];
        _fmtMoney(m, sizeof(m), r.cost, r.currency);
        snprintf(cost, sizeof(cost), " \xE2\x80\xA2 %s%s", m, r.cost_partial ? "+" : "");
    }
    snprintf(rc.headline, sizeof(rc.headline), "%s%s%s", dur, g, cost);
    for (const auto& t : r.tools) {
        if (rc.n_lines >= UI_JOB_TOOLS) break;
        auto& ln = rc.lines[rc.n_lines++];
        ln.color_rgb = _rgbOf(t.color);
        char lbl[24], m[24] = "";
        _toolLabel(lbl, sizeof(lbl), t.tool, t.material, t.ams_unit, t.slot);
        if (t.cost >= 0.f) _fmtMoney(m, sizeof(m), t.cost, r.currency);
        snprintf(ln.text, sizeof(ln.text), "%s  %.1f g  %s", lbl, t.grams, m);
    }
    _hsPublishBegin();
    s_hs.rcpt = rc;
    _hsPublishEnd(HS_RCPT);
}
static void _refreshJobView() {
    static uint32_t s_lastHash = 0, s_lastMs = 0, s_closeSeq = 0;
    static bool s_valid = false, s_closeInit = false;
    static String s_openedFor;   // job id the view auto-opened for (A1: once per job)
    static BambuPrinter::LiveJobTool s_tools[16];   // Strings; kept off loopTask's stack

    BambuPrinter* p = nullptr;
    for (const auto& pp : g_bambu.printers()) {
        if (pp && pp->state().link == BambuLinkState::Connected) { p = pp.get(); break; }
    }

    // Receipt: a close on the LCD printer since the last tick.
    if (p) {
        if (!s_closeInit) { s_closeSeq = p->jobCloseSeq(); s_closeInit = true; }
        if (p->jobCloseSeq() != s_closeSeq) {
            s_closeSeq = p->jobCloseSeq();
            _publishReceipt(p->lastClosedJobId());
        }
    }

    const PrinterState* st = p ? &p->state() : nullptr;
    const bool active = st && (st->gcode_state == "RUNNING" || st->gcode_state == "PAUSE" ||
                               st->gcode_state == "PREPARE");
    const String jobId = p ? p->currentJobId() : String();

    uint32_t h = 2166136261u;
    _fnvV(h, active);
    if (active) {
        _fnvS(h, jobId); _fnvS(h, st->gcode_state); _fnvS(h, st->subtask_name);
        _fnvV(h, st->progress_pct); _fnvV(h, st->remaining_min);
        _fnvV(h, st->layer_num); _fnvV(h, st->total_layers);
        _fnvV(h, (int)st->nozzle_temp); _fnvV(h, (int)st->nozzle_target);
        _fnvV(h, (int)st->bed_temp); _fnvV(h, (int)st->bed_target);
        _fnvV(h, (int)st->chamber_temp); _fnvV(h, st->speed_level);
        _fnvV(h, st->fan_part); _fnvV(h, st->fan_aux); _fnvV(h, st->fan_chamber);
        _fnvV(h, p->lastAnalysis().valid); _fnvV(h, g_store.generation());
        _fnvV(h, LocaleConfig::nowEpoch() / 60);
    }
    uint32_t now = millis();
    if (s_valid && h == s_lastHash && (now - s_lastMs) < kLcdSafetyMs) return;
    s_valid = true; s_lastHash = h; s_lastMs = now;

    static UiJobSnapshot js;
    js = UiJobSnapshot{};
    js.active = active;
    js.progress_pct = -1;
    js.remaining_min = -1;
    js.layer_num = -1;
    js.plate = -1;
    js.fan_part = js.fan_aux = js.fan_chamber = -1;
    js.nozzle_c = js.nozzle_target_c = js.bed_c = js.bed_target_c = js.chamber_c = INT16_MIN;
    if (active) {
        String name = st->subtask_name;
        if (name.endsWith(".3mf")) name.remove(name.length() - 4);
        js.plate = p->lastAnalysis().valid ? p->lastAnalysis().plate : -1;
        snprintf(js.title, sizeof(js.title), "%s", name.length() ? name.c_str() : "Print");
        auto deg = [](float v) -> int16_t { return (int16_t)lroundf(v); };
        // nozzle_temp / bed_temp stay 0 until the first report carries them.
        if (st->nozzle_temp > 0.f)    js.nozzle_c        = deg(st->nozzle_temp);
        if (st->nozzle_target >= 0.f) js.nozzle_target_c = deg(st->nozzle_target);
        if (st->bed_temp > 0.f)       js.bed_c           = deg(st->bed_temp);
        if (st->bed_target >= 0.f)    js.bed_target_c    = deg(st->bed_target);
        if (st->chamber_temp > -999.f) js.chamber_c      = deg(st->chamber_temp);
        js.speed_level = st->speed_level;
        js.fan_part    = st->fan_part;
        js.fan_aux     = st->fan_aux;
        js.fan_chamber = st->fan_chamber;
        snprintf(js.state, sizeof(js.state), "%s", st->gcode_state.c_str());
        js.progress_pct  = st->progress_pct;
        js.remaining_min = st->remaining_min;
        js.layer_num     = st->layer_num;
        js.total_layers  = st->total_layers;
        if (st->remaining_min >= 0 && LocaleConfig::nowEpoch()) {
            String e = LocaleConfig::hhmm(LocaleConfig::nowEpoch() + (uint32_t)st->remaining_min * 60);
            snprintf(js.ends_at, sizeof(js.ends_at), "%s", e.c_str());
        }
        const int n = p->liveJobTools(s_tools, 16);
        js.analysed = n > 0;
        float costNow = 0.f, costAll = 0.f;
        bool anyRate = false, allRate = true;
        for (int i = 0; i < n; ++i) {
            const auto& t = s_tools[i];
            if (t.rate >= 0.f) { costNow += t.used_g * t.rate; costAll += t.total_g * t.rate; anyRate = true; }
            else allRate = false;
            if (i < UI_JOB_TOOLS) {
                UiJobTool& u = js.tools[js.n_tools++];
                snprintf(u.name, sizeof(u.name), "T%d %s", t.tool, t.material.length() ? t.material.c_str() : "?");
                if (t.ams_unit == 254) snprintf(u.slot, sizeof(u.slot), "Ext");
                else if (t.ams_unit >= 0 && t.slot >= 0) snprintf(u.slot, sizeof(u.slot), "%d.%d", t.ams_unit + 1, t.slot + 1);
                u.color_rgb = _rgbOf(t.color);
                u.used_g    = t.used_g;
                u.total_g   = t.total_g;
                u.spool_g   = t.spool_left_g;
            }
        }
        js.more_tools = n > UI_JOB_TOOLS ? n - UI_JOB_TOOLS : 0;
        if (anyRate) {
            char b[20];
            const String cur = LocaleConfig::currency();
            _fmtMoney(js.cost_now, sizeof(js.cost_now), costNow, cur);
            _fmtMoney(b, sizeof(b), costAll, cur);
            snprintf(js.cost_all, sizeof(js.cost_all), "%s%s", b, allRate ? "" : "+");
        }
    }
    _hsPublishBegin();
    s_hs.job = js;
    _hsPublishEnd(HS_JOB);

    // A1: open the view once per job, when the history record appears.
    if (active && jobId.length() && jobId != s_openedFor) {
        s_openedFor = jobId;
        _hsPublishBegin();
        _hsPublishEnd(HS_JOBOPEN);
    }
}

// Combined OTA-pending banner refresh. Reads the console's own pending
// state from g_ota_checker plus the cached scale push (g_scale.scaleOtaPending)
// and reflects either / both on the LCD home screen. Hides the banner when
// nothing is pending. Cheap — one LVGL call only when the message text
// actually changed.
static void _refreshOtaBannerImpl();
static void _refreshOtaBanner() {
    static uint32_t s_lastHash = 0, s_lastMs = 0;
    static bool s_valid = false;
    uint32_t h = 2166136261u;
    {
        auto cp = g_ota_checker.pending();
        const auto& sp = g_scale.scaleOtaPending();
        _fnvV(h, cp.firmware); _fnvV(h, cp.frontend); _fnvS(h, cp.firmware_latest);
        _fnvV(h, sp.valid); _fnvV(h, sp.firmware_update);
        _fnvV(h, sp.frontend_update); _fnvS(h, sp.firmware_latest);
    }
    uint32_t now = millis();
    if (s_valid && h == s_lastHash && (now - s_lastMs) < kLcdSafetyMs) return;
    s_valid = true; s_lastHash = h; s_lastMs = now;
    _refreshOtaBannerImpl();
}
static void _refreshOtaBannerImpl() {
    auto cp = g_ota_checker.pending();
    const auto& sp = g_scale.scaleOtaPending();
    bool consolePending = cp.firmware || cp.frontend;
    bool scalePending   = sp.valid && (sp.firmware_update || sp.frontend_update);

    static String _lastText;
    if (!consolePending && !scalePending) {
        if (!_lastText.isEmpty()) {
            _hsPublishBegin();
            s_hs.otaShow = false;
            _hsPublishEnd(HS_OTA);
            _lastText = "";
        }
        return;
    }

    String text;
    if (consolePending && scalePending) {
        text = "Update: Console " + cp.firmware_latest +
               " + Scale "  + sp.firmware_latest;
    } else if (consolePending) {
        text = "Console " + cp.firmware_latest + " ready - tap to install";
    } else {
        text = "Scale "   + sp.firmware_latest + " ready - tap to install";
    }
    if (text != _lastText) {
        _hsPublishBegin();
        s_hs.otaShow = true;
        snprintf(s_hs.otaText, sizeof(s_hs.otaText), "%s", text.c_str());
        _hsPublishEnd(HS_OTA);
        _lastText = text;
    }
}

// Banner-tap handler — fires on either device that has a pending update.
// With both pending, only the scale starts now; the console follows when the
// scale is back (g_consoleOtaAfterScale), so the progress screen shows one
// device at a time. Console alone: sets g_pendingOta directly.
static void _onOtaBannerTap() {
    auto cp = g_ota_checker.pending();
    const auto& sp = g_scale.scaleOtaPending();
    if (sp.valid && (sp.firmware_update || sp.frontend_update) && !g_scaleOtaActive) {
        g_scale.requestScaleOtaUpdate();
        // Same as the Settings "Update scale" path: arm the progress mirror,
        // otherwise the scale updates silently and the tap looks ignored.
        g_scaleOtaActive = true;
        // Console (if also pending) runs after the scale; see
        // g_consoleOtaAfterScale.
        g_consoleOtaAfterScale = cp.firmware || cp.frontend;
        return;
    }
    if ((cp.firmware || cp.frontend) && !g_scaleOtaActive) {
        g_pendingOta = true;
    }
}

// ── Loop ─────────────────────────────────────────────────────
#define LAT_STEP(id, name, expr) do {                                    \
    uint32_t __t0 = micros();                                            \
    expr;                                                                \
    uint32_t __dtu = micros() - __t0;                                    \
    LoopStat::add(LoopStat::id, __dtu);                                  \
    uint32_t __dt = __dtu / 1000;                                        \
    if (__dt > 200) Serial.printf("[LoopLat] %s=%lums\n", name,          \
                                 (unsigned long)__dt);                   \
} while (0)
void loop() {
    uint32_t __loop_t0 = micros();
    LAT_STEP(S_WIFI, "wifi",            g_wifi.update());
    LAT_STEP(S_SCALE, "scale",           g_scale.update());
    LAT_STEP(S_NFC, "nfc",             g_nfc.update());
    if (s_injTagPending.load()) {
        SpoolTag t;
        t.uid_hex = s_injTagUid;
        t.format  = "Unknown";
        s_injTagPending.store(false);
        if (s_handleTagRead) s_handleTagRead(t, "Debug");
    }
    if (!housekeepingActive()) {   // fallback only; normally the housekeeping task owns these
        LAT_STEP(S_SD, "sd",              g_sd.update());
        LAT_STEP(S_CRASH_LOG, "crash_log",       CrashLogger::update());
    }
    LAT_STEP(S_BAMBU, "bambu",           g_bambu.update());
    LAT_STEP(S_SSDP, "ssdp",            ssdp_hub_poll());
    LAT_STEP(S_BAMBU_DISC, "bambu_discovery", g_bambu_discovery.update());
    LAT_STEP(S_SCALE_DISC, "scale_discovery", g_scale_discovery.update());
    LAT_STEP(S_OTA_CHECK, "ota_check",       g_ota_checker.update());

    // Once per second, rebuild the home-screen AMS tile strip from whichever
    // printer is currently connected. Cheap in absolute terms but not so
    // cheap it should run at loop() frequency (LVGL lock, string formatting,
    // spool-store lookups × 5). Footer (hostname + IP) rides the same tick.
    static uint32_t _lastAmsRefresh = 0;
    if (millis() - _lastAmsRefresh > 1000) {
        _lastAmsRefresh = millis();
        if (_keepScreenAwake()) ConsoleDisplay::wake();
        LAT_STEP(S_AMS_PANEL, "ams_panel", _refreshHomeAmsPanel());
        _refreshJobView();
        LAT_STEP(S_HOME_FOOT, "home_foot", _refreshHomeFooter());
        LAT_STEP(S_OTA_BANNER, "ota_banner", _refreshOtaBanner());

        // Device-config live push — only while the screen is up. Sources
        // every field from its owning module (OTA checker, scale link)
        // so ui.cpp stays presentation-only.
        uint32_t __tdc = micros();
        if (ui_devcfg_visible()) {
            auto cp = g_ota_checker.pending();
            const auto& sp = g_scale.scaleOtaPending();
            bool scaleLinked  = g_scale.isConnected();
            uint32_t ts = g_ota_checker.lastCheckTs();
            UiDevcfgLive live{};
            live.free_heap_b     = ESP.getFreeHeap();
            live.scale_linked    = scaleLinked;
            live.scale_version   = g_scale.scaleFirmwareVersion().c_str();
            live.sleep_timeout_s = ConsoleDisplay::sleepTimeout();
            live.ota_checking    = g_ota_checker.checkInFlight();
            live.console_update  = cp.firmware || cp.frontend;
            live.console_latest  = cp.firmware_latest.c_str();
            live.scale_update    = scaleLinked && sp.valid &&
                                   (sp.firmware_update || sp.frontend_update);
            live.scale_latest    = sp.firmware_latest.c_str();
            live.check_status    = g_ota_checker.lastStatus().c_str();
            live.check_age_s     = (ts == 0) ? -1 : (int)(time(nullptr) - ts);
            ui_set_devcfg_live(live);
        }
        LoopStat::add(LoopStat::S_DEVCFG, micros() - __tdc);
        uint32_t __tws = micros();

        // Push the slow-changing infra resources. Each push helper is
        // rate-gated inside broadcastState (5–30 s gates) so a 1 Hz
        // call here yields the right effective cadence per resource:
        //   * ota:           5 s   — captures periodic checker completion
        //   * discovery:     2 s   — picks up between SSDP NOTIFY bursts
        //   * wifi/firmware: 30 s  — RSSI bucket / heap sample
        // Cheap when no WS clients (each helper short-circuits on
        // _ws.count() == 0).
        g_web.pushOtaStatus();
        g_web.pushDiscoveryPrinters();
        g_web.pushDiscoveryScales();
        g_web.pushWifiStatus();
        g_web.pushFirmwareInfo();
        // Heartbeat the scale-link snapshot too. The cached weight only
        // changes when the scale emits a NewLoad / LoadChanged event,
        // and a stable load on the platform produces no events at all —
        // which left the dashboard's live-weight indicator looking
        // frozen even when the link was healthy. broadcastState short-
        // circuits on _ws.count()==0 so this is free when nothing's
        // watching, and the scale_link key has no rate gate so it goes
        // out every second when a tab IS open. The "ago_ms" alone
        // updating every second tells the user the link is alive.
        // Event-driven now: ScaleLink pushes on every event/handshake
        // transition itself. This is only the keep-alive so the dashboard's
        // *_ago_ms fields (weight/event/heartbeat) refresh — gated to 5 s
        // (or immediately on a connect/disconnect flip).
        {
            static uint32_t s_lastLinkPush = 0;
            static bool s_lastLinked = false;
            bool linked = g_scale.isConnected();
            uint32_t nowp = millis();
            if (linked != s_lastLinked || nowp - s_lastLinkPush >= 5000) {
                s_lastLinked = linked;
                s_lastLinkPush = nowp;
                g_web.pushScaleLink();
            }
        }
        // ESPAsyncWebServer holds AsyncWebSocketClient instances even
        // after the underlying TCP connection drops abruptly (page
        // navigated away, network change, browser killed). Without a
        // periodic cleanupClients() those zombie entries keep their
        // queued frames pinned in heap until the next handshake from
        // the same id reuses the slot. Calling once per second is the
        // canonical workaround documented in the library's README.
        g_web.cleanupWsClients();
        LoopStat::add(LoopStat::S_WS_PUSH, micros() - __tws);
    }
    uint32_t __loop_dt = (micros() - __loop_t0) / 1000;
    if (__loop_dt > 500) Serial.printf("[LoopLat] total=%lums\n",
                                       (unsigned long)__loop_dt);
    uint32_t __tail_t0 = micros();

    // Keep the scale-weight cache fresh while the spool-detail screen is
    // open. The scale only pushes LoadChanged* on state transitions; if the
    // load was stable before the console booted / reconnected, the console's
    // `_lastWeightG` stays at 0 until the user wiggles the spool. Polling
    // GetCurrentWeight at ~1 Hz while the user is waiting to capture means
    // the live readout (and the button-press capture helper) always see a
    // recent value. Idle-cheap when no spool screen is up — the whole block
    // skips.
    static uint32_t _lastWeightPollMs = 0;
    bool wantWeightPoll = (!g_activeSpoolId.isEmpty()) ||
                          (g_web.wsClientCount() > 0);
    if (wantWeightPoll && g_scale.isConnected() &&
        (millis() - _lastWeightPollMs) > 1000) {
        // Pulls the scale's current reading even when no
        // LoadChanged* event would otherwise fire (steady load on the
        // platform, or the load was already stable before the console
        // booted). The CurrentWeight reply lands in scale_link's
        // _dispatch which fires _recordEvent, which triggers a
        // pushScaleLink — so the dashboard's live weight tile keeps
        // refreshing as long as any browser is watching.
        g_scale.requestCurrentWeight();
        _lastWeightPollMs = millis();
    }

    // Deferred auto-close of the spool-detail screen once a scanned spool
    // has been confirmed in an AMS tray. Scheduled by the BambuPrinter
    // onSpoolAssigned hook — dwell gives the user a beat to see the
    // "✓ AMS → <printer> slot N" confirmation before we jump to home.
    if (g_spoolAutoCloseAt && (int32_t)(millis() - g_spoolAutoCloseAt) >= 0) {
        g_spoolAutoCloseAt = 0;
        g_activeSpoolId = "";
        g_activeSpoolExpiresAt = 0;
        if (!ui_wizard_active()) ui_show_home();
    }

    // AMS-load timeout: if we armed PendingAms for a scanned spool but the
    // Bambu printer never reported a matching tray load within the 2-minute
    // window, the spool-detail screen has been sitting open waiting. Drop
    // it now — the user's returned the spool to storage or stepped away.
    if (!g_activeSpoolId.isEmpty() &&
        g_spoolAutoCloseAt == 0 &&
        (int32_t)(millis() - g_activeSpoolExpiresAt) >= 0) {
        Serial.printf("[Spool] AMS load timeout for %s — closing screen\n",
                      g_activeSpoolId.c_str());
        ui_set_spool_ams_state(UI_AMS_FAILED);
        g_activeSpoolId = "";
        g_activeSpoolExpiresAt = 0;
        // Brief dwell so the user sees the "timed out" text before the
        // screen dismisses — reuses the auto-close pipeline.
        g_spoolAutoCloseAt = millis() + SPOOL_AUTOCLOSE_MS;
    }

    // Switch from onboarding → home as soon as WiFi transitions to Connected.
    // Footer labels (IP + hostname) are refreshed by _refreshHomeFooter()
    // on every tick, which covers both this transition and the much more
    // common already-connected-at-boot path that setup() takes directly.
    if (!g_showedHome && g_wifi.getState() == WifiState::Connected) {
        ui_show_home();
        g_showedHome = true;
    }

    // Scale-OTA progress mirror + completion routing — armed by the LCD
    // "Apply scale update" confirm. The scale flashes itself and pushes
    // percent frames over the link until it reboots; mirror those onto the
    // shared s_ota screen, then route back to device-config's Info tab once
    // the scale reconnects on the new version. Bounded by an overall
    // timeout so a scale that never starts / never returns can't strand us.
    if (g_scaleOtaActive) {
        static bool     s_scaleSawProgress = false;
        static bool     s_scaleSawDrop     = false;
        static int      s_lastScalePct     = -1;
        static uint32_t s_scaleArmedAt     = 0;
        static uint32_t s_scaleLastActMs   = 0;
        uint32_t now = millis();
        if (s_scaleArmedAt == 0) {
            s_scaleArmedAt = s_scaleLastActMs = now;
            // Immediate feedback: the scale's first progress frame only
            // arrives after its manifest fetch.
            ConsoleDisplay::wake();
            ui_show_ota_progress(0, "Updating scale", "starting");
        }
        const auto& sf = g_scale.scaleOtaInFlight();
        // Ignore a progress record left over from an earlier run.
        bool fresh     = sf.valid && (int32_t)(sf.last_update_ms - s_scaleArmedAt) >= 0;
        bool connected = g_scale.isConnected();
        auto finish = [&](bool ok) {
            g_scaleOtaActive = false; s_scaleSawProgress = false; s_scaleSawDrop = false;
            s_lastScalePct = -1; s_scaleArmedAt = 0;
            if (g_consoleOtaAfterScale) {
                g_consoleOtaAfterScale = false;
                auto cp = g_ota_checker.pending();
                if (cp.firmware || cp.frontend) {
                    // Console next; its OTA block below takes over the screen.
                    g_pendingOta = true;
                    return;
                }
            }
            if (!ok) { ui_show_home(); return; }
            // Land on Info to show the bumped scale version.
            String host = g_wifi.getDeviceName();
            host.toLowerCase(); host.replace(' ', '-');
            if (host.length()) host += ".local";
            String ip = (WiFi.status() == WL_CONNECTED) ? WiFi.localIP().toString()
                                                         : String("—");
            ui_show_device_config(host.c_str(), ip.c_str(), FW_VERSION, FE_VERSION,
                                  /*startOnInfo=*/true);
        };
        if (fresh) {
            s_scaleSawProgress = true;
            s_scaleLastActMs   = now;
            if (sf.percent != s_lastScalePct) {
                s_lastScalePct = sf.percent;
                ConsoleDisplay::wake();
                ui_show_ota_progress(sf.percent, "Updating scale",
                                     sf.kind.length() ? sf.kind.c_str() : "");
            }
        } else if (s_scaleSawProgress && !connected) {
            // Link dropped after progress: the scale is rebooting into the
            // new image (the in-flight record clears on disconnect).
            s_scaleSawDrop = true;
        } else if (s_scaleSawDrop && connected) {
            finish(true);   // flashed -> rebooted -> reconnected
        }
        // No progress for 2 min (never started, stalled, or never came
        // back): give up rather than strand a stale progress screen.
        if (g_scaleOtaActive && (now - s_scaleLastActMs) > 120000) finish(false);
    }

    // Pending OTA triggered via web API / LCD. otaRun executes on its own
    // "ota_run" task (otaTaskSpawn) so loopTask keeps running (WDT, UI,
    // MQTT). The progress callback runs on the OTA task and must NOT touch
    // LVGL: it only publishes into atomics; loopTask renders them below.
    static std::atomic<int>  s_otaKind{0};       // 0 idle, 1 firmware, 2 frontend
    static std::atomic<int>  s_otaPercent{0};
    static bool     s_otaActive    = false;      // loopTask-only
    static bool     s_otaSeenTask  = false;
    static uint32_t s_otaSpawnMs   = 0;
    static uint32_t s_otaPrevSleepS = 0;
    static String   s_otaFwLabel, s_otaFeLabel;
    static int      s_otaShownKind = -1, s_otaShownPct = -1;
    static uint32_t s_otaGateSinceMs = 0;

    if (g_pendingOta && !s_otaActive && !otaTaskInFlight()) {
        // Internal-DRAM gate (same threshold as the OTA checker): the task
        // stack + TLS handshake come from internal DRAM; below this the
        // handshake OOM-panics (see project_console_ota_oom_panic_loop).
        // Keep the request pending and retry; give up after 2 minutes.
        constexpr size_t kOtaMinFreeInternal = 50 * 1024;
        size_t freeInternal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        if (freeInternal < kOtaMinFreeInternal) {
            if (!s_otaGateSinceMs) {
                s_otaGateSinceMs = millis() | 1;
                Serial.printf("[OTA] apply deferred — free internal DRAM %u < %u\n",
                              (unsigned)freeInternal, (unsigned)kOtaMinFreeInternal);
            } else if (millis() - s_otaGateSinceMs > 120000UL) {
                Serial.println("[OTA] apply abandoned — DRAM gate never cleared");
                g_pendingOta = false;
                s_otaGateSinceMs = 0;
            }
        } else {
            g_pendingOta = false;
            s_otaGateSinceMs = 0;
            OtaConfig cfg; cfg.load();

            // Pull the target versions out of the cached manifest so the
            // LCD's "vX.Y.Z" subtitle reflects what's actually being
            // flashed, instead of the static "firmware" placeholder.
            auto manifest = g_ota_checker.lastManifest();
            s_otaFwLabel = manifest.firmware_version.length()
                           ? "v" + manifest.firmware_version : String("firmware");
            s_otaFeLabel = manifest.frontend_version.length()
                           ? "v" + manifest.frontend_version : String("frontend");

            // Disable the screen-sleep timer for the duration of the
            // update; restored below if the run fails (on success the
            // device reboots).
            s_otaPrevSleepS = ConsoleDisplay::sleepTimeout();
            ConsoleDisplay::setSleepTimeout(0);

            g_ota_in_flight = { true, "firmware", 0, millis() };
            s_otaKind = 1; s_otaPercent = 0;
            s_otaShownKind = -1; s_otaShownPct = -1;
            ui_show_ota_progress(0, "Updating Firmware", s_otaFwLabel.c_str());

            s_otaActive = true; s_otaSeenTask = false; s_otaSpawnMs = millis();
            TaskHandle_t h = otaTaskSpawn(cfg, [](OtaProgress p) {
                int k = p.kind == OtaProgress::Kind::Frontend ? 2 :
                        p.kind == OtaProgress::Kind::Firmware ? 1 : 0;
                const char* kind = k == 2 ? "frontend" : k == 1 ? "firmware" : "";
                g_ota_in_flight = { true, kind, p.percent, g_ota_in_flight.started_ms };
                s_otaKind = k;
                s_otaPercent = p.percent;
            });
            if (!h) s_otaSeenTask = true;  // spawn refused/failed -> finish below
        }
    }

    if (s_otaActive) {
        // Render progress published by the OTA task (loopTask owns LVGL).
        int k = s_otaKind, pct = s_otaPercent;
        if (k != s_otaShownKind || pct != s_otaShownPct) {
            s_otaShownKind = k; s_otaShownPct = pct;
            const char* title = k == 2 ? "Updating Frontend" :
                                k == 1 ? "Updating Firmware" : nullptr;
            const char* ver   = k == 2 ? s_otaFeLabel.c_str() :
                                k == 1 ? s_otaFwLabel.c_str() : nullptr;
            ui_show_ota_progress(pct, title, ver);
        }
        // Keep the backlight pinned even if the timeout override is lost.
        ConsoleDisplay::wake();

        // otaRun() reboots on success; the task only exits when the run
        // failed. otaTaskInFlight() is set from inside the task, so wait to
        // see it go true (or 5 s) before treating "false" as finished.
        bool running = otaTaskInFlight();
        if (running) s_otaSeenTask = true;
        else if (!s_otaSeenTask && millis() - s_otaSpawnMs > 5000UL) s_otaSeenTask = true;
        if (!running && s_otaSeenTask) {
            ConsoleDisplay::setSleepTimeout(s_otaPrevSleepS);
            g_ota_in_flight = {};
            s_otaActive = false;
            ui_show_home();
        }
    }

    uint32_t __body_end = micros();
    LoopStat::add(LoopStat::S_TAIL, __body_end - __tail_t0);
    delay(5);
    LoopStat::endIteration(__body_end - __loop_t0, micros() - __body_end);
}
