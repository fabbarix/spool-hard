# SpoolHard firmware — project notes for Claude

This repo holds two ESP32-S3 firmwares that talk to each other over a
WebSocket JSON protocol:

- `console/` — the wall-mounted console with LCD + PN532 NFC reader.
  Talks to Bambu printers over MQTT and to the scale over a port-81
  WebSocket client.
- `scale/` — the load-cell scale with its own PN532 NFC reader. Runs the
  WebSocket server the console connects to.

The two firmwares each have a PlatformIO project at `*/firmware/`, a
Vite/React config UI at `*/frontend/`, and a `VERSION` file.

## Flashing

See **[FLASHING.md](./FLASHING.md)** for the exact commands. TL;DR:
**both devices flash over WiFi OTA** — neither is USB-attached.

- Console (`spuletto.local` / 192.168.20.153): multipart POST to
  `/api/upload/firmware` + `/api/upload/spiffs` with `?key=$SPULETTO_KEY`,
  bins from `console/firmware/.pio/build/esp32-s3/`.
- Scale (`scalinata.local` / 192.168.20.151 — DHCP, was .154; prefer the
  hostname): same endpoints with
  `?key=$SCALINATA_KEY`, bins from `scale/firmware/.pio/build/esp32-s3/`.
- CAUTION: whatever enumerates as `/dev/ttyACM0` (CH343 UART adapter) is
  some OTHER ESP32-S3 board, NOT the console or scale. Don't flash it.

## Protocol

Wire format is a serde-externally-tagged JSON enum matching yanshay's
upstream `SpoolEase shared/src/scale.rs`. Both sides have a `protocol.h`
and `protocol.cpp` with mirrored enums:

- `ScaleToConsole::*` — events pushed from the scale (`NewLoad`,
  `LoadChangedStable`, `TagStatus`, `CurrentWeight`, …).
- `ConsoleToScale::*` — commands the console sends (`Calibrate`, `ReadTag`,
  `WriteTag`, `GetCurrentWeight`, `TagsInStore`, …).

When adding a new message type, edit **four** files: the enum in each
`protocol.h`, plus the `nameToType` / `typeToString` / `send` switches in
each `protocol.cpp`. Missing one side silently drops the frame.

## Building

Both firmwares build with plain `pio run` from their `firmware/` dir.
The platform is pinned (`espressif32@8.0.0` = arduino-esp32 3.3.12 /
ESP-IDF 5.x) in both `platformio.ini`s — an unpinned platform let a
cold CI cache silently jump majors. That builder adds no `-O` level,
so `-Os` is in `build_flags`; without it the console image is ~4 MB
and overflows its 3 MB OTA slot. `lib_deps` are pinned exactly for the
same reason.

`shared/firmware/scripts/patch_asyncwebserver.py` (pre-build, both
products) patches ESPAsyncWebServer so form-urlencoded / text/plain POST
bodies over 8 KB skip the lib's char-by-char param parser — unpatched, a
single unauthenticated ~300 KB form POST to any route wedges async_tcp
until the task WDT panics. The script fails the build if a lib bump moves
its anchors; re-verify rather than delete it.

The release scripts under `*/scripts/release.sh` additionally build the
frontend, gzip it, produce a SPIFFS image, and emit a `manifest.json` for
distribution — only needed for actual releases.

## Local secrets — `.env` at repo root

`.env` (gitignored) holds local credentials needed to talk to the running
devices. Source it or read keys directly:

- `SPULETTO_KEY` — fixed-key for the **console** at `192.168.20.153`
  (hostname `spuletto.local`). Used as `Authorization: Bearer <KEY>` or
  `?key=<KEY>` against `/api/*` endpoints.
- `SCALINATA_KEY` — fixed-key for the **scale** at `192.168.20.151`
  (hostname `scalinata.local`). In typical setups this is the same key as
  the console.
- `BAMBU_PRINTER_IP` / `BAMBU_PRINTER_SERIAL` / `BAMBU_PRINTER_ACCESS_CODE`
  — paired Bambu printer's LAN address, serial, and access code.
- `ACCESS_TOKEN` — Bambu Cloud bearer token for `tools/bambu_login.py`
  / `tools/get_resources.py`.

Typical use:

```bash
export $(grep -v '^#' .env | xargs)
curl -H "Authorization: Bearer $SCALINATA_KEY" http://scalinata.local/api/logs
```

## Shared firmware library: `spoolhard_core`

Code that's identical for both products lives in
**`shared/firmware/spoolhard_core/`** as a PlatformIO local library. Each
product's `platformio.ini` pulls it in via:

```ini
lib_extra_dirs = ../../shared/firmware
```

(no entry in `lib_deps` is required — PlatformIO LDF picks it up because
the headers are `#include`d).

**What's in the lib today**

- `spoolhard/ota.h` / `src/ota.cpp` — manifest-driven OTA: scheduled
  version checker, `OtaConfig` (NVS-backed), `otaRun()` runner that
  flashes firmware then frontend with sha256 verification, and
  `otaTaskSpawn()` which lifts the run onto its own FreeRTOS task so
  the caller's loop keeps running through the multi-minute fetch.
- `spoolhard/product_signature.h` — `SPOOLHARD-PRODUCT=<id>` byte marker
  + `ProductSignatureMatcher` for streaming-upload validation.
- `spoolhard/version_marker.h` / `src/version_marker.cpp` —
  `SPOOLHARD-VERSION=<v>\x01` byte marker + `VersionMarkerParser` that
  pulls the version out of an uploaded firmware image.
- `spoolhard/backup.h` / `src/backup.cpp` — `/api/backup` + `/api/restore`.
  Backups are a streamed POSIX tar (`manifest.json`, `nvs.json`,
  `<fs-label>/<path>` members — `tar tf` to inspect); restore streams
  members to `<path>.restore` and only commits (rename + NVS apply) once
  the whole archive arrived. Never build backups in RAM: the console's
  SD spool DB is ~500 KB and the old single-JSON format silently dropped
  large files. Legacy JSON (<256 KB) is still accepted on restore. Each
  product's `_backupSource()` is the single list of namespaces, mounts and
  skip rules used by both directions.
- `spoolhard/ring_log.h` / `src/ring_log.cpp` — bounded in-RAM log ring
  + `dlog(tag, fmt, ...)` printf-style helper. Backs `/api/logs`. Fixed
  80 x 160-char slot ring allocated once (PSRAM if present, else one
  internal block); `push(const char*, len)` and `Serial.printf` via the
  mirror (192-byte stack buffer, truncates with `...`) never allocate.
  `snapshot()` still returns Strings (read path only); `forEach()` is
  the allocation-free iterator (runs under the ring mutex).
- `spoolhard/serial_mirror.h` / `src/serial_mirror.cpp` — `Serial`
  macro override that mirrors every `Serial.print*` to the ring log.
  Include AFTER all framework + project headers in each TU.
- `spoolhard/psram_json_alloc.h` / `src/psram_json_alloc.cpp` — `g_psramJsonAlloc`
  singleton: `JsonDocument doc(&g_psramJsonAlloc);` routes the node
  tree to PSRAM. All hot WS/HTTP paths use this.
  Console: every hot/large `JsonDocument` (per-MQTT AMS debug payload,
  spool/filament/printer lists + single-record GET/POST, cloud-preset
  detail bodies, FTPS list payload, SpoolRecord/FilamentRecord line
  parse) uses it; tiny (<~300 B) docs deliberately stay on the default
  allocator. `StockFilamentsStore` keeps the raw filaments.jsonl in one
  PSRAM buffer + a PSRAM index and parses rows on demand (no resident
  FilamentRecord Strings).
