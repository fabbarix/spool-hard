import { useQuery, useMutation, useQueryClient } from '@tanstack/react-query';

export interface AmsTray {
  id: number;
  material: string;
  color: string;            // "RRGGBBAA"
  tray_info_idx: string;    // Bambu material code
  tag_uid: string;
  spool_id: string;         // resolved against local SpoolStore (empty if unknown)
  spool_override: boolean;  // true when the mapping came from a user override
                            // rather than automatic tag_uid matching
  remain_pct: number;       // -1 if unknown
  nozzle_min_c: number;
  nozzle_max_c: number;
  k: number;                // pressure-advance K (0 if unset)
  cali_idx: number;         // Bambu calibration index; -1 when direct-set
}

export interface AmsDrying {
  duration_h?: number;
  temperature_c?: number;
  filament?: string;
}

export interface AmsUnit {
  id: number;
  humidity: number;          // Bambu's 1..5 scaled humidity (-1 if unknown)
  humidity_raw?: number;     // raw % RH; absent when the printer doesn't report it
  temp_c?: number;           // chamber temp in °C; absent when not reported
  drying?: AmsDrying;        // present only while a dry cycle is active
  trays: AmsTray[];
}

export interface PrinterState {
  link: 'connected' | 'connecting' | 'disconnected' | 'failed';
  gcode_state?: string;
  progress_pct?: number;
  layer_num?: number;
  total_layers?: number;
  bed_temp?: number;
  nozzle_temp?: number;
  active_tray?: number;
  last_report_ms_ago?: number;
  error?: string;
  // True when the printer refused our last control command with its
  // authorization error (needs LAN Only + Developer Mode).
  commands_rejected_auth?: boolean;
  // Developer Mode (LAN control authorised): detected from command acks,
  // persisted by the firmware across reboots. 'unknown' until first evidence.
  developer_mode?: 'on' | 'off' | 'unknown';
  // secured: slicer cert + key installed (commands signed). Otherwise from
  // the unsigned probe: developer (accepted), limited (refused), unknown.
  control_mode?: 'secured' | 'developer' | 'limited' | 'unknown';
  // Command-signing certificate registration on this printer (it forgets
  // it on every power cycle; the console re-registers automatically).
  signing_cert?: 'off' | 'checking' | 'installing' | 'trusted' | 'failed';
  signing_cert_detail?: string;
  // `signed`: the command carried a header signed with the certificate from
  // Config -> Printers -> Command signing.
  last_command?: { command: string; result: string; reason: string; err_code: number; ms_ago: number; signed?: boolean };
  ams?: AmsUnit[];
  // External spool holder (single-extruder printers). Bambu calls this
  // `vt_tray`; id is typically 254. Absent on printers that don't report one.
  vt_tray?: AmsTray;
}

export interface Printer {
  name: string;
  serial: string;
  ip: string;
  access_code_preview?: string;
  auto_restore_k?: boolean;
  track_print_consume?: boolean;
  // Set while a scanned spool is armed on the console and waiting for a
  // destination (see useClaimPendingSpool). Absent otherwise.
  pending_spool_id?: string;
  state: PrinterState;
}

export function usePrinters() {
  return useQuery<Printer[]>({
    queryKey: ['printers'],
    queryFn: () => fetch('/api/printers').then((r) => r.json()),
    // Push-driven via WS `state.printers` — see WebSocketProvider.
    // The HTTP queryFn is only used on initial mount and on WS-reconnect
    // invalidation (so a long disconnect doesn't leave stale data).
  });
}

export function useUpsertPrinter() {
  const qc = useQueryClient();
  return useMutation({
    mutationFn: (body: { name: string; serial: string; ip: string; access_code: string }) =>
      fetch('/api/printers', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(body),
      }).then(async (r) => {
        if (!r.ok) throw new Error((await r.json()).error ?? 'save failed');
        return r.json();
      }),
    onSuccess: () => qc.invalidateQueries({ queryKey: ['printers'] }),
  });
}

export function useDeletePrinter() {
  const qc = useQueryClient();
  return useMutation({
    mutationFn: (serial: string) =>
      fetch(`/api/printers/${encodeURIComponent(serial)}`, { method: 'DELETE' }).then((r) => r.json()),
    onSuccess: () => qc.invalidateQueries({ queryKey: ['printers'] }),
  });
}

// Fires an SSDP M-SEARCH probe + force-reconnect on every configured
// printer. Use after powering on a printer so the console picks up the
// new lease + reattaches without waiting for the next ~30s NOTIFY tick.
export function useRefreshPrinters() {
  const qc = useQueryClient();
  return useMutation({
    mutationFn: () =>
      fetch('/api/printers/refresh', { method: 'POST' }).then(async (r) => {
        if (!r.ok) throw new Error((await r.json().catch(() => ({}))).error ?? 'refresh failed');
        return r.json();
      }),
    onSuccess: () => {
      qc.invalidateQueries({ queryKey: ['printers'] });
      qc.invalidateQueries({ queryKey: ['discovery-printers'] });
    },
  });
}

export interface AnalysisTool {
  tool_idx: number;
  grams: number;           // total predicted for this tool over the whole print
  mm: number;
  ams_unit: number;
  slot_id: number;
  spool_id: string;
  material: string;
  color: string;
  grams_consumed: number;  // live: grams extruded so far (backend uses M73 table)
}

