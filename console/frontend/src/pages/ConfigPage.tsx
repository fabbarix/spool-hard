import { useState, useEffect } from 'react';
import { Cpu, Scale, Printer, Shield, Wrench, Bug, Cloud } from 'lucide-react';
import { SubTabBar, type SubTab } from '@spoolhard/ui/components/SubTabBar';
import { WifiSection } from '../components/config/WifiSection';
import { DeviceNameSection } from '@spoolhard/ui/components/DeviceNameSection';
import { SettingsGroup } from '@spoolhard/ui/components/SettingsGroup';
import { QueryErrorBanner } from '@spoolhard/ui/components/QueryErrorBanner';
import { OtaSection } from '../components/config/OtaSection';
import { SecurityKeySection } from '../components/config/SecurityKeySection';
import { ScaleSection } from '../components/config/ScaleSection';
import { PrintersSection } from '../components/config/PrintersSection';
import { BambuSigningSection } from '../components/config/BambuSigningSection';
import { DirectUploadSection } from '../components/config/DirectUploadSection';
import { DeviceControlSection } from '@spoolhard/ui/components/DeviceControlSection';
import { DisplaySection } from '../components/config/DisplaySection';
import { LocaleSection } from '../components/config/LocaleSection';
import { QuickWeightsSection } from '../components/config/QuickWeightsSection';
import { CalibrationPresetsSection } from '../components/config/CalibrationPresetsSection';
import { FilamentsDbSection } from '../components/config/FilamentsDbSection';
import { BambuCloudSection } from '../components/config/BambuCloudSection';
import { CloudPublicCacheSection } from '../components/config/CloudPublicCacheSection';
import { BackupRestoreSection } from '@spoolhard/ui/components/BackupRestoreSection';
import { DebugSection } from '../components/config/DebugSection';

type ConfigTab = 'setup' | 'scale' | 'printers' | 'cloud' | 'security' | 'device' | 'debug';

const tabs: SubTab<ConfigTab>[] = [
  { id: 'setup',    label: 'Setup',    icon: <Cpu size={14} /> },
  { id: 'scale',    label: 'Scale',    icon: <Scale size={14} /> },
  { id: 'printers', label: 'Printers', icon: <Printer size={14} /> },
  { id: 'cloud',    label: 'BambuLab Cloud', icon: <Cloud size={14} /> },
  { id: 'security', label: 'Security', icon: <Shield size={14} /> },
  { id: 'device',   label: 'Device',   icon: <Wrench size={14} /> },
  { id: 'debug',    label: 'Debug',    icon: <Bug size={14} /> },
];

function getInitialTab(): ConfigTab {
  const params = new URLSearchParams(window.location.search);
  const t = params.get('tab');
  if (t && tabs.some((tab) => tab.id === t)) return t as ConfigTab;
  return 'setup';
}

export function ConfigPage() {
  const [activeTab, setActiveTab] = useState<ConfigTab>(getInitialTab);

  const navigate = (t: ConfigTab) => {
    const url = new URL(window.location.href);
    url.searchParams.set('tab', t);
    window.history.replaceState(null, '', url.toString());
    setActiveTab(t);
  };

  useEffect(() => {
    const onPop = () => setActiveTab(getInitialTab());
    window.addEventListener('popstate', onPop);
    return () => window.removeEventListener('popstate', onPop);
  }, []);

  return (
    <div className="space-y-4">
      <SubTabBar tabs={tabs} active={activeTab} onChange={navigate} />
      <QueryErrorBanner />

      <div className="animate-in">
        {activeTab === 'setup' && (
          <SettingsGroup title="Identity & network">
            <DeviceNameSection />
            <WifiSection />
            <DisplaySection />
            <LocaleSection />
          </SettingsGroup>
        )}

        {activeTab === 'scale' && (
          <div className="space-y-4">
            <ScaleSection />
            <CalibrationPresetsSection />
            <QuickWeightsSection />
          </div>
        )}

        {activeTab === 'printers' && (
          <div className="space-y-4">
            <PrintersSection />
            <BambuSigningSection />
          </div>
        )}

        {activeTab === 'cloud' && (
          <div className="space-y-4">
            <BambuCloudSection />
            <CloudPublicCacheSection />
          </div>
        )}

        {activeTab === 'security' && <SecurityKeySection />}

        {activeTab === 'device' && (
          <div className="space-y-6">
            <SettingsGroup title="Updates">
              <OtaSection />
              <DirectUploadSection />
            </SettingsGroup>
            <SettingsGroup title="Data" description="Filament library, backup and restore" defaultOpen={false}>
              <FilamentsDbSection />
              <BackupRestoreSection product="console" />
            </SettingsGroup>
            <SettingsGroup title="Danger zone" danger>
              <DeviceControlSection factoryResetMessage="This will erase WiFi, security key, paired scale, printers, and the spool database, then reboot. This cannot be undone." />
            </SettingsGroup>
          </div>
        )}

        {activeTab === 'debug' && <DebugSection />}
      </div>
    </div>
  );
}
