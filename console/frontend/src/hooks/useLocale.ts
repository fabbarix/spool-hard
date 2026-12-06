import { useQuery, useMutation, useQueryClient } from '@tanstack/react-query';

export interface LocaleConfig {
  tz: string;            // POSIX rule used by the console
  tz_name: string;       // IANA name it came from (display only)
  currency: string;      // ISO 4217 code
  now: number;           // console UTC epoch s (0 = clock not set)
  clock_set: boolean;
  last_sync: number;     // epoch of the last SNTP sync this boot (0 = none yet)
  history_storage: 'sd' | 'internal' | 'none';
}

export function useLocale() {
  return useQuery<LocaleConfig>({
    queryKey: ['locale'],
    queryFn: () => fetch('/api/locale').then((r) => r.json()),
    staleTime: 60_000,
  });
}

export function useSaveLocale() {
  const qc = useQueryClient();
  return useMutation({
    mutationFn: (cfg: { tz?: string; tz_name?: string; currency?: string }) =>
      fetch('/api/locale', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(cfg),
      }).then(async (r) => {
        if (!r.ok) throw new Error((await r.json().catch(() => ({}))).error ?? 'save failed');
        return r.json() as Promise<LocaleConfig>;
      }),
    onSuccess: (data) => qc.setQueryData(['locale'], data),
  });
}

/** Format an amount in the console's currency ("€0.29"); "—" when unknown (< 0). */
export function formatMoney(amount: number | undefined | null, currency: string): string {
  if (amount == null || amount < 0) return '—';
  try {
    return new Intl.NumberFormat(undefined, { style: 'currency', currency }).format(amount);
  } catch {
    return `${amount.toFixed(2)} ${currency}`;
  }
}