- `spoolhard/ws_buffer_pool.h` / `src/ws_buffer_pool.cpp` — `g_wsBufPool`
  singleton: up to 8 × 8 KB (console; scale caps at 4) `AsyncWebSocketSharedBuffer` slots.
  Eliminates internal-DRAM churn on broadcastDebug/broadcastState pushes.
  Scale uses it lazy (`begin(count, cap, lazy=true)`): slots are created
  on demand up to `SCALE_WS_POOL_SLOTS` (4, `scale/firmware/include/config.h`),
  and `maintain(wsClients)` (1 Hz) shrinks idle slots down to the client
  count once the surplus has persisted 3 s (0 clients -> 0 slots). Only
  dashboard tabs (`/ws`) use the pool; the console link (`/ws/console`,
  separate AsyncWebSocket fed by ConsoleTx) takes no slot and is never
  refused. Dashboard tabs beyond `SCALE_WS_MAX_DASHBOARDS` (3) are closed
  in `WS_EVT_CONNECT` with code 1013 + `[WS] ... REFUSED` log. Console
  keeps its eager 8-slot pool (PSRAM-backed).
  `begin(count, cap, lazy)`: console is eager (pre-allocated, PSRAM-backed);
  the scale is **lazy** (no PSRAM, tight DRAM): slots are allocated on the
  first `acquire()` (only if largest free internal block >= cap + 12 KB,
  else the push is dropped, warning at most 1/min) and `maintain(wsCount)`
  (1 Hz, from `ScaleWebServer::cleanupClients()`) frees idle slots
  (`use_count()==1`) when no browser is connected and trims grown idle
  slots back to cap otherwise. `/ws/console` does not use the pool.
- `spoolhard/auth.h` / `src/auth.cpp` — `requireAuth`, `wsAuthHandshake`,
  `handleAuthStatus`, `handleTestKey`, `handleFixedKeyConfigPost`,
  `handleDeviceName{Get,Post}`. The fixed key is cached in RAM (constant-time
  compare); anything writing `fixed_key` outside auth.cpp must call
  `invalidateKeyCache()`. Shared NVS schema: namespace `wifi_cfg`
  with keys `ssid`, `pass`, `device_name`, `fixed_key`.
- `spoolhard/common_routes.h` / `src/common_routes.cpp` — `registerAll(server)`
  installs `/api/restart` + `/api/logs` + `/api/heap` (heap_caps stats
  for DRAM-budget work). Both products call this once in `_setupRoutes`.
  (`/api/logs/current` + `/api/logs/previous` are console-specific —
  SD-persisted output.) NB: the esp32async fork's default route matcher
  is prefix-style; `/api/logs` uses `AsyncURIMatcher::exact()` so it
  doesn't shadow those sub-routes. Register specific-before-generic.
- Lazy mutexes (ring_log, scale protocol.cpp) are created via a CAS
  helper (build candidate, compare-exchange into the slot, delete if
  lost) so concurrent first use is race-free and usable before setup().
- `spoolhard/path_route.h` — `spoolhard::addPathRoute(server, method, prefix,
  suffix, allowSlash, digitsOnly, onRequest[, onBody])` + `spoolhard::pathArg(req,
  prefix, suffix, allowSlash)`: regex-free `<prefix><arg><suffix>` routes (arg
  1..64 chars, else the route does not match and later handlers decide; `addPathReject` registers a 404 catch-all before each collection route so over-long or malformed ids never reach the collection handler). Replaces `-DASYNCWEBSERVER_REGEX` /
  `req->pathArg()`; do NOT re-enable the regex flag (std::regex was ~220 KB of
  console flash). Registration order is priority: specific before generic, and
  per-id routes BEFORE the literal collection routes (literal `on("/api/x")`
  also prefix-matches `/api/x/...`).
- `spoolhard/deferred_reboot.h` / `src/deferred_reboot.cpp` —
  `spoolhardDeferredReboot()`: reboot from a detached task so an
  AsyncWebServer handler's queued response actually flushes first.
  Never `delay()+ESP.restart()` inline in a handler.
- `spoolhard/psram_task.h` / `src/psram_task.cpp` — one-shot task
  spawner that would prefer a PSRAM stack, but the PSRAM path is
  compiled out unless `-DSPOOLHARD_PSRAM_TASK_STACKS=1` AND the sdkconfig
  has `CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY` (FreeRTOS PANICS on
  external stack buffers without it — arduino-esp32 2.x lacked it; 3.x
  has it). The opt-in is off: the path has never run in the field and
  external-stack tasks must not write flash. Read the header before
  touching.
