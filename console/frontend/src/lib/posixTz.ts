// IANA zone ("Europe/Rome") -> POSIX TZ rule ("CET-1CEST,M3.5.0/2,M10.5.0/3")
// for the console's newlib tzset(). Derived from the browser's own Intl data
// for the current year, so no zone table ships with the app.
//
// Limits: one DST pair per year, DST = the larger offset (true everywhere
// except Ireland's "negative DST", which still yields correct wall times).

const MIN = 60_000;
const DAY = 86_400_000;

function offsetMin(zone: string, t: number): number {
  const parts = new Intl.DateTimeFormat('en-US', {
    timeZone: zone, hourCycle: 'h23',
    year: 'numeric', month: 'numeric', day: 'numeric',
    hour: 'numeric', minute: 'numeric', second: 'numeric',
  }).formatToParts(new Date(t));
  const v = (k: string) => Number(parts.find((p) => p.type === k)?.value ?? 0);
  const asUtc = Date.UTC(v('year'), v('month') - 1, v('day'), v('hour'), v('minute'), v('second'));
  return Math.round((asUtc - Math.floor(t / 1000) * 1000) / MIN);
}

function abbrev(zone: string, t: number, fallback: string): string {
  const name = new Intl.DateTimeFormat('en-US', { timeZone: zone, timeZoneName: 'short' })
    .formatToParts(new Date(t))
    .find((p) => p.type === 'timeZoneName')?.value ?? '';
  return /^[A-Za-z]{3,6}$/.test(name) ? name : fallback;
}

// POSIX offsets are west-positive: UTC+1 is "-1".
function fmtOffset(east: number): string {
  const west = -east;
  const sign = west < 0 ? '-' : '';
  const a = Math.abs(west);
  const h = Math.floor(a / 60), m = a % 60;
  return `${sign}${h}${m ? ':' + String(m).padStart(2, '0') : ''}`;
}

// Find the first minute in (lo, hi] where the offset differs from lo's.
function findTransition(zone: string, lo: number, hi: number): number {
  const base = offsetMin(zone, lo);
  while (hi - lo > MIN) {
    const mid = lo + Math.floor((hi - lo) / 2 / MIN) * MIN;
    if (offsetMin(zone, mid) === base) lo = mid; else hi = mid;
  }
  return hi;
}

function rule(zone: string, t: number): string {
  const before = offsetMin(zone, t - MIN);
  // Rule times are wall-clock in the offset in force before the change.
  const wall = new Date(t + before * MIN);
  const y = wall.getUTCFullYear(), mo = wall.getUTCMonth(), d = wall.getUTCDate();
  const dim = new Date(Date.UTC(y, mo + 1, 0)).getUTCDate();
  const week = d + 7 > dim ? 5 : Math.ceil(d / 7);
  const hh = wall.getUTCHours(), mm = wall.getUTCMinutes();
  return `M${mo + 1}.${week}.${wall.getUTCDay()}/${hh}${mm ? ':' + String(mm).padStart(2, '0') : ''}`;
}

export function browserZone(): string {
  return Intl.DateTimeFormat().resolvedOptions().timeZone || 'UTC';
}

export function ianaToPosix(zone: string, year = new Date().getUTCFullYear()): string {
  const start = Date.UTC(year, 0, 1);
  const end = Date.UTC(year + 1, 0, 1);
  const transitions: number[] = [];
  let prev = offsetMin(zone, start);
  for (let t = start + DAY; t <= end; t += DAY) {
    const o = offsetMin(zone, t);
    if (o !== prev) transitions.push(findTransition(zone, t - DAY, t));
    prev = o;
  }
  const jan = offsetMin(zone, start);
  if (transitions.length < 2) {
    return `${abbrev(zone, start, 'STD')}${fmtOffset(jan)}`;
  }
  const offs = transitions.slice(0, 2).map((t) => ({ t, after: offsetMin(zone, t) }));
  const dstOff = Math.max(offs[0].after, offs[1].after);
  const stdOff = Math.min(offsetMin(zone, offs[0].t - MIN), offs[0].after);
  const startT = offs.find((o) => o.after === dstOff)?.t ?? offs[0].t;
  const endT = offs.find((o) => o.t !== startT)?.t ?? offs[1].t;
  const stdName = abbrev(zone, endT + DAY, 'STD');
  const dstName = abbrev(zone, startT + DAY, 'DST');
  return `${stdName}${fmtOffset(stdOff)}${dstName}${fmtOffset(dstOff)},${rule(zone, startT)},${rule(zone, endT)}`;
}
