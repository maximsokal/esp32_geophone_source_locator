import { Suspense, lazy, useEffect, useLayoutEffect, useRef, useState } from 'react';
import { clientDiagnostics } from '../../data/clientDiagnostics';
import './workflow.css';
import { confirmsScanStart } from '../../xr/scanLaunch';
import type { DeviceStatus, RangingProgressStatus } from '../../domain/device';
import { capturePhoneLocation, fetchSessionSearchVolume, retryPreemptedRead, type WorkflowCommandResult } from '../../api/deviceApi';
import { searchVolumeIsProblem, searchVolumeTexts, type SearchVolumeState } from '../../domain/searchVolume';
import { SearchVolumeProjection } from '../../components/SearchVolumeProjection';
import { scannerStorageActionsDisabled } from '../objects/measurementTransition';
import { nodeName } from '../../domain/layoutFeedback';
import type { PhoneLocationInput } from '../../domain/device';
import { ensureLazyI18nCatalog, useLocale, useT, type I18nKey } from '../../i18n';
import { formatDuration, formatDistance, formatNumber, formatPercent } from '../../i18n/format';
import MaterialSettingsForm from '../objects/MaterialSettingsForm';
import PhoneCalculation from './PhoneCalculation';

import SampleRateSelect from '../objects/SampleRateSelect';
import {
  cmText,
  isWeakRanging,
  placementBlocker,
  placementReasonKey,
  rangingPairQualityNotes,
  rangingPairDiagnostics,
  rangingPairsSummary,
  rangingUncertaintyMm,
  resultFailureKey,
  workflowNumberText,
  workflowViewModel,
  yesNo,
  WORKFLOW_UNKNOWN,
  type WorkflowBodySection,
  type WorkflowViewAction,
} from './workflowViewModel';

import './geometryEditor.css';
import ManualDistanceForm from './ManualDistanceForm';
const GeometrySection = lazy(() =>
  Promise.all([ensureLazyI18nCatalog(), import('./GeometrySection')]).then(([, module]) => module));
const CalibrationSection = lazy(() =>
  Promise.all([ensureLazyI18nCatalog(), import('./CalibrationSection')]).then(([, module]) => module));
const LiveSeismicPanel = lazy(() =>
  Promise.all([ensureLazyI18nCatalog(), import('../seismic/LiveSeismicPanel')]).then(([, module]) => module));
const WorkflowResultViewer = lazy(() =>
  Promise.all([ensureLazyI18nCatalog(), import('./WorkflowResultViewer')]).then(([, module]) => module));
type ScanModule = Pick<typeof import('./WorkflowScanView'), 'default'>;
type ScanProps = Parameters<ScanModule['default']>[0];

async function loadScanView(): Promise<ScanModule> {
  // Avoid opening another TLS connection for the viewer while fetching the catalog.
  await ensureLazyI18nCatalog();
  return import('./WorkflowScanView');
}

export function WorkflowScanView({ load = loadScanView, ...props }: ScanProps & { load?: () => Promise<ScanModule> }) {
  // React.lazy caches rejected imports. Retry only the view, preserving the workflow and unsaved input.
  const createView = () => lazy(async () => {
    try { return await load(); }
    catch (reason) {
      clientDiagnostics.error('WORKFLOW_SCAN_VIEW_LOAD_FAILED', String(reason));
      return { default: function LoadFailed() {
        const t = useT();
        return <div role="alert"><p>{t('console.scanner.chunk_load_failed')}</p>
          <button type="button" onClick={() => setView(createView)}>{t('workflow.action.retry')}</button></div>;
      } };
    }
  });
  const [View, setView] = useState(createView);
  // Keep the lazy component's owner mounted through first suspension so the import is not restarted.
  const t = useT();
  return <Suspense fallback={<p role="status">{t('workflow.scan3d.loading')}</p>}><View {...props} /></Suspense>;
}

/**
 * The saved scan is shown before recording and with the result, when bulk storage reads are allowed.
 */
const SCAN_VIEW_STEPS = new Set(['SCAN_CHOICE', 'SCANNING', 'RESULT']);
/** Until a recording exists the scan lives in staging, which the viewer reads with no session id. */
const STAGED_SCAN_STEPS = new Set(['SCAN_REVIEW', 'SCAN_CHOICE', 'SCANNING', 'RECORD_READY']);

interface Props {
  status: DeviceStatus | null;
  /** Last status fetch failed: link states shown on Live are the last known. */
  statusStale?: boolean;
  objectName: string | null;
  sendCommand: (command: string, generation: number, location?: PhoneLocationInput) => Promise<WorkflowCommandResult>;
  onRefreshStatus: () => Promise<boolean>;
  onWorkflowUpdate: (workflow: NonNullable<DeviceStatus['workflow']>) => void;
  onOpenScanner: (objectId: string, sessionId: string | null) => void;
  onStartFreshScan?: (objectId: string, sessionId: null, generation: number) => void;
  scanLaunchLoading?: boolean;
  scanLaunchPending?: boolean;
  scanLaunchError?: string | null;
  /** Present when only a page reload can clear `scanLaunchError`. */
  onReloadPage?: () => void;
  /** Starts/stops the geophone signal preview; without it the live-signal toggle is not offered. */
  onAcquisition?: (running: boolean) => Promise<void>;
  /** Chooses the recording sample rate of the next run; without it the selector is not offered. */
  onSampleRate?: (sampleRateHz: number) => Promise<void>;
  /** Opens the recordings of the object with the session this workflow just made selected. */
  onOpenRecordings?: (objectId: string, sessionId: string | null) => void;
}

function rangingReasonLabel(reason: string, t: (key: I18nKey, params?: Readonly<Record<string, string | number>>) => string): string {
  const normalized = reason.trim();
  if (normalized === 'timeout' || normalized === 'geometry_inconsistent' || normalized === 'insufficient_nodes')
    return t(`workflow.ranging.reason.${normalized}`);
  const pair = normalized.match(/^(pair_failed|cable_exceeded|directions_disagree):(.+)$/);
  if (pair) return t(`workflow.ranging.reason.${pair[1]}` as I18nKey, { pair: pair[2].replace(/\d+/g, id => nodeName(Number(id))) });
  const triangle = normalized.match(/^triangle_inconsistent:(.+)$/);
  if (triangle !== null) return t('workflow.ranging.reason.triangle_inconsistent', { nodes: triangle[1] });
  const node = normalized.match(/^geometry_(?:unsolved|uncertain):(.+)$/);
  if (node !== null) return t('workflow.ranging.reason.geometry_unsolved', { node: node[1] });
  return t('workflow.reason.unknown', { reason: normalized || WORKFLOW_UNKNOWN });
}