- `spoolhard/spiffs_upload.h` / `src/spiffs_upload.cpp` — `SpiffsUpload::`
  integrity-checked raw write of the SPIFFS partition, used by both
  `/api/upload/spiffs` handlers and the frontend step of `otaRun`. Size
  comes from the partition table; `begin()` takes an FS lock
  (`tryLockFs()/unlockFs()`: `PanicPersist::tick`, scale `/tags_in_store.txt`
  writer back off) and `SPIFFS.end()`s; every `Update.write` return is
  checked; `finish()` spawns a task that does Update.end, optional client
  sha256 (`?sha256=` / `X-Sha256`), tail erase, flash-readback hash, remount
  + read every file, and on ANY failure formats SPIFFS. 20 s stall timer
  recovers abandoned uploads. HTTP contract: POST answers 202 `verifying`,
  poll `GET /api/upload/spiffs/status`; device reboots after `ok`. First 4 KB are staged so a wrong-product marker is rejected before the partition is erased (best-effort: `shared/firmware/scripts/spiffs_marker.py` embeds the marker in every packed file's header because mkspiffs file order is readdir-dependent, and its `check` guard fails the spiffs.bin build if the marker offset >= 3500); uploads are identified by generation token, completion runs once (atomic claim), OOM on task spawn retries via timer (never inline). Any new
  code that writes SPIFFS from a task must wrap it in `tryLockFs()`.
- `spoolhard/panic_persist.h` / `src/panic_persist.cpp` — best-effort
  crash-log persistence without an esp_core_dump partition. On boot,
  if `esp_reset_reason()` indicates panic/WDT/brownout AND a pending
  ring-log tail file exists, it's promoted to `/crash_<seq>.txt`. The
  pending file is rewritten every 120 s during normal operation (skipped when the ring is unchanged; `PanicPersist::pause()/resume()` suspend it). Each
  product registers its own `/api/crashes` route to surface the files.
- `spoolhard/vector_print.h` — `VectorPrint`: `Print` sink appending into
  a `std::vector<uint8_t>` (header-only). Used to `serializeJson` straight
  into a `g_wsBufPool` slot.
- `spoolhard/state_rate_gate.h` — `StateRateLimit` row + `StateRateGate`
  (`pass()` consuming check, `due()` non-consuming peek) for the
  `broadcastState` per-resource min-interval gate. The TABLE stays
  per-product in each `web_server.cpp`; only the lookup logic is shared.
- `spoolhard/wifi_util.h` / `src/wifi_util.cpp` — `SpoolhardWifi::`
  helpers used by both `WifiProvisioning` classes: `installEventLogger()`
  (WiFi event ring-log), `reasonTag()`, `parseBssid()`,
  `startProvisioningAp(prefix)` / `stopProvisioningAp()`,
  `loadPinnedBssid()`, `saveCredentials()` (wifi_cfg NVS writes). The
  per-product `WifiProvisioning` state machine, connect timeouts
  (console 45 s / scale 15 s), discovery hooks (console mDNS only, scale
  mDNS + SSDP NOTIFY), CrashLogger flush, captive-portal HTML and the
  scan/config routes are deliberately NOT shared.

**Per-product identity**: the library has no per-product config header
on its include path. Identity comes in as `-D` build flags from each
product's `platformio.ini`:

```
-DPRODUCT_ID=\"console\"            ; or "spoolscale"
-DPRODUCT_NAME=\"SpoolHard\ Console\"
-DOTA_DEFAULT_URL=\"https://…manifest.json\"
```

`FW_VERSION` / `FE_VERSION` are stamped in by
`scripts/patch_version.py` from each product's `VERSION` file at build
time. Between releases `VERSION` is `<next-patch>-dev` (bumped right after
each release tag); such builds get `.<git short hash>[-dirty]` appended
(e.g. `0.17.2-dev.07e0ace`). The OTA check orders any suffixed version
below the bare release, so devices on a dev build take the next release.
`update_changelog.sh` and the release workflow refuse a `-dev` VERSION /
a VERSION that doesn't match the tag. The library headers `#error` out if any of these macros are
missing.

**NVS schema (OTA)** is owned by `spoolhard_core/src/ota.cpp` — namespace
`ota_cfg`, keys `url`, `use_ssl`, `verify_ssl`, `ck_en`, `ck_hrs`,
`lck_ts`, `lck_st`, `lk_fw`, `lk_fe`. Both products use the same
schema; do not re-define those keys in the per-product `config.h`.

When adding new shared code, prefer extending the lib over duplicating
between `console/` and `scale/`.

## Debug LCD access (console only)

Session-only toggle `lcd_debug` (Config -> Debug "LCD remote access", or
`POST /api/debug/config {"lcd_debug":true}`; also reported by GET). Off by
default on every boot; while off both endpoints return 403 and no LCD code
runs. Both need auth (`?key=` / Bearer).

- `GET /api/debug/lcd.bmp` — 480x320 24-bit BMP (negative height, top-down)
  of `lv_screen_active()` (top/sys layers excluded). First call returns
  `202 {"state":"capturing"}` and spawns a one-shot `lcd_snap` task that
  renders (`lv_snapshot_take`, `LV_USE_SNAPSHOT=1`) into one PSRAM RGB565
  buffer (~300 KB); poll again for `200 image/bmp`, streamed through a
  chunked fill callback that converts RGB565->BGR24 per chunk (no big
  internal alloc). Once claimed, the buffer is owned by the response's fill lambda (shared_ptr `SnapStream`) and freed only when that response is destroyed (end/disconnect/lib timeout) - never swept or aborted mid-stream. An unclaimed buffer is swept after 30 s / on toggle off.
  A stream in progress -> 409. Implemented in `display.cpp`.
- `POST /api/debug/lcd/touch {"x":0..479,"y":0..319,"action":"tap|press|release"}`
  — packed atomic command word consumed by `touch_cb` (LVGL task). tap =
  press ~100 ms then release; press holds until release (auto-release 5 s).
  400 bad input, 409 if the previous injection is still unconsumed. Real
  touch takes precedence; injected touches wake a sleeping screen without
  the wake-swallow.
- `POST /api/debug/lcd/tag {"uid":"04AABBCCDDEEFF"}` (8..20 hex chars) — fake
  tag scan: queued (409 while one is pending) and run on loopTask through the
  same `handleTagRead` path as the PN532/scale (source `Debug`, format
  `Unknown`). An unknown uid opens the new-tag wizard. Same gate as touch.

## Scale firmware task model (0.8.0+)

The scale used to run everything serially in `loop()`. As of 0.8.0
sensors and slow operations are split into dedicated FreeRTOS tasks
so the coordinator loop never blocks on hardware I/O:

| Task            | Stack | Core | Owns                                       |
|-----------------|-------|------|--------------------------------------------|
| `loopTask`      | Arduino default | 1 | Coordinator: drains task event queues, dispatches WS broadcasts, runs the LED state machine, services WiFi state machine. |
| `sensor_task`   | 4 KB (deliberately kept: measured peak ~0.9 KB covers only the poll loop; calibrate/addCalPoint paths with float printf + NVS commit are unmeasured, est. 2-2.5 KB) | 1    | `g_scale` (LoadCell). 100 Hz poll, drains command queue (tare/calibrate/addCalPoint/clear/reloadParams). Publishes a seqlock snapshot. |
| `nfc_task`      | 4 KB  | 1    | `g_nfc` (NfcReader / PN532 SPI). 50 Hz poll, drains write/erase/emulate command queue. Publishes status as an atomic; the SpoolTag (Strings) is copied under a mutex, and events queue heap pointers. |
| `console_tx`    | 4 KB  | 1    | Single writer to the port-80 `/ws/console` AsyncWebSocket. Drains a 32-deep frame queue. |
| `ota_run`       | 12 KB | 0    | Spawned on demand by `otaTaskSpawn`; self-deletes when done. Handles HTTPS manifest + binary fetch, sha256, `Update.write`. |
| `AsyncTCP_task` | system | 0   | mathieucarbou's lib + lwIP + WiFi. |

**Cross-task communication rules:**

- Single writer per resource. `g_scale` is mutated only from
  `sensor_task`; reads from anywhere else go through `SensorTask::*`
  accessors which are seqlock-safe. Same for `g_nfc` /
  `NfcTask::*`. Outbound WS frames go through `ConsoleTx::send()`,
  which the dedicated sender task drains.
- Bounded queues, drop-on-overflow. No queue grows without bound; if
  a queue is full, the producer logs a warning and discards. The
  sample/event loops are idempotent — the next tick always carries
  the latest authoritative state.
- Atomics for cross-task flags. `g_pendingOta`, `g_pendingPushHandshake`,
  `g_pendingPushPending`, `g_uploadActiveUntil`, `g_haveLastSuccessTag`
  are `std::atomic<>` because they're set from AsyncTCP callbacks and
  consumed by `loopTask`. Use `.exchange(false)` when reading-and-clearing
  to avoid TOCTOU windows.
- `ConsoleToScale::g_queue` is mutex-guarded (FreeRTOS semaphore). The
  inbound parser (`deliver`) runs on AsyncTCP; the dispatcher
  (`receive`) runs on `loopTask`.

**NFC presence (scale)**: an NTAG left ACTIVE after a READ ignores the
REQA of `readPassiveTargetID`, so polling alone flaps on a held tag. While
a readable NTAG is held, `NfcReader::update()` pings with
`ntag2xx_ReadPage(3)` each tick, falls back to `readPassiveTargetID`
(same-UID hit = no event), and declares removal only after >=5 misses AND
1.5 s wall time. Emulate clears the ping state. `GET /api/debug/nfc`
(auth + session-only `POST /api/debug/config?nfc=1`, off at boot) returns
the seqlock-cached last tag (uid/sak/atqa/pages 4..19/counters); the
handler never touches the PN532. The wire `is_bambulab` bool is just
`uid_len == 7`; logs call it `ntag-7byte-uid`.

**Single web server**: as of 0.8.0 there's only one `AsyncWebServer`
on port 80. `/ws` serves the browser dashboard, `/ws/console` serves
the paired console link. The retired port-81 server lives on in
`SCALE_WS_PORT_LEGACY` / `SCALE_WS_PATH_LEGACY` for older scale
firmware fallback (none deployed today).

**HX711 hardware rate**: `HX711_HW_RATE_HZ` in `scale/firmware/include/config.h`
documents whether the chip's RATE pin is wired for 80 Hz vs the 10 Hz
default. The `sensor_task` polls at 100 Hz unconditionally; the
constant is informational + drives the default `STABLE_COUNT_REQ`.

## Console NFC task

The console's own PN532 (`console/firmware/src/nfc_reader.cpp`) runs in a
dedicated `nfc_task` (5 KB internal stack (raised from 4 KB), core 1, prio 2, 200 ms poll). The
task is the sole PN532/SPI user (the console never writes/erases tags),
debounces by UID BEFORE any page reads (a held tag yields exactly one event;
removal (8 empty polls, ~2 s; held NTAGs are presence-pinged with a page-3 READ because an ACTIVE tag ignores REQA) re-arms), reads NTAG pages 4..19 as 4 x 16-byte READs, and
posts POD events (char buffers, no Strings) to a 4-deep queue. `NfcReader::update()`
on loopTask drains the queue and fires the callback (LVGL/store access stays
on loopTask). `GET /api/debug/nfc` (auth + session-only `nfc_debug` toggle via
`POST /api/debug/config`, off by default) returns the last detected tag from a
seqlock-published POD snapshot: uid, SAK/ATQA, per-READ results (page, ok, raw hex),
pages 4..19 hex, url, NDEF TLV/record-header decode, counters. Read-only; the
handler never touches the PN532.  `[NFC]` log lines carry polls/pageReads/events counters.

## Code navigation & editing — use Serena MCP

This repo has the **Serena** MCP server attached. Prefer Serena's
symbol-aware tools over `grep`/`Read`/`Edit` for any task that involves
finding or modifying C/C++/JS/TS symbols. Serena uses the language
server, so it understands scope, overloads, and cross-file references —
which matters here because the protocol enums and OTA helpers are
mirrored across `console/`, `scale/`, and `shared/firmware/`.

**Discovery (read-only, cheap):**
- `mcp__serena__get_symbols_overview` — first call when opening an
  unfamiliar file; returns the top-level symbol tree without reading the
  body. Use this instead of `Read` for orientation.
- `mcp__serena__find_symbol` — locate a class/function/method by
  `name_path` (e.g. `ConsoleToScale/send`, or `/OtaConfig` for an
  absolute match). Pass `include_body=true` only when you need the
  source; pass `depth=1` to list members of a class without their
  bodies. Use `relative_path` to scope to one file/dir — much faster.
- `mcp__serena__find_referencing_symbols` — before renaming or deleting
  a symbol, or when adding a new protocol message and you need to find
  every `nameToType` / `typeToString` / `send` switch that has to be
  updated in lockstep.

**Editing:**
- `mcp__serena__replace_symbol_body` — swap the body of a known
  function/method without re-reading the surrounding file. Body must
  start at the signature line and exclude leading comments/imports.
- `mcp__serena__insert_after_symbol` / `insert_before_symbol` — add a
  new enum value, method, or include without hand-counting line numbers.
- `mcp__serena__rename_symbol` — repo-wide rename via the language
  server (handles call sites). Use this instead of `Edit ... replace_all`
  for anything that crosses files.
- `mcp__serena__safe_delete_symbol` — refuses to delete if references
  exist; returns the reference list so you know what to clean up first.

**When NOT to use Serena tools:**
- Plain text files (`VERSION`, `*.md`, `*.json`, `platformio.ini`,
  `CMakeLists.txt`) — use `Read` / `Edit` / `Write`.
- Whole-file rewrites or new-file creation — use `Write`.
- Looking for a literal string (URL, log message, config key) — use
  `grep` via `Bash`. Serena indexes symbols, not arbitrary text.
- One-off reads where you already know the exact lines you need —
  `Read` with `offset`/`limit` is fine.

**Serena's project memory** (`mcp__serena__{list,read,write}_memory`)
is separate from the `~/.claude/projects/.../memory/` auto-memory above.
Don't duplicate; only write a Serena memory if a fact is specifically
useful to future Serena symbol-navigation sessions (e.g. "the protocol
enum lives at `*/firmware/src/protocol.h`").

## Console SSDP + manual OTA (0.12.16+)

- `SsdpListener::_onPacket` runs on the async_udp task (tiny stack): it only
  parses and enqueues a POD record (4-deep ring, drop on overflow).
  Subscribers run from `loopTask` via `ssdp_hub_poll()`.
- Console manual OTA (`g_pendingOta`) now uses `otaTaskSpawn` like the scale.
  The progress callback only writes atomics; `loop()` renders LVGL and
  detects failure (task exit). Same 50 KB internal-DRAM gate as the checker.
## Console SpoolStore concurrency + caching

`SpoolStore` (`console/firmware/include/store.h`) is hit from loopTask,
AsyncTCP, the LVGL task and printer tasks. All public ops take a recursive
mutex (created in the constructor); `onChange` fires after the lock is
released. `findById` is served from an 8-entry LRU cache that is cleared on
every mutation (upsert/remove/pack/migrate/begin/rebuild); `generation()`
increments on each mutation. `list()` opens the file once. The LVGL
`ui_set_ams_panel` / `ui_set_printer_panel` skip identical snapshots, the
lvgl task sleeps per `lv_timer_handler()`'s return (5..30 ms awake, <=50 ms
asleep), and `[ScaleLink][ws]` logs only anomalies + a 60 s summary.

## Console AMS override keys + scanned-spool claim

- `PrinterConfig::ams_overrides_json` keys are `"<ams_unit>:<slot_id>"`. The
  external holder is ALWAYS `"254:0"` (its tray id 254 is NOT a slot). Real AMS
  is `0..3:0..3`. `ams_slot.h::normalizeAmsSlot` enforces this in the
  `ams-mapping`, `import-ams-spool` and `claim-pending` endpoints (254/255 ->
  254:0, other out-of-range -> 400). `PrinterConfig::migrateAmsOverrides()` runs
  on load and rewrites legacy `254:254`/`255:255` keys to `254:0`.
  Host test: `console/firmware/test/host/test_ams_slot.cpp` (g++ one-liner in header).
- Bambu MQTT reports are deserialized through an ArduinoJson filter
  (`console/firmware/include/bambu_report_filter.h`, used by
  `BambuPrinter::_onMessage`): only the keys `_parseReport` / `_recordCommandAck` /
  `_parseAms` / `_parseExternalTray` read survive (`ams`, `vt_tray`, `vir_slot`
  kept whole), ~4x smaller doc than the 16 KB H2S report. **If you read a new
  key from the report doc, add it to the filter.** Host test (full vs filtered
  digest on synthetic + fixture reports, plus a drift scan of
  `bambu_printer.cpp`): `g++ -std=c++17 -O2 -I console/firmware/include -I console/firmware/.pio/libdeps/esp32-s3/ArduinoJson/src console/firmware/test/host/test_report_filter.cpp -o /tmp/trf && /tmp/trf console/firmware/test/host/fixtures console/firmware/src/bambu_printer.cpp [captures_dir]`
- PendingAms auto-claim only fires on an empty->populated tray transition, which
  never happens on the H2S external holder. `POST /api/printers/<serial>/claim-pending`
  `{ams_unit, slot_id}` queues an explicit claim (atomic in BambuPrinter,
  consumed in `loop()` on loopTask -> same `_maybeAssignPendingSpool` path).
  `/api/printers` rows carry `pending_spool_id` while a scanned spool is armed;
  the dashboard external card shows "Assign scanned spool ... to External".
  No LCD destination-choice step (ui.cpp has no small, safe place for it).
- Command acks: every published Bambu command uses a unique `sequence_id`
  (`BambuPrinter::_nextSeq`); `_recordCommandAck` parses `print.command/result/
  reason/err_code` from reports, dlogs them and keeps `PrinterState::last_cmd*`.
  `commands_rejected_auth` (reason "mqtt message verify failed" / err 84033543 =
  printer not in LAN Only + Developer Mode) is exposed in `/api/printers`
  state (`commands_rejected_auth`, `last_command`) and shown as a notice on the
  dashboard card. No retry loop; `POST /api/printers/<serial>/resync` clears the
  per-slot "last synced" cache so the next report re-pushes.
- Developer Mode reminder: `PrinterState::dev_mode` (0 unknown / 1 off / 2 on)
  is probed on every MQTT connect ONLY while signing is off
  (`_sendDevModeProbe`; with signing on the rejected probe made Studio report
  a badly signed command on each console restart): an UNSIGNED
  `print.command` with a random name; the printer checks signatures before
  command lookup, so err 84033543 -> off, success -> on (safe mid-print). Also
  derived in `_recordCommandAck` from unsigned control acks (pushall and signed
  commands never count), persisted as `PrinterConfig::dev_mode` (JSON
  `developer_mode`) via `_setDevMode`, exposed as `state.developer_mode`.
  Passive hook `kFunBitDevMode` is -1 = DISABLED (bit of `print.fun` unknown, do
  not guess). Web: `DevModeBanner` (content-width, non-dismissible) while any
  printer is "on" (now `ControlModeBanner`). While signing is enabled the mode cannot be observed
  (every command is signed and works either way), so connect and every
  signer change set it to unknown (also persisted) instead of keeping a
  stale value. `/api/printers` `state.control_mode` (`controlMode()` in
  web_server.cpp) is the one value the UI uses: `secured` (signer enabled),
  else from the probe `developer` / `limited` / `unknown`. Dashboard: a mode
  chip on the printer card; `ControlModeBanner` shows a red Limited banner
  with both fixes (Secured: supply cert/key/CRL, button scrolls to
  `#command-signing` on Config; or LAN Only + Developer Mode) and the amber
  Developer Mode reminder. LCD: no Dev Mode indicator (the header warning triangle
  means printer offline / none configured, see LCD design rules).
- Command signing (`console/firmware/{include,src}/bambu_signer.*`), verified
  working on the H2S. User supplies slicer cert CHAIN (slicer_cert.pem = leaf +
  2 CAs) + key + CRL; every `print.*` publish goes through
  `BambuPrinter::_publishPrint` -> `BambuSigner::wrap`:
  `{"header":{cert_id,payload_len,sign_alg RSA_SHA256,sign_string,sign_ver
  v1.0},"print":<canonical>}` (header first, keys sorted, as Bambu Studio;
  header-last also verified accepted). canonical = keys sorted at every depth,
  no whitespace; signed bytes = `{"print":` + canonical + `}`; cert_id = leaf
  serial lowercase hex (32) + `CN=<issuer CN>`. Hard-won rules:
  * **sequence_id must be >= 10000** for signed commands, else 84033545 (looks
    like an unregistered cert). `_nextSeq` stays in Studio's 20000-29999
    window (random start per boot, wraps): ids > 2^31-1 hang the AMS, and
    some firmware reportedly rejects ids reused across a client restart
    (ClusterM open-bamboo-networking `research/06.02-mqtt.md`); the H2S tested
    accepted reused ids.
  * The printer must have the cert registered: `security.app_cert_install`
    `{app_cert:<chain>,command,crl,sequence_id}` (unsigned, never acked) then
    poll `security.app_cert_list` (`cert_ids[]`). Registration is global (any
    MQTT client) and lost on printer power cycle. The console installs on every
    connect (like Studio), polls the list (`_certLoop`, `PrinterState::
    cert_trust`, `/api/printers` `state.signing_cert`), re-registers on a
    signed 84033545 and then `requestResync()`s so the refused push re-runs.
  * Error codes: 84033543 no envelope; 84033545 cert not registered OR
    sequence_id < 10000; 84033546 malformed (e.g. whitespace in the signed
    object on the wire); 84033547 bad chain/CRL; 84033548 bad signature.
  * No TLS client cert is needed.
  One identity per console. Files on userfs `/bambu_sign/{cert,key,crl}.pem`
  (+ `disabled` flag file); survive OTA, excluded from backups (secret).
  `BambuSigner::generation()` bumps on install/enable/remove (printers
  re-register). API (auth): `GET/DELETE /api/bambu-signing` (status has
  `chain_certs`), `POST` `{cert_pem,key_pem,crl_pem?}` or `{enabled}`; `POST
  /api/bambu-signing/test` signs a FIXED payload (no signing oracle) for
  off-device verification. `POST /api/bambu-signing/printer-test[?serial=]`
  (202; 409 signing off / offline / busy) queues `requestSignTest`: registers
  the cert if needed, then re-sends the first loaded tray's CURRENT values as a
  signed ams_filament_setting (no-op) and matches the ack by sequence_id; `GET`
  polls `{state: idle|queued|registering|sent|accepted|refused|failed|timeout,
  slot, reason, err, elapsed_ms}`. The web form requires all three files,
  keeps every CERTIFICATE block of a pasted/dropped chain, and parses the leaf
  + CRL client-side (`config/pemInfo.ts`) for expiry; paste falls back to a
  textarea (console is plain http, no async clipboard). RSA-2048 sign ~160-380
  ms on loopTask, only per pushed command. Local probing without the console:
  paho-mqtt to `<printer>:8883` user `bblp` / access code, TLS unverified.
  Test certs live in repo-root `/secrets/` (gitignored, never commit).
  **Cloud fetch**: instead of uploading the three files, `POST /api/bambu-signing/fetch
  {"secret":"..."}` (202; 409 busy/low DRAM <50 KB) runs `BambuSigner::fetchStart` ->
  `sign_fetch` task (12 KB, core 1) -> `bambuclient::fetch_appcert` (vendored in
  `console/firmware/lib/bambuclient/`, port of /opt/mrwho/Projects/bambulab/bambuclient from
  OpenSSL+curl to mbedtls+HTTPClient; see its README) -> `BambuSigner::install`. The
  CLIENT SECRET IS ALWAYS USER-SUPPLIED (the repo embeds none; never put it in git, docs, tests or
  .env-tracked files). After a successful fetch it is kept in NVS ns `bambu_sign` key `secret`
  (not in `_backupSource()`, never logged or returned; `secret_saved` bool in
  `GET /api/bambu-signing`); an empty POST body re-uses it, `DELETE /api/bambu-signing/secret`
  forgets it. `GET` polls `{state: idle|running|done|failed, message}`. Endpoint is on
  api.bambulab.com, so the Cloudflare TLS-fingerprint block (see memory) may reject the
  ESP32: failure shows the HTTP status/body prefix; uploading the files stays the fallback.
- `POST /api/printers` MERGES onto the stored record by serial
  (`PrinterConfig::fromJson` only overwrites fields present in the body), so the
  Config page's partial save (name/serial/ip/access_code) keeps ams_overrides,
  dev_mode, auto_restore_k, track_print_consume. `?dry=1` returns the would-be
  merged record (secret masked) without saving or reloading.

## Console AMS sync + user-preset cloud push

- AMS identifies a filament ONLY by `tray_info_idx` (= preset `filament_id`;
  user presets are `P` + 7 hex, shared by every nozzle variant). Studio
  resolves a P-id only if a matching preset is in the user's cloud AND
  compatible with the printer+nozzle.
- `_syncSpoolToPrinter` re-pushes when the mapped spool OR its push signature
  (`_spoolPushSig`: slicer_filament, setting_id, colour, type, temp range)
  changes, and the "already in sync" check also compares idx + temps.
  `_persistTrayInfoIdx` adopts the printer's idx into the spool only when the
  printer-side value CHANGED since last seen (`_seenTrayIdx`), so a stale
  report can't revert a fresh console edit.
- `POST /api/user-filaments/<id>/cloud-push` assigns a `P%07x` filament_id if
  missing, then `BambuCloudFilaments::createOne` emits one Studio-shaped
  STANDALONE preset per (printer, nozzle): `inherits` "", template `kTemplate`
  in `bambu_cloud_filaments.cpp` (copied from a Studio-made "Jayo PETG Matte
  @Bambu Lab H2S" preset), vendor/type/filament_id unquoted,
  settings_id/compatible_printers quoted, per-extruder values fanned out to
  the `filament_extruder_variant` count (H2S 0.6 = 3 incl. E3D High Flow,
  else Standard + High Flow; H2S 0.4/0.6 add E3D High Flow), envelope version 2.8.0.9, base_id null. The
  thin `inherits`-based preset the console used to push showed in Studio as
  "unknown filament, generic preset used". PETG-family types get the full
  template; other types drop the PETG-only keys (plate temps, fans, drying,
  calibration coefs; Studio fills them from defaults) and get
  `kMaterials` plate/fan/max-volumetric-speed values. Variants without a
  printer/nozzle (or no variants) target the current printer (`model_code` +
  `nozzle_diameters[0]`, connected printers first); none -> rejected with a
  "no printer" stage. Print temp without a variant value = range midpoint.
- Parent presets: the web form's "Base on a filament" picker offers stock AND
  the user's own presets (`findLocalParent` in `useUserFilaments.ts`; the
  record being edited is excluded). Picking a parent does NOT copy its
  filament_id. At push time the handler fills the pushed copy's unset temps /
  density / type / subtype / vendor / variants from the `parent_setting_id`
  chain (user store, then stock; max 4 levels; the stored record keeps
  inheriting), and replaces a filament_id that is empty or equal to the
  direct parent's (older picks copied it) with a fresh `P` id.
- `base_id` = Bambu id OF the chosen parent (Studio stores the parent's
  setting_id there): a stock parent's own preset id (family form, e.g.
  `GFSL99`; stock rows carry it in `base_id`), a user parent's
  `cloud_setting_id` (empty until pushed). Picking a parent fills only
  blank type/subtype/vendor; what the user typed wins. Informational: the
  push stays standalone.
