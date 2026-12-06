import { useEffect, useMemo, useRef, useState } from 'react';
import { X, Trash2, Undo2, Save } from 'lucide-react';
import { Button } from '@spoolhard/ui/components/Button';
import { ConfirmDialog } from '@spoolhard/ui/components/ConfirmDialog';
import {
  useEditJob, useDeleteJob, jobSeconds, formatDuration,
  type JobRecord, type JobEdit, type JobStatus,
} from '../../hooks/useHistory';
import { useSpools, type SpoolRecord } from '../../hooks/useSpools';
import { formatMoney } from '../../hooks/useLocale';
import { JobPreview, StatusPill } from './printUi';
import { STATUS_LABEL, swatch, formatWhen, formatGrams } from './printFormat';

interface ToolDraft { t: number; spool: string; g: string; cost: string }

const EDITABLE_STATUS: Exclude<JobStatus, 'running'>[] = ['finished', 'failed', 'cancelled', 'interrupted'];

function spoolLabel(s: SpoolRecord): string {
  return [s.brand || 'Unknown', s.material_type, s.color_name].filter(Boolean).join(' · ');
}

function initialTools(job: JobRecord): ToolDraft[] {
  return job.tools.map((t) => ({
    t: t.t,
    spool: t.spool,
    g: t.g.toFixed(2),
    cost: t.cost >= 0 ? t.cost.toFixed(2) : '',
  }));
}

const inputCls = 'w-full min-h-11 rounded-button border border-surface-border bg-surface-input px-3 text-sm text-text-primary';

