import { useEffect, useRef, useState } from 'react';
import { downloadSessionSamples } from '../../api/deviceApi';
import { useT } from '../../i18n';

export default function DownloadRecording({objectId, sessionId}: {objectId: string; sessionId: string}) {
  const t = useT();
  const [percent,setPercent] = useState<number | null>(null);
  const [error,setError] = useState('');
  const generation = useRef(0);
  useEffect(() => () => { generation.current++; }, []);
  async function save() {
    const id = ++generation.current;
    setPercent(0);
    setError('');
    try {
      const bytes = await downloadSessionSamples(objectId, sessionId, (n,total) => {
        if (id === generation.current) setPercent(Math.floor(100*n/total));
      });
      if (id !== generation.current) return;
      const link = document.createElement('a');
      link.href = URL.createObjectURL(new Blob([bytes], { type: 'application/octet-stream' }));
      link.download = objectId+'-'+sessionId+'-samples.bin';
      try { link.click(); } finally { setTimeout(() => URL.revokeObjectURL(link.href), 30000); }
    } catch (e) {
      if (id === generation.current) setError(String(e));
    } finally {
      if (id === generation.current) setPercent(null);
    }
  }
  return <>
    <button type="button" className="secondary" disabled={percent !== null} onClick={() => void save()}>
      {t('workflow.download_recording')} {percent !== null && percent+'%'}
    </button>
    {error && <small role="alert">{error}</small>}
  </>;
}