- Stock `filaments.jsonl` (`scripts/bambu-filaments/jsonl_writer.py`):
  `@base` presets have no setting_id, so `base_id` is taken from a
  per-printer sibling (`GFSA12_12` -> `GFSA12`); the
  `filament_id`->`GFS..` pattern fails for 13 rows, never derive it.
  Rows are keyed `"<name>"`; older builds used `"<name> @base"` and
  `StockFilamentsStore::findById` / `findLocalParent` accept both.
- AMS tray_info_idx for a spool = `_effectiveTrayIdx` in bambu_printer.cpp:
  the linked user filament's CURRENT `filament_id` wins over the spool's
  `slicer_filament` (a copy that goes stale when a push mints a new P-id);
  it is also what `_spoolPushSig` hashes, so an id change re-pushes. The
  web form never shows filament_id as inherited ("assigned on cloud push").
- Cloud sync (`_cloudSyncTask`) overwrites a matched local record with the
  cloud copy but KEEPS the local `parent_setting_id` / `base_id` when the
  cloud copy has none (pushed presets are standalone, so the cloud never
  carries the parent).
- Studio AMS matching (`PresetBundle::sync_ams_list`): first preset with
  `is_compatible && get_preset_base(f) == &f && filament_id == tray idx`;
  extra/missing setting keys and `filament_extruder_variant` play no part.
  A tray whose `filament_changed` is false keeps Studio's previous pick.
