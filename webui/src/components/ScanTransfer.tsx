import { useT } from '../i18n';

interface TransferProps {
  stage?: 1 | 2 | 3 | 4;
  saved: boolean;
  manualNodes?: string;
  busy: boolean;
  retryAvailable: boolean;
  retryLabel?: 'scan.retry.scan' | 'scan.retry.occupancy' | 'scan.retry.preview';
  tagState?: 'loading' | 'error' | 'ready';
  retry: () => void;
  retryTags: () => void;
  advance?: () => void;
}

export function ScanTransfer({stage=1,saved,manualNodes,busy,retryAvailable,retryLabel,tagState,retry,retryTags,advance}: TransferProps) {
  const t = useT();
  const steps = ['scan.transfer.surface','scan.transfer.volume','scan.transfer.preview','scan.transfer.markers'] as const;
  if (busy || (tagState==='loading' && !retryAvailable)) return <button type="button" disabled aria-busy="true">
    {t('scan.transfer.busy')} {stage}/4 &middot; {t(steps[stage-1])}
    <progress aria-label={t('scan.transfer.busy')} value={stage-1} max={4}/>
  </button>;
  if (retryAvailable) return <button type="button" onClick={retry}>{t(retryLabel ?? 'scan.transfer.retry')}</button>;
  if (!saved) return <span role="status">{t('scan.transfer.incomplete')}</span>;
  if (tagState==='error') return <button type="button" onClick={retryTags}>{t('scan.transfer.tags')}</button>;
  return <><span role="status">{t('scan.transfer.verified')}</span>
    {advance && manualNodes && <span data-scan-placement="manual">{t('xr.recovery.manual',{nodes:manualNodes})}</span>}
    {advance && <button type="button" className="xr-start-button" onClick={advance}>{t('scan.transfer.done')}</button>}</>;
}