function PlacementSection({ value }: { value: Extract<WorkflowBodySection, { kind: 'placement' }>['value'] }) {
  const { locale } = useLocale();
  const t = useT();
  const reasonText = (reason: string): string => {
    const key = placementReasonKey(reason);
    return key === null ? reason : t(key);
  };
  const blocker = placementBlocker(value);
  return (
    <>
      <p>{t('workflow.placement.limit', {
        max: formatNumber(locale, Math.ceil(value.max_range_mm / 10)),
        samples: formatNumber(locale, value.min_samples),
      })}</p>
      {!value.all_stable && blocker !== null && (
        <div className="console-alert warning" role="status" data-testid="placement-blocked">
          <p>{t('workflow.placement.blocked', { node: blocker.node, reason: reasonText(blocker.reason) })}</p>
          <p>{t('workflow.placement.blocked_detail', {
            node: blocker.node,
            samples: formatNumber(locale, blocker.samples),
            range: cmText(blocker.range_mm, locale, 'up'),
          })}</p>
        </div>
      )}
      <div className="workflow-node-list">
        {value.per_node.map((node, index) => (
          <article className="workflow-node" key={`${node.node}-${index}`}>
            <h3>{node.node || WORKFLOW_UNKNOWN}</h3>
            <dl className="console-dl">
              <div><dt>{t('workflow.placement.vertical')}</dt><dd>{yesNo(node.vertical, t)}</dd></div>
              <div><dt>{t('workflow.placement.height_rel_main')}</dt><dd>{cmText(node.height_rel_main_mm, locale, 'nearest')}</dd></div>
              <div><dt>{t('workflow.placement.altitude_asl')}</dt><dd>{node.altitude_asl_m === null ? WORKFLOW_UNKNOWN : `${workflowNumberText(node.altitude_asl_m, locale)} m`}</dd></div>
              <div><dt>{t('workflow.placement.stable')}</dt><dd>{yesNo(node.stable, t)}</dd></div>
              <div><dt>{t('workflow.placement.reason')}</dt><dd data-reason={node.reason}>{reasonText(node.reason)}</dd></div>
              <div><dt>{t('workflow.placement.samples')}</dt><dd>{formatNumber(locale, node.samples)}</dd></div>
              <div><dt>{t('workflow.placement.range')}</dt><dd>{cmText(node.range_mm, locale, 'up')}</dd></div>
            </dl>
          </article>
        ))}
      </div>
    </>
  );
}

type LayoutPairs = Record<string, number | null>;

function LiveRangingPairs({ progress }: { progress: RangingProgressStatus }) {
  const t = useT();
  const { locale } = useLocale();
  const ids = progress.direction_ids ?? [];
  const rows = progress.pairs?.map(pair => {
    const { node_a: a, node_b: b } = pair;
    const mask = ids.reduce((bits, id, index) =>
      id === (a << 8 | b) || id === (b << 8 | a) ? bits | (1 << index) : bits, 0);
    const done = mask & (progress.direction_done ?? 0);
    const live = mask & (progress.direction_live ?? 0);
    const missing = mask & (progress.direction_attempted ?? 0) & ~done;
    const valid = pair.state === 'valid';
    const pending = pair.state === 'pending' || pair.state === 'unknown';
    const diagnostics = pending ? null : rangingPairDiagnostics(pair);
    const cause = diagnostics?.cause;
    const state = valid ? (isWeakRanging(pair) || pair.single_direction ? 'weak' : 'good')
      : !pending ? 'error' : live ? 'live' : missing ? 'unresolved' : done ? 'received' : 'queued';
    const activeId = ids.find((_, index) => (live || missing || done) & (1 << index));
    const status = pair.manual ? t('workflow.distance.manual')
      : state === 'error' ? (cause ? t(`workflow.ranging.pair_cause.${cause}`) : t('workflow.ranging.unresolved'))
      : pair.single_direction && valid ? t('workflow.ranging.pair_one_direction')
      : state === 'received' && done !== mask ? '1 / 2'
      : t(`workflow.ranging.${state}`);
    const value = (valid || pair.state === 'cable_exceeded') && pair.distance_mm >= 0
      ? cmText(pair.distance_mm, locale, 'nearest')
      : activeId !== undefined && pending
        ? done === mask && (done & (done - 1)) ? '↔' : nodeName(activeId >>> 8) + ' → ' + nodeName(activeId & 255)
        : diagnostics && <>
          {diagnostics.forward && <span>→ {cmText(diagnostics.forward.mm, locale, 'nearest')}</span>}
          {diagnostics.reverse && <span>← {cmText(diagnostics.reverse.mm, locale, 'nearest')}</span>}
        </>;
    return { a, b, value, status, state, confidence: valid && !pair.manual ? pair.confidence : undefined };
  }).filter(row => row.state !== 'queued') ?? [];
  if (!rows.length) return null;
  return <table className="workflow-live-pairs">
    <thead><tr><th>{t('workflow.ranging.pair')}</th><th>{t('workflow.ranging.range')}</th>
      <th>{t('workflow.ranging.status')}</th></tr></thead>
    <tbody>{rows.map(row => <tr key={row.a + '-' + row.b} data-pair-state={row.state}>
      <th scope="row">{nodeName(row.a)}–{nodeName(row.b)}</th>
      <td>{row.value}</td>
      <td>{row.status}{row.confidence !== undefined &&
        <small title={t('workflow.ranging.confidence', { value: row.confidence })}> · {row.confidence}</small>}</td>
    </tr>)}</tbody>
  </table>;
}

