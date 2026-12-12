# Changelog

All notable changes to SpoolHard are documented in this file.
The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

New entries are appended automatically by `scripts/update_changelog.sh`,
which pulls commit subjects from `git log <previous-tag>..HEAD` and drops
anything tagged `[chore]`. See the script header for the full release flow.

## [0.20.2] - 2026-12-12

**Changes**

- Console LCD print job screen redesigned. Three cards across the top: time
  left with the progress bar, end time and layer; nozzle, bed and chamber
  temperatures in Now / Target columns (orange while still heating) with the
  speed mode; and part, aux and chamber fan speeds. The filament card lists
  each tool's grams in Used / Total / Spool columns, where Spool is what is
  left on the mapped spool, shown in red with "!" when it is less than the
  rest of the print needs.
- The back button is a compact chevron.
- `/api/printers` state now also reports nozzle and bed targets, chamber
  temperature, speed level and fan speeds.

## [0.20.1] - 2026-12-07

**Changes**

- Console LCD spool screen redesigned. The saved weight and the net weight on
  the scale sit side by side, with the gross reading and the difference below.
  The scale and AMS status are coloured icons in the header, next to a Close
  button. Tag, core weight and filament used since the last weigh share one
  icon strip.
- New **Core <g>** button saves the empty-spool (core) weight straight from the
  scale. **Save** turns orange when the scale reading differs from the saved
  weight.

## [0.20.0] - 2026-12-06

**New**
- Console: print history. Every print is recorded on the SD card with its
  start and end time, result, the grams taken from each spool, the cost and
  the slicer's estimates, plus the plate preview from the 3MF. The new
  **Prints** tab shows totals for this month, last month, this year or all
  time, a list (or a grid of previews) you can search and filter, and a panel
  to correct a print: name, result, which spool and how many grams, cost and
  a note. Edits can also adjust the spool weights, the original values are
  kept so an edit can be reverted, and deleting a print can return its
  filament to the spools. "Delete older prints" clears old entries.
- Console: spool prices. Enter what a spool cost in the spool editor; each
  print's cost is worked out from it and kept with the print, so later price
  changes don't rewrite past prints.
- Console: time zone and currency (Config → Setup → "Time & cost"). The
  console's clock follows your time zone; "Use this browser's zone" sets it.
- Console screen: a print job view with a progress ring, time left and end
  time, cost so far, and a bar per spool. It opens when a print starts;
  "Home" goes back, and tapping the printer header on Home ("Job >") reopens
  it. When a print ends, a receipt shows the time, grams and cost until you
  tap Done.
- Console screen and dashboard: the scale state is an icon. Empty pans: the
  scale is empty (grey) or has no reading yet (blue). Full pans: the weight is
  stable (green). Rocking: the weight is settling (orange). "!": the scale is
  uncalibrated (orange).

**Changes**
- Console screen: the €, £ and ¥ signs are now in the screen fonts.

**Fixes**
- Console: filament use on H2-series printers now includes the flush during
  filament changes, so multi-colour prints match the slicer's figures.

## [0.19.0] - 2026-11-29

**New**
- Console dashboard: each printer shows how SpoolHard controls it.
  **Secured** (green): the slicer certificate and key are installed, so
  commands are signed. **Developer Mode** (amber): the printer accepts
  unsigned commands (LAN Only + Developer Mode). **Limited** (red): the
  printer refuses SpoolHard's commands, so AMS filaments and K values are not
  set. A Limited printer gets a banner with both fixes: supply the slicer
  certificate (with a button to Command signing), or turn on LAN Only +
  Developer Mode on the printer.

**Fixes**
- Console: the dashboard said the printer was in Developer Mode when it was
  only using signed commands (a stale value from before signing was set up).

## [0.18.0] - 2026-11-22

**Fixes**
- Console: print consumption was billed to the wrong spool when the printer
  still had the previous job's filament loaded as the print started (the
  H2S swaps to the job's AMS slot only later). Single-filament prints now
  follow the slot that is actually feeding. If the printer switches slots
  mid-print (e.g. AMS auto-refill), the first spool keeps what it used and
  the new one is billed only for the rest.

## [0.17.1] - 2026-11-22

**Changes**
- Console: when a new spool is created by duplicating an existing one, the
  new-tag wizard now offers the color step too. It opens with the source
  spool's color selected; tap a swatch to change it or Keep to leave it.
- Console: development builds show their exact build in Device -> Info
  (for example `0.17.2-dev.1a2b3c4`); the footer shows `V 0.17.2-dev`.
  Official releases still update devices running a development build.

**Fixes**
- Console: a spool created with Duplicate lost its filament preset, so the
  AMS slot reached Bambu Studio as plain "PETG" instead of the preset. It
  now keeps the source spool's preset, temperatures and density. A stock
  filament picked with New filament is also recognized in Studio now.
- Console: the version in the screen footer no longer wraps onto two lines.

## [0.17.0] - 2026-11-10

**New**
- Console: command signing can fetch the Bambu app certificate from the
  cloud. Under Config -> Printers -> Command signing, enter your client
  secret instead of uploading the three files; the console downloads and
  installs the certificate. The secret is remembered (never shown, logged
  or included in backups) so renewal is one click, and can be forgotten.
- Console: a user filament can be based on another of your own presets,
  not only a stock one. Values you leave unset (temperatures, density,
  type, vendor, variants) are filled from the parent chain when the
  preset is pushed to the cloud.

