import { useQuery, useMutation, useQueryClient } from '@tanstack/react-query';
import { getStoredKey } from '@spoolhard/ui/utils/authStorage';

export type JobStatus = 'running' | 'finished' | 'failed' | 'cancelled' | 'interrupted';

export interface JobTool {
  t: number;              // slicer tool index
  spool: string;          // spool id ("" = unmapped tray)
  material: string;
  color: string;          // RRGGBB[AA]
  unit: number;           // AMS unit, 254 = external
  slot: number;
  g: number;              // billed grams
  slicer_g: number;       // slicer estimate, -1 unknown
  rate: number;           // cost per gram snapshot, -1 unknown
  cost: number;           // -1 unknown
}

export interface JobRecord {
  id: string;
  printer: string;
  printer_name?: string;
  name: string;
  plate: number;
  task_id?: string;
  started_at: number;     // UTC epoch s, 0 = clock not set
  ended_at: number;
  status: JobStatus;
  progress: number;
  est_s: number;
  est_g: number;
  tools: JobTool[];
  g: number;
  cost: number;           // -1 = no tool had a price
  cost_partial: boolean;
  currency: string;
  preview: boolean;
  preview_small: boolean;
  note: string;
  edited: boolean;
  orig?: {
    name: string;
    status: JobStatus;
    g: number;
    cost: number;
    tools: { t: number; spool: string; g: number; cost: number }[];
  };
}

export interface HistoryPage {
  total: number;
  offset: number;
  limit: number;
  currency: string;
  rows: JobRecord[];
}

export interface HistoryMonth {
  month: string;          // "YYYY-MM", console local time
  prints: number;
  seconds: number;
  grams: number;
  cost: number;
  costed: number;
}

export interface HistorySummary {
  currency: string;
  prints: number;
  seconds: number;
  grams: number;
  cost: number;
  costed: number;
  by_status: Partial<Record<JobStatus, number>>;
  months: HistoryMonth[];
  by_material: Record<string, number>;
}

async function json<T>(r: Response): Promise<T> {
  if (!r.ok) {
    const body = await r.json().catch(() => ({}));
    throw new Error(body.error ?? `HTTP ${r.status}`);
  }
  return r.json();
}

// The firmware caps one page at 200 rows; the Prints page loads up to
// `pages` pages so filters and the grid work client-side.
export function useHistory(limit = 200) {
  return useQuery<HistoryPage>({
    queryKey: ['history', limit],
    queryFn: () => fetch(`/api/history?offset=0&limit=${limit}`).then((r) => json<HistoryPage>(r)),
    // No WS push for history: poll while a print is in progress.
    refetchInterval: (q) => (q.state.data?.rows.some((r) => r.status === 'running') ? 15_000 : false),
  });
}

export function useHistorySummary() {
  return useQuery<HistorySummary>({
    queryKey: ['history', 'summary'],
    queryFn: () => fetch('/api/history/summary').then((r) => json<HistorySummary>(r)),
  });
}

export interface JobEdit {
  name?: string;
  note?: string;
  status?: Exclude<JobStatus, 'running'>;
  tools?: { t: number; spool?: string; g?: number; cost?: number | null }[];
  adjust_spools?: boolean;
}

export function useEditJob() {
  const qc = useQueryClient();
  return useMutation({
    mutationFn: ({ id, edit }: { id: string; edit: JobEdit }) =>
      fetch(`/api/history/${encodeURIComponent(id)}`, {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(edit),
      }).then((r) => json<JobRecord>(r)),
    onSuccess: (_d, v) => {
      qc.invalidateQueries({ queryKey: ['history'] });
      if (v.edit.adjust_spools) qc.invalidateQueries({ queryKey: ['spools'] });
    },
  });
}

export function useDeleteJob() {
  const qc = useQueryClient();
  return useMutation({
    mutationFn: ({ id, adjust }: { id: string; adjust: boolean }) =>
      fetch(`/api/history/${encodeURIComponent(id)}${adjust ? '?adjust_spools=1' : ''}`, { method: 'DELETE' })
        .then((r) => json<{ ok: boolean }>(r)),
    onSuccess: (_d, v) => {
      qc.invalidateQueries({ queryKey: ['history'] });
      if (v.adjust) qc.invalidateQueries({ queryKey: ['spools'] });
    },
  });
}

// Deletes ended prints that started before `before` (epoch s). The console
// removes at most 100 per request, so repeat while it reports more.
export function usePruneHistory() {
  const qc = useQueryClient();
  return useMutation({
    mutationFn: async (before: number) => {
      let removed = 0;
      for (let i = 0; i < 200; i++) {
        const r = await fetch('/api/history/prune', {
          method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ before }),
        }).then((x) => json<{ removed: number; more: boolean }>(x));
        removed += r.removed;
        if (!r.more || r.removed === 0) break;
      }
      return removed;
    },
    onSettled: () => qc.invalidateQueries({ queryKey: ['history'] }),
  });
}

// <img> can't send the Authorization header the fetch wrapper adds, so the
// key rides in the query string (same as the WebSocket URL).
export function previewUrl(job: Pick<JobRecord, 'id'>, small: boolean): string {
  const p = new URLSearchParams();
  if (small) p.set('small', '1');
  const key = getStoredKey();
  if (key) p.set('key', key);
  const q = p.toString();
  return `/api/history/${encodeURIComponent(job.id)}/preview${q ? `?${q}` : ''}`;
}

export function jobSeconds(j: Pick<JobRecord, 'started_at' | 'ended_at'>): number {
  return j.started_at && j.ended_at > j.started_at ? j.ended_at - j.started_at : 0;
}

export function formatDuration(s: number): string {
  if (s <= 0) return '—';
  const h = Math.floor(s / 3600);
  const m = Math.round((s % 3600) / 60);
  return h ? `${h} h ${String(m).padStart(2, '0')} m` : `${m} m`;
}