function RangingSection({ layoutPairs, value, workflowReason, workflow, onSaved, onRefresh }: {
  layoutPairs: LayoutPairs;
  value: Extract<WorkflowBodySection, { kind: 'ranging' }>['value'];
  workflowReason: string | null | undefined;
  workflow: DeviceStatus['workflow'];
  onSaved: (workflow: NonNullable<DeviceStatus['workflow']>) => void;
  onRefresh: () => Promise<boolean>;
}) {
  const { locale } = useLocale();
  const t = useT();
  const radioReason = workflow?.reason || workflowReason;
  const stopError = radioReason === 'wifi_stop_timeout' || radioReason === 'wifi_stop_failed' ||
    (value?.radio_stop_failed && value.radio !== 'idle');
  if (stopError) {
    return <div className="workflow-ranging"><p role="alert" className="workflow-ranging-wifi">
      {t(radioReason === 'wifi_stop_timeout' ? 'workflow.ranging.wifi_timeout' : 'workflow.ranging.wifi_stop_failed')}
    </p></div>;
  }
  const progress = value?.available === true ? value.progress : undefined;
  const lastResult = !progress?.active && value?.last_result?.available === true && !value.last_result.invalidated
    ? value.last_result : undefined;
  const pairs = progress?.pairs ?? lastResult?.pairs ?? [];
  const summary = rangingPairsSummary(pairs);
  const coverage = summary.total > 0 && (progress?.complete || (!progress && lastResult));
  const directions = progress?.active ? progress.direction_ids : undefined;
  const measured = progress?.direction_done ?? 0;
  const live = progress?.direction_live ?? 0;
  const lost = progress?.direction_lost ?? 0;
  const attempted = progress?.direction_attempted ?? 0;
  const count = (mask: number) => directions?.filter((_, i) => mask & (1 << i)).length ?? 0;
  const groups = [
    [t('workflow.ranging.queued'), ~(measured | live | attempted)],
    [t('workflow.ranging.unresolved'), attempted & ~measured],
    [t('workflow.ranging.directions'), measured],
  ] as const;
  const done = directions ? count(measured) : coverage ? summary.valid : progress?.pairs_done;
  const total = directions?.length ?? (coverage ? summary.total : progress?.pairs_total);
  const progressLabel = coverage
    ? t('workflow.ranging.pairs_valid', {valid: workflowNumberText(done, locale), total: workflowNumberText(total, locale)})
    : t(directions ? 'workflow.ranging.directions' : 'workflow.ranging.pairs');
  // The radio reports all windows done before the results have been collected.
  const percent = typeof done === 'number' && typeof total === 'number' && total > 0 &&
    (directions || coverage || (!progress?.complete && done < total))
    ? Math.max(0, Math.min(100, (done / total) * 100))
    : null;
  const geometry = progress?.geometry ?? lastResult?.geometry;
  const failureReason = progress?.active ? '' : progress?.failure_reason?.trim() || workflowReason?.trim() || '';
  const residual = progress?.solution_residual_mm ?? geometry?.residual_mm;
  return (
    <div className="workflow-ranging">
      {progress?.active && progress.waiting && <p role="status">
        {t('workflow.ranging.wait_node',{node:progress.waiting_node ? 'G'+progress.waiting_node : 'MAIN',
          window:progress.waiting_window === 255 ? '?' : String(progress.waiting_window),seconds:String(Math.floor((progress.waiting_ms ?? 0)/1000))})}
        {(progress.waiting_initiator ?? 255)<5 && (progress.waiting_reflector ?? 255)<5 &&
          ' (' + [progress.waiting_initiator,progress.waiting_reflector].map(id=>id?'G'+id:'MAIN').join(' -> ') + ')'}
        {progress.waiting_reason === 'unreadable' && ' '+t('workflow.ranging.unreadable')}
        {progress.waiting_reason === 'stalled' && ' '+t('workflow.ranging.stalled')}
      </p>}
      {value?.radio === 'pending' && <p role="status" className="workflow-ranging-wifi">{t('workflow.ranging.wifi_pending')}</p>}
      {value?.radio === 'off' && <p role="status" className="workflow-ranging-wifi">{t('workflow.ranging.wifi_off')}</p>}
      {value?.radio_resume_failed && <p role="alert" className="workflow-ranging-wifi">{t('workflow.ranging.wifi_resume_failed')}</p>}
      {!value?.radio_resume_failed && value?.radio === 'resuming' && <p role="status" className="workflow-ranging-wifi">{t('workflow.ranging.wifi_back')}</p>}
      {progress?.complete === true && <p role="status">{t(progress.partial
        ? 'workflow.ranging.partial' : progress.success ? 'workflow.ranging.success' : 'workflow.ranging.failed')}</p>}
      <p>{progressLabel}{!coverage && percent !== null && <>: {workflowNumberText(done, locale)} / {workflowNumberText(total, locale)}</>}
        {percent !== null && ` (${formatPercent(locale, percent / 100)})`}</p>
      <progress max={100} value={percent ?? undefined} aria-label={progressLabel} />
      {directions && <>
        {lost !== 0 && <p role="status">{t('workflow.ranging.recover', {
          lost: String(count(lost)), saved: String(count(lost & measured)),
        })}</p>}
        {live !== 0 && <dl className="workflow-direction-live" aria-live="polite"><dt>{t('workflow.ranging.live')}</dt>
          <dd>{directions.filter((_, i) => live & (1 << i)).map(id => nodeName(id >>> 8) + ' → ' + nodeName(id & 255)).join(', ')}</dd>
        </dl>}
      </>}
      {progress?.active && summary.total > 0 && <>
        <p className="workflow-live-summary">{t('workflow.ranging.pairs_valid', {
          valid: workflowNumberText(summary.valid, locale), total: workflowNumberText(summary.total, locale),
        })}</p>
        <LiveRangingPairs progress={progress} />
      </>}
      {directions && <details className="workflow-direction-list">
        <summary>{t('workflow.ranging.details')} · {t('workflow.ranging.queued')} {count(~(measured | live | attempted))}</summary>
        <dl>
          {groups.map(([label, mask]) => {
            const items = directions.filter((_, i) => mask & (1 << i));
            return items.length ? <div key={label}>
              <dt>{label} ({items.length})</dt>
              <dd>{items.map(id => nodeName(id >>> 8) + ' → ' + nodeName(id & 255)).join(', ')}</dd>
            </div> : null;
          })}
        </dl>
      </details>}
      {!progress?.active && (residual ?? Infinity) < 2147483647 && <p>{t('workflow.ranging.residual')}: {cmText(residual, locale, 'nearest')}</p>}
      {coverage && summary.failed.length > 0 && (
          <p role="status" className="workflow-ranging-summary" data-valid-pairs={summary.valid} data-total-pairs={summary.total}>
            {t('workflow.ranging.pairs_failed', { pairs: summary.failed.map((pair) => `${nodeName(pair.a)}\u2013${nodeName(pair.b)}`).join(', ') })}
          </p>
      )}
      {!progress?.active && pairs.map((pair, index) => {
        const layoutMm = layoutPairs[pair.node_a*10+pair.node_b];
        return <div className="workflow-pair-result" data-pair-state={pair.state !== 'valid' ? 'error' : isWeakRanging(pair) ? 'weak' : 'good'}
          key={`${pair.node_a}-${pair.node_b}-${index}`}><p>
          {t('workflow.ranging.pair_distance', { a: nodeName(pair.node_a), b: nodeName(pair.node_b) })}:{' '}
          {pair.state === 'cable_exceeded'
            ? `${cmText(pair.distance_mm, locale, 'nearest')} \u2014 ${t('workflow.ranging.cable_exceeded')}`
            : pair.state === 'valid' && pair.distance_mm >= 0
              ? cmText(pair.distance_mm, locale, 'nearest') : t('workflow.ranging.pair_unavailable')}
          {layoutMm != null && ' XYZ '+layoutMm+' mm'}
          {pair.manual === true && ` (${t('workflow.distance.manual')})`}
        </p>
        {(() => {
          const diagnostics = rangingPairDiagnostics(pair);
          if (diagnostics === null) return null;
          const side = (entry: typeof diagnostics.forward): string => entry === null
            ? t('workflow.ranging.pair_diag_none')
            : t('workflow.ranging.pair_diag_side', {
              distance: cmText(entry.mm, locale, 'nearest'),
              accepted: workflowNumberText(entry.accepted, locale),
              samples: workflowNumberText(entry.samples, locale),
            });
          return (
            <>
              {diagnostics.cause !== null && (
                <p className="workflow-ranging-quality" data-pair-cause={diagnostics.cause}>
                  {t('workflow.ranging.pair_cause_label')}: {t(`workflow.ranging.pair_cause.${diagnostics.cause}` as I18nKey)}
                </p>
              )}
              {(diagnostics.forward !== null || diagnostics.reverse !== null) && (
                <p className="workflow-ranging-quality workflow-ranging-diag">
                  {t('workflow.ranging.pair_diag', {
                    a: nodeName(pair.node_a), b: nodeName(pair.node_b), forward: side(diagnostics.forward), reverse: side(diagnostics.reverse),
                  })}
                </p>
              )}
            </>
          );
        })()}
        {rangingPairQualityNotes(pair).map((note) => (
          <p key={note.key} className="workflow-ranging-quality">
            {note.key === 'workflow.ranging.pair_disagreement'
              ? t(note.key, { value: cmText(note.value, locale, 'nearest') })
              : note.key === 'workflow.ranging.pair_failed_attempts'
                ? t(note.key, { count: workflowNumberText(note.count, locale) })
                : t(note.key)}
          </p>
        ))}
        {workflow?.step === 'RANGING_RESULT' && progress?.complete === true &&
          workflow.allowed_actions.some(action => action.toUpperCase() === 'SET_DISTANCE') &&
          Number.isSafeInteger(progress.started_at_ms) && Number.isSafeInteger(progress.updated_at_ms) && (
          <ManualDistanceForm
            layoutMm={layoutMm}
            pair={pair} generation={workflow.generation} startedAtMs={progress.started_at_ms!}
            updatedAtMs={progress.updated_at_ms!} onSaved={onSaved} onRefresh={onRefresh} />
        )}
        </div>;
      })}
      {failureReason !== '' && <p role="alert">{t('workflow.ranging.failure_reason')}: {rangingReasonLabel(failureReason, t)}</p>}
      {!progress?.active && (geometry?.nodes ?? []).map((node, index) => {
        const uncertainty = rangingUncertaintyMm(node.uncertainty_mm);
        if (node.node_id === 0 || !node.solved || uncertainty === null) return null;
        return (
          <p key={`${node.node_id}-${index}`}>
            {t('workflow.ranging.remote_sigma', { number: workflowNumberText(node.node_id, locale) })}:{' '}
            {cmText(uncertainty, locale, 'nearest')}
          </p>
        );
      })}
    </div>
  );
}