**Changes**
- Console: presets pushed to Bambu Cloud are now full standalone presets
  shaped like the ones Bambu Studio creates, so Studio recognises them
  instead of showing "unknown filament, generic preset used".
- Console: a filament's base ID is now the parent's own Bambu ID, and
  spools always follow their filament's current ID.
- Console: AMS tile tooltips show the spool ID; the tag is shown only for
  a real Bambu RFID tag.
- Console: H2S 0.4 nozzle presets list E3D High Flow, as Studio does.

**Fixes**
- Console: print consumption over-counted by 30-45% (every unretract was
  billed as usage). It now bills net extrusion and matches the slicer's
  estimate within 0.3%. Stopped or failed prints bill only up to the
  progress reached.
- Console: a mapped AMS spool is re-sent to the printer when its settings
  change, and the printer's own filament choice no longer overwrites a
  fresh edit on the console. Inverted nozzle temperature ranges are fixed.
- Console: Bambu Cloud sync no longer drops a filament's local parent.
- Console: with command signing on, the console no longer sends an
  unsigned Developer Mode probe at startup, which made Bambu Studio report
  a badly signed command on every console restart.

## [0.16.0] - 2026-10-30

**New**
- Console: the new-tag wizard has a color step. After picking a filament,
  choose from 15 common filament colors (or Skip to keep the tag's color).
  The Review & save screen shows the spool color as a button; tap it to
  change the color on either path.
- Console: picking a filament now goes Type -> Brand -> list. Type adds
  "Other" for everything beyond PLA/PETG/ABS/TPU; the Brand step lists
  only brands that have that type, with counts, and is skipped when
  there is just one.

**Changes**
- Console: tapping a filament in the list only highlights it; Next
  confirms. Taps while the list is scrolling, or right after, are
  ignored, and slow drags now scroll instead of selecting.
- Console: lists that continue below the screen show a visible
  scrollbar and an "N more" shortcut that scrolls a page.

**Fixes**
- Console: if the screen left the new-tag wizard on its own (for example
  an earlier spool's AMS wait timing out), every later tag scan, from the
  console or the scale, was ignored until a reboot. The wizard now
  recovers, and the earlier spool's timers no longer close it.
- Console: the screen now goes to sleep after its timeout while a browser
  dashboard is open. It stays on only while a print is running or paused,
  or a spool is on the scale.

## [0.15.0] - 2026-10-26

**New**
- Console: command signing. Under Config -> Printers -> Command signing,
  add the certificate, private key and CRL from your own Bambu Studio
  install (choose the files, drop them, or paste the text; the expiry
  dates show before you install). SpoolHard then signs its commands, so
  setting filament and K values works with Developer Mode off. The
  console registers the certificate with the printer automatically
  (printers forget it when switched off) and keeps the key out of
  backups.
- Console: "Test with printer" on the same card re-sends one loaded
  slot's current settings, signed, and shows whether the printer
  accepted them. Nothing on the printer changes.

**Fixes**
- Console: the Developer Mode banner no longer sticks after the mode is
  turned off; the console checks the printer each time it connects. The
  banner now lines up with the page instead of spanning the full window.
- Scale dashboard: the paused console log's count of held-back lines now
  updates as lines arrive.

## [0.14.4] - 2026-10-26

**Changes**
- Console LCD: when the printer is offline, the home screen keeps showing
  its name with an "Offline - reconnecting..." card and a Retry button,
  and the empty filament area reads "Looking for your printer...".
- Console LCD: the yellow warning triangle in the header now means "printer
  offline or not set up" (tap it to retry). It no longer shows for
  Developer Mode and never appears next to the print percentage; it also
  no longer sticks out past the card edge. The web dashboard's Developer
  Mode banner is unchanged.

## [0.14.3] - 2026-10-25

**Fixes**
- Console LCD: when both the console and the scale have an update, one tap
  on the banner now updates the scale first (with its progress) and then
  the console, instead of starting both at once with the two progress
  displays fighting each other. If the scale update fails or stalls for
  2 minutes, the console update still runs.

## [0.14.2] - 2026-10-25

**Fixes**
- Console LCD: tapping the "Scale x.y.z ready - tap to install" banner now
  shows the scale's update progress and lands on the Info screen with the
  new version. Before, the scale updated silently in the background and
  the tap looked like it did nothing.
- Console: scale update progress was being discarded (in both the LCD
  progress screen and the web UI), so it stayed at 0 % for the whole
  update.

## [0.14.1] - 2026-10-25

**Fixes**
- Console web UI: the dashboard and printer slot cards now update a spool's
  remaining weight live while it prints (it only refreshed on page reload).
  The firmware saves print consumption every 5 % of progress, so the value
  steps rather than moving continuously. No firmware change; the scale is
  unchanged apart from the version number.

## [0.14.0] - 2026-10-25

A console responsiveness and NFC release: a redesigned printer-first LCD
home screen, reliable tag reads on the console, no more tag flapping on the
scale, a much lighter console main loop, and leaner MQTT parsing.

**Behaviour changes — read before updating**
- **Scale dashboard: at most 3 browser tabs at once.** Extra tabs get
  "too many dashboards" and retry after 30 s. This keeps the scale (which
  has no PSRAM) from running out of memory with many tabs open.
- **Console NFC: one event per tag presentation.** A tag left on the
  reader no longer re-fires every 3 s; it is reported once and counted as
  removed after ~2 s without seeing it. Lifting and re-tapping still works.
- SD card access (crash log, spool/filament stores, downloads,
  backup/restore) now goes through a single lock, and the crash-log flush
  runs on a background housekeeping task.

**Features**
- Console LCD: new printer-first home — large progress percentage and bar,
  five centred slot tiles (AMS 1-4 + External) with colour swatches, a
  FEEDING badge on the active slot, and an offline card with Retry.
- Console LCD: "Load into slot..." on the spool screen lets you pick the
  destination (AMS slot 1-4 or External) for a scanned spool.
- Debug tools (off by default; session-only toggles under Config → Debug):
  LCD screenshot (`/api/debug/lcd.bmp`) and touch injection, NFC tag dump
  (`/api/debug/nfc` on console and scale), gcode-analysis timing
  (`/api/debug/analysis`), and loop timing in `/api/heap`.

**Fixes**
- Console NFC: NTAG tags that failed to read (shown as unknown/generic) now
  read reliably — the PN532 target number was uninitialised. Pages are read
  four at a time and polling runs on its own task.
- Scale NFC: a tag held on the reader no longer flaps between removed and
  read every 0.4-2 s; brief contact drop-outs are absorbed. The log no
  longer labels every 7-byte UID as "BambuLab".
- Scale: idle WebSocket buffers are released when dashboards close (all of
  them when no dashboard is connected).
- LCD: missing glyphs (g/cm³, Import icon), clipped rows, small touch
  targets (all now ≥ 44 px), low-contrast muted text, and the gap between
  the FEEDING badge and the slot border.
- LCD screenshot endpoint no longer returns truncated images.

**Performance**
- Console main loop busy time down from ~50 % to ~18 % at idle (OTA config
  cached instead of ~200 NVS opens/s, SD and crash-log work moved to a
  housekeeping task, home tiles updated by an LVGL timer).
- Bambu MQTT reports are parsed through an ArduinoJson filter: parse
  memory 24.5 KB → 6.0 KB and about 4x faster, with identical results
  (host test over 50 real H2S reports).
- Hot JSON documents and the stock-filament list moved to PSRAM; LVGL
  trimmed. Console firmware is 75 KB smaller (2,320,800 → 2,245,616 B)
  despite the new features.
- Scale minimum free memory with 3 dashboards open: ~75-82 KB (was 25 KB
  with unbounded tabs).
- Duplicated console/scale code (WiFi helpers, rate gating, printing)
  moved into the shared `spoolhard_core` library.

**Known limitations**
- Printer control still requires LAN Only + Developer Mode on newer Bambu
  firmware (see 0.13.0).

## [0.13.0] - 2026-10-24

A reliability, memory and UI release: the scale's NFC heap-corruption
bugs, several remote-crash and data-loss paths in the web API, verified
frontend uploads, live spool weights in the web UI, external-spool
assignment on H2S, and a redesigned dashboard — with ~220 KB less flash
and a lot more free RAM on both devices.

**Behaviour changes — read before updating**
- **Printer control needs Developer Mode.** Newer Bambu firmware (seen on
  H2S) rejects unsigned LAN control commands ("mqtt message verify
  failed"). Without LAN Only + Developer Mode, SpoolHard still reads
  status and tracks consumption but can't push filament / K-value
  settings to the printer. The console now detects this, shows a notice
  with a Retry button, and shows a reminder banner (web) and warning
  icon (LCD) while a printer *is* in Developer Mode.
- **Frontend uploads are verified:** `POST /api/upload/spiffs` now
  answers `202 {"status":"verifying"}`; the real result is at
  `GET /api/upload/spiffs/status` and the device reboots only after
  `ok`. A wrong-product image is rejected before anything is erased; a
  failed or corrupted upload leaves an empty frontend to re-upload
  instead of a silently broken one.
- All `/api` routes are exact-match; malformed or over-long ids now get
  404. Backups are `.tar` files (since 0.12.14).

**Fixes**
- External spool: assigning a spool to the external holder from the
  dashboard was saved under the wrong slot and never took effect (no
  weight tracking, generic filament shown). Fixed, existing entries are
  migrated, and there's a new "Assign scanned spool to External" action
  for printers whose external holder can't detect a spool swap (H2S).
- Saving a printer in Config no longer wipes its AMS/external spool
  assignments and flags.
- The web UI now shows the same live remaining weight as the LCD
  (last weighing − filament used since) in the Spools list, spool
  detail, slot picker and tray cards, updating during prints without a
  reload.
- Scale: fixed heap corruption on NFC scans of tags with URLs/NDEF
  payloads, a per-tick tag copy at 100 Hz, torn calibration reads, and
  tag writes that ignored the target tag / capacity.
- Web API: removed a long-URL stack-overflow crash (regex routing),
  per-id routes that returned the whole list, `/api/restart/<anything>`
  rebooting the device, and an over-long id reaching a delete-all
  route; request size is now capped.
- Printer command replies are read and logged (rejections are no
  longer reported as success). Console OTA no longer stalls the main
  loop; SSDP handling no longer risks the UDP task's stack; several
  startup mutex races fixed; deleting a spool now clears its tag index.
- `index.html` is no longer cached for a day after a frontend update.

**Performance / memory** (measured on the devices vs 0.12.14)
- Console: flash 2.45 → 2.26 MB; free internal RAM 119 → ~145 KB,
  minimum 81 → ~112 KB.
- Scale: flash 1.56 → 1.34 MB; free internal RAM ~102 → ~140 KB at
  boot, minimum during the boot update check 11.5 → ~123 KB (WebSocket
  buffers now allocated only while a browser is connected).
- Allocation-free logging and gcode analysis (analysis results
  identical on a real print), spool-store cache, LCD redraws skipped
  when nothing changed, quieter logs (status chatter once a minute),
  far fewer flash writes from crash-log persistence.
- Web: first-load JavaScript 127 → 83 KB gzipped; fonts are bundled
  (no Google Fonts requests, works on an offline LAN).

**UI**
- Phone bottom tab bar; printer-first dashboard with device stats
  collapsed; clearer tray cards (real black swatches, no bogus 0%,
  obvious active slot, full-width external card); Spools page search,
  filters, remaining-weight bars and delete with Undo; settings grouped
  consistently on console and scale; readable contrast, focus outlines
  and screen-reader labels; type-to-confirm factory reset.

## [0.12.15] - 2026-10-24

Spool database compaction and two small build fixes.

- fix(store): the spool and user-filament databases are now compacted
  at boot. Every spool edit or consumption update rewrites the record
  by appending a new line, and nothing ever cleaned up the old ones —
  on a real console the spool DB had reached 501 KB for 11 spools
  (899 superseded lines) and took ~6 s to load at boot. Compaction
  runs once superseded lines outnumber live records; it writes a
  complete temp copy before replacing the original, and a power cut
  mid-way is recovered on the next boot. First boot after updating
  takes a few seconds longer while it compacts.
- fix(scale): the scale firmware image now carries its version
  marker (it was dropped at link time), and firmware uploads log the
  detected version.
- build: the ESPAsyncWebServer security patch now reports on stderr,
  so CI release logs show that it was applied.

## [0.12.14] - 2026-10-24

H2-series external spool support, a working backup/restore, and the
move to arduino-esp32 3.x. (Includes 0.12.13, whose release build never
completed.)

**Upgrade note:** backups are now `.tar` files. Backups taken with
0.12.12 or earlier on a console whose SD spool database had grown large
are incomplete (large files were silently emptied) — take a fresh backup
after updating. Old small `.json` backups can still be restored.

- feat(bambu): detect and show the external spool on H2S/H2D. These
  printers report it in `print.vir_slot[]` instead of `print.vt_tray`,
  so the external holder never appeared. The active slot now comes from
  `device.extruder.info[].snow` (`ams.tray_now` stays "0" with no AMS
  attached, which billed print consumption to a nonexistent AMS slot).
  Loading a freshly scanned spool on the external holder now
  auto-assigns it like an AMS slot, and spool settings are pushed to
  the external tray with Bambu Studio's addressing.
- fix(backup): backup and restore now stream a tar archive instead of
  building one JSON document in RAM. The old format ran PSRAM dry on a
  console with a ~500 KB spool database and silently wrote large files
  as empty — restoring such a backup would have truncated the spool DB
  (legacy restore now refuses content/size mismatches). Restore only
  commits once the whole archive has arrived; a truncated, foreign or
  wrong-product upload changes nothing. Logs, crash dumps, caches and
  temp files are no longer included.
- fix(http): a single large form-encoded POST to any route (no auth
  needed) could hang the web server task until the watchdog rebooted
  the device. ESPAsyncWebServer is now patched at build time so large
  form bodies bypass its byte-by-byte parameter parser.
- build: move to espressif32 8.0.0 (arduino-esp32 3.3.12 / ESP-IDF 5.x),
  with the platform and every library pinned exactly so CI releases what
  was tested. The new platform drops the `-Os` flag (the console image
  ballooned to 4 MB); it is now set explicitly.
- perf: the new framework costs ~23 KB of internal RAM; trimmed the web
  server and LVGL draw-task stacks to recover ~11 KB on the console and
  ~9 KB on the scale. `/api/heap` now reports each task's stack size.

## [0.12.7] - 2026-05-30

Console: stop mid-print OOM rollbacks; instrument the heap.

Internal DRAM (not PSRAM) is the device's scarce heap — it idles ~51 KB
and was observed dropping to ~5 KB during gcode analysis on a running
print, OOM-panicking and triggering a boot rollback (which is why
several OTAs earlier "didn't take"). PSRAM sits ~98% free.

The fix is the analysis gate. The instrumentation added here disproved
the original hypothesis that the WS broadcast pool (8×8 KB) and MQTT
buffer (32 KB) were eating internal DRAM: `ws_pool_psram` reports 8/8
slots already in PSRAM, and shrinking the MQTT buffer left idle
internal free_heap unchanged — both are >4 KB so CONFIG_SPIRAM_USE_MALLOC
already places them in PSRAM. The real pressure is the flood of sub-4 KB
internal allocations during analysis (lwIP pbufs, mbedtls records, FTPS
working set), which the gate sidesteps.

- fix(bambu): pre-flight internal-DRAM gate on gcode analysis. If free
  internal DRAM is below 38 KB when a print starts, defer the analysis
  and let the existing 30 s retry pick it up once memory recovers,
  instead of launching the FTPS+MQTT+WS working set into an OOM-panic.
  Converts the crash into a graceful retry. (This is the load-bearing
  change.)
- feat(ws-pool): high-water + placement instrumentation in
  /api/firmware-info (`ws_pool_max_cap`, `ws_pool_grown`,
  `ws_pool_psram`). `max_cap` 8192 / `grown` 0 confirms broadcast
  frames never exceed the 8 KB reserve, and `ws_pool_psram` 8/8
  confirms the pool already lives in PSRAM.

## [0.12.6] - 2026-05-29

Console: on-device config screen on the LCD.

- feat(lcd): new Device screen reached by tapping the home
  footer strip (gear glyph hints tappability). Two tabs
  toggled by a header segment control:
  - **Settings**: display sleep-timeout presets (Never / 30s /
    1m / 2m / 5m / 15m, with a "Current: N s" readout for a
    web-set custom value); "Check for updates" (kicks both the
    console and the paired scale); a push-driven status line
    (Checking… / Update available / Up to date / Check
    failed); conditional "Apply update" (console) and "Apply
    scale update" buttons that appear only when that device
    has a pending update; and "Restart". Apply + Restart go
    through a confirm dialog.
  - **Info**: read-only host / IP / firmware / frontend / free
    heap / scale link + version.
- feat(lcd): reusable `ui_show_confirm()` full-screen confirm
  (captures + restores the prior screen on cancel).
- feat(lcd): applying a scale update from the console mirrors
  the scale's self-flash progress onto the shared OTA screen
  and routes back to the Info tab once the scale reconnects on
  the new version.
- refactor(display): `setAndPersistSleepTimeout()` shared by
  the web `/api/display-config` handler and the LCD so the
  clamp + NVS keys can't drift; a new `state.display_config`
  WS broadcast keeps an open web client in sync when the value
  is changed on the device (and vice versa).
- fix(dashboard): suppress the "Link to filament" affordance
  while the user-filaments + stock-filaments queries are still
  in flight. On dashboard reload the printer state is push-
  cached and renders immediately, but the library queries fire
  a tick later — populated slots briefly read as "unmatched"
  before the libraries arrive, causing the link prompt to
  flash. Now gated on a `librariesReady` flag.

## [0.12.3] - 2026-05-26

Console: link spools and AMS slots to Bambu's slicer presets
end-to-end, plus push user filaments back to Bambu Cloud.

- fix(bambu): normalize Bambu's MQTT tag_uid suffix. Bambu
  publishes 4-byte tag UIDs as 16 hex chars padded with the
  constant tail `00000100`; the console's PN532 stores the
  raw 4-byte UID (8 hex chars), so `SpoolStore::findByTagId`
  never matched and AMS slot weights silently rendered as
  "—". The MQTT ingest paths in `bambu_printer.cpp` now strip
  the documented suffix on the way in. 7-byte (NTAG2xx) UIDs
  are unchanged.
- feat(dashboard): "Link to filament" affordance on AMS slot
  cards that report a `tray_info_idx` no filament-DB row
  claims yet — the most common case for custom Studio presets
  that came in from Bambu Cloud sync without a `filament_id`.
  Click → modal lists user-filament rows filtered by material;
  pick one and the chosen row's `filament_id` is set to the
  slot's preset code. Stock Bambu codes (`GF…`) are
  recognised against the bundled filament library and
  suppress the affordance. Future spools linked to that
  filament then ship the right `tray_info_idx` on their
  first AMS load.
- feat(bambu): `_publishAmsFilamentSetting` falls back to the
  linked filament's `filament_id` when the spool's own
  `slicer_filament` is empty. Closes the "wrong-settings
  window" on a freshly-paired spool that's never been in an
  AMS slot before — the moment the user picks the filament
  preset in the wizard, the very first MQTT push ships the
  right `tray_info_idx` without waiting for an auto-import
  round-trip.
- fix(bambu-cloud): rewrite the user-filament cloud-push
  payload to match Bambu's actual stored format. Per-
  extruder numeric fields (`nozzle_temperature`,
  `nozzle_temperature_initial_layer`,
  `nozzle_temperature_range_low/high`,
  `filament_max_volumetric_speed`, `pressure_advance`) ship
  as N-element comma-joined strings; `filament_extruder_variant`
  ships as semicolon-joined with each segment escape-quoted;
  identity strings (`filament_vendor`, `filament_type`,
  `filament_settings_id`, `compatible_printers`) ship as
  single escape-quoted strings. Also adds `inherits`,
  `from:"User"`, in-setting `version:"2.6.0.2"`, and
  `compatible_printers` (parsed from `cloud_inherits` when
  the variant didn't capture printer_model + nozzle_diameter
  during sync). Skips `enable_pressure_advance:"1"` when all
  stored PA values are zero. Previously the cloud rejected
  every push with HTTP 422 "Invalid input parameters"; now
  multi-extruder presets like "Tinmorry PETG-CF" push
  cleanly.

## [0.12.0] - 2026-05-23

Scale: surface "uncalibrated" as its own LED state and expose
the full LED palette to the operator.

- feat(led): new `showUncalibrated()` state — magenta 1 Hz
  flash, held continuously while the load cell has no
  calibration points stored. Takes priority over the network
  ladder so a paired-but-uncalibrated scale reads as "needs
  config" rather than "looks fine". Sits below NFC and weight
  overlays so live calibration captures still flash their
  burst through.
- feat(api): `GET /api/led-legend` returns a JSON catalog of
  every LED state (id, label, kind, color, period, description).
  `POST /api/led-test?state=<id>&ms=<duration>` pins the
  requested pattern over normal arbitration for up to 30 s
  via a single-writer atomic-flag handoff to `loopTask`.
- feat(config UI): new LED Legend section under Setup. Renders
  the catalog with CSS animations that match the firmware
  patterns (flash/pulse/burst) and a per-row "Test" button
  that fires the pattern on the physical LED for 5 s.

## [0.11.7] - 2026-05-23

Console: Bambu printer SSDP discovery — listen on the channel
printers actually use, surface discovered ones in the UI.

- fix(discovery): add a UDP/2021 broadcast listener. Earlier
  code only listened on multicast 239.255.255.250:1990/1900;
  observed traffic and `inindev/bambu-bridge` both show
  X1/P1/H2D/O1S broadcasting their NOTIFY frame to
  255.255.255.255:2021 instead, so configured printers reached
  on a fresh DHCP lease couldn't be re-discovered. The existing
  on-announce → BambuManager wiring now picks up IP changes
  via this new channel.
- fix(ssdp): `SsdpListener::begin` gained a `joinMulticast`
  flag so the broadcast path uses `AsyncUDP::listen()` instead
  of `listenMulticast()` and `sendMSearch` targets
  255.255.255.255 in that mode.
- feat(discovery): parse `DevName.bambu.com` and
  `DevModel.bambu.com` from the NOTIFY frame. The user-set
  printer name (e.g. "Bambozzo") and model code (e.g. "O1S",
  "X1C") are now exposed on `/api/discovery/printers`.
- feat(config UI): the Printers tab now shows a dedicated
  "Discovered on network" list of unconfigured printers above
  the Add-Printer button. Each row has its own Add button that
  pre-fills the form with the printer's name, serial, and IP,
  leaving only the access code to enter. Replaces the older
  flow that hid the discovered list inside the Add panel.

## [0.11.0] - 2026-05-09

Catch-up release rolling up everything since v0.7.0. Headline fix:
the scale↔console WebSocket link no longer cycles every 17–19 s.

- fix(ws): upgrade both products from `mathieucarbou/ESPAsyncWebServer`
  3.0.6 + `AsyncTCP-esphome` 2.1.4 to `esp32async/ESPAsyncWebServer`
  3.11.0 + `esp32async/AsyncTCP` 3.4.10. The old pairing had a
  send-queue drain stall (lib's `_messageQueue` accumulated frames
  that never reached TCP — `tcp_sndbuf` stayed at full-of-free-space
  the whole cycle); once the queue hit `WS_MAX_QUEUED_MESSAGES=32`,
  `closeWhenFull=true` slammed the connection and the console
  reconnected. ESP32Async v3.10.0 refactored the WS send/queue path
  (PR #383/#387/#388) and v3.11.0 flipped `closeWhenFull` default to
  `false` (PR #434), eliminating both halves of the failure mode.
  Validated on hardware: 7+ minutes of continuous link, qlen never
  above 1, `sndbuf` actively cycles.
- feat(scale): WebSocket queue/state diagnostics surface at
  `/api/logs` — `ws-stats` per-second tick (qlen / peak / cansend /
  sndbuf / status / txA / txF / rxF / age), `ws-tx` snapshot when
  outbound queue gets unhealthy, `DISCONN` summary on every
  WS_EVT_DISCONNECT.
- chore(scale): add `-DASYNCWEBSERVER_REGEX=1` to scale's build_flags
  (console always had it). The new lib hard-errors at compile time
  when `pathArg()` is used without it; the old lib silently treated
  the regex as a literal string, which is why the
  `/api/crashes/<seq>` route fell through to the listing endpoint.
- feat(scale): 0.8.0+ task-model split — sensor_task (HX711, 100 Hz),
  nfc_task (PN532 SPI, 50 Hz), console_tx_task (single writer to
  `/ws/console`), AsyncTCP_task (mathieucarbou's lib + lwIP + WiFi);
  the coordinator `loopTask` no longer blocks on hardware I/O.
  Single-port web server (port 80) with `/ws` (browser dashboard)
  and `/ws/console` (paired console).
- feat(infra): new shared firmware library `spoolhard_core` carrying
  OTA, product-signature + version markers, NVS-namespace backup /
  restore, ring log + `dlog`, panic-persist, PSRAM JSON allocator,
  WS buffer pool, auth, and common routes. Both products consume
  it as a PlatformIO local library; identity comes in via build_flags
  (`-DPRODUCT_ID`, `-DPRODUCT_NAME`, `-DOTA_DEFAULT_URL`).
- feat(console+scale): panic-persist crash logger — boot-time
  promotion of pending ring-log tail to `/crash_<seq>.txt` when the
  previous reset reason was crashy; surfaced via `/api/crashes` +
  `/api/crashes/<seq>` for retrieval over HTTP.
- feat(console): H2S (Bambu model O1S) printer support — bigger
  MQTT packet buffer (32 KB; H2S pushall is ~17 KB), no SSDP fallback,
  FTPS data-port LIST-then-handshake ordering quirk, self-healing
  per-printer NVS cache + manual reset endpoint.
- fix(console): Bambu AMS sync — uppercase RGBA before publishing
  `ams_filament_setting`. Bambu's printer silently drops mixed/lower-
  case `tray_color` and reverts to black.
- fix(console): Bambu FTPS — raw-mbedtls FTPS with TLS session reuse,
  PSRAM allocator override, analyzer reset() restoration.
- feat(console): print-analysis improvements — G2/G3 arc parsing,
  `; filament_ids/colour/density` slicer-header parsing, `.bbl`
  companion JSON for AMS mapping, 4-tier slicer-tool → physical-AMS-
  slot resolver, streaming inflate for ZIP method=8.
- feat(infra): release artifacts now include bootloader / partition
  table / boot_app0 alongside firmware / frontend, plus an
  `flasher-manifest.json` for esp-web-tools browser flashing.

## [0.5.9] - 2026-04-27

Print-analysis accuracy + AMS-slot resolution overhaul, plus
heap-pressure resilience for the FTPS analyser.

- feat(analyzer): parse G2/G3 arc moves. Bambu's slicer rewrites runs
  of short G1 segments as arcs by default, so the old "G1 only" path
  was silently under-counting extruded length by ~30 % on any print
  with curved walls (1.72 m → 1.2 m kind of miss).
- feat(analyzer): parse `; filament_ids`, `; filament_colour`, and
  `; filament_density` slicer-header comments into a per-slot table.
  Densities also override the family-default so gram totals stay
  accurate on mixed-material prints.
- feat(analyzer): fetch the `.bbl` companion JSON
  (`/cache/<N>_<name>.gcode.bbl`) right after the gcode and parse its
  `ams mapping` array.
- feat(analyzer): 4-tier slicer-tool → physical-AMS-slot resolver —
  `.bbl ams_mapping[i]` first, then `filament_ids[i]` matched against
  each tray's `tray_info_idx` (incl. `vt_tray`), then `filament_colour`
  RGB-prefix matched against `tray_color`, then the live
  `active_tray` for single-tool prints. Fixes the case where a
  single-tool slicer T4 was reporting `tool_idx=4 / ams_unit=-1 /
  spool_id=""` instead of the loaded AMS slot.
- feat(analyzer): streaming inflate for ZIP method=8 entries via the
  ROM-bundled miniz `tinfl_decompress`, with a 32 KiB PSRAM sliding
  dictionary. Pipes FTP retrieve-range chunks through the inflater so
  the analyser can read deflated 3MFs without buffering the whole
  archive in RAM.
- feat(infra): `BambuPrinter::startAnalyseTask` (and equivalents for
  the FTP-debug and MQTT-connect tasks) now allocates the FreeRTOS
  stack in internal DRAM first, falling back to a static PSRAM-backed
  stack when contiguous internal heap is fragmented (typical mid-print
  with MQTT pushall + mbedtls + LVGL all live).
- fix(ui): LCD "Reconnect" button was silently failing under heap
  pressure because the MQTT-connect task spawn returned `pdFAIL`. The
  PSRAM fallback above plus a `dlog("ui", "reconnect tapped …")` in
  the handler make the button work and the failure visible in
  `/api/logs?tag=ui`.
- fix(web): `POST /api/printers/<serial>/analyze` now rejects with
  409 when the printer isn't `RUNNING` or `PAUSE`. Bambu tears the
  FTPS cache down within seconds of `FINISH` and the task would
  otherwise race the teardown for an opaque mbedtls error.

## [0.5.4] - 2026-04-26

Tare + multi-point calibrate directly from the console LCD, plus a
batch of UX polish on top of v0.5.0.

- feat(scale): tap the home-screen Scale card to open a Scale settings
  view with live weight, calibration status, and Tare / Add point /
  Clear / Close actions.
- feat(scale): 3-step calibration wizard — pick known weights from a
  configurable preset list, place + capture (button gates on the
  scale's stable / new state, and on uncalibrated for the first
  bootstrap point after a Clear), confirm and add another or finish.
- feat(scale): chip taps in the wizard ADD into a running sum so the
  user can compose any reference weight from what they own
  (e.g. 100 g + 200 g = 300 g).
- feat(scale): prominent "Target: N g" label on the capture screen
  plus a signed delta-vs-target line that turns teal within ±1 % (or
  ±1 g) of the target, so the user can see at a glance when the load
  is close.
- feat(scale): web Config → Scale gains a "Calibration Weights"
  section to manage the LCD wizard's preset chips (sorted, deduped,
  capped at 12). Defaults to 100 / 250 / 500 g + 1 / 2 / 5 kg.
- feat(protocol): three new console↔scale messages —
  ConsoleToScale::AddCalPoint(weight), ConsoleToScale::ClearCalPoints,
  and ScaleToConsole::CalibrationStatus(num_points, tare_raw). Pushed
  on every tare / add / clear and once on console-connect so the LCD
  status line never has to poll. Console-side ScaleLink exposes the
  matching addCalPoint / clearCalPoints / onCalibrationStatus +
  cached calNumPoints / calTareRaw snapshot.
- fix(ui): AMS tile weight on both LCD and the web Printers panel now
  shows max(0, weight_current - consumed_since_weight) so the
  displayed remaining ticks down through a print as the gcode
  analyzer forecasts consumption — the breakdown is still on the
  detail screens for transparency.
- fix(scale fw): added `#include <HTTPClient.h>` to scale main.cpp so
  PlatformIO's LDF pulls in the bundled lib for spoolhard_core's
  ota.cpp. The console resolved it transitively via bambu_cloud.cpp;
  the scale had no equivalent caller and was failing to build locally.

## [0.3.1] - 2026-04-23

- fix(filaments): expanded row + edit form fall back to base_id when no inherits
- feat(filaments): edit form auto-fills from the cloud parent's settings
- feat(filaments): SD-cached public-catalog index + Config UI to manage it
- feat(filaments): "Try fetching parent from cloud" — public-catalog walker
- feat(filaments): per-preset cloud-detail viewer for cloud-synced customs
- feat(filaments): custom filaments inherit unset fields from a stock parent
- feat(backup): download/upload full-device backup for console + scale
- fix: OTA page no longer flashes "scale waiting / unavailable" on every WS reconnect

## [0.3.0] - 2026-04-22

- feat: bambu-filaments build pipeline emits filaments.jsonl (replaces SQLite); cloud-helper tools
- feat: Filaments tab + AMS tray_info_idx sync + per-spool empty marker + per-(filament, nozzle) PA + remote /api/logs

## [0.2.7] - 2026-04-22

Bambu Cloud login: paste-blob workflow + soft-verify.

- New helper script `tools/bambu_login.py` runs the Bambu Lab cloud
  login on a desktop (where Cloudflare lets the request through, since
  the WAF that blocks the ESP32 is keying off the device's TLS
  fingerprint). On success it prints a `SPOOLHARD-TOKEN:<base64>` blob
  carrying token + region + account label on a single line.
- The console firmware detects the prefix in the manual-paste field
  and unpacks the blob automatically; raw JWTs from other tools still
  work (no prefix, no behaviour change).
- `BambuCloudAuth::verifyToken` now returns a tri-state
  (`Verified` / `Rejected` / `Unreachable`). When the verify endpoint
  is itself blocked by Cloudflare, the token is saved anyway with an
  amber "couldn't verify" warning in the UI — a perfectly valid token
  no longer gets rejected just because the verify call hits the same
  WAF as the login.
- `looksLikeCloudflareBlock()` parses the static "Sorry, you have been
  blocked" template and extracts the Ray ID for diagnostics.
- TLS-fingerprint changes + framework upgrade (pioarduino /
  arduino-esp32 v3 / mbedtls 3.x for TLS 1.3) were investigated and
  deferred — even if it bypassed Cloudflare today it'd be a treadmill
  against bot-management updates, and the paste-blob flow handles the
  WAF case cleanly.

## [0.2.6] - 2026-04-22

OTA UX polish + Bambu Cloud login fix.

- Console LCD home screen now carries a non-modal "update available"
  banner across the bottom (Phase 3). The text reflects whichever
  products have updates pending — console, scale, or both — and a tap
  triggers the matching OTA(s) without leaving the home screen.
- "Update Now" buttons in the web UI now show progress feedback the
  whole way through: "Starting…" → "Updating firmware/frontend: X%" →
  "Rebooting…" → "✓ Updated to vX.Y.Z". Buttons are disabled while an
  update is in flight, status polling speeds up to 2 s for the
  duration, and React Query's auto-retry is off so connection failures
  during the reboot surface immediately as the rebooting cue.
- Server-side `OtaInFlight` tracker + extended `OtaProgressUpdate`
  wire frame (now carries `kind` + `percent`) so the console can
  surface the scale's flashing progress in the same banner.
- Bambu Cloud login redesigned to match the working
  `temp/bambu_login.py` reference — browser-shaped User-Agent +
  Origin/Referer headers, dropped the "agent" fingerprint headers
  that were tripping Cloudflare's WAF, and routed TFA to the website
  host (`bambulab.com/api/sign-in/tfa`) rather than the user-service
  host. Direct password login should work again.

## [0.2.5] - 2026-04-22

OTA overhaul + shared firmware library.

- New `shared/firmware/spoolhard_core/` PlatformIO library carries the
  manifest-driven OTA module (scheduled checker, sha256-verified
  firmware+frontend update, semver compare), the product-signature
  matcher, and the firmware-version marker parser. Both products link
  it via `lib_extra_dirs`; per-product identity (PRODUCT_ID, PRODUCT_NAME,
  OTA_DEFAULT_URL) now travels in `platformio.ini` build_flags so the
  library has no dependency on a per-product `config.h`.
- Scale gets full OTA parity with the console: scheduled manifest
  checker, NVS-backed `check_enabled` / `check_interval_h`, last-check
  telemetry, "Check now" + "Update now" buttons, single-product status
  panel.
- Scale ↔ console wire protocol gains three messages: `OtaPending`
  (scale pushes its pending state on connect / on change),
  `RunOtaUpdate` and `CheckOtaUpdates` (console-driven triggers). The
  console caches the scale's state and folds it into `/api/ota-status`
  so the React UI shows console + scale in one combined banner with
  per-product "Update now" buttons.
- OTA settings UI: toggles + interval picker collapsed onto a single
  row to save vertical space; auto-saves on every change (no Save
  button) — same behaviour on console and scale.
- New Bambu Cloud authentication section on the console (in progress —
  Cloudflare WAF blocks the ESP32's mbedTLS fingerprint on direct
  login, so the shipped path is manual token paste; full step-by-step
  diagnostics surface the raw response when a step fails).

## [0.2.3] - 2026-04-22

CI build fix. v0.2.2's release workflow failed at the console build step
because a fresh `^1.2.0` resolve picked LovyanGFX 1.3.x, whose vendored
LVGL adapter (`lgfx/v1/lv_font/font_fmt_txt.h`) collides with the real
lvgl package (duplicate enums / typedefs). Pinned LovyanGFX to 1.2.19
exactly, and extended `console/scripts/patch_lvgl.py` to also stub the
vendored lv_font headers if a future bump re-introduces them.

## [0.2.2] - 2026-04-22

Release pipeline only — no firmware-side changes from v0.2.1. Tag-triggered
GitHub Actions workflow now builds both products + the filaments DB and
publishes a Release with all assets renamed to the
`spoolhard-<product>-<file>` convention the browser flasher expects. The
v0.2.1 manifests referenced unprefixed names so the flasher couldn't find
them on the Release; v0.2.2 fixes that.

## [0.2.1] - 2026-04-21

First public release.
