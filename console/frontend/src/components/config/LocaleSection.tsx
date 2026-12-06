import { useState } from 'react';
import { Clock } from 'lucide-react';
import { SectionCard } from '@spoolhard/ui/components/SectionCard';
import { Button } from '@spoolhard/ui/components/Button';
import { useLocale, useSaveLocale } from '../../hooks/useLocale';
import { browserZone, ianaToPosix } from '../../lib/posixTz';

const CURRENCIES = ['EUR', 'USD', 'GBP', 'CHF', 'CAD', 'AUD', 'JPY', 'SEK', 'NOK', 'DKK', 'PLN', 'CZK'];

function consoleTime(epoch: number, zone: string): string {
  if (!epoch) return 'not set yet (waiting for the time server)';
  try {
    return new Intl.DateTimeFormat(undefined, {
      timeZone: zone, dateStyle: 'medium', timeStyle: 'short',
    }).format(new Date(epoch * 1000));
  } catch {
    return new Date(epoch * 1000).toISOString();
  }
}

// Time zone + currency. The console stores times in UTC and needs the zone
// only for times it shows on its own screen; costs are shown in `currency`.
export function LocaleSection() {
  const { data } = useLocale();
  const save = useSaveLocale();
  const [currency, setCurrency] = useState('');
  const here = browserZone();

  const cur = currency || data?.currency || 'EUR';
  const zoneDiffers = !!data && data.tz_name !== here;

  const useBrowserZone = () => save.mutate({ tz: ianaToPosix(here), tz_name: here });

  return (
    <SectionCard
      title="Time & cost"
      icon={<Clock size={16} />}
      description="The console sets its clock from the internet. The time zone is used for times shown on the console screen; print history is shown in this browser's time zone. Costs use the currency below."
    >
      <div className="grid gap-3 sm:grid-cols-2">
        <div className="space-y-1">
          <div className="text-xs text-text-secondary">Console time zone</div>
          <div className="text-sm text-text-primary">{data?.tz_name ?? '…'}</div>
          <div className="text-xs text-text-muted">
            Now on the console: {data ? consoleTime(data.now, data.tz_name) : '…'}
          </div>
          {zoneDiffers && (
            <Button variant="secondary" onClick={useBrowserZone} disabled={save.isPending} className="!mt-2">
              Use this browser's zone ({here})
            </Button>
          )}
        </div>
        <div className="space-y-1">
          <label htmlFor="locale-currency" className="text-xs text-text-secondary">Currency</label>
          <div className="flex gap-2">
            <select
              id="locale-currency"
              value={cur}
              onChange={(e) => setCurrency(e.target.value)}
              className="min-h-11 rounded-button bg-surface-input border border-surface-border px-3 text-sm text-text-primary"
            >
              {[...new Set([cur, ...CURRENCIES])].map((c) => (
                <option key={c} value={c}>{c}</option>
              ))}
            </select>
            <Button
              onClick={() => save.mutate({ currency: cur })}
              disabled={save.isPending || !data || cur === data.currency}
            >
              Save
            </Button>
          </div>
          <div className="text-xs text-text-muted">
            Spool prices are entered in this currency. Prints already in the history keep the currency they were billed in.
          </div>
        </div>
      </div>
      {save.isError && <div className="text-xs text-status-error">{(save.error as Error).message}</div>}
    </SectionCard>
  );
}