function RecordingSection({ value }: { value: Extract<WorkflowBodySection, { kind: 'recording' }>['value'] }) {
  const { locale } = useLocale();
  const t = useT();
  const recording = value?.recording;
  const state = recording?.state?.toLowerCase() ?? '';
  const stateKeys: Record<string, I18nKey> = {
    idle: 'workflow.state.idle',
    recording: 'workflow.state.recording',
    stopping: 'workflow.state.stopping',
    error: 'workflow.state.failed',
  };
  const stateKey = stateKeys[state];
  const objectId = value?.workflow?.object_id || null;
  const sessionId = value?.workflow?.session_id || recording?.session_id;
  const elapsed = formatDuration(recording?.recording_ms || value?.measurement?.recording_ms);
  const key = recording?.running && objectId && sessionId && value?.workflow?.has_scan ? `${objectId}/${sessionId}` : null;
  const [volumeRead, setVolumeRead] = useState<{ key: string; state: SearchVolumeState } | null>(null);
  const volumeState: SearchVolumeState = volumeRead !== null && volumeRead.key === key ? volumeRead.state : { kind: 'loading' };

  useEffect(() => {
    if (!key || !objectId || !sessionId) return undefined;
    let cancelled = false;
    void retryPreemptedRead(() => fetchSessionSearchVolume(objectId, sessionId)).then((volume) => {
      if (!cancelled) setVolumeRead({ key, state: { kind: 'read', volume } });
    }).catch((reason: unknown) => {
      if (!cancelled) setVolumeRead({ key, state: { kind: 'failed', error: String(reason) } });
    });
    return () => { cancelled = true; };
  }, [key, objectId, sessionId]);

  if (value?.measurement?.state === 'STARTING' || (!recording?.running && (!state || state === 'idle')))
    return <p role="status">{t('calc.job_starting')}</p>;

  return (
    <div>
      <p>{t('workflow.recording.live_status')}: {stateKey ? t(stateKey) : WORKFLOW_UNKNOWN}</p>
      <p>{t('workflow.recording.samples')}: {workflowNumberText(recording?.samples_written, locale)}</p>
      {sessionId && <p>{t('workflow.recording.session')}: {sessionId}</p>}
      <p>{t('objects.elapsed')}: {elapsed}{recording?.sample_rate_hz ? ' / '+recording.sample_rate_hz+' Hz' : ''}</p>
      {key !== null && (
        <section aria-label={t('scan.search.heading')}>
          <p><strong>{t('scan.search.heading')}</strong></p>
          <SearchVolumeProjection state={volumeState} />
          <p role={searchVolumeIsProblem(volumeState) ? 'alert' : 'status'}>{searchVolumeTexts(volumeState, locale).join(' ')}</p>
        </section>
      )}
    </div>
  );
}

function SensorPreflight({ status }: { status: DeviceStatus | null }) {
  const t = useT();
  const { locale } = useLocale();
  const healthText = (current: boolean, valid: boolean, fault = false): string => t(
    !current ? 'workflow.preflight.unavailable'
      : fault ? 'workflow.preflight.error'
        : valid ? 'workflow.preflight.ready' : 'workflow.preflight.unavailable',
  );
  const rail = status?.power?.channels?.find((channel) => channel.id === 3);
  const adc = status?.hardware?.modules.find((module) => module.id === 'ad7606');
  // In the PB2 split the converter is wired to the PocketBeagle: its preview stream is the only evidence.
  const preview = status?.acquisition?.preview;
  const pb2Adc = preview?.source === 'PB2' ? preview.state : undefined;
  return (
    <div className="workflow-node-list">
      <p>{t('workflow.preflight.main', {
        barometer: healthText(status?.main !== undefined,
          status?.main?.sensor_valid?.bmp280 === true,
          // A barometer not sampled yet is not an error: the firmware says when it gave up on the sensor.
          status?.main?.height_reference?.state === 'sensor_invalid'),
        power: healthText(status?.power?.stale !== true, status?.power?.valid === true),
        rail: rail?.valid === true && rail.stale !== true
          ? `${formatNumber(locale, rail.voltage_v, { maximumFractionDigits: 2 })} V${
            rail.overcurrent_latched === true || rail.overcurrent === 'critical'
              ? ` (${t('workflow.preflight.error')})` : ''}`
          : t('workflow.preflight.unavailable'),
        adc: pb2Adc !== undefined ? healthText(pb2Adc === 'live', true)
          : healthText(adc !== undefined && adc.state !== 'unknown', adc?.state === 'present',
            adc?.state === 'fault' || adc?.state === 'absent'),
      })}</p>
      {(status?.pods ?? []).map((pod) => {
        const health = pod.sensor_health;
        const connected = pod.node_link_status !== undefined
          ? ['CONNECTED', 'READY', 'MEASURING'].includes(pod.node_link_status)
          : ['READY', 'WARNING', 'ERROR'].includes(pod.state.toUpperCase());
        const current = connected && health?.current === true;
        return <p key={pod.id}>{t('workflow.preflight.node', {
          node: pod.id,
          link: healthText(connected, connected, pod.state === 'ERROR'),
          imu: healthText(current, health?.imu_valid === true, health?.imu_fault === true),
          barometer: healthText(current, health?.barometer_valid === true, health?.barometer_fault === true),
          calibration: t(current && health?.imu_calibrated === true && pod.height_reference?.state === 'valid'
            ? 'workflow.state.calibrated' : 'workflow.preflight.uncalibrated'),
        })}</p>;
      })}
    </div>
  );
}

