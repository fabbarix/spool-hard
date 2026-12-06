import type { JobStatus } from '../../hooks/useHistory';

export const STATUS_LABEL: Record<JobStatus, string> = {
  running: 'Printing',
  finished: 'Finished',
  failed: 'Failed',
  cancelled: 'Cancelled',
  interrupted: 'Interrupted',
};

export function swatch(color: string): string {
  const c = (color || '').replace(/^#/, '').slice(0, 6);
  return /^[0-9a-fA-F]{6}$/.test(c) ? `#${c}` : '#64748b';
}

const dateFmt = new Intl.DateTimeFormat(undefined, { day: 'numeric', month: 'short', hour: '2-digit', minute: '2-digit' });
const fullFmt = new Intl.DateTimeFormat(undefined, { dateStyle: 'medium', timeStyle: 'short' });

export function formatWhen(epoch: number, full = false): string {
  if (!epoch) return 'time unknown';
  return (full ? fullFmt : dateFmt).format(new Date(epoch * 1000));
}

export function formatGrams(g: number): string {
  if (!(g >= 0)) return '—';
  return g >= 1000 ? `${(g / 1000).toFixed(2)} kg` : `${g.toFixed(1)} g`;
}