- New variants start with an empty extruder list (= the per-printer list at
  push); per-extruder max-volumetric-speed / PA values <= 0 fall back to the
  material default.
- `modelFromSerial`: `093` = H2S (real H2S serial 0938..., SSDP model O1S).

## Console LCD: scan -> choose destination

After a spool tag scan the spool screen arms `PendingAms` (auto-claim on a
real AMS empty->populated edge stays). Its **Load into slot...** button opens
the choose-destination screen (`ui_show_destination`): 4 AMS slots of the
first connected printer + **External spool** (the H2S external holder never
produces the edge, so the explicit pick is the reliable path) + Cancel. The
pick calls `BambuPrinter::claimPendingExplicit()` — the same validate+queue
function behind `POST /api/printers/<serial>/claim-pending`; the MQTT publish
still happens on loopTask via `_maybeAssignPendingSpool`. LVGL callbacks run
on the `lvgl` task, so they must only validate/queue, never publish or block.

**Spool screen** (`build_spool` in ui.cpp, design "F2"): header = swatch +
name | scale chip (same icons as the home strip) | AMS chip | Close (X, 48x44).
Weight card (design "G1": labels top-left, values centred in each half):
"Saved" (weight_current, 36pt amber; below it a centred bar + "4%" = share of
advertised left, red <10%, amber <25%) beside "On scale" (net = gross - core,
36pt teal `COL_SCALE_VAL`; "-- g" / settling in muted teal `COL_SCALE_NONE`)
with the gross reading centred below and a delta tag top-right ("+5 g" orange
/ "same" green).
Header subtitle = colour name only. Info strip: icon + value, no text labels:
tag (tag icon) / core (reel) / used since weigh (printer with a part on the bed); advertised
only drives the bar. No hint line when the scale is empty. Buttons: **Save <net> g** (orange
= differs from saved, plain = same; opens the weight-confirm screen),
**Core <gross> g** (reel icon, always save-orange when enabled; stores
weight_core directly), **Load into slot**. Both captures are disabled until the
scale is stable. `ui_show_spool`'s `weight_core` is `_resolveCoreWeight()` (record
or learned core), the same value the Save path subtracts. The AMS status is an
icon state, `ui_set_spool_ams_state(UI_AMS_WAITING|SENDING|LOADED|FAILED|NONE)`
(amber arrow bobbing / blue / green check / red cross), not text. Chip and
button icons come from `build_scale_icons.py` (`SMALL` set, LCD only).