function WorkflowSection({ layoutPairs, section, status, onRangingSaved, onRefresh }: {
  layoutPairs: LayoutPairs;
  section: WorkflowBodySection;
  status: DeviceStatus | null;
  onRangingSaved: (workflow: NonNullable<DeviceStatus['workflow']>) => void;
  onRefresh: () => Promise<boolean>;
}) {
  const { locale } = useLocale();
  const t = useT();
  switch (section.kind) {
    case 'object': return <p className="workflow-object-name">{section.name || WORKFLOW_UNKNOWN}</p>;
    case 'sensor_check': return (
      <div>
        <p>{t('workflow.sensor_check.connected')}: {workflowNumberText(section.connectedRemotes, locale)}</p>
        <p>{section.messageKey === null ? WORKFLOW_UNKNOWN : t(section.messageKey)}</p>
        <SensorPreflight status={status} />
      </div>
    );
    case 'calib_prep': return <p>{t('workflow.calib_prep.instruction')}</p>;
    case 'calibration': return (
      <Suspense fallback={<p role="status">{t('workflow.state.calibrating')}</p>}>
        <CalibrationSection value={section.value} />
      </Suspense>
    );
    case 'placement': return <PlacementSection value={section.value} />;
    case 'gps': {
      const messageKey = section.value.step === 'GPS_PENDING'
        ? 'workflow.gps.waiting'
        : section.value.gps_status === 'accepted' ? 'workflow.gps.accepted'
          : section.value.gps_status === 'skipped' ? 'workflow.gps.skipped'
            : section.value.gps_status === 'failed' ? 'workflow.gps.failed'
              : 'workflow.gps.choice';
      return <p role="status">{t(messageKey)}</p>;
    }
    case 'layout': return (
      <>
        <p role="status">{t(section.value.placement.all_stable ? 'workflow.layout.ready' : 'workflow.layout.waiting')}</p>
        {section.value.placement.all_stable && <p className="workflow-layout-wifi">{t('workflow.layout.wifi_choice')}</p>}
      </>
    );
    case 'ranging': return (
      <>
        {status?.workflow?.step === 'RANGING' && <p role="status">{t('workflow.ranging.wait')}</p>}
        {status?.workflow?.step !== 'RANGING' && status?.workflow?.layout_result !== null && status?.workflow?.layout_result !== undefined && (
          <p role="status">{t(status.workflow.layout_result ? 'workflow.layout.solved' : 'workflow.layout.unsolved')}</p>
        )}
        <RangingSection layoutPairs={layoutPairs} value={section.value} workflowReason={status?.workflow?.layout_reason}
          workflow={status?.workflow} onSaved={onRangingSaved} onRefresh={onRefresh} />
      </>
    );
    case 'scan': return (
      <p role="status">{t(section.scanning
        ? section.value.scan_upload_status === 'verified' ? 'workflow.scan.saved' : 'workflow.scan.phone'
        : section.value.has_scan === true ? 'workflow.scan.choice_have_scan' : 'workflow.scan.choice')}</p>
    );
    case 'record_ready': return <p>{t('workflow.record_ready.instruction')}</p>;
    case 'recording': return <RecordingSection value={section.value} />;
    case 'stopped': return (
      <div>
        <RecordingSection value={status} />
        <p>{t('workflow.stopped.instruction')}</p>
      </div>
    );
    case 'stopping': return <p>{t('workflow.stopping.instruction')}</p>;
    case 'record_error': return <p role="alert">{t('workflow.record_error.instruction')} {section.reason}</p>;
    case 'calculating': return (
      <div>
        <p>{t('workflow.calculating.progress')}: {workflowNumberText(section.progress, locale)}{section.progress === null ? '' : '%'}</p>
        <progress max={100} value={section.progress ?? undefined} aria-label={t('workflow.calculating.progress')} />
      </div>
    );
    case 'result': {
      const objectId = status?.workflow?.object_id ?? null;
      const sessionId = status?.workflow?.session_id ?? null;
      const showScan = status?.workflow?.has_scan && !scannerStorageActionsDisabled(status);
      return (
      <div>
        <p>{t(section.success ? 'workflow.result.success' : resultFailureKey(section.calculationClass))}</p>
        {section.identicalChannels && (
          <p role="alert" data-testid="channels-identical">
            {t('workflow.result.channels_identical', { channels: section.identicalChannels })}
          </p>
        )}
        {section.silentChannels && (
          <p role="alert" data-testid="channels-silent">
            {t('workflow.result.channels_silent', { channels: section.silentChannels })}
          </p>
        )}
        {section.reason?.trim() && <p>{t('workflow.result.reason')}: {section.reason}</p>}
        {section.success && (
          <Suspense fallback={<p role="status">{t('workflow.result.loading')}</p>}>
            <WorkflowResultViewer key={status?.workflow?.generation} objectId={objectId} sessionId={sessionId}
              {...(showScan && objectId && sessionId ? {
                renderScan: (listing, fallback) => <WorkflowScanView objectId={objectId} sessionId={sessionId}
                  finished {...(listing ? {listing} : {})} fallback={fallback} />,
              } : {})}
            />
          </Suspense>
        )}
      </div>
    );
    }
    case 'geometry': return status?.workflow?.step === 'SCAN_REVIEW' && !status.workflow.layout
      ? <p role="status">{t('workflow.layout.waiting')}</p> : null;
    case 'idle': return <p>{t('workflow.idle.instruction')}</p>;
    case 'unknown': return <p>{WORKFLOW_UNKNOWN}</p>;
  }
}

