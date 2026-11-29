import { TriangleAlert, ShieldAlert } from 'lucide-react';
import { usePrinters, type Printer } from '../../hooks/usePrinters';

// Per-printer control mode, reported by the firmware as state.control_mode:
//   secured   slicer cert + key installed: every command is signed (no banner)
//   developer no keys, an unsigned probe was accepted (LAN Only + Developer Mode)
//   limited   no keys and the probe was refused: SpoolHard cannot set
//             filaments / K values on this printer until the user picks one
//             of the two fixes below
//   unknown   not probed yet (no banner)
// Banners are not dismissible; they follow the firmware state.
export function ControlModeBanner({ onOpenSigning }: { onOpenSigning: () => void }) {
  const { data: printers } = usePrinters();
  const list = printers ?? [];
  const limited   = list.filter((p) => p.state.control_mode === 'limited');
  const developer = list.filter((p) => p.state.control_mode === 'developer');
  if (limited.length === 0 && developer.length === 0) return null;
  return (
    // Same column as the header / tabs / page content.
    <div className="mx-auto w-full max-w-[1100px] px-4 pt-3 space-y-2">
      {limited.length > 0 && <LimitedBanner printers={limited} onOpenSigning={onOpenSigning} />}
      {developer.length > 0 && <DeveloperBanner printers={developer} />}
    </div>
  );
}

const names = (ps: Printer[]) => ps.map((p) => p.name || p.serial).join(', ');

function LimitedBanner({ printers, onOpenSigning }: { printers: Printer[]; onOpenSigning: () => void }) {
  const one = printers.length === 1;
  return (
    <div
      role="alert"
      className="rounded-card border border-red-500/40 bg-red-500/10 px-3 py-2 text-xs text-red-200 space-y-1.5"
    >
      <div className="flex items-center gap-2">
        <ShieldAlert size={14} className="shrink-0 text-red-300" />
        <span>
          <strong>{names(printers)}</strong> {one ? 'is' : 'are'} in <strong>Limited</strong> mode: the
          printer refuses SpoolHard's commands, so AMS filaments and K values are not set. Pick one:
        </span>
      </div>
      <ol className="list-decimal pl-8 space-y-1">
        <li>
          <strong>Secured</strong> (recommended, keeps Bambu Cloud): supply the slicer certificate chain,
          private key and CRL from your Bambu Studio install, or fetch them from Bambu Cloud with your
          client secret.{' '}
          <button type="button" onClick={onOpenSigning} className="underline text-red-100 hover:text-white">
            Open Command signing
          </button>
        </li>
        <li>
          <strong>Developer Mode</strong>: on the printer's screen open Settings, turn on{' '}
          <em>LAN Only Mode</em>, then turn on <em>Developer Mode</em>. Bambu Cloud and the Bambu Handy app
          stop working while it is on. SpoolHard detects it on the next printer connection.
        </li>
      </ol>
    </div>
  );
}

function DeveloperBanner({ printers }: { printers: Printer[] }) {
  const one = printers.length === 1;
  return (
    <div
      role="status"
      className="flex items-center gap-2 rounded-card border border-amber-500/40 bg-amber-500/10 px-3 py-2 text-xs text-amber-300"
    >
      <TriangleAlert size={14} className="shrink-0" />
      <span>
        <strong>{names(printers)}</strong> {one ? 'is' : 'are'} in Developer Mode (LAN only): SpoolHard can
        control {one ? 'it' : 'them'}; remember to switch back if you need Bambu Cloud.
      </span>
    </div>
  );
}