export interface GcodeAnalysis {
  in_progress: boolean;
  valid: boolean;
  path: string;
  error: string;
  started_ms: number;
  finished_ms: number;
  total_grams: number;
  total_mm: number;
  has_pct_table: boolean;  // true when backend has per-% exact consumption data
  progress_pct: number;    // 0..100, last value reported by the printer
  gcode_state: string;     // "IDLE" | "PREPARE" | "RUNNING" | "PAUSE" | "FINISH" | "FAILED"
  tools: AnalysisTool[];
  // Live snapshot updated every ~1 KB of fetched gcode while in_progress
  // is true; meaningful only during analysis. progress_total_bytes is 0
  // when unknown (raw .gcode streams without SIZE).
  progress_bytes: number;
  progress_total_bytes: number;
  running_grams: number;
  running_mm: number;
}

export function usePrinterAnalysis(serial: string | undefined) {
  return useQuery<GcodeAnalysis>({
    queryKey: ['printer-analysis', serial],
    queryFn: () =>
      fetch(`/api/printers/${encodeURIComponent(serial!)}/analysis`).then((r) => r.json()),
    enabled: !!serial,
    // Push-driven via WS `state.printer_analysis` — the firmware fires
    // it at ≤4 Hz during in-progress (rate-gated in broadcastState) and
    // unconditionally at completion. HTTP queryFn covers the initial
    // mount and WS-reconnect invalidation only.
  });
}

export function useSetAmsMapping() {
  const qc = useQueryClient();
  return useMutation({
    mutationFn: ({ serial, ams_unit, slot_id, spool_id }: {
      serial: string; ams_unit: number; slot_id: number; spool_id: string;
    }) =>
      fetch(`/api/printers/${encodeURIComponent(serial)}/ams-mapping`, {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ ams_unit, slot_id, spool_id }),
      }).then(async (r) => {
        if (!r.ok) throw new Error((await r.json().catch(() => ({}))).error ?? 'save failed');
        return r.json();
      }),
    onSuccess: () => qc.invalidateQueries({ queryKey: ['printers'] }),
  });
}

// Forget what was last pushed to the printer so the spool settings are
// re-sent on the next report (after enabling Developer Mode on the printer).
export function useResyncPrinter() {
  const qc = useQueryClient();
  return useMutation<unknown, Error, { serial: string }>({
    mutationFn: ({ serial }) =>
      fetch(`/api/printers/${encodeURIComponent(serial)}/resync`, { method: 'POST' }).then(async (r) => {
        if (!r.ok) throw new Error((await r.json().catch(() => ({}))).error ?? 'resync failed');
        return r.json();
      }),
    onSuccess: () => qc.invalidateQueries({ queryKey: ['printers'] }),
  });
}

// Assign the spool the console just scanned (PendingAms) to a chosen slot.
// For the external holder send ams_unit 254 / slot_id 0. The firmware queues
// the claim (202); the printers query picks the new mapping up on the next push.
export function useClaimPendingSpool() {
  const qc = useQueryClient();
  return useMutation<{ ok: true; spool_id: string }, Error, { serial: string; ams_unit: number; slot_id: number }>({
    mutationFn: ({ serial, ams_unit, slot_id }) =>
      fetch(`/api/printers/${encodeURIComponent(serial)}/claim-pending`, {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ ams_unit, slot_id }),
      }).then(async (r) => {
        if (!r.ok) throw new Error((await r.json().catch(() => ({}))).error ?? 'claim failed');
        return r.json();
      }),
    onSuccess: () => {
      setTimeout(() => qc.invalidateQueries({ queryKey: ['printers'] }), 800);
      qc.invalidateQueries({ queryKey: ['printers'] });
    },
  });
}

// Pull the AMS-reported filament info (material, sub-brand, color,
// slicer_filament, nozzle temps, brand) onto the spool currently mapped
// to a slot. Returns the list of spool fields that actually changed; an
// empty list means the record was already in sync. Invalidates `spools`
// so the dashboard / list / detail panel pick up the new fields, and
// `printers` so any AMS-derived display in the slot card refreshes.
export interface ImportAmsSpoolResult {
  ok: true;
  spool_id: string;
  imported: string[];
  unchanged?: boolean;
}

export function useImportAmsSpool() {
  const qc = useQueryClient();
  return useMutation<ImportAmsSpoolResult, Error, { serial: string; ams_unit: number; slot_id: number }>({
    mutationFn: ({ serial, ams_unit, slot_id }) =>
      fetch(`/api/printers/${encodeURIComponent(serial)}/import-ams-spool`, {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ ams_unit, slot_id }),
      }).then(async (r) => {
        if (!r.ok) throw new Error((await r.json().catch(() => ({}))).error ?? 'import failed');
        return r.json();
      }),
    onSuccess: () => {
      qc.invalidateQueries({ queryKey: ['spools'] });
      qc.invalidateQueries({ queryKey: ['printers'] });
    },
  });
}

export function useStartPrinterAnalysis() {
  const qc = useQueryClient();
  return useMutation({
    mutationFn: ({ serial, path }: { serial: string; path?: string }) =>
      fetch(`/api/printers/${encodeURIComponent(serial)}/analyze`, {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(path ? { path } : {}),
      }).then(async (r) => {
        if (!r.ok && r.status !== 202)
          throw new Error((await r.json().catch(() => ({}))).error ?? 'start failed');
        return r.json();
      }),
    onSuccess: (_data, vars) =>
      qc.invalidateQueries({ queryKey: ['printer-analysis', vars.serial] }),
  });
}
