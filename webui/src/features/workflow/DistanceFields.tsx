import { useId, useState } from 'react';
import { sendWorkflowCommand } from '../../api/deviceApi';
import type { DeviceWorkflowStatus, RangingPairStatus } from '../../domain/device';
import { useLocale, useT } from '../../i18n';
import { lengthInput, metresText } from '../../domain/lengthInput';
import { nodeName } from '../../domain/layoutFeedback';

export interface Props {
  close: () => void;
  layoutMm?: number | null;
  pair: RangingPairStatus;
  generation: number;
  startedAtMs: number;
  updatedAtMs: number;
  onSaved: (workflow: DeviceWorkflowStatus) => void;
  onRefresh: () => Promise<boolean>;
}

export default function DistanceFields({ close, layoutMm, pair, generation, startedAtMs, updatedAtMs, onSaved, onRefresh }: Props) {
  const t = useT();
  const id = useId();
  const [base] = useState({ updatedAtMs, distance: pair.distance_mm });
  const { locale } = useLocale();
  const [draft, setDraft] = useState<string | null>(null);
  // SET_DISTANCE accepts tenths of a metre. SAVE_LAYOUT retains integer XYZ in mm.
  const initial = layoutMm == null ? base.distance : Math.round(layoutMm/100)*100;
  const value = draft ?? (initial > 0 ? metresText(initial / 1000, locale) : '');
  const [pending, setPending] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const label = t('workflow.ranging.pair_distance', { a: nodeName(pair.node_a), b: nodeName(pair.node_b) });
  const save = async (): Promise<void> => {
    const distance = draft === null ? initial : lengthInput(draft, 'distance');
    if (distance == null || !Number.isSafeInteger(distance) || distance <= 0 || distance > 2147483647) {
      setError(t('workflow.distance.invalid'));
      return;
    }
    setPending(true);
    setError(null);
    try {
      const result = await sendWorkflowCommand('SET_DISTANCE', generation, {}, undefined, {
        node_a: pair.node_a, node_b: pair.node_b, distance_mm: distance,
        ranging_started_at_ms: startedAtMs, ranging_updated_at_ms: base.updatedAtMs,
      });
      if (result.ok) {
        onSaved(result.workflow);
        close();
      } else {
        const stale = result.reason === 'stale';
        setError(t(result.reason === 'unknown_outcome' ? 'api.error_control_outcome_unknown'
          : stale ? 'workflow.state_changed' : 'workflow.distance.rejected'));
      }
      await onRefresh();
    } catch {
      setError(t('workflow.distance.rejected'));
    } finally {
      setPending(false);
    }
  };
  return <form className="console-form" onSubmit={event => { event.preventDefault(); void save(); }}>
    <label htmlFor={id}>{t('workflow.distance.value')} — {label}</label>
    <input id={id} type="text" inputMode="decimal" aria-invalid={error !== null}
      value={value} disabled={pending} onChange={event => { setDraft(event.target.value); setError(null); }}
      onKeyDown={event => { if (event.key === 'Escape') close(); }} />
    {layoutMm != null && initial !== layoutMm && draft === null &&
      <p>{t('workflow.ranging.layout_distance', { mm: layoutMm, metres: value || '?' })}</p>}
    <p>{t('workflow.distance.hint')}</p>
    {error !== null && <p role="alert">{error}</p>}
    <button type="submit" disabled={pending}>{t(pending ? 'workflow.distance.saving' : 'workflow.distance.save')}</button>
    <button type="button" className="secondary" disabled={pending} onClick={() => close()}>{t('workflow.distance.cancel')}</button>
  </form>;
}
