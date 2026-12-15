import { useT } from '../i18n';

interface TransferProps {
  saved: boolean;
  busy: boolean;
  retryAvailable: boolean;
  tagState?: 'loading' | 'error' | 'ready';
  retry: () => void;
  retryTags: () => void;
  advance?: () => void;
}

export function ScanTransfer({saved,busy,retryAvailable,tagState,retry,retryTags,advance}: TransferProps) {
  const t = useT();
  if (busy || tagState==='loading') return <button disabled>{t('scan.transfer.busy')}</button>;
  if (retryAvailable) return <button type="button" onClick={retry}>{t('scan.transfer.retry')}</button>;
  if (!saved) return <span role="status">{t('scan.transfer.incomplete')}</span>;
  if (tagState==='error') return <button type="button" onClick={retryTags}>{t('scan.transfer.tags')}</button>;
  return advance ? <button type="button" onClick={advance}>{t('scan.transfer.done')}</button>
    : <span role="status">{t('workflow.scan.saved')}</span>;
}
