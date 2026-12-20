import { currentAttempt } from '../../domain/currentLocalization';
import { watchLocalization } from '../../domain/localizationUpdate';
import { selectLocalizationSources } from '../../xr/sourceHighlight';
import { Suspense, lazy, useEffect, useMemo, useRef, useState, type ReactNode } from 'react';
import '../../scan.css';
import {
  ApiRequestPreemptedError,
  BulkTransferPreemptedError,
  fetchScanInfo,
  fetchLocalizationRuns,
  isRequestCancellation,
  loadObjectScanArtifact,
  loadSessionRegistration,
  retryPreemptedRead,
  type LocalizationRun,
  type LocalizationRunListing,
} from '../../api/deviceApi';
import { readScanTags } from '../../xr/readScanTags';
import { takeStagedScan } from '../../xr/workflowScanHandoff';
import type { ViewCommand } from '../../components/SceneViewport';
import { ViewportFailureBoundary } from '../../components/ViewportFailureBoundary';
import { clientDiagnostics } from '../../data/clientDiagnostics';
import { ensureLazyI18nCatalog, useLazyI18n, useT } from '../../i18n';
import {
  ScanDecodeClient,
  ScanDecodeCancelledError,
  SCAN_DECODE_TRANSIENT_BUDGET_BYTES,
} from '../../xr/scanDecodeClient';
import type { ScanPointCloudSnapshot } from '../../xr/webxrRuntime';
import { decodeRegistrationArtifact, type RegistrationArtifact } from '../../xr/fiducial/registrationArtifact';
import { tagLayoutMarkers, tagLayoutRegistration } from '../../xr/fiducial/tagLayoutScene';
import { decodeTagPositions, type TagPositionsArtifact } from '../../xr/fiducial/tagPositionsArtifact';
import { displayForScanMode } from '../../xr/scanDisplayModes';
import { registrationApplicability } from '../../xr/registrationApplicability';
import { useSavedEsp32Voxels } from '../../xr/esp32SavedVoxels';
import { ScanRepresentationSelect, type ScanRepresentation } from '../../components/ScanRepresentationSelect';
import { Esp32VoxelLoadStatus } from '../../components/Esp32VoxelLoadStatus';

const ScanPointCloudViewport = lazy(() =>
  Promise.all([ensureLazyI18nCatalog(), import('../../components/ScanPointCloudViewport')])
    .then(([, module]) => ({ default: module.ScanPointCloudViewport })));

const VIEW: ViewCommand = { preset: 'perspective', sequence: 0 };
const DISPLAY = displayForScanMode('mesh');

/** The staged scan of a placement that has no recording yet lives under this session id. */
export const STAGING_SESSION_ID = 'staging';

const SavedPreviewViewport = lazy(() => import('../../components/ScanPointCloudViewport')
  .then(module => ({ default: module.SavedPreviewViewport })));

function PhoneMissingPreview({ objectId, sessionId, scanId, retry }: {
  objectId: string; sessionId: string; scanId: string; retry: () => void;
}) {
  const t = useT();
  const voxels = useSavedEsp32Voxels({ objectId, sessionId, scanId, kind: 'preview' });
  return <section className="workflow-scan3d">
    <h3>{t('scan.representation.esp32_preview')}</h3>
    <p role="status">{t('scan.storage.phone_missing')}</p>
    <Esp32VoxelLoadStatus state={voxels} />
    {voxels.view?.kind === 'preview' && <ViewportFailureBoundary
      diagnosticEvent="WORKFLOW_SCAN_VIEW_RENDERER_FAILED"
      renderFailure={() => <p role="alert">{t('workflow.scan3d.unavailable')}</p>}>
      <Suspense fallback={<p role="status">{t('workflow.scan3d.loading')}</p>}>
        <SavedPreviewViewport view={voxels.view} />
      </Suspense>
    </ViewportFailureBoundary>}
    <button type="button" onClick={retry}>{t('scan.retry.load')}</button>
  </section>;
}

interface Props {
  objectId: string;
  /** The recording's session; null or empty before the recording exists, when the scan is still in staging. */
  sessionId: string | null;
  /** The calculation has run for this session (it can have a source to show). */
  finished: boolean;
  /** A result page already read this attempt. Keep the scan and the distances in sync. */
  listing?: LocalizationRunListing;
  fallback?: ReactNode;
}