function ActionButton({ action, pending, deleteArmed, onClick }: {
  action: WorkflowViewAction;
  pending: boolean;
  deleteArmed: boolean;
  onClick: () => void;
}) {
  const t = useT();
  const key = action.command.toUpperCase() === 'DELETE_RECORDING' && deleteArmed
    ? 'workflow.delete_confirm.button'
    : action.labelKey;
  return (
    <button
      type="button"
      data-command={action.command}
      className={action.back || !action.primary ? 'secondary' : undefined}
      disabled={pending || action.disabled === true}
      aria-disabled={action.disabled === true ? true : undefined}
      onClick={onClick}
    >{t(key)}</button>
  );
}

export default function WorkflowPanel({
  status,
  statusStale,
  objectName,
  sendCommand,
  onRefreshStatus,
  onWorkflowUpdate,
  onOpenScanner,
  onStartFreshScan,
  scanLaunchLoading = false,
  scanLaunchPending = false,
  scanLaunchError = null,
  onReloadPage,
  onAcquisition,
  onSampleRate,
  onOpenRecordings,
}: Props) {
  const t = useT();
  const workflow = status?.workflow;
  const { locale } = useLocale();
  // With the layout editor shown, its history lists these distances with "apply".
  const editorShown = !!workflow?.layout && workflow.allowed_actions.includes('CONFIRM_LAYOUT');
  const previousPairs = !editorShown && workflow?.step === 'LAYOUT_READY' && workflow.reason === 'ranging_geometry_changed' &&
    status?.ranging?.available && status.ranging.progress?.complete && !status.ranging.progress.active
    ? status.ranging.progress.pairs?.filter(pair => pair.state === 'valid' && pair.distance_mm > 0) : undefined;
  const scope = JSON.stringify([workflow?.object_id, workflow?.step, workflow?.generation,
    workflow?.layout?.saved_revision, status?.ranging?.progress?.started_at_ms]);
  // Returning to the same object and revision starts a new visit.
  const scanVisit = useRef(0);
  const [draftPairs, setDraftPairs] = useState<LayoutPairs>({});
  const model = workflowViewModel(status, objectName);
  const [pendingCommand, setPendingCommand] = useState<string | null>(null);
  useLayoutEffect(() => {
    setPendingCommand(current => current === 'SCAN_START' ? null : current);
    return () => { scanVisit.current++; };
  }, [scope]);
  const [deleteArmed, setDeleteArmed] = useState(false);
  const [notice, setNotice] = useState<'workflow.state_changed' | 'workflow.gps.failed' | null>(null);
  const [error, setError] = useState<string | null>(null);
  const [gpsRetry, setGpsRetry] = useState<{generation:number; objectId?:string|null; location:PhoneLocationInput} | null>(null);
  const gpsCaptureGenerationRef = useRef<number | null>(null);
  const [reconcile, setReconcile] = useState<{
    command: string; generation: number; objectId?: string | null; sessionId?: string | null;
  } | null>(null);
  useEffect(() => {
    if (!reconcile || !workflow) return;
    if (workflow.object_id !== reconcile.objectId) {
      setReconcile(null);
      return;
    }
    if (workflow.generation <= reconcile.generation) return;
    // START clears session_id until the recorder assigns it. Only the immediate
    // RECORDING -> [STOPPING ->] STOPPED transitions can fill that missing ID.
    const sameRecording = reconcile.sessionId
      ? workflow.session_id === reconcile.sessionId
      : !!reconcile.objectId && workflow.generation - reconcile.generation <= 2 &&
        (workflow.step === 'STOPPING' || !!workflow.session_id);
    const confirmed = reconcile.command === 'STOP_RECORDING'
      ? sameRecording && (workflow.step === 'STOPPING' || workflow.step === 'STOPPED')
      : workflow.gps_status === 'accepted' ||
        (reconcile.command === 'REQUEST_GPS' && workflow.step === 'GPS_PENDING');
    if (confirmed) {
      setNotice(null);
      setError(null);
      setGpsRetry(null);
    } else if (reconcile.command === 'GPS_ACCEPT' && workflow.gps_status !== 'accepted') {
      setNotice('workflow.state_changed');
    }
    setReconcile(null);
  }, [workflow, reconcile]);
  const [showLive, setShowLive] = useState(false);
  const pb2 = status?.acquisition?.preview?.source === 'PB2';
  // Live preview is offered after ranging to avoid interference with calibration.
  const liveStep = workflow !== undefined && (workflow.step === 'RANGING_RESULT'
    || (pb2 && workflow.step === 'SENSOR_CHECK'));
  const showLiveRef = useRef(false);
  const onAcquisitionRef = useRef(onAcquisition);
  useEffect(() => {
    showLiveRef.current = showLive && !pb2;
    onAcquisitionRef.current = onAcquisition;
  });
  // The preview belongs to the live steps: leaving them (or the panel) must release the acquisition lease,
  // otherwise the AD7606 keeps running through ranging and recording setup.
  useEffect(() => {
    if (liveStep) return;
    setShowLive(false);
    if (showLiveRef.current) void onAcquisitionRef.current?.(false);
  }, [liveStep]);
  useEffect(() => () => {
    if (showLiveRef.current) void onAcquisitionRef.current?.(false);
  }, []);
  const toggleLive = async (): Promise<void> => {
    if (onAcquisition === undefined) return;
    if (pb2) {
      setShowLive(open => !open);
      return;
    }
    if (showLive) {
      setShowLive(false);
      await onAcquisition(false);
      return;
    }
    setShowLive(true);
    if (status?.acquisition.running !== true) await onAcquisition(true);
  };

  useEffect(() => {
    if (!model.actions.some((action) => action.command.toUpperCase() === 'DELETE_RECORDING')) {
      setDeleteArmed(false);
    }
  }, [model.actions]);

  // A 409 refresh changes the step before the operator can read the notice.
  useEffect(() => setNotice(null), [workflow?.object_id]);
  useEffect(() => {
    setNotice(current => current === 'workflow.gps.failed' ? null : current);
  }, [workflow?.step]);

  const handleCommandResult = (result: WorkflowCommandResult, command: string, generation: number): boolean => {
    setDeleteArmed(false);
    setReconcile(null);
    if (result.ok) {
      onWorkflowUpdate(result.workflow);
      setNotice(null);
      setError(null);
      return true;
    }
    if (['REQUEST_GPS', 'GPS_ACCEPT', 'STOP_RECORDING'].includes(command) && result.reason !== 'error') {
      setReconcile({command, generation, objectId: workflow?.object_id, sessionId: workflow?.session_id});
    }
    if (result.reason === 'stale' || result.reason === 'not_allowed') {
      void onRefreshStatus();
      // A second client may already have supplied GPS for this generation.
      if (command !== 'GPS_ACCEPT') setNotice('workflow.state_changed');
    } else if (result.reason === 'unknown_outcome') {
      void onRefreshStatus();
      setError(t('api.error_control_outcome_unknown'));
    } else if (result.reason === 'error') {
      setError(result.message === 'invalid_response' ? t('workflow.command.invalid_response') : result.message);
    }
    return false;
  };

  const captureAndAcceptGps = async (generation: number, fix: Promise<PhoneLocationInput>): Promise<void> => {
    const location = await fix.catch(() => undefined);
    try {
      const result = location ? await sendCommand('GPS_ACCEPT', generation, location)
        : await sendCommand('GPS_CAPTURE_FAILED', generation);
      if (location && !result.ok && result.reason === 'not_allowed') {
        setGpsRetry({generation, objectId:workflow?.object_id, location});
        setError(t('console.error.phone_gps_not_saved'));
        void onRefreshStatus();
      } else if (handleCommandResult(result, location ? 'GPS_ACCEPT' : 'GPS_CAPTURE_FAILED', generation) && !location) setNotice('workflow.gps.failed');
    } catch (reason) {
      setError(reason instanceof Error ? reason.message : String(reason));
    }
  };

  useEffect(() => {
    if (pendingCommand === 'REQUEST_GPS') return;
    if (workflow?.step !== 'GPS_PENDING' || workflow.gps_status !== 'pending' ||
        !Number.isSafeInteger(workflow.generation) || gpsCaptureGenerationRef.current === workflow.generation) {
      return;
    }
    if (typeof navigator === 'undefined' || !('geolocation' in navigator)) return;
    gpsCaptureGenerationRef.current = workflow.generation;
    void captureAndAcceptGps(workflow.generation, capturePhoneLocation());
  }, [workflow?.generation, workflow?.gps_status, workflow?.step, pendingCommand]);

  const sessions = status?.recording_sessions;
  const session = sessions?.object_id === workflow?.object_id
    ? sessions?.sessions.find((entry) => entry.session_id === workflow?.session_id)
    : undefined;
  const rate = workflow?.session_sample_rate_hz || session?.sample_rate_hz;
  const limit = workflow?.esp32_analysis_max_rate_hz ?? session?.esp32_analysis_max_rate_hz;
  const [phoneBusy, setPhoneBusy] = useState(false);
  const pb2Available = (workflow?.pb2_archive_available ?? session?.pb2_archive_available) === true;
  const usePb2 = pb2Available || (workflow?.pb2_archive_required ?? session?.pb2_archive_required) === true;
  const pb2Action = usePb2 ? model.actions.find(action => action.command.toUpperCase() === 'CALCULATE_SOURCES') : undefined;
  const rateBlocked = !usePb2 && rate !== undefined && limit !== undefined && rate > limit;
  const cannotCalculate = (action: WorkflowViewAction) => (rateBlocked || (usePb2 && !pb2Available) || phoneBusy) && action.command.toUpperCase() === 'CALCULATE_SOURCES';

  const runAction = async (action: WorkflowViewAction): Promise<void> => {
    if (cannotCalculate(action)) return;
    const command = action.command.toUpperCase();
    if (command === 'DELETE_RECORDING' && !deleteArmed) {
      setDeleteArmed(true);
      return;
    }
    if (workflow === undefined || !Number.isSafeInteger(workflow.generation)) return;
    /* Back from "ready to record" with a scan saved goes to the scan (its result and Continue), not to the question "start a 3D scan?" (phone run 2026-11-22). */
    if (command === 'BACK' && workflow.step === 'RECORD_READY' && !workflow.layout && workflow.has_scan === true && workflow.object_id) {
      onOpenScanner(workflow.object_id, null);
      return;
    }

    // A saved scan opens a preview. Reserve the camera only on Scan again.
    const reopen = command === 'SCAN_START';
    const visit = scanVisit.current;
    if (reopen) {
      if (!workflow.object_id) return;
      if (!workflow.has_scan) return onStartFreshScan?.(workflow.object_id, null, workflow.generation);
      if (!workflow.layout) return onOpenScanner(workflow.object_id, null);
    }

    setPendingCommand(action.command);
    setError(null);
    const requestsGps = command === 'REQUEST_GPS';
    const gpsFix = requestsGps
      ? capturePhoneLocation()
      : undefined;
    // Observe early denial while the command is pending; the original rejection still reaches the GPS failure path.
    if (gpsFix !== undefined) void gpsFix.catch(() => undefined);
    try {
      const result = await sendCommand(action.command, workflow.generation);
      if (reopen && scanVisit.current !== visit) return;
      if (reopen && result.ok && workflow.object_id) {
        if (!confirmsScanStart(result.workflow, workflow.object_id, workflow.generation)) {
          setNotice('workflow.state_changed');
          void onRefreshStatus();
          return;
        }
        onWorkflowUpdate(result.workflow);
        onOpenScanner(workflow.object_id, null);
        return;
      }
      if (handleCommandResult(result, action.command, workflow.generation) && gpsFix && result.ok && result.workflow.step === 'GPS_PENDING') {
        gpsCaptureGenerationRef.current = result.workflow.generation;
        void captureAndAcceptGps(result.workflow.generation, gpsFix);
      }
    } catch (reason) {
      if (reopen && scanVisit.current !== visit) return;
      setDeleteArmed(false);
      setError(reason instanceof Error ? reason.message : String(reason));
    } finally {
      if (!reopen || scanVisit.current === visit) setPendingCommand(null);
    }
  };

  const showScanButton = workflow?.has_scan === true && !scannerStorageActionsDisabled(status) && (
    workflow.step === 'SCAN_REVIEW' || workflow.step === 'SCAN_CHOICE' || workflow.step === 'RECORD_READY' || workflow.step === 'STOPPED' ||
    (workflow.step === 'RESULT' && model.sections.some((section) => section.kind === 'result' && section.success))
  );
  const scanObjectId = workflow?.object_id ?? null;
  const scanSessionId = workflow?.session_id ?? null;

  return (
    <section className="console-page workflow-page">
      <article className="console-card">
        <div className="card-heading">
          <div>
            <h1>{objectName?.trim() || WORKFLOW_UNKNOWN}</h1>
          </div>
          <h2>{t(model.titleKey)}</h2>
        </div>
        {gpsRetry && workflow?.step === 'GPS_PENDING' && workflow.gps_status === 'pending' &&
          workflow.generation === gpsRetry.generation && workflow.object_id === gpsRetry.objectId &&
          <button type="button" disabled={pendingCommand !== null} onClick={() => {
            setGpsRetry(null);
            setError(null);
            void captureAndAcceptGps(gpsRetry.generation, Promise.resolve(gpsRetry.location));
          }}>{t('workflow.action.retry')}</button>}
        {!!previousPairs?.length && <section className="workflow-ranging">
          <h3>{t('workflow.ranging.previous')}</h3>
          <p>{t('workflow.ranging.previous_note')}</p>
          {previousPairs.map(pair => <p key={pair.node_a + '-' + pair.node_b}>
            {t('workflow.ranging.pair_distance', { a: nodeName(pair.node_a), b: nodeName(pair.node_b) })}{' '}
            {formatDistance(locale, pair.distance_mm / 1000, 3)}
          </p>)}
        </section>}
        {notice !== null && <p className="console-alert" role="status">{t(notice)}</p>}
        {error !== null && <p className="console-error" role="alert">{t('workflow.command_failed', { error })}</p>}
        {scanLaunchError !== null && <p className="console-error" role="alert">{scanLaunchError}</p>}
        {onReloadPage && <button type="button" onClick={onReloadPage}>{t('console.scanner.reload_page')}</button>}
        {scanLaunchPending && <p role="status">{t('xr.starting_ar')}</p>}
          {onOpenRecordings !== undefined && workflow?.object_id &&
            (workflow.step === 'STOPPED' || workflow.step === 'RESULT') && (
            <button
              type="button"
              className="secondary"
              data-command="OPEN_RECORDINGS"
              onClick={() => { onOpenRecordings(workflow.object_id!, workflow.session_id ?? null); }}
            >{t('workflow.open_recordings')}</button>
          )}
        {status && workflow && (workflow.layout || workflow.step === 'RANGING_RESULT' || workflow.step === 'LAYOUT_READY') && (
          <Suspense fallback={null}>
            <GeometrySection key={scope} status={status} stale={statusStale}
              onPairs={setDraftPairs} onSaved={onWorkflowUpdate} onRefresh={onRefreshStatus} />
          </Suspense>
        )}
        {model.sections.map((section, index) => (
          <WorkflowSection layoutPairs={draftPairs} key={section.kind==='ranging' ? scope : section.kind+index} section={section} status={status}
            onRangingSaved={onWorkflowUpdate} onRefresh={onRefreshStatus} />
        ))}
        {pb2Action && (
          <>
            <div className="console-actions">
              <ActionButton action={{...pb2Action, primary:true, labelKey:'workflow.pb2.calculate'}}
                pending={cannotCalculate(pb2Action) || pendingCommand !== null}
                deleteArmed={false} onClick={() => { void runAction(pb2Action); }} />
            </div>
            {pb2Available && <p>{t('workflow.pb2.description')}</p>}
          </>
        )}
        {workflow?.step === 'STOPPED' && (
          <>
            {usePb2 && !pb2Available && <p role="status">{t('workflow.pb2.unavailable')}</p>}
            <PhoneCalculation key={workflow.session_id}
              objectId={workflow.object_id ?? null}
              sessionId={workflow.session_id ?? null}
              settingsReady={workflow.calc_settings_ready !== false && pendingCommand === null}
              backup={usePb2} onRunningChange={setPhoneBusy}
            />
          </>
        )}
        {workflow?.step === 'CALIB_RESULT' && workflow.allowed_actions.some((a) => a.toUpperCase() === 'PLACE_SENSORS') && (
          <p>{t('workflow.calib_result.next')}</p>
        )}
        {(workflow?.step === 'STOPPED' || workflow?.step === 'RECORD_READY') && workflow.object_id && (
          <>
            {workflow.calc_settings_ready !== true && (
              <p>{t('workflow.material.choose_hint')}</p>
            )}
            <MaterialSettingsForm
              objectId={workflow.object_id}
              ready={workflow.calc_settings_ready === true}
              onSaved={onRefreshStatus}
            />
          </>
        )}
        {workflow?.has_scan === true && workflow.object_id && SCAN_VIEW_STEPS.has(workflow.step) && !scannerStorageActionsDisabled(status) &&
          !model.sections.some(section => section.kind === 'result' && section.success && workflow.session_id) && (
          <WorkflowScanView key={workflow.generation}
            objectId={workflow.object_id}
            sessionId={STAGED_SCAN_STEPS.has(workflow.step) ? null : workflow.session_id ?? null}
            finished={workflow.step === 'STOPPED' || workflow.step === 'RESULT'}
          />
        )}
        {deleteArmed && <p role="alert">{t('workflow.delete_confirm.prompt')}</p>}
        {liveStep && onAcquisition !== undefined && showLive && (
          pb2 || status?.acquisition.running === true
            ? (
              <Suspense fallback={<p>{t('workflow.live.starting')}</p>}>
                <LiveSeismicPanel preview={status?.acquisition?.preview} nodeLinks={status?.node_links} statusStale={statusStale} />
              </Suspense>
            )
            : <p role="status">{t('workflow.live.starting')}</p>
        )}
        {liveStep && onAcquisition !== undefined && <p>{t('workflow.live.hint')}</p>}
        {workflow?.step === 'RECORD_READY' && onSampleRate !== undefined && (
          <SampleRateSelect
            acquisition={status?.acquisition}
            busy={pendingCommand !== null}
            locked={status?.acquisition.running === true}
            onSelect={(hz) => { void onSampleRate(hz); }}
          />
        )}
        {workflow?.step === 'STOPPED' && status?.measurement?.stopped_by_limit === true && (
          <p className="console-alert warning" role="status">{t('objects.rate_stopped_by_limit')}</p>
        )}
        {rateBlocked && (workflow?.step === 'STOPPED' || model.actions.some(cannotCalculate)) && (
          <p role="status">{t('calc.esp32_rate_limit', { rate, limit })}</p>
        )}
        <div className="console-actions" aria-busy={pendingCommand !== null}>
          {model.actions.filter(action => action !== pb2Action).map((action) => (
            <ActionButton
              key={action.command}
              action={action}
              pending={phoneBusy || cannotCalculate(action) || pendingCommand !== null || scanLaunchPending || (action.command === 'SCAN_START' && workflow?.has_scan !== true && (scanLaunchLoading || onStartFreshScan === undefined))}
              deleteArmed={deleteArmed}
              onClick={() => { void runAction(action); }}
            />
          ))}
          {liveStep && onAcquisition !== undefined && (
            <button
              type="button"
              className="secondary"
              data-command="LIVE_SIGNALS"
              onClick={() => { void toggleLive(); }}
            >{t(showLive ? 'workflow.live.hide' : 'workflow.live.show')}</button>
          )}
          {showScanButton && (
            <button
              type="button"
              className="secondary"
              disabled={scanObjectId === null}
              onClick={() => {
                /* A staged scan (no recording yet) has no session id: the scanner opens it as `null`, exactly as the viewer above reads it. */
                if (scanObjectId !== null) onOpenScanner(scanObjectId, workflow !== null && STAGED_SCAN_STEPS.has(workflow.step) ? null : scanSessionId);
              }}
            >{t('workflow.open_3d')}</button>
          )}
        </div>
      </article>
    </section>
  );
}
