import { useMemo, useState } from 'react';
import { Search, List, LayoutGrid, History, Trash2 } from 'lucide-react';
import { Card } from '@spoolhard/ui/components/Card';
import { Button } from '@spoolhard/ui/components/Button';
import { ConfirmDialog } from '@spoolhard/ui/components/ConfirmDialog';
import { ErrorBanner } from '@spoolhard/ui/components/ErrorBanner';
import { SkeletonRows } from '@spoolhard/ui/components/Skeleton';
import { StatCard } from '@spoolhard/ui/components/StatCard';
import {
  useHistory, usePruneHistory, jobSeconds, formatDuration,
  type JobRecord, type JobStatus,
} from '../hooks/useHistory';
import { useLocale, formatMoney } from '../hooks/useLocale';
import { PrintDetail } from '../components/prints/PrintDetail';
import { JobPreview, StatusPill } from '../components/prints/printUi';
import { formatWhen, formatGrams } from '../components/prints/printFormat';

type Period = 'month' | 'last-month' | 'year' | 'all';
type StatusFilter = 'all' | JobStatus;
type View = 'list' | 'grid';

const PERIODS: { id: Period; label: string }[] = [
  { id: 'month', label: 'This month' },
  { id: 'last-month', label: 'Last month' },
  { id: 'year', label: 'This year' },
  { id: 'all', label: 'All time' },
];

const STATUS_CHIPS: { id: StatusFilter; label: string }[] = [
  { id: 'all', label: 'All' },
  { id: 'finished', label: 'Finished' },
  { id: 'failed', label: 'Failed' },
  { id: 'cancelled', label: 'Cancelled' },
  { id: 'running', label: 'Printing' },
];

function periodRange(p: Period): [number, number] {
  const now = new Date();
  const y = now.getFullYear(), m = now.getMonth();
  const s = (d: Date) => Math.floor(d.getTime() / 1000);
  switch (p) {
    case 'month':      return [s(new Date(y, m, 1)), Infinity];
    case 'last-month': return [s(new Date(y, m - 1, 1)), s(new Date(y, m, 1))];
    case 'year':       return [s(new Date(y, 0, 1)), Infinity];
    default:           return [-Infinity, Infinity];
  }
}

const VIEW_KEY = 'prints.view';
function loadView(): View {
  try { return localStorage.getItem(VIEW_KEY) === 'grid' ? 'grid' : 'list'; } catch { return 'list'; }
}