**New-tag wizard colour step** (`ui_wizard.cpp`, `kColors`): fixed 15-swatch
palette (3 x 5, 84x52 px, name inside, black/white text by higher WCAG contrast), sets
`color_name` + `color_code` (uppercase RRGGBB). Shown after the filament pick
on the New-filament path (Skip keeps the tag hint / grey `cccccc`) and after
the template pick on the Duplicate path (preselected with the source spool's
colour; the Skip button reads "Keep"). Duplicate copies the source spool's
filament link (`setting_id` + `slicer_filament`) and its temps/density; the
New-filament pick sets `setting_id` + `slicer_filament` = the preset's
`filament_id` (temps/density stay inherited). Without `slicer_filament` a
stock pick reached the AMS with an empty tray_info_idx (Studio: bare "PETG"). The Done screen's colour chip (filled with the current colour)
reopens it on both paths and returns to Done.

**New-tag wizard filament picker**: Type (PLA/PETG/ABS/TPU/Other/All; Other =
any filament_type outside those four) -> Brand (2-col grid with counts, built
from the type's rows; skipped when <= 1 brand) -> list. A row tap only
highlights it (LV_STATE_CHECKED, amber); the Next button commits. Row taps
while the list scrolls or < 300 ms after a scroll ends (the tap that stops a
fling) are ignored. The touch indev uses `lv_indev_set_scroll_limit(6)` (LVGL
default 10) so slow drags start scrolling instead of landing as taps. Brand
grid + list overflow cue: always-on 6 px scrollbar in its own gutter
(`style_scroll_cont`) + a bottom-bar "more" button (`make_more_btn`: "v N
more" scrolls a page, "^ Top" at the end, hidden when it all fits).

## Console LCD design rules (480x320, `console/firmware/src/ui/`)

Printer-first home: header (LED + printer name 22pt + big 36pt percent),
16 px progress bar, state/layer + temps row, a 44 px tappable scale strip
(opens scale settings; its right end shows the weight state as a 40x32 icon:
hollow pans = empty (muted) / no reading yet (sky blue), solid pans = stable
(green), solid + rocking L/R via a 450 ms lv_timer = settling (orange), "!" =
uncalibrated (orange). Icons are A8 images recoloured at runtime, generated with
the web copy by `console/scripts/build_scale_icons.py` -> `src/ui/scale_icons.c`
+ `frontend/src/components/dashboard/scaleIcons.ts`; the web Dashboard mirrors
it), five 88x128 filament tiles (AMS 1.1-1.4 + Ext; the
active tray shows a **FEEDING** badge in place of the K line), 44 px footer
(host / version / IP, tap -> device config). Offline / no printer: a red
card at y=44..92 with message + 44 px **Retry** button (reconnect all +
re-probe) replaces bar/state rows; the tile area shows a hint. The OTA banner
is a 44 px amber strip over the footer. A yellow warning triangle at the
right end of the header (the percent's spot; never both) shows only while the
printer is offline or none is configured; tap = Retry.

Rules for any new LCD UI: text >= 16pt (fonts shipped: 16/18/22/28/36; no
new sizes needed so far — `console/scripts/build_fonts.sh` has them);
`COL_TEXT_MUTED` is `0x94a3b8` (>= 5.75:1 on every surface, 6.56:1 on
`COL_CARD`; the old `0x64748b` was 3.5:1 and fails AA); touch targets >= 44 px
(destination slots/External >= 64 px); keep tile border width constant so
children don't shift; set a label's width BEFORE `lv_obj_align` on
right/mid alignments. Debug: `GET /api/debug/lcd.bmp`, `POST
/api/debug/lcd/touch` (see lcd_debug toggle).

**Screen sleep**: backlight off after `sleep_timeout_s` (NVS, `/api/display-config`)
without touch, EXCEPT while any connected printer is RUNNING/PAUSE or a load
>= 50 g sits on the scale (`_keepScreenAwake()` in main.cpp, checked in the
1 Hz block; also wakes a sleeping screen). Weight frames wake the screen only
on `NewLoad`: the 1 Hz `GetCurrentWeight` poll (runs while any dashboard tab
is open) must never call wake, or the screen never stays off.

## Console loop instrumentation (`[LoopStat]`)

`console/firmware/src/loop_stat.{h,cpp}` times the WHOLE `loop()` (body +
`delay(5)`) and every `LAT_STEP` in microseconds with static counters (no
heap, no Strings). Every 10 s it emits four back-to-back `dlog("LoopStat")`
lines (ring-log lines cap at 159 chars, hence the split): window summary
(`it/s`, `busy%` = body time / wall, `loop_max`, avg body/whole), then
`max_us` per step and `avg_us` per step. The finished window is also
served under `loop_stat` in `GET /api/heap` (added via
`SpoolhardCommonRoutes::setHeapExtra()`, add-only; scale doesn't set it).
The old `[LoopLat]` >200 ms per-step / >500 ms first-half lines remain.

**Housekeeping task (step 4)**: `console/firmware/src/housekeeping.cpp` runs
`SdCard::update()` (2 s mount/liveness gate) and `CrashLogger::update()` (3 s
spill gate) from one `housekeeping` task (5 KB internal stack, core 0, prio 1,
100 ms tick; logs `[HK] stack_hwm` at +30 s then every 5 min; 4 KB measured only ~1.1 KB free, so raised; keep >= ~1 KB free). `loop()` only
calls them when `housekeepingActive()` is false (task-create failure
fallback), so LoopStat `sd`/`crash_log` now read ~0. `SdCard::_mounted` is
`std::atomic<bool>`. `CrashLogger::flush(sdLockTimeoutMs=50)` is still callable
synchronously (pre-restart in `wifi_provisioning.cpp`, `/api/logs/current`);
the housekeeping call uses 200 ms, and the ring snapshot is now taken under
`s_mtx` so concurrent flushers can't write duplicate lines.

**OTA checker config cache**: `OtaChecker::update()` runs every loop tick
(~200 Hz on the console). It used to `OtaConfig::load()` (NVS open + 9
reads) each tick; it now caches only `check_enabled` + `check_interval_h`
and re-reads when `OtaConfig::save()` bumps a static generation counter
(config POSTs take effect on the next tick) or when the cache is >10 s old
(safety net for writers that bypass `save()`, e.g. `/api/restore`). A real
check start does one fresh full `load()` for url/ssl flags. `kickNow()`,
the 5-min force floor and the interval/boot gates are unchanged.

**Event-driven 1 Hz block (step 2)**: the LCD refreshes in `loop()`
(`_refreshHomeAmsPanel` / `_refreshHomeFooter` / `_refreshOtaBanner`) now
FNV-hash the values they display (printer state incl. trays/temps/progress,
`g_store.generation()`, wifi state/name, OTA pending) on loopTask and skip the
LVGL/String-building work when the hash is unchanged, forcing a refresh at
least every 5 s (`kLcdSafetyMs`) and on the first tick after screen wake
(the hash is invalidated while asleep). `pushScaleLink()` from the 1 Hz
block is a keep-alive only every 5 s (or immediately on a connect flip);
`ScaleLink` still pushes on every event/handshake transition itself.

**Home-UI snapshot (step 5)**: loopTask still hashes state and decides when a
tile needs repainting, but no longer calls `ui_set_*` for the AMS/printer
panel, footer (hostname/IP), dev-mode warning or OTA banner. It publishes
fixed-size POD sections (`HomeSnap` in main.cpp, 5 independent sections each
with an atomic seq, short leaf mutex `s_homeMtx`, no Strings) and a 100 ms
`lv_timer` (`_homeUiTimerCb`, created in `_homeUiBegin()` after `ui_init()`)
applies changed sections on the lvgl task. `lv_timer` callbacks run with
`lv_lock` held; LV_USE_OS=FREERTOS makes it a recursive mutex, so the
`lv_lock()` inside each `ui_set_*` re-enters safely. Lock order:
`lv_lock` -> `s_homeMtx` (leaf; never held across a `ui_*` call; loopTask
never takes lv_lock for these). Don't add store/SD/String work to the timer
callback. The devcfg live push (`ui_set_devcfg_live`) is still on loopTask.
## Console global SD mutex (`SdLock`)

`console/firmware/include/sdcard.h` + `src/sdcard.cpp`: a recursive FreeRTOS
mutex (created in `SdCard::begin`, lazy-safe fallback) guards ALL SD file I/O —
the Arduino SD/FAT stack is not thread-safe and loopTask, AsyncTCP handlers,
scale_link, FTP/analyse tasks all touch the card. Use `SdLock l(timeout_ms);
if (!l) { /* log+skip */ }` (default 500 ms, `[SD] lock timeout` logged on
failure; never block forever). `SdCard::update()` (mount/unmount) takes it too.

**Lock order** (outermost first): `CrashLogger::s_mtx` -> store mutexes
(`SpoolStore::_mtx`) -> `SdLock` -> leaf (RingLog mutex / Serial). Never take the
LVGL lock, a queue/other mutex, or do a network send / FTP read while holding
`SdLock`. Hold it only for short bounded ops; chunked streams re-take it per
chunk (`sendSdFile()` in web_server.cpp for downloads — replaces
`req->send(SD, ...)`, which read the File unlocked from AsyncTCP; the
backup tar stream/restore via `FsMount::lock/unlock` hooks in
`spoolhard/backup.h`, add-only, null on scale). `CrashLogger::flush()` (loopTask)
uses a 50 ms timeout and retries next tick. Covered: crash logger, spool store,
user/stock filament stores, cloud public cache, filaments upload/info/delete,
ftp_dl.bin write + download, /api/logs/{current,previous}, crash downloads,
backup/restore, storage migration, boot-time first-boot migration.
New SD code must take the lock.

## Print consumption tracking (console)

`GCodeAnalyzer` (`console/firmware/src/gcode_analyzer.cpp`) bills NET
extrusion: a retraction becomes a per-tool debt (`_retractDebt`) that later
positive E repays before anything counts. Counting only positive E (the old
code) billed every unretract and over-counted PETG prints by 30-45%
(Coffee Clip: 115.4 g vs slicer used_g 88.6 g; net = 88.7 g). Host test with
real plate gcode: `console/firmware/test/host/test_gcode_analyzer.cpp` (g++
one-liner in header; `test/host/stubs/Arduino.h` supplies String). On a
terminal transition `_commitPrintConsumption(finished)` bills 100% only on
FINISH; FAILED / IDLE (stopped) bill up to the last `progress_pct` seen while
printing (the report's mc_percent is applied after the transition handler).
H2-series filament-change FLUSH is not in the gcode as moves: the printer
does it from `M620.10 ... L<len>`, and the file only carries commented
`;VG1 E<mm>` lines between `; VFLUSH_START` / `; VFLUSH_END` (after
`T<next>`). The analyzer counts those for the incoming tool, without retract
debt (`_addPositive`); without them a 4-change print read 10.59 g vs the
slicer's 13.11 g, with them per-tool matches used_g (+~0.15 g start purge
line, which the slicer omits). Prime tower / start purge are normal moves.
Single-tool prints bind the tool to the feeding tray (`active_tray`), but the
analysis finishes ~30 s in, while the H2S still has the PREVIOUS job's
filament loaded. `_followSingleToolTray()` (end of every `_parseReport`)
re-binds to the live feeding tray. Before the first commit this is a plain
rebind. After it (e.g. AMS auto-refill) the old spool keeps its grams and
the new spool's job mark is seeded at the grams committed so far.

## Print history, cost and clock (console)

- Clock: `LocaleConfig` (`locale_config.{h,cpp}`, NVS ns `locale`: `tz` POSIX
  rule, `tz_name` IANA name, `cur` ISO currency). `begin()` starts SNTP via
  `configTzTime` (plain `configTime(0,0,..)` would pin UTC). Records store UTC
  epoch; `nowEpoch()` is 0 until the clock is plausible (>= 2024). The web
  converts the browser's IANA zone to a POSIX rule from `Intl` offsets
  (`frontend/src/lib/posixTz.ts`, no zone table). `GET/POST /api/locale`.
- Spool `price` (console currency, -1 unknown); rate = price / weight_advertised.
- `JobHistory` (`job_history.{h,cpp}`, `g_history`): `<dir>/jobs.jsonl`
  (append-then-tombstone, like SpoolStore but append FIRST) + `<id>.png` /
  `<id>_s.png` previews. `<dir>` = `/spoolease/history` on SD, else LittleFS
  `/history` (chosen at boot). Lifecycle in `BambuPrinter` (loopTask):
  `_jobOpen` on the start edge (resumes a "running" record with the same job
  key after a reboot, marks others "interrupted"), `_jobTick` after each report
  attaches the analysis once valid + writes previews, every 5% commit rewrites
  the record's grams, `_jobClose` on the terminal edge (finished / failed /
  cancelled). A boot that finds the printer idle closes a leftover "running"
  record. Each tool's cost rate is snapshotted once and kept.
- The analyse task also reads `Metadata/plate_<N>.png` (512 px, stored, ~7 KB),
  `plate_<N>_small.png` (128 px) and `Metadata/slice_info.config` (deflated;
  `prediction` s, `weight` g, per-filament `used_g`, filament id = T+1) via
  `_fetchZipEntry` (PSRAM; `tinfl_decompress` with a heap decompressor, never
  the ROM `_mem_to_mem` which puts ~11 KB on the stack). Previews reach loopTask
  through `_pvBuf` swapped under `_pvMux` (free outside the spinlock).
- API (`web_history.cpp`): `GET /api/history?offset&limit`, `/summary`
  (totals, by_status, months in console-local time, by_material),
  `GET|POST|DELETE /api/history/<id>`, `GET /api/history/<id>/preview[?small=1]`.
  Edits keep the pre-edit values in `orig` (first edit). `adjust_spools`
  (POST body / DELETE query) moves grams on the spools; running jobs -> 409.
  `/api/printers` state carries `job_id` and `remaining_min`
  (`mc_remaining_time`, in the report filter).
  `POST /api/history/prune {before}` drops ended jobs started before `before`,
  at most 100 per request (`more` -> client repeats; each remove is SD I/O on
  AsyncTCP).
- Web: **Prints** tab (`pages/PrintsPage.tsx`, `components/prints/`): period
  chips + totals strip, ledger list with a grid toggle (localStorage
  `prints.view`), edit drawer (name/result/per-tool spool+grams+cost/note,
  "change spool weights" checkbox, Revert to `orig`), delete with "return
  filament to spools", "Delete older prints". `<img>` previews carry `?key=`.
- LCD job view (`src/ui/ui_job.cpp`, design "K2-A + fans"): chevron-only
  44x44 back button, title + recoloured subtitle (plate . state . cost);
  three top cards: time (28pt time left, bar + percent, ends, layers),
  temperatures (icon-only rows, **Now / Target** columns for nozzle, bed,
  chamber; current orange while > 3 deg off target; speed mode) and **Fans**
  (Part / Aux / Chamber %, muted at 0); filament card with **Used / Total /
  Spool** gram columns (no "/" anywhere: column headings carry the meaning;
  Spool = `weight_current - consumed_since_weight` of the mapped spool,
  `LiveJobTool::spool_left_g`, red + "!" when less than the rest of the print
  needs; very dark filaments get an outline). Temps come from
  `PrinterState::{nozzle,bed}_target`, `chamber_temp` (`chamber_temper` or H2
  `device.ctc.info.temp`) and `speed_level` (`spd_lvl`); fans from
  `PrinterState::fan_{part,aux,chamber}` (H2 `device.airduct.parts[]` func
  0/1/2 `state` %, else legacy `cooling_fan_speed` / `big_fan1_speed` /
  `big_fan2_speed` 0..15 strings scaled to %). All are in the report filter
  and in `/api/printers` state. Icons (nozzle/bed/chamber/speed/layers/fan)
  are in `build_scale_icons.py` `SMALL`. The back button hides it; while a job is active Home shows "Job >" and the header +
  bar (y 0..70) is a tap target that reopens it. Opens by itself once per job
  id at print start, and only over Home/job/receipt. On a history close the
  receipt shows until Done (5 min -> Home). loopTask builds `UiJobSnapshot` /
  `UiJobReceipt` in `_refreshJobView()` (main.cpp, 1 Hz, hashed) from
  `BambuPrinter::liveJobTools()` / `jobCloseSeq()`; the home-UI lv_timer applies
  them (sections `HS_JOB`, `HS_JOBOPEN`, `HS_RCPT`). Money: EUR/USD/GBP/JPY use
  € $ £ ¥ (glyphs added in `build_fonts.sh`), others "0.29 CHF". No plate preview on the LCD (no PNG decoder).

## Gcode-analysis inflate placement measurement (console only)

`analyseRemote()` times every run (`InflateStats` in `bambu_printer.h`:
total/stream/inflate-only/feed ms, bytes in/out, placement, free internal
DRAM start/min) and logs one `dlog("inflate", ...)` line per run. Session-only
toggles via `POST /api/debug/config` (off/default at boot):

- `inflate_psram` (default `true` = shipped): `false` puts the ~11 KB
  `tinfl_decompressor` in internal DRAM (falls back to PSRAM if the alloc fails,
  reported as `fallback`). The 32 KiB dict is always PSRAM. The 38 KB analysis
  DRAM gate in `startAnalyseTask` adds `sizeof(tinfl_decompressor)` only when
  `inflate_psram` is false.
- `analysis_debug`: enables `GET /api/debug/analysis` (auth; 403 when off) which
  returns per-printer `InflateStats`.

Re-trigger without touching config/printer: `POST /api/printers/<serial>/analyze`
(empty body; FTP read only, no printer commands; only while gcode_state is
RUNNING/PAUSE, 409 if already running). A deflate 3MF is required for inflate
numbers (`deflate:true`).
