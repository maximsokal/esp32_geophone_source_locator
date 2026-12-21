import PlanarSourceNotice from '../objects/PlanarSourceNotice';
import { currentAttempt, primaryResult } from '../../domain/currentLocalization';
import { watchLocalization } from '../../domain/localizationUpdate';
import { buildLocalizationOverlay, classifyRunCurrency, isConstrainedMethod, dimensionalityLabel } from '../../domain/localizationOverlay';
import { lazy, Suspense, useEffect, useMemo, useState, type ReactNode } from 'react';
import { ViewportFailureBoundary } from '../../components/ViewportFailureBoundary';
import {
  fetchDeviceStatus,
  fetchScanInfo,
  fetchLocalizationRuns,
  isRequestCancellation,
  retryPreemptedRead,
} from '../../api/deviceApi';
import type { LocalizationRunListing, LocalizationRun, LocalizationSessionPodGeometry } from '../../api/deviceApi';
import type { SavedSeismicSnapshot } from '../../domain/device';
import { fetchResultSegment, resultViewSourceDistances } from '../../domain/resultSegment';
import { useLocale, useT } from '../../i18n';
import { formatDistance, formatNumber } from '../../i18n/format';
import { materialNameKey } from '../objects/material';
import { envelopePolylinePoints } from '../seismic/savedWaveform';
import { WORKFLOW_UNKNOWN } from './workflowViewModel';

const ResultScene = lazy(() => import('../objects/LocalizationOverlayScene'));

interface ResultData {
  listing?: LocalizationRunListing;
  primary?: LocalizationRun;
  methods?: LocalizationRun[];
  partial: boolean;
  snapshot: SavedSeismicSnapshot | null | undefined;
  pods: LocalizationSessionPodGeometry[];
  distances: (number | null)[];
  material: string | null;
  method?: string;
}

interface Props {
  objectId: string | null;
  sessionId: string | null;
  renderScan?: (listing: LocalizationRunListing | undefined, fallback: ReactNode) => ReactNode;
}