interface Loaded {
  snapshot: ScanPointCloudSnapshot;
  scanId: string;
  /** SHA-256 of the decoded scan file, when known: the device voxels must be bound to exactly this scan, not only to its CRC32. */
  scanSha256?: string;
  tags: TagPositionsArtifact | null;
  tagError: 'read' | 'invalid' | null;
  runs: readonly LocalizationRun[];
  registration: RegistrationArtifact | null;
  /** A result exists but the scan has nothing to carry it into. */
  sourceUnplaced: boolean;
}

type State =
  | { phase: 'loading' }
  | { phase: 'none' }
  | { phase: 'preview'; objectId: string; sessionId: string; scanId: string }
  | { phase: 'failed' }
  | { phase: 'ready'; data: Loaded };

function geometryIsFromTagLayout(listing: LocalizationRunListing): boolean {
  const computed = listing.geometry.pods.filter((pod) => pod.computed);
  return computed.length > 0 && computed.every((pod) => pod.position_source === 'apriltag_layout');
}

/** Everything the view needs besides the scan itself; never throws, a missing piece only hides its part. */
async function loadCompanions(
  objectId: string, sessionId: string, scanId: string, finished: boolean, cancelled: () => boolean,
  supplied?: LocalizationRunListing,
): Promise<Pick<Loaded, 'tags' | 'tagError' | 'runs' | 'registration' | 'sourceUnplaced'>> {
  let tags: TagPositionsArtifact | null = null;
  let tagError: Loaded['tagError'] = 'read';
  try {
    const text = await readScanTags(objectId, sessionId, cancelled);
    tagError = 'invalid';
    const decoded = text === null ? null : decodeTagPositions(text);
    /* Positions seen in another scan do not belong in this one. */
    tags = decoded !== null && decoded.scan_frame_id === scanId ? decoded : null;
    if (text === null || tags !== null) tagError = null;
  } catch (reason) {
    if (!isRequestCancellation(reason)) clientDiagnostics.warn('WORKFLOW_SCAN_TAGS_UNREADABLE', { objectId, sessionId, error: reason instanceof Error ? reason.message : String(reason) });
  }
  if (cancelled() || !finished) return { tags, tagError, runs: [], registration: null, sourceUnplaced: false };

  let listing: LocalizationRunListing | null = null;
  try {
    listing = supplied?.object_id === objectId && supplied.session_id === sessionId
      ? supplied : await retryPreemptedRead(() => fetchLocalizationRuns(objectId, sessionId));
  } catch (reason) {
    if (!isRequestCancellation(reason)) clientDiagnostics.warn('WORKFLOW_SCAN_RUNS_UNREADABLE', { objectId, sessionId, error: reason instanceof Error ? reason.message : String(reason) });
  }
  const runs = listing === null ? [] : currentAttempt(listing, objectId, sessionId).runs;
  const run = selectLocalizationSources(runs, { objectId, sessionId }, scanId)[0]?.run ?? null;
  if (listing === null || run === null) return { tags, tagError, runs, registration: null, sourceUnplaced: false };

  /* Positions the calculation used: the tag layout's, carried by the translation to MAIN, or the Channel Sounding ones, carried by the saved registration. */
  let registration: RegistrationArtifact | null = null;
  if (tags !== null && geometryIsFromTagLayout(listing)) {
    registration = tagLayoutRegistration(tags, run.geometry_computed_at_ms);
  } else {
    try {
      const json = await loadSessionRegistration(objectId, sessionId);
      const saved = json === null ? null : decodeRegistrationArtifact(json);
      registration = registrationApplicability(saved, { geometryComputedAtMs: run.geometry_computed_at_ms, scanFrameId: scanId }).ok ? saved : null;
    } catch {
      registration = null;
    }
  }
  return { tags, tagError, runs, registration, sourceUnplaced: registration === null };
}

/**
 * The 3D scan of the placement on the recording page: the scan mesh, MAIN and the geophones where the tags put them, and, once the
 * calculation has run, the source of the seismic event. It reads what the phone already saved on the ESP32 and changes nothing.
 */
