import { useState } from 'react';
import { previewUrl, type JobRecord, type JobStatus } from '../../hooks/useHistory';
import { STATUS_LABEL, swatch } from './printFormat';

const STATUS_CLASS: Record<JobStatus, string> = {
  running: 'text-brand-400 border-brand-500/40 bg-brand-500/10',
  finished: 'text-status-ok border-status-ok/40 bg-status-ok/10',
  failed: 'text-status-error border-status-error/40 bg-status-error/10',
  cancelled: 'text-text-secondary border-surface-border bg-surface-input',
  interrupted: 'text-brand-600 border-brand-600/40 bg-brand-600/10',
};

export function StatusPill({ job }: { job: Pick<JobRecord, 'status' | 'progress'> }) {
  const partial = job.status !== 'finished' && job.status !== 'running' && job.progress > 0 && job.progress < 100;
  return (
    <span className={`inline-flex items-center rounded-full border px-2 py-0.5 text-xs font-medium whitespace-nowrap ${STATUS_CLASS[job.status] ?? STATUS_CLASS.cancelled}`}>
      {STATUS_LABEL[job.status] ?? job.status}
      {job.status === 'running' && ` ${job.progress}%`}
      {partial && ` at ${job.progress}%`}
    </span>
  );
}

/**
 * Plate preview from the 3MF, or (no preview: bare .gcode jobs, failed
 * capture) vertical stripes in the filament colours.
 */
export function JobPreview({ job, small, className = '' }: { job: JobRecord; small: boolean; className?: string }) {
  const has = small ? job.preview_small || job.preview : job.preview || job.preview_small;
  const [broken, setBroken] = useState(false);
  if (has && !broken) {
    // Small thumbnails fall back to the big image when only that exists.
    const useSmall = small ? job.preview_small : !job.preview;
    return (
      <img
        src={previewUrl(job, useSmall)}
        alt=""
        loading="lazy"
        onError={() => setBroken(true)}
        className={`object-contain bg-surface-input ${className}`}
      />
    );
  }
  const colors = job.tools.length ? job.tools.map((t) => swatch(t.color)) : ['#334155'];
  return (
    <div className={`flex overflow-hidden bg-surface-input ${className}`} aria-hidden="true">
      {colors.map((c, i) => <div key={i} className="flex-1" style={{ background: c, opacity: 0.85 }} />)}
    </div>
  );
}