export default function WorkflowResultViewer({ objectId, sessionId, renderScan }: Props) {
  const { locale } = useLocale();
  const t = useT();
  const [data, setData] = useState<ResultData | null>(null);
  const [loading, setLoading] = useState(true);
  const [failed, setFailed] = useState(false);

  const [revision, refresh] = useState(0);
  useEffect(() => watchLocalization(objectId, sessionId, () => refresh((value) => value + 1)), [objectId, sessionId]);
  useEffect(() => {
    let cancelled = false;
    setData(null);
    setFailed(false);
    setLoading(true);

    const load = async (): Promise<void> => {
      try {
        if (objectId === null || sessionId === null) {
          if (!cancelled) setData({ partial: false, snapshot: null, pods: [], distances: [], material: null });
          return;
        }
        const [status, listing] = await Promise.all([
          retryPreemptedRead(() => fetchDeviceStatus(false, objectId)).catch(() => null),
          retryPreemptedRead(() => fetchLocalizationRuns(objectId, sessionId)),
        ]);
        if (cancelled) return;
        const summary = status?.recording_sessions?.sessions.find((item) => item.session_id === sessionId);
        const attempt = currentAttempt(listing, objectId, sessionId);
        const pick = attempt.picks[0];
        const scan = attempt.runs.some((item) => isConstrainedMethod(item.method_name))
          ? await fetchScanInfo(objectId, sessionId).catch(() => null) : null;
        if (cancelled) return;
        const current = attempt.runs.filter((item) => {
          const currency = classifyRunCurrency(item, scan?.present ? scan.id ?? null : null);
          return currency === 'current' || currency === 'unconstrained';
        });
        const run = primaryResult(current);
        const distances = run?.source_position === undefined
          ? []
          : resultViewSourceDistances(run.source_position, listing.geometry.pods, run.dimensionality === 'planar_2d');
        const result: ResultData = {
          listing, partial: listing.partial_error, pods: listing.geometry.pods,
          distances, material: run?.material ?? null, snapshot: undefined,
          methods: current.filter((item) => item.kind === 'individual_method'),
          ...(run ? { primary: run, method: run.method_name + ' · ' + dimensionalityLabel(run.dimensionality, locale) } : {}),
        };
        // A PB2 waveform read can stall or fail independently of the saved solution.
        setData(result);
        setLoading(false);
        const segment = summary === undefined || pick === undefined
          ? null
          : await fetchResultSegment(
            objectId,
            sessionId,
            pick.channels,
            summary.sample_rate_hz,
            summary.samples_written,
          ).catch(() => null);
        if (!cancelled) setData({ ...result, snapshot: segment?.session ?? null });
      } catch (reason) {
        if (!cancelled && !isRequestCancellation(reason)) setFailed(true);
      } finally {
        if (!cancelled) setLoading(false);
      }
    };

    void load();
    return () => { cancelled = true; };
  }, [objectId, sessionId, revision, locale]);

  const model = useMemo(() => {
    if (!data?.primary || !data.listing) return null;
    const geometry = data.listing.geometry;
    const scene = buildLocalizationOverlay([data.primary], geometry, data.primary.method_name);
    if (!scene.sectors.length) return null;
    // MAIN defines the origin. The recording stores just the four remote pods.
    for (const sensor of scene.sensors) sensor.label = 'G' + sensor.pod;
    scene.sensors.unshift({ pod: 0, label: 'MAIN', position: { x_m: 0, y_m: 0, z_m: 0 } });
    return scene;
  }, [data?.listing, data?.primary]);

  const lines = useMemo(() => data?.snapshot === null || data?.snapshot === undefined
    ? []
    : [0, 1, 2, 3].map((channel) => envelopePolylinePoints(
      data.snapshot!.points,
      channel,
      720,
      120,
      data.snapshot!.start_timestamp_us,
      data.snapshot!.end_timestamp_us,
    )), [data]);

  if (loading) return <p role="status">{t('workflow.result.loading')}</p>;
  if (failed) return <><p role="alert">{t('workflow.result.load_failed')}</p>{renderScan?.(undefined, null)}</>;
  if (data === null) return <p>{WORKFLOW_UNKNOWN}</p>;

  const position = data.primary?.source_position;
  const scene = model && (
    <ViewportFailureBoundary diagnosticEvent="WORKFLOW_RESULT_RENDERER_FAILED"
      renderFailure={({message, retry}) => <div role="alert">{t('scan.renderer.failed', {error: message})}
        <button type="button" onClick={retry}>{t('workflow.action.retry')}</button></div>}>
      <Suspense fallback={<p role="status">{t('overlay.loading_3d')}</p>}>
        <div className="workflow-source-viewport"><ResultScene model={model} showLayout /></div>
      </Suspense>
    </ViewportFailureBoundary>
  );
  return (
    <div className="workflow-result-viewer">
      {data.partial && <div className="console-alert" role="alert">{t('calc.partial_listing_warning')}</div>}
      {data.method && <p>{data.method}</p>}
      {data.methods && data.methods.length > 0 && <p>{t('workflow.result.methods_solved', {
        solved: data.methods.filter(method => method.solved).length, total: data.methods.length,
      })}</p>}
      {position && <p>{t('overlay.source_estimates')} · {['X', 'Y', 'Z'].slice(0, data.primary?.dimensionality === 'planar_2d' ? 2 : 3)
        .map((axis, i) => axis + ' ' + formatDistance(locale, [position.x_m, position.y_m, position.z_m][i])).join(' · ')}</p>}
      <PlanarSourceNotice run={data.primary} picks={data.listing?.picks} />
      {renderScan ? renderScan(data.listing, scene) : scene}
      {data.material !== null && (
        <p>{t('workflow.material.run', { name: t(materialNameKey(data.material)) })}</p>
      )}
      <h3>{t('workflow.result.waveform')}</h3>
      {data.snapshot === undefined ? <p role="status">{t('workflow.result.loading')}</p> : data.snapshot === null
        ? <p>{t('workflow.result.waveform_unavailable')}</p>
        : <div className="saved-seismic-stack">
          {[0, 1, 2, 3].map((channel) => (
            <div className="saved-seismic-row" key={channel}>
              <strong>{t('workflow.result.channel', { number: formatNumber(locale, channel + 1) })}</strong>
              <svg viewBox="0 0 720 120" role="img" aria-label={t('workflow.result.channel', { number: channel + 1 })} preserveAspectRatio="none">
                <line x1="0" y1="60" x2="720" y2="60" className="seismic-zero" />
                <path d={lines[channel]?.min ?? ''} className={`saved-seismic-line saved-min channel-${channel + 1}`} />
                <path d={lines[channel]?.max ?? ''} className={`saved-seismic-line saved-max channel-${channel + 1}`} />
              </svg>
            </div>
          ))}
        </div>}
      <h3>{t('workflow.result.sensor_distances')}</h3>
      {data.pods.length === 0
        ? <p>{WORKFLOW_UNKNOWN}</p>
        : <ul>
          {data.pods.map((pod, index) => {
            const distance = data.distances[index];
            return (
              <li key={`${pod.pod}-${index}`}>
                {t('workflow.result.remote_distance', { number: pod.pod })}:{' '}
                {distance === null || distance === undefined ? WORKFLOW_UNKNOWN : formatDistance(locale, distance)}
              </li>
            );
          })}
        </ul>}
    </div>
  );
}