export default function WorkflowScanView({ objectId, sessionId, finished, listing, fallback }: Props) {
  const t = useT();
  useLazyI18n();
  const [attempt,retry] = useState(0);
  const [tagAttempt,retryTags] = useState(0);
  const [readingTags,setReadingTags] = useState(false);
  const cache = useRef<{objectId:string; session:string; attempt:number; data:Loaded} | null>(null);
  const [state, setState] = useState<State>({ phase: 'loading' });
  const [representation, setRepresentation] = useState<ScanRepresentation>('mesh');
  const effectiveSession = sessionId !== null && sessionId !== '' ? sessionId : STAGING_SESSION_ID;

  useEffect(() => listing ? undefined : watchLocalization(objectId, effectiveSession, () => retry((n) => n + 1)),
    [objectId, effectiveSession, listing]);
  useEffect(() => {
    let cancelled = false;
    const prior = cache.current;
    if (prior && prior.objectId === objectId && prior.session === effectiveSession && prior.attempt === attempt) {
      setReadingTags(true);
      void loadCompanions(objectId, effectiveSession, prior.data.scanId, finished, () => cancelled, listing)
        .then(companions => {
          if (cancelled) return;
          const data = {...prior.data,...companions};
          cache.current = {...prior,data};
          setState({phase:'ready',data});
        })
        .catch(() => { if (!cancelled) setState({phase:'failed'}); })
        .finally(() => { if (!cancelled) setReadingTags(false); });
      return () => {cancelled = true;};
    }
    cache.current = null;
    setReadingTags(false);
    const decoder = new ScanDecodeClient();
    setState({ phase: 'loading' });
    setRepresentation('mesh');
    void (async () => {
      try {
        const local = effectiveSession === STAGING_SESSION_ID ? takeStagedScan(objectId) : undefined;
        let artifact: Uint8Array | null = null;
        for (let retries = 0; !cancelled; retries++) {
          try {
            if (local) {
              const info = await fetchScanInfo(objectId, effectiveSession);
              if (cancelled || !info.present) break;
              if (info.id === local.id && info.bytes === local.bytes.byteLength) {
                artifact = local.bytes;
                break;
              }
            }
            artifact = await loadObjectScanArtifact(objectId, effectiveSession);
            break;
          } catch (reason) {
            // The API queue runs the critical command first. Requeue reads only.
            const transient = reason instanceof Error &&
              /^ESP (API (network error|timeout) \(POST \/api\/control\?scan=info|scan load (network error|timeout))/.test(reason.message);
            if (retries >= 2 || !(transient || reason instanceof BulkTransferPreemptedError ||
              reason instanceof ApiRequestPreemptedError)) throw reason;
          }
        }
        if (cancelled) return;
        if (artifact === null) { setState({ phase: 'none' }); return; }
        const decoded = await decoder.decode(artifact, { transferInput: true, budgetLimitBytes: SCAN_DECODE_TRANSIENT_BUDGET_BYTES });
        if (cancelled) return;
        if (decoded.snapshot.pointCount <= 0) { setState({ phase: 'none' }); return; }
        const scanId = decoded.identity.frameId;
        const companions = await loadCompanions(objectId, effectiveSession, scanId, finished, () => cancelled, listing);
        if (cancelled) return;
        const data = { snapshot: decoded.snapshot, scanId, ...(decoded.identity.sha256 === undefined ? {} : { scanSha256: decoded.identity.sha256 }), ...companions };
        cache.current = {objectId,session:effectiveSession,attempt,data};
        setState({ phase: 'ready', data });
        clientDiagnostics.info('WORKFLOW_SCAN_VIEW_READY', {
          objectId, sessionId: effectiveSession, stablePoints: decoded.snapshot.pointCount,
          tags: companions.tags?.nodes.length ?? 0, source: companions.registration !== null, finished,
        });
      } catch (reason) {
        if (cancelled || reason instanceof ScanDecodeCancelledError) return;
        if (reason instanceof Error && reason.message === 'phone_cloud_missing' &&
            'scanId' in reason && typeof reason.scanId === 'string' && /^scan-crc32:[a-f0-9]{8}$/.test(reason.scanId)) {
          setState({ phase: 'preview', objectId, sessionId: effectiveSession, scanId: reason.scanId });
          return;
        }
        clientDiagnostics.warn('WORKFLOW_SCAN_VIEW_FAILED', { objectId, sessionId: effectiveSession, error: reason instanceof Error ? reason.message : String(reason) });
        setState({ phase: 'failed' });
      } finally {
        void clientDiagnostics.flush();
      }
    })();
    return () => { cancelled = true; decoder.dispose(); };
  }, [objectId, effectiveSession, finished, attempt, tagAttempt, listing]);

  const data = state.phase === 'ready' ? state.data : null;
  /* The same representation choice as the scanner result: the voxels are read back from the ESP32 for THIS scan only. */
  const voxels = useSavedEsp32Voxels(
    data !== null && representation !== 'mesh'
      ? { objectId, sessionId: effectiveSession, kind: representation === 'esp32-preview' ? 'preview' : 'solver', scanId: data.scanId, scanSha256: data.scanSha256 }
      : null,
  );
  const markers = useMemo(() => data?.tags === null || data === null ? [] : tagLayoutMarkers(data.tags), [data]);

  if (state.phase === 'preview') {
    if (state.objectId !== objectId || state.sessionId !== effectiveSession) return null;
    return <>{fallback}<PhoneMissingPreview key={state.scanId} objectId={objectId} sessionId={effectiveSession}
      scanId={state.scanId} retry={() => retry(n => n + 1)} /></>;
  }
  if (state.phase === 'none') return fallback ?? null;
  if (state.phase === 'loading') return <p role="status">{t('workflow.scan3d.loading')}</p>;
  if (state.phase === 'failed') return <div>
    {fallback}
    <p role="alert">{t('workflow.scan3d.unavailable')}</p>
    <button type="button" onClick={()=>retry(n=>n+1)}>{t('scan.retry.load')}</button>
  </div>;
  const loaded = state.data;
  const sourceNote = !finished ? t('workflow.scan3d.source_pending')
    : loaded.sourceUnplaced ? t('workflow.scan3d.source_unplaced')
      : loaded.registration !== null ? t('workflow.scan3d.source_shown') : null;

  return (
    <section className="workflow-scan3d" aria-label={t('workflow.scan3d.title')}>
      <h3>{t('workflow.scan3d.title')}</h3>
      <ScanRepresentationSelect representation={representation} meshActive={representation === 'mesh'} preview="ready" solver="ready" onChoose={setRepresentation} />
      <Esp32VoxelLoadStatus state={voxels} />
      <ViewportFailureBoundary
        key={loaded.scanId}
        diagnosticEvent="WORKFLOW_SCAN_VIEW_RENDERER_FAILED"
        renderFailure={() => <p role="alert">{t('workflow.scan3d.unavailable')}</p>}
      >
        <Suspense fallback={<p role="status">{t('workflow.scan3d.loading')}</p>}>
          <ScanPointCloudViewport
            snapshot={loaded.snapshot}
            viewCommand={VIEW}
            display={DISPLAY}
            mode="mesh"
            esp32Voxels={representation === 'mesh' ? null : voxels.view}
            voxelsSelected={representation !== 'mesh'}
            sensorMarkers={markers}
            registrationArtifact={loaded.registration}
            localizationRuns={loaded.runs}
            currentScanId={loaded.scanId}
            scanIdentityKey={`workflow:${loaded.scanId}`}
            objectId={objectId}
            sessionId={effectiveSession}
          />
        </Suspense>
      </ViewportFailureBoundary>
      {loaded.tagError ? <div>
        <p role="alert">{t(loaded.tagError === 'read' ? 'xr.recovery.read' : 'xr.recovery.invalid')}</p>
        <button type="button" data-testid="retry-workflow-tags" disabled={readingTags}
          onClick={() => retryTags(n=>n+1)}>{t('xr.recovery.retry')}</button>
      </div> : <p>{loaded.tags === null ? t('workflow.scan3d.no_tags') : t('workflow.scan3d.sensors', { count: loaded.tags.nodes.length })}</p>}
      {sourceNote !== null && <p role="status">{sourceNote}</p>}
      {loaded.registration === null && fallback}
    </section>
  );
}