// The parent keys this component on the record's content, so a save (or the
// running-job poll) remounts it with a fresh draft.
export function PrintDetail({ job, onClose }: { job: JobRecord; onClose: () => void }) {
  const edit = useEditJob();
  const del = useDeleteJob();
  const { data: spoolPage } = useSpools(0, 200);
  const spools = useMemo(() => spoolPage?.rows ?? [], [spoolPage]);
  const spoolById = useMemo(() => new Map(spools.map((s) => [s.id, s])), [spools]);

  const [name, setName] = useState(job.name);
  const [status, setStatus] = useState<JobStatus>(job.status);
  const [note, setNote] = useState(job.note);
  const [tools, setTools] = useState<ToolDraft[]>(() => initialTools(job));
  const [adjust, setAdjust] = useState(true);
  const [confirmDelete, setConfirmDelete] = useState(false);
  const [deleteAdjust, setDeleteAdjust] = useState(job.status !== 'finished');
  const panel = useRef<HTMLDivElement>(null);

  useEffect(() => {
    panel.current?.focus();
    const onKey = (e: KeyboardEvent) => { if (e.key === 'Escape' && !confirmDelete) onClose(); };
    document.addEventListener('keydown', onKey);
    return () => document.removeEventListener('keydown', onKey);
  }, [onClose, confirmDelete]);

  const running = job.status === 'running';
  const init = useMemo(() => initialTools(job), [job]);
  const toolChanges = tools.filter((d, i) => d.spool !== init[i].spool || d.g !== init[i].g || d.cost !== init[i].cost);
  const gramsMoved = tools.some((d, i) => d.spool !== init[i].spool || d.g !== init[i].g);
  const badGrams = tools.some((d) => d.g === '' || !(Number(d.g) >= 0));
  const dirty = name !== job.name || status !== job.status || note !== job.note || toolChanges.length > 0;

  const save = () => {
    const body: JobEdit = {};
    if (name !== job.name) body.name = name;
    if (note !== job.note) body.note = note;
    if (status !== job.status && status !== 'running') body.status = status;
    if (toolChanges.length) {
      body.tools = toolChanges.map((d) => {
        const i = init.find((x) => x.t === d.t)!;
        const out: NonNullable<JobEdit['tools']>[number] = { t: d.t };
        if (d.spool !== i.spool) out.spool = d.spool;
        out.g = Number(d.g);
        // Untouched cost -> null so the console recomputes it from the
        // price snapshot (a new spool takes a new snapshot).
        out.cost = d.cost !== i.cost && d.cost !== '' ? Number(d.cost) : null;
        return out;
      });
      body.adjust_spools = gramsMoved && adjust;
    }
    edit.mutate({ id: job.id, edit: body });
  };

  const revert = () => {
    if (!job.orig) return;
    edit.mutate({
      id: job.id,
      edit: {
        name: job.orig.name,
        status: job.orig.status === 'running' ? undefined : job.orig.status,
        tools: job.orig.tools.map((t) => ({ t: t.t, spool: t.spool, g: t.g, cost: t.cost >= 0 ? t.cost : null })),
        adjust_spools: adjust,
      },
    });
  };

  const secs = jobSeconds(job);
  const totalG = tools.reduce((a, d) => a + (Number(d.g) || 0), 0);

  return (
    <div className="fixed inset-0 z-40 flex justify-end bg-black/50" onMouseDown={(e) => { if (e.target === e.currentTarget) onClose(); }}>
      <div
        ref={panel}
        tabIndex={-1}
        role="dialog"
        aria-modal="true"
        aria-label={`Print ${job.name}`}
        className="h-full w-full sm:max-w-lg overflow-y-auto bg-surface-card border-l border-surface-border shadow-2xl outline-none"
      >
        <div className="sticky top-0 z-10 flex items-center gap-3 border-b border-surface-border bg-surface-card px-4 py-3">
          <div className="min-w-0 flex-1">
            <div className="truncate text-sm font-semibold text-text-primary">{job.name || 'Untitled'}</div>
            <div className="text-xs text-text-muted">
              {job.printer_name || job.printer}{job.plate > 0 && ` · plate ${job.plate}`}
            </div>
          </div>
          <StatusPill job={job} />
          <button onClick={onClose} aria-label="Close" className="min-h-11 min-w-11 flex items-center justify-center rounded-button text-text-secondary hover:text-text-primary cursor-pointer">
            <X size={18} />
          </button>
        </div>

        <div className="space-y-5 p-4">
          <JobPreview job={job} small={false} className="aspect-square w-full max-w-xs mx-auto rounded-card border border-surface-border" />

          <dl className="grid grid-cols-2 gap-x-4 gap-y-2 text-sm">
            <dt className="text-text-muted">Started</dt>
            <dd className="text-text-primary text-right">{formatWhen(job.started_at, true)}</dd>
            <dt className="text-text-muted">{running ? 'Running for' : 'Took'}</dt>
            <dd className="text-text-primary text-right font-mono tabular-nums">
              {running ? 'in progress' : formatDuration(secs)}
              {job.est_s > 0 && <span className="text-text-muted"> / plan {formatDuration(job.est_s)}</span>}
            </dd>
            <dt className="text-text-muted">Filament</dt>
            <dd className="text-text-primary text-right font-mono tabular-nums">
              {formatGrams(job.g)}
              {job.est_g > 0 && <span className="text-text-muted"> / plan {formatGrams(job.est_g)}</span>}
            </dd>
            <dt className="text-text-muted">Cost</dt>
            <dd className="text-text-primary text-right font-mono tabular-nums">
              {formatMoney(job.cost, job.currency)}
              {job.cost_partial && job.cost >= 0 && <span className="text-text-muted"> (some spools have no price)</span>}
            </dd>
          </dl>

          {running && (
            <div className="rounded-button border border-brand-500/30 bg-brand-500/10 px-3 py-2 text-xs text-text-secondary">
              This print is still running. You can edit it once it ends.
            </div>
          )}

          <fieldset disabled={running || edit.isPending} className="space-y-4">
            <label className="block space-y-1">
              <span className="text-xs text-text-secondary">Name</span>
              <input value={name} onChange={(e) => setName(e.target.value)} className={inputCls} />
            </label>

            {!running && (
              <label className="block space-y-1">
                <span className="text-xs text-text-secondary">Result</span>
                <select value={status} onChange={(e) => setStatus(e.target.value as JobStatus)} className={inputCls}>
                  {EDITABLE_STATUS.map((s) => <option key={s} value={s}>{STATUS_LABEL[s]}</option>)}
                </select>
              </label>
            )}

            <div className="space-y-2">
              <div className="text-xs text-text-secondary">Filament used</div>
              {tools.length === 0 && <div className="text-sm text-text-muted">No filament was recorded for this print.</div>}
              {tools.map((d, i) => {
                const t = job.tools[i];
                const sp = spoolById.get(d.spool);
                const known = !d.spool || sp;
                return (
                  <div key={d.t} className="rounded-button border border-surface-border bg-surface-input/50 p-3 space-y-2">
                    <div className="flex items-center gap-2 text-sm">
                      <span className="h-4 w-4 rounded-full border border-white/20 shrink-0" style={{ background: swatch(sp?.color_code || t.color) }} />
                      <span className="font-medium text-text-primary">T{d.t}</span>
                      <span className="text-text-secondary">{t.material || '—'}</span>
                      {t.unit >= 0 && (
                        <span className="text-text-muted text-xs">{t.unit === 254 ? 'External' : `AMS ${t.unit + 1}.${t.slot + 1}`}</span>
                      )}
                      {t.slicer_g >= 0 && <span className="ml-auto text-xs text-text-muted">plan {formatGrams(t.slicer_g)}</span>}
                    </div>
                    <select
                      aria-label={`Spool for T${d.t}`}
                      value={d.spool}
                      onChange={(e) => setTools(tools.map((x, j) => (j === i ? { ...x, spool: e.target.value } : x)))}
                      className={inputCls}
                    >
                      <option value="">No spool</option>
                      {!known && <option value={d.spool}>{d.spool} (deleted spool)</option>}
                      {spools.map((s) => <option key={s.id} value={s.id}>{spoolLabel(s)}</option>)}
                    </select>
                    <div className="grid grid-cols-2 gap-2">
                      <label className="space-y-1">
                        <span className="text-xs text-text-muted">Grams</span>
                        <input
                          inputMode="decimal"
                          value={d.g}
                          onChange={(e) => setTools(tools.map((x, j) => (j === i ? { ...x, g: e.target.value } : x)))}
                          className={`${inputCls} font-mono`}
                        />
                      </label>
                      <label className="space-y-1">
                        <span className="text-xs text-text-muted">
                          Cost ({job.currency}){t.rate >= 0 && d.spool === t.spool && ` · ${formatMoney(t.rate * 1000, job.currency)}/kg`}
                        </span>
                        <input
                          inputMode="decimal"
                          value={d.cost}
                          placeholder={d.spool !== t.spool ? 'from new spool price' : 'no price'}
                          onChange={(e) => setTools(tools.map((x, j) => (j === i ? { ...x, cost: e.target.value } : x)))}
                          className={`${inputCls} font-mono`}
                        />
                      </label>
                    </div>
                  </div>
                );
              })}
              {tools.length > 1 && (
                <div className="text-right text-xs text-text-muted font-mono tabular-nums">total {formatGrams(totalG)}</div>
              )}
            </div>

            <label className="block space-y-1">
              <span className="text-xs text-text-secondary">Note</span>
              <textarea value={note} onChange={(e) => setNote(e.target.value)} rows={3} className={`${inputCls} py-2`} />
            </label>

            {gramsMoved && (
              <label className="flex items-start gap-2 text-sm text-text-secondary cursor-pointer">
                <input type="checkbox" checked={adjust} onChange={(e) => setAdjust(e.target.checked)} className="mt-1 h-4 w-4 accent-brand-500" />
                <span>Also change the spool weights by the difference (grams taken off a spool are returned to it).</span>
              </label>
            )}
          </fieldset>

          {edit.isError && <div className="text-xs text-status-error">{(edit.error as Error).message}</div>}
          {job.edited && (
            <div className="text-xs text-text-muted">
              Edited.{job.orig && ` Originally ${job.orig.name || 'Untitled'}, ${STATUS_LABEL[job.orig.status] ?? job.orig.status}, ${formatGrams(job.orig.g)}.`}
            </div>
          )}

          {!running && (
            <div className="flex flex-wrap gap-2 border-t border-surface-border pt-4">
              <Button onClick={save} disabled={!dirty || badGrams || edit.isPending} className="inline-flex items-center gap-2">
                <Save size={14} /> {edit.isPending ? 'Saving…' : 'Save'}
              </Button>
              {job.edited && job.orig && (
                <Button variant="secondary" onClick={revert} disabled={edit.isPending} className="inline-flex items-center gap-2">
                  <Undo2 size={14} /> Revert to original
                </Button>
              )}
              <Button variant="danger" onClick={() => setConfirmDelete(true)} className="ml-auto inline-flex items-center gap-2">
                <Trash2 size={14} /> Delete
              </Button>
            </div>
          )}
        </div>
      </div>

      <ConfirmDialog
        open={confirmDelete}
        title="Delete this print?"
        message={
          <div className="space-y-3">
            <div>{job.name || 'Untitled'} ({formatWhen(job.started_at)}) is removed from the history, with its preview.</div>
            {job.g > 0 && job.tools.some((t) => t.spool) && (
              <label className="flex items-start gap-2 cursor-pointer">
                <input type="checkbox" checked={deleteAdjust} onChange={(e) => setDeleteAdjust(e.target.checked)} className="mt-0.5 h-4 w-4 accent-brand-500" />
                <span>
                  Also return the filament to the spools:{' '}
                  {job.tools.filter((t) => t.spool && t.g > 0).map((t) => {
                    const sp = spoolById.get(t.spool);
                    return `${formatGrams(t.g)} to ${sp ? spoolLabel(sp) : t.spool}`;
                  }).join(', ')}
                </span>
              </label>
            )}
          </div>
        }
        confirmLabel={del.isPending ? 'Deleting…' : 'Delete'}
        busy={del.isPending}
        onConfirm={() => del.mutate({ id: job.id, adjust: deleteAdjust }, {
          onSuccess: () => { setConfirmDelete(false); onClose(); },
        })}
        onCancel={() => setConfirmDelete(false)}
      />
    </div>
  );
}