export function PrintsPage() {
  const { data, isLoading, isError, error, refetch, isFetching } = useHistory();
  const currency = useLocale().data?.currency ?? data?.currency ?? 'EUR';
  const [period, setPeriod] = useState<Period>('month');
  const [status, setStatus] = useState<StatusFilter>('all');
  const [printer, setPrinter] = useState('');
  const [query, setQuery] = useState('');
  const [view, setView] = useState<View>(loadView);
  const [openId, setOpenId] = useState<string | null>(null);
  const [pruneOpen, setPruneOpen] = useState(false);

  const all = useMemo(() => data?.rows ?? [], [data]);
  const printers = useMemo(() => {
    const m = new Map<string, string>();
    for (const r of all) m.set(r.printer, r.printer_name || r.printer);
    return [...m.entries()];
  }, [all]);

  const inPeriod = useMemo(() => {
    const [lo, hi] = periodRange(period);
    // Jobs started before the clock was set (started_at 0) only show under All time.
    return all.filter((r) => (period === 'all' ? true : r.started_at >= lo && r.started_at < hi));
  }, [all, period]);

  const rows = useMemo(() => {
    const q = query.trim().toLowerCase();
    return inPeriod.filter((r) =>
      (status === 'all' || r.status === status) &&
      (!printer || r.printer === printer) &&
      (!q || r.name.toLowerCase().includes(q) || r.note.toLowerCase().includes(q) ||
        r.tools.some((t) => t.material.toLowerCase().includes(q))),
    );
  }, [inPeriod, status, printer, query]);

  const totals = useMemo(() => {
    let secs = 0, g = 0, cost = 0, costed = 0;
    for (const r of rows) {
      secs += jobSeconds(r);
      g += r.g;
      if (r.cost >= 0) { cost += r.cost; costed++; }
    }
    return { n: rows.length, secs, g, cost, costed };
  }, [rows]);

  const open = openId ? all.find((r) => r.id === openId) ?? null : null;
  const truncated = data ? data.total > all.length : false;

  const setViewSaved = (v: View) => {
    setView(v);
    try { localStorage.setItem(VIEW_KEY, v); } catch { /* private mode */ }
  };

  const chip = (active: boolean) =>
    `min-h-11 rounded-full border px-4 text-sm font-medium cursor-pointer transition-colors ${
      active
        ? 'border-brand-500 bg-brand-500 text-surface-body'
        : 'border-surface-border bg-surface-input text-text-secondary hover:text-text-primary'
    }`;

  return (
    <div className="space-y-4">
      <div role="group" aria-label="Period" className="flex flex-wrap gap-2">
        {PERIODS.map((p) => (
          <button key={p.id} type="button" aria-pressed={period === p.id} onClick={() => setPeriod(p.id)} className={chip(period === p.id)}>
            {p.label}
          </button>
        ))}
      </div>

      <div className="grid grid-cols-2 md:grid-cols-4 gap-3">
        <StatCard label="Prints" value={String(totals.n)} />
        <StatCard label="Print time" value={formatDuration(totals.secs)} />
        <StatCard label="Filament" value={formatGrams(totals.g)} />
        <StatCard
          label="Cost"
          value={
            <span>
              {totals.costed ? formatMoney(totals.cost, currency) : '—'}
              {totals.costed > 0 && totals.costed < totals.n && (
                <span className="block text-xs font-normal text-text-muted">of {totals.costed} of {totals.n} prints</span>
              )}
            </span>
          }
        />
      </div>

      <Card
        title={`Prints (${rows.length})`}
        actions={
          <div className="flex items-center gap-1">
            <button
              type="button" aria-label="List view" aria-pressed={view === 'list'} onClick={() => setViewSaved('list')}
              className={`min-h-9 min-w-9 flex items-center justify-center rounded-button cursor-pointer ${view === 'list' ? 'text-brand-400 bg-brand-500/10' : 'text-text-muted hover:text-text-primary'}`}
            >
              <List size={16} />
            </button>
            <button
              type="button" aria-label="Grid view" aria-pressed={view === 'grid'} onClick={() => setViewSaved('grid')}
              className={`min-h-9 min-w-9 flex items-center justify-center rounded-button cursor-pointer ${view === 'grid' ? 'text-brand-400 bg-brand-500/10' : 'text-text-muted hover:text-text-primary'}`}
            >
              <LayoutGrid size={16} />
            </button>
          </div>
        }
      >
        <div className="space-y-3">
          <div className="flex flex-col sm:flex-row gap-2">
            <label className="flex flex-1 items-center gap-2 rounded-button border border-surface-border bg-surface-input px-3 min-h-11 focus-within:border-brand-500/60">
              <Search size={14} className="text-text-muted shrink-0" aria-hidden="true" />
              <input
                type="search" value={query} onChange={(e) => setQuery(e.target.value)}
                placeholder="Search name, note, material" aria-label="Search prints"
                className="min-w-0 flex-1 bg-transparent text-sm text-text-primary placeholder:text-text-muted outline-none"
              />
            </label>
            {printers.length > 1 && (
              <select
                aria-label="Printer" value={printer} onChange={(e) => setPrinter(e.target.value)}
                className="min-h-11 rounded-button border border-surface-border bg-surface-input px-3 text-sm text-text-primary"
              >
                <option value="">All printers</option>
                {printers.map(([id, n]) => <option key={id} value={id}>{n}</option>)}
              </select>
            )}
          </div>

          <div role="group" aria-label="Filter by result" className="flex flex-wrap gap-2">
            {STATUS_CHIPS.map((c) => (
              <button key={c.id} type="button" aria-pressed={status === c.id} onClick={() => setStatus(c.id)} className={chip(status === c.id)}>
                {c.label}
              </button>
            ))}
          </div>

          {isError && (
            <ErrorBanner
              title="Could not load print history"
              detail={error instanceof Error ? error.message : undefined}
              onRetry={() => refetch()}
              retrying={isFetching}
            />
          )}
          {isLoading && <SkeletonRows rows={4} />}

          {!isLoading && !isError && rows.length === 0 && (
            <div className="py-10 text-center space-y-1">
              <History size={28} className="mx-auto text-text-muted" aria-hidden="true" />
              <div className="text-base font-semibold text-text-primary">
                {all.length === 0 ? 'No prints yet' : 'No prints match'}
              </div>
              <div className="text-sm text-text-muted">
                {all.length === 0
                  ? 'Prints are recorded here from the next print the console sees, with a plate preview, the filament used and its cost.'
                  : 'Try another period or filter.'}
              </div>
            </div>
          )}

          {view === 'list' ? (
            <ul className="divide-y divide-surface-border">
              {rows.map((r) => <LedgerRow key={r.id} job={r} onOpen={() => setOpenId(r.id)} />)}
            </ul>
          ) : (
            <ul className="grid grid-cols-2 sm:grid-cols-3 lg:grid-cols-4 gap-3">
              {rows.map((r) => <GridCard key={r.id} job={r} onOpen={() => setOpenId(r.id)} />)}
            </ul>
          )}

          {truncated && (
            <div className="text-xs text-text-muted">
              Showing the latest {all.length} of {data!.total} prints.
            </div>
          )}

          {all.length > 0 && (
            <div className="flex justify-end border-t border-surface-border pt-3">
              <Button variant="secondary" onClick={() => setPruneOpen(true)} className="inline-flex items-center gap-2">
                <Trash2 size={14} /> Delete older prints…
              </Button>
            </div>
          )}
        </div>
      </Card>

      {open && (
        <PrintDetail
          key={`${open.id}:${open.status}:${open.progress}:${open.g}:${open.cost}:${open.name}:${open.note}:${open.edited}`}
          job={open}
          onClose={() => setOpenId(null)}
        />
      )}
      <PruneDialog open={pruneOpen} onClose={() => setPruneOpen(false)} all={all} />
    </div>
  );
}

