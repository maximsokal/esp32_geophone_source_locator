import { useId, useState } from 'react';
import { useLocale, useT } from '../../i18n';
import { lengthInput, metresText } from '../../domain/lengthInput';

interface Props {
  pod: number;
  metres: number;
  disabled: boolean;
  implicit?: boolean;
  save: (pod: number, length: number) => Promise<void | boolean>;
}

export default function CableField({ pod, metres, disabled, implicit, save }: Props) {
  const t = useT();
  const { locale } = useLocale();
  const id = useId();
  const [draft, setDraft] = useState<string | null>(null);
  const [error, setError] = useState(false);
  const [pending, setPending] = useState(false);
  const commit = async () => {
    if (disabled || pending || draft === null) return;
    const value = lengthInput(draft, 'cable');
    if (value === null) { setError(true); return; }
    setPending(true);
    try {
      if (metres !== value && await save(pod, value) === false) return;
      setDraft(prev => prev === draft ? null : prev);
    } finally {
      setPending(false);
    }
  };
  return <label>
    <span>{t('objects.pod', { number: pod })} (m)</span>
    <input type="text" inputMode="decimal" disabled={disabled || pending}
      value={draft ?? metresText(metres, locale)} aria-invalid={error}
      aria-describedby={error ? id : undefined}
      onChange={e => { setDraft(e.target.value); setError(false); }}
      onBlur={implicit ? () => void commit() : undefined}
      onKeyDown={e => {
        if (e.key === 'Enter') {
          e.preventDefault();
          if (implicit) e.currentTarget.blur(); else void commit();
        }
        if (e.key === 'Escape') {
          e.preventDefault();
          setDraft(null);
          setError(false);
        }
      }} />
    {!implicit && <button type="button" disabled={disabled || pending} onClick={() => void commit()}>{t('objects.save')}</button>}
    {error && <span id={id} role="alert">{t('objects.cable_invalid')}</span>}
  </label>;
}
