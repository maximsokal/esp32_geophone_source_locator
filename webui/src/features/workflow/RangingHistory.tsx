import { useLocale, useT } from '../../i18n';
import { formatDistance } from '../../i18n/format';
import { useEffect, useState } from 'react';
import type { DeviceStatus } from '../../domain/device';
import { nodeName } from '../../domain/layoutFeedback';
import { isWeakRanging } from './workflowViewModel';

// Historical observations never have a RangingPairStatus shape. Only the current
// device response can supply inputs for the geometry editor and manual distances.
export type Distance = { a: number; b: number; mm: number; confidence?: number };
type Attempt = { owner: string; scope: string; start: number; boot: number; pairs: Distance[] };
const key = 'workflow.ble.history.v1';
const limit = 6;
const clockToleranceMs = 30_000;

function validDistance(pair: Distance): boolean {
  return pair && Number.isInteger(pair.a) && Number.isInteger(pair.b) &&
    pair.a >= 0 && pair.a < pair.b && pair.b <= 4 &&
    Number.isSafeInteger(pair.mm) && pair.mm > 0 && pair.mm <= 200000;
}

function read(): Attempt[] {
  try {
    const raw: unknown = JSON.parse(localStorage.getItem(key) ?? '[]');
    if (Array.isArray(raw)) return raw.slice(0, limit).filter(item =>
      item && typeof item.owner === 'string' && typeof item.scope === 'string' && Number.isSafeInteger(item.boot) &&
      Number.isSafeInteger(item.start) && item.start > 0 && Array.isArray(item.pairs) &&
      item.pairs.length > 0 && item.pairs.length <= 10 && item.pairs.every(validDistance));
  } catch { /* Storage may be denied or contain a damaged entry. */ }
  return [];
}

function useRangingHistory(status: DeviceStatus | null, applicable: boolean): Attempt[] {
  const workflow = status?.workflow;
  const layout = workflow?.layout;
  const progress = status?.ranging?.available ? status.ranging.progress : undefined;
  const start = progress?.started_at_ms ?? 0;
  const uptime = status?.system?.uptime_ms ?? 0;
  const inResults = workflow?.step === 'RANGING_RESULT';
  const changed = workflow?.step === 'LAYOUT_READY' && workflow.reason === 'ranging_geometry_changed';
  const owner = workflow?.object_id && (inResults || workflow.step === 'LAYOUT_READY') &&
    Number.isSafeInteger(uptime) && uptime > 0 ? JSON.stringify([workflow.object_id, workflow.session_id]) : null;
  const scope = owner && layout && layout.saved_revision != null && progress?.membership_generation != null &&
    Number.isSafeInteger(start) && start > 0 && uptime >= start
    ? JSON.stringify([owner, layout.saved_revision, layout.revision_ms,
      layout.nodes.map(node => [node.id, node.cable]), progress.membership_generation,
      status?.nrf_logs?.map(node => [node.node, node.boot_id])]) : null;
  const [history, setHistory] = useState<Attempt[]>([]);
  useEffect(() => {
    if (!owner || (!scope && !changed)) return;
    const boot = Date.now() - uptime;
    const stored = read();
    // A retry replaces progress, including failed edges. Preserve each completed
    // attempt separately, even when the height reference has been refreshed.
    if (inResults && scope && progress?.complete && !progress.active) {
      const pairs = (progress.pairs ?? []).filter(pair => pair.state === 'valid' && !pair.manual)
        .map(pair => ({ a: pair.node_a, b: pair.node_b, mm: pair.distance_mm, confidence: pair.confidence }))
        .filter(validDistance);
      const seen = stored.some(item => item.scope === scope && item.start === start &&
        Math.abs(item.boot - boot) <= clockToleranceMs);
      if (pairs.length && !seen) {
        stored.unshift({ owner, scope, start, boot, pairs });
        stored.length = Math.min(stored.length, limit);
        try { localStorage.setItem(key, JSON.stringify(stored)); } catch { /* Keep the live panel usable. */ }
      }
    }
    setHistory(stored.filter(item => item.owner === owner && item.start <= uptime &&
      Math.abs(item.boot - boot) <= clockToleranceMs));
  }, [owner, scope, start, uptime, inResults, changed, progress]);
  if (!owner) return [];
  const attempts = new Map<number, Attempt>();
  // Invalidation can clear both layout and progress. Do not infer that a
  // different layout shares the old measurements.
  const visibleProgress = changed && progress?.complete && !progress.active &&
    progress.pairs?.some(pair => pair.state === 'valid' && pair.distance_mm > 0);
  if (changed) {
    const latest = history.find(item => item.owner === owner && (!start || item.start === start));
    // Otherwise the panel already lists the visible run; the editor needs it here to apply it.
    if (latest && (!visibleProgress || applicable)) attempts.set(latest.start, latest);
  } else {
    for (const item of history) {
      if (item.scope === scope && (item.start < start || (!inResults && item.start === start))) {
        attempts.set(item.start, item);
      }
    }
  }
  // The device may have finished a run while Wi-Fi was off. Prefer its complete
  // attempt over a browser copy, without filling missing edges from another run.
  if (Array.isArray(workflow?.ranging_history)) {
    for (const entry of workflow.ranging_history.slice(0, 2)) {
      const at = entry?.started_at_ms;
      if (!Number.isSafeInteger(at) || at <= 0 || at > uptime || (start && at > start) ||
          ((inResults || (visibleProgress && !applicable)) && at === start) || !Array.isArray(entry.pairs)) continue;
      const pairs = entry.pairs.slice(0, 10).map(pair =>
        ({ a: pair?.node_a, b: pair?.node_b, mm: pair?.distance_mm, confidence: pair?.confidence }))
        .filter(validDistance);
      if (pairs.length) attempts.set(at, { owner, scope: 'device', start: at, boot: Date.now() - uptime, pairs });
    }
  }
  return [...attempts.values()].sort((a, b) => b.start - a.start);
}

export default function RangingHistory({ status, onApply }: {
  status: DeviceStatus;
  /** Present while the layout editor can take the distances of one earlier run. */
  onApply?: (pairs: Distance[]) => void;
}) {
  const history = useRangingHistory(status, onApply !== undefined);
  const workflow = status.workflow;
  const { locale } = useLocale();
  const t = useT();
  if (!history.length) return null;
  return <details className="workflow-ranging">
    <summary>{t('workflow.ranging.previous')} ({history.length})</summary>
    <p>{t(workflow?.reason === 'ranging_geometry_changed' ? 'workflow.ranging.previous_note' : 'workflow.ranging.history_note')}</p>
    {history.map(attempt => <section key={attempt.start}>
      <h4>{new Date(attempt.boot + attempt.start).toLocaleString(locale === 'uk' ? 'uk-UA' : 'en-US')}</h4>
      {attempt.pairs.map(pair => <p key={pair.a + '-' + pair.b}>
        {t('workflow.ranging.pair_distance', { a: nodeName(pair.a), b: nodeName(pair.b) })}{' '}
        {formatDistance(locale, pair.mm / 1000, 3)}
        {isWeakRanging(pair) && <> <small>{t('workflow.ranging.weak')}</small></>}
      </p>)}
      {onApply && <button type="button" onClick={() => onApply(attempt.pairs)}>{t('workflow.ranging.apply')}</button>}
    </section>)}
  </details>;
}