function LedgerRow({ job, onOpen }: { job: JobRecord; onOpen: () => void }) {
  return (
    <li>
      <button type="button" onClick={onOpen} className="w-full flex items-center gap-3 py-2.5 text-left cursor-pointer hover:bg-surface-card-hover rounded-button px-1">
        <JobPreview job={job} small className="h-12 w-12 shrink-0 rounded-button border border-surface-border" />
        <div className="min-w-0 flex-1">
          <div className="flex items-center gap-2 min-w-0">
            <span className="truncate text-sm font-medium text-text-primary">{job.name || 'Untitled'}</span>
            {job.status !== 'finished' && <StatusPill job={job} />}
            {job.edited && <span className="text-[11px] text-text-muted">edited</span>}
          </div>
          <div className="text-xs text-text-muted truncate">
            {formatWhen(job.started_at)} · {formatDuration(jobSeconds(job))}
            {job.tools.length > 0 && ` · ${[...new Set(job.tools.map((t) => t.material).filter(Boolean))].join(' + ')}`}
          </div>
        </div>
        <div className="shrink-0 text-right">
          <div className="text-sm font-mono tabular-nums text-text-primary">{formatGrams(job.g)}</div>
          <div className="text-xs font-mono tabular-nums text-brand-400">{formatMoney(job.cost, job.currency)}</div>
        </div>
      </button>
    </li>
  );
}

function GridCard({ job, onOpen }: { job: JobRecord; onOpen: () => void }) {
  return (
    <li>
      <button type="button" onClick={onOpen} className="w-full text-left rounded-card border border-surface-border bg-surface-input/40 overflow-hidden cursor-pointer hover:border-brand-500/50">
        <JobPreview job={job} small={false} className="aspect-square w-full" />
        <div className="p-2 space-y-1">
          <div className="truncate text-sm font-medium text-text-primary">{job.name || 'Untitled'}</div>
          <div className="flex items-center justify-between gap-2 text-xs">
            <span className="font-mono tabular-nums text-text-secondary">{formatGrams(job.g)}</span>
            <span className="font-mono tabular-nums text-brand-400">{formatMoney(job.cost, job.currency)}</span>
          </div>
          {job.status !== 'finished' && <StatusPill job={job} />}
        </div>
      </button>
    </li>
  );
}

const PRUNE_OPTIONS = [
  { months: 3, label: '3 months' },
  { months: 6, label: '6 months' },
  { months: 12, label: '1 year' },
  { months: 24, label: '2 years' },
];

function PruneDialog({ open, onClose, all }: { open: boolean; onClose: () => void; all: JobRecord[] }) {
  const prune = usePruneHistory();
  const [months, setMonths] = useState(12);
  const before = useMemo(() => {
    const d = new Date();
    d.setMonth(d.getMonth() - months);
    return Math.floor(d.getTime() / 1000);
  }, [months]);
  const n = all.filter((r) => r.status !== 'running' && r.started_at && r.started_at < before).length;

  return (
    <ConfirmDialog
      open={open}
      title="Delete older prints"
      message={
        <div className="space-y-3">
          <label className="flex items-center gap-2">
            <span>Delete prints older than</span>
            <select
              value={months} onChange={(e) => setMonths(Number(e.target.value))}
              className="min-h-9 rounded-button border border-surface-border bg-surface-input px-2 text-sm text-text-primary"
            >
              {PRUNE_OPTIONS.map((o) => <option key={o.months} value={o.months}>{o.label}</option>)}
            </select>
          </label>
          <div>
            {n === 0 ? 'No prints are that old.' : `${n} print${n === 1 ? '' : 's'} and their previews will be removed. Spool weights are not changed.`}
          </div>
          {prune.isError && <div className="text-status-error">{(prune.error as Error).message}</div>}
        </div>
      }
      confirmLabel={prune.isPending ? 'Deleting…' : 'Delete'}
      busy={prune.isPending}
      onConfirm={() => { if (n > 0) prune.mutate(before, { onSuccess: onClose }); else onClose(); }}
      onCancel={onClose}
    />
  );
}
