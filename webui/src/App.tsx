import { currentAttempt } from './domain/currentLocalization';
import { watchLocalization } from './domain/localizationUpdate';
import { Suspense, useCallback, useEffect, useMemo, useRef, useState } from 'react';

import './scan.css';

import {
  deleteObjectScanArtifact,
  fetchLocalizationRuns,
  fetchSessionSearchVolume,
  fetchScanInfo,
  isRequestCancellation,
  deleteSessionRegistration,
  deleteSessionTagPositions,
  loadObjectScanArtifact,
  loadSessionRegistration,
  saveObjectScanArtifact,
  saveSessionRegistration,
  saveSessionTagPositions,
  saveSessionOccupancyArtifact,
  saveSessionPreviewArtifact,
  retryPreemptedRead,
} from './api/deviceApi';
import type { LocalizationRunListing, LocalizationSessionGeometry } from './api/deviceApi';
import type { DeviceStatus } from './domain/device';
import { readReconstructionMethod, writeReconstructionMethod } from './xr/reconstructionMethodSetting';
import { buildSessionOccupancyArtifact, decodeOccupancySolverArtifact, solverOccupancyDiagnostics, type DecodedOccupancyArtifact } from './xr/occupancySolverArtifact';
import { buildVoxelPreviewArtifact, decodeVoxelPreviewArtifact, VOXEL_PREVIEW_EMPTY_REASON } from './xr/voxelPreview';
import { decodeRegistrationArtifact, encodeRegistrationArtifact, toOccupancyRegistration, type RegistrationArtifact, type RegistrationGeophonePositions } from './xr/fiducial/registrationArtifact';
import { TAG_FINALIZE_WINDOW_MS } from './xr/fiducial/tagModeState';
import {
  registrationApplicability,
  registrationBindingApplicability,
  REGISTRATION_INAPPLICABLE_KEYS,
  type RegistrationExpectation,
} from './xr/registrationApplicability';
import { bindRegistrationToScan, decideContinuationRegistration, type RegistrationAgreement } from './xr/registrationCompose';
import { rememberStagedScan } from './xr/workflowScanHandoff';
import { prepareDeviceScanUpload, rememberLocalDenseScan, resolveDeviceScan } from './xr/deviceScanUpload';
import { ScanTransfer } from './components/ScanTransfer';
import { ScanPersistenceController, SCAN_STORAGE_BLOCKED_MESSAGE, scanPersistenceSessionId, type PreparedDerivatives, type ScanPersistenceState } from './xr/scanPersistence';
import { esp32SolverState, esp32VoxelPreviewState } from './xr/esp32VoxelStatus';
import { useSavedEsp32Voxels } from './xr/esp32SavedVoxels';
import { Esp32VoxelLoadStatus } from './components/Esp32VoxelLoadStatus';
import type { Esp32VoxelView } from './components/ScanPointCloudViewport';
import { ScanRepresentationSelect, type ScanRepresentation } from './components/ScanRepresentationSelect';
import { scannerStorageActionsDisabled } from './features/objects/measurementTransition';
import type { ViewCommand } from './components/SceneViewport';
import { XrRuntimePanel, type ScanFinishMeta, type ScanStartIntent } from './components/XrRuntimePanel';
import {
  resultViewportIdentityKey,
  VIEWPORT_FAILURE_MAX_ATTEMPTS,
  ViewportFailureBoundary,
} from './components/ViewportFailureBoundary';
import { clientDiagnostics } from './data/clientDiagnostics';
import { countCoverageQualityBands } from './xr/coverageQuality';
import {
  deviceComputeProfilePromise,
  type DeviceComputeProfile,
} from './xr/deviceComputeProfile';
import {
  SCAN_ANNOTATION_CAPACITY_ERROR,
  encodeScanArtifact,
} from './xr/scanArtifact';
import { capturePhoneLabBytes } from './xr/phoneLabCapture';
import { mergeSavedLayoutMarkers } from './xr/fiducial/tagLayoutScene';
import { buildSensorPlacementScene, mergeLiveTagAnchorMarkers } from './xr/sensorPlacementScene';
import type { TagSensorAnchor } from './xr/fiducial/liveTagTracker';
import { buildTagLayout, tagAnchorsToBaseFrame, tagLayoutQuality, tagLayoutReplaces } from './xr/fiducial/tagLayout';
import { assessRelockBase, withinRelockBounds, relockTransformDelta, type SavedRelockPosition } from './xr/fiducial/continuationRelocalization';
import { encodeTagPositions, extendTagPositions, tagPositionsFromLayout, decodeTagPositions, type TagPositionsArtifact } from './xr/fiducial/tagPositionsArtifact';
import { readScanTags } from './xr/readScanTags';
import { TAG_BINDINGS, tagIdForNode } from './xr/fiducial/tagBindings.gen';
import { computeScanDistanceRefinement } from './xr/scanDistanceRefinement';
import { ScanDistanceRefinementCard } from './components/ScanDistanceRefinementCard';
import {
  CONTINUATION_TRANSIENT_BUDGET_BYTES,
  type ScanContinuationPhase,
  type RigidTransform,
} from './xr/scanContinuation';
import { ContinuationBudgetExceededError, ContinuationCancelledError, ContinuationClient, ContinuationTimeoutError } from './xr/continuationClient';
import { readContinuationDraft, removeContinuationDraft, saveContinuationDraft, type ContinuationDraft } from './xr/continuationDraft';
import { checkpointMergeAdmission, readDurableScanCheckpoint, removeDurableScanCheckpointIfMatch, validateFreshTagEvidence, type DurableCheckpointIdentity } from './xr/scanCheckpointStore';
import { resolveContinuationTags } from './xr/fiducial/continuationTagResult';
import { reportRefusedCheckpoint } from './xr/scanCheckpointRefusal';
import { forgetContinuationRejection, rememberContinuationRejection, rememberedContinuationRejection } from './xr/continuationRejectionMemory';
import { decodeScanArtifact } from './xr/scanArtifact';
import { ContinuationLedger, continuationGate, type ContinuationOutcome, type RelockSummary } from './xr/continuationOutcome';
import {
  ScanEncodeClient,
  ScanEncodeCancelledError,
  SCAN_ENCODE_TRANSIENT_COPY_BUDGET_BYTES,
  releaseScanEncodeResult,
  type ScanEncodeResult,
} from './xr/scanEncodeClient';
import {
  ScanDecodeCancelledError,
  ScanDecodeClient,
  SCAN_DECODE_TRANSIENT_BUDGET_BYTES,
  releaseScanDecodeResult,
} from './xr/scanDecodeClient';
import {
  beginProvisionalScan,
  captureAborted,
  captureStarted,
  authoritativeSnapshot,
  continueAvailable,
  confirmScanCommitted,
  confirmScanNotCommitted,
  emptyScanDurability,
  localizationReady,
  markScanUnknown,
  markScanVerifying,
  previousKeptProvable,
  reconcileDurableScan,
  resultControlsAvailable,
  savedScanAvailable,
  shouldShowScanningPresentation,
  setScanDerivativesReady,
  viewportProvenance,
  viewportSnapshot,
  type ScanDurabilityState,
} from './xr/scanDurability';
import {
  displayForScanMode,
  scanViewForMode,
  toggleScanLayer,
  type ScanDisplayOptions,
  type ScanMode,
} from './xr/scanDisplayModes';
import type { ScanPointCloudSnapshot, WebXrCapabilities } from './xr/webxrRuntime';
import { formatErrorText, TranslatedError, translate, useLazyI18n, useLocale, useT, type I18nLocale } from './i18n';
import { formatDistance, formatNumber } from './i18n/format';
/*
 * Imported statically, not lazily. Board 2026-11-17: the viewer chunk was fetched with import() while the scan was still being
 * saved to the board, whose HTTPS server takes one client at a time; the fetch failed ("Failed to fetch dynamically imported
 * module"), and a failed import() is remembered by the browser for the page's life, so Retry could not help and the 3D result
 * was never shown. In the scanner's own chunk the viewer arrives with the scanner, before any scan exists.
 */
import { ScanPointCloudViewport } from './components/ScanPointCloudViewport';
import type { ScanLaunch } from './xr/scanLaunch';
import { searchVolumeIsProblem, searchVolumeSceneBounds, searchVolumeTexts, type SearchVolumeState } from './domain/searchVolume';
import { SearchVolumeProjection } from './components/SearchVolumeProjection';


type ScanStoragePhase =
  | 'unbound'
  | 'loading'
  | 'reading'
  | 'none'
  | 'scanning'
  | 'continuing'
  | 'preparing'
  | 'saving'
  | 'saved'
  | 'loaded'
  | 'deleting'
  | 'error';


interface AppProps {
  objectId: string | null;
  /* Existing session scans remain session-owned; null marks an explicit
   * workflow scan that is saved to pre-record object staging. */
  sessionId: string | null;
  status: DeviceStatus | null;
  preparedScan?: ScanLaunch;
  onPreparedScanDiscard?: () => void;
  onScanSaved?: (advance?:boolean) => void | Promise<void>;
  /** Every Continue ends in exactly one observable terminal state; the host shows it wherever the operator is (TASK 05). */
  onContinuationOutcome?: (outcome: ContinuationOutcome) => void;
}

/** Build the React identity for the result viewport from the durable scan ID or provisional generation. */
export function resultViewportKey(
  scan: { objectId: string | null; durableScanId: string | null },
  provisionalGeneration: number,
): string {
  return `${scan.objectId ?? 'none'}:${resultViewportIdentityKey(scan.durableScanId, provisionalGeneration)}`;
}

/** Wait for the final tag result slightly longer than the panel own bounded window (never delays the scan upload). */
const TAG_RESULT_WAIT_MS = TAG_FINALIZE_WINDOW_MS + 500;
/* the recording protects the card: the search volume is asked again until it has stopped */
const SEARCH_VOLUME_RETRY_MS = 5000;

type RegistrationStageState = 'idle' | 'pending' | 'saving' | 'saved' | 'failed';

/**
 * MAX-403/405/416: registration of one accepted scan candidate. It is resolved once (memoized) after
 * the bounded tag window and then feeds the derivative builders and the standalone registration
 * write, so occupancy, preview and registration-v1.json always agree about the same scan identity.
 */
interface ScanRegistrationStage {
  objectId: string;
  sessionId: string;
  intent: ScanStartIntent;
  scanId: string;
  /** SHA-256 of the scan this registration is for: sent with the save so the device binds it to that scan, not only by CRC32 (issue #34). */
  scanSha256?: string;
  base: RegistrationArtifact | null;
  savedGeophones?: RegistrationGeophonePositions;
  extensionToBase: RigidTransform | null;
  tagFinal: boolean;
  tagResult: RegistrationArtifact | null;
  windowClosed: boolean;
  waiters: Array<() => void>;
  resolution: Promise<{ artifact: RegistrationArtifact | null; conflict: RegistrationAgreement | null }> | null;
  persistStarted: boolean;
}

function geometryGeneration(geometry: LocalizationSessionGeometry | null): number | null {
  if (geometry === null) return null;
  const value = Math.max(0, ...geometry.pods.filter((pod) => pod.computed).map((pod) => pod.computed_at_ms ?? 0));
  return value > 0 ? value : null;
}

function formatMeters(value: number, locale: I18nLocale): string {
  return formatDistance(locale, value, 2);
}

function extentFromBounds(
  bounds: ScanPointCloudSnapshot['bounds'],
): readonly [number, number, number] | null {
  if (bounds === null) return null;
  return [
    bounds.max[0] - bounds.min[0],
    bounds.max[1] - bounds.min[1],
    bounds.max[2] - bounds.min[2],
  ];
}

function computeProfileTitle(profile: DeviceComputeProfile, locale: I18nLocale): string {
  const capability = (available: boolean) => translate(locale, available ? 'scan.compute.available' : 'scan.compute.unavailable');
  return [
    translate(locale, 'scan.compute.logical_processors', { count: formatNumber(locale, profile.reportedLogicalProcessors) }),
    translate(locale, 'scan.compute.live_workers', { count: formatNumber(locale, profile.liveWorkerBudget) }),
    translate(locale, 'scan.compute.post_workers', { count: formatNumber(locale, profile.postScanWorkerBudget) }),
    translate(locale, 'scan.compute.shared_memory', { state: capability(profile.sharedMemory) }),
    translate(locale, 'scan.compute.wasm_threads', { state: capability(profile.wasmThreads) }),
    translate(locale, 'scan.compute.webgpu', { state: capability(profile.webGpu) }),
    translate(locale, 'scan.compute.tier', { tier: profile.tier }),
  ].join(' | ');
}

function scanStorageLabel(phase: ScanStoragePhase, objectId: string | null, locale: I18nLocale): string {
  if (phase === 'unbound') return translate(locale, 'scan.storage.unbound');
  const keys = {
    loading: 'scan.storage.loading', reading: 'scan.storage.reading', none: 'scan.storage.none', scanning: 'scan.storage.scanning', continuing: 'scan.storage.continuing',
    preparing: 'scan.storage.preparing', saving: 'scan.storage.saving', saved: 'scan.storage.saved', loaded: 'scan.storage.loaded',
    deleting: 'scan.storage.deleting', error: 'scan.storage.error',
  } as const;
  return translate(locale, keys[phase], {
    object: objectId ?? translate(locale, 'scan.storage.no_object'),
  });
}

/*
 * The measurement workflow leaves the scanner only once the solver input is on the device: the occupancy (the scan's
 * FREE and OCCUPIED voxels) is saved, or it cannot exist for this scan (unavailable). A transport failure -- Wi-Fi
 * dropping during that upload -- keeps the operator here with the retry; leaving used to record the session without its
 * voxels, so the source calculation silently ran unconstrained.
 */
function workflowScanSettled(persistence: ScanPersistenceState): boolean {
  return persistence.scan === 'saved' && (persistence.occupancy === 'ready' || persistence.occupancy === 'unavailable');
}

function occupancyStatusLabel(persistence: ScanPersistenceState | null, locale: I18nLocale): string {
  if (persistence?.scan !== 'saved' && persistence?.scan !== 'derived_stale') return translate(locale, 'scan.occupancy.checking');
  const keys = {
    pending: 'scan.occupancy.pending', saving: 'scan.occupancy.saving', ready: 'scan.occupancy.ready',
    failed: 'scan.occupancy.failed', stale: 'scan.occupancy.stale', unavailable: 'scan.occupancy.unavailable',
  } as const;
  return translate(locale, keys[persistence.occupancy]);
}

function previewStatusLabel(persistence: ScanPersistenceState | null, locale: I18nLocale): string {
  if (persistence?.scan !== 'saved' && persistence?.scan !== 'derived_stale') return translate(locale, 'scan.preview.checking');
  const keys = {
    pending: 'scan.preview.pending', saving: 'scan.preview.saving', ready: 'scan.preview.ready',
    failed: 'scan.preview.failed', stale: 'scan.preview.stale', unavailable: 'scan.preview.unavailable',
  } as const;
  return translate(locale, keys[persistence.preview]);
}

function persistedScanStorageLabel(
  phase: ScanStoragePhase,
  objectId: string | null,
  persistence: ScanPersistenceState | null,
  locale: I18nLocale,
): string {
  if (phase === 'reading') return scanStorageLabel(phase, objectId, locale);
  if (phase === 'preparing') return scanStorageLabel(phase, objectId, locale);
  if (persistence?.scan === 'verifying') return translate(locale, 'scan.storage.verifying');
  if (persistence?.scan === 'unknown' || persistence?.scan === 'derived_stale') return translate(locale, 'scan.storage.unknown');
  const scanLabel = scanStorageLabel(phase, objectId, locale);
  if (phase !== 'saved' && phase !== 'loaded') return scanLabel;
  return `${scanLabel} | ${occupancyStatusLabel(persistence, locale)}`;
}

const TAG_UPLOAD_MAX_RETRIES = 3;
const TAG_UPLOAD_RETRY_BASE_MS = 5000;

export default function App({ objectId, sessionId, status, preparedScan, onPreparedScanDiscard, onScanSaved, onContinuationOutcome }: AppProps) {
  const { locale } = useLocale();
  const localeRef = useRef(locale);
  localeRef.current = locale;
  const onContinuationOutcomeRef = useRef(onContinuationOutcome);
  onContinuationOutcomeRef.current = onContinuationOutcome;
  const t = useT();
  useLazyI18n();
  const scanSessionId = scanPersistenceSessionId(sessionId);
  // The START response can advance the workflow before the next measurement status arrives.
  const storageActionsDisabled = scannerStorageActionsDisabled(status) ||
    status?.workflow?.step === 'RECORDING' || status?.workflow?.step === 'STOPPING';
  const [xrSessionActive, setXrSessionActive] = useState(false);
  const [xrCapabilities, setXrCapabilities] = useState<WebXrCapabilities | null>(null);
  const [computeProfile, setComputeProfile] = useState<DeviceComputeProfile | null>(null);
  const [scanDurability, setScanDurability] = useState<ScanDurabilityState<ScanPointCloudSnapshot>>(() => emptyScanDurability());
  const scanDurabilityRef = useRef(scanDurability);
  const activeScanCandidate = useRef<{ snapshot: ScanPointCloudSnapshot; id: string } | null>(null);
  const updateScanDurability = useCallback((update: (current: ScanDurabilityState<ScanPointCloudSnapshot>) => ScanDurabilityState<ScanPointCloudSnapshot>): void => {
    const next = update(scanDurabilityRef.current);
    scanDurabilityRef.current = next;
    setScanDurability(next);
  }, []);
  const scanSnapshot = viewportSnapshot(scanDurability);
  const scanAuthority = authoritativeSnapshot(scanDurability);
  const scanViewportProvenance = viewportProvenance(scanDurability);
  const [scanStoragePhase, setScanStoragePhase] = useState<ScanStoragePhase>(
    objectId === null ? 'unbound' : 'loading',
  );
  const [scanStorageError, setScanStorageError] = useState<unknown | null>(null);
  type DraftRecord = {key:string; draft:ContinuationDraft; durable:boolean};
  const [continuationDraft, setContinuationDraft] = useState<DraftRecord | null>(null);
  const [draftStorageError, setDraftStorageError] = useState<string | null>(null);
  const consumedDraft = useRef<{record:DraftRecord; scanId:string} | null>(null);
  const continuationDraftKey = objectId === null ? null : JSON.stringify([objectId,scanSessionId]);
  useEffect(() => {
    if (continuationDraftKey === null) return;
    let active = true;
    void readContinuationDraft(continuationDraftKey).then(draft => {
      if (active && draft !== undefined) setContinuationDraft(current =>
        current?.key === continuationDraftKey ? current : {key:continuationDraftKey,draft,durable:true});
    }, () => { if (active) setDraftStorageError(continuationDraftKey); });
    return () => { active=false; };
  }, [continuationDraftKey]);
  const [liveTagAnchors, setLiveTagAnchors] = useState<readonly TagSensorAnchor[]>([]);
  const [excludedScanTags, setExcludedScanTags] = useState<ReadonlySet<number>>(() => new Set());
  const excludedScanTagsRef = useRef(excludedScanTags);
  /* True once the scanner has handed over its tags for this scan (an empty list counts: it means none were seen). */
  const [tagAnchorsDelivered, setTagAnchorsDelivered] = useState(false);
  const [tagCommitId, setTagCommitId] = useState<string | null>(null);
  const tagUploadKeyRef = useRef<string | null>(null);
  /* A failed save/delete of the tag sidecar is retried a few times with growing delays (issue #20); the tick re-runs the upload effect. */
  const [tagRetryTick, setTagRetryTick] = useState(0);
  const tagRetryAttempts = useRef(0);
  const tagRetryTimer = useRef<ReturnType<typeof setTimeout> | null>(null);
  /*
   * Who owns the delivered anchors. `baseId` is the durable scan that was on screen when the scanner started: anchors may only be saved once a
   * DIFFERENT durable scan exists (a rejected continuation leaves the base durable, so nothing is written against it). `frame` is 'pending'
   * while a continuation is being merged, the accepted T_BA once it was (anchors are in frame B and must be moved into A), or 'fresh'.
   */
  const [tagOwner, setTagOwner] = useState<{ baseId: string | null; frame: 'fresh' | 'pending' | RigidTransform; baseLayout?: TagPositionsArtifact | null }>({ baseId: null, frame: 'fresh' });
  /* The best layout saved for the scan on screen: a weaker look at the same scan (rejected continuation) must not replace it. */
  const savedTagLayoutRef = useRef<{ scanId: string; nodes: number; confirmed: number } | null>(null);
  /* The tag layout read back from the ESP32 (or last saved) for this object/session: the baseline a continuation inherits, and what survives a page reload. */
  /* The saved tag layout of the scan on screen, as state: it draws the sensors when there are no live anchors (a scan restored from the ESP32). */
  const [savedTagView, setSavedTagView] = useState<TagPositionsArtifact | null>(null);
  const [savedTagLoad, setSavedTagLoad] = useState<{ key: string; status: 'ready' | 'error' } | null>(null);
  const notifiedScan = useRef<string | null>(null);
  const [savedTagWrite, setSavedTagWrite] = useState<{ key: string; status: 'ready' | 'loading' | 'error' } | null>(null);
  /* The mesh the viewer draws (the lighter copy from the reconstruction worker): the scanner draws the same one over the camera. */
  const savedScanMeshRef = useRef<{ snapshot: ScanPointCloudSnapshot; trianglePositions: Float32Array } | null>(null);
  const keepReferenceMesh = useCallback((snapshot: ScanPointCloudSnapshot, trianglePositions: Float32Array): void => {
    savedScanMeshRef.current = { snapshot, trianglePositions };
  }, []);
  const savedTagArtifactRef = useRef<{ objectId: string; sessionId: string; artifact: TagPositionsArtifact } | null>(null);
  /* SHA-256 of the scans this page encoded or restored, by their CRC32 frame id: the tag layout upload names the digest of the scan it belongs to. */
  const scanShaByFrameId = useRef(new Map<string, string>());
  /* Anchors belong to the scan just made for this target; another object/session starts without them. */
  useEffect(() => {
    setLiveTagAnchors([]);
    excludedScanTagsRef.current = new Set();
    setExcludedScanTags(excludedScanTagsRef.current);
  }, [objectId, sessionId]);
  const [continuationPhase, setContinuationPhase] = useState<ScanContinuationPhase | null>(null);
  const [scanPersistence, setScanPersistence] = useState<ScanPersistenceState | null>(null);
  /* The derivative bytes the controller prepared for the scan being saved (issue #44) and which representation of the scan is on screen. */
  const [esp32Prepared, setEsp32Prepared] = useState<PreparedDerivatives | null>(null);
  const [representation, setRepresentation] = useState<ScanRepresentation>('mesh');
  const [localizationGeometry, setLocalizationGeometry] = useState<LocalizationSessionGeometry | null>(null);
  const [evidenceRevision, refreshEvidence] = useState(0);
  const [localizationRunListing, setLocalizationRunListing] = useState<LocalizationRunListing | null>(null);
  const [registrationArtifact, setRegistrationArtifact] = useState<RegistrationArtifact | null>(null);
  const [display, setDisplay] = useState<ScanDisplayOptions>(() => displayForScanMode('quality'));
  const [scanMode, setScanMode] = useState<ScanMode | null>('quality');
  const [meshWireframe, setMeshWireframe] = useState(false);
  const [meshMethod, setMeshMethod] = useState(() => readReconstructionMethod());
  const [viewCommand] = useState<ViewCommand>({
    preset: 'perspective',
    sequence: 0,
  });
  const storageGeneration = useRef(0);
  const scanDecodeOwnerGeneration = useRef(0);
  const scanDecodeClient = useRef<ScanDecodeClient | null>(null);
  const scanDecodePreviousPhase = useRef<ScanStoragePhase | null>(null);
  const scanEncodeOwner = useRef({ objectId, sessionId });
  scanEncodeOwner.current = { objectId, sessionId };
  const scanEncodeClient = useRef<ScanEncodeClient | null>(null);
  const scanEncodeOwnerGeneration = useRef(0);
  const scanEncodePreviousPhase = useRef<ScanStoragePhase | null>(null);
  const scanLoadSession = useRef<string | null>(null);
  const sessionEvidenceLoad = useRef<string | null>(null);
  /* A failed READ of the saved scan (HTTP/SD hiccup, decode worker crash) is retryable in place; a scan with no usable surface is not. */
  const [scanReadRetryable, setScanReadRetryable] = useState(false);
  const [scanLoadAttempt, setScanLoadAttempt] = useState(0);
  /* Raw mirror of registrationArtifact. Builders and viewers never use it without the applicability predicate. */
  const registrationForSession = useRef<{ objectId: string; sessionId: string; artifact: RegistrationArtifact } | null>(null);
  const geometryGenerationRef = useRef<number | null>(null);
  const evidenceReady = useRef<Promise<unknown>>(Promise.resolve());
  const registrationStage = useRef<ScanRegistrationStage | null>(null);
  const provisionalTag = useRef<{ artifact: RegistrationArtifact | null; final: boolean }>({ artifact: null, final: false });
  const rejectedContinuation = useRef(false);
  const freshClearedRegistration = useRef(false);
  const continuationBaseRegistration = useRef<RegistrationArtifact | null>(null);
  const persistStageRef = useRef<(stage: ScanRegistrationStage) => void>(() => undefined);
  const [registrationStageView, setRegistrationStageView] = useState<RegistrationStageState>('idle');
  useEffect(() => {
    const consumed = consumedDraft.current;
    if (consumed === null || consumed.record.key !== continuationDraftKey || scanStoragePhase !== 'saved' ||
        consumed.scanId !== scanDurability.durableId ||
        savedTagWrite?.key !== `${objectId}/${scanSessionId}/${consumed.scanId}` || savedTagWrite.status !== 'ready' ||
        (registrationStageView !== 'saved' && registrationStageView !== 'idle')) return;
    consumedDraft.current = null;
    void removeContinuationDraft(consumed.record.key,consumed.record.draft).then(() => {
      setContinuationDraft(current => current?.draft === consumed.record.draft ? null : current);
      setDraftStorageError(current => current === consumed.record.key ? null : current);
    }, () => setDraftStorageError(consumed.record.key));
  }, [continuationDraftKey,objectId,scanSessionId,scanStoragePhase,scanDurability.durableId,savedTagWrite,registrationStageView]);

  const durableCheckpointKey = objectId === null ? null : `${objectId}:${scanSessionId ?? 'staging'}`;
  const consumedCheckpointRef = useRef<(DurableCheckpointIdentity & {
    key: string;
    baseId: string | null;
    committedFrameId: string | null;
    /** The checkpoint carried tag evidence: it is the only copy until the tag sidecar of the committed scan is verified. */
    requiresTags?: boolean;
  }) | null>(null);
  useEffect(() => {
    const consumed = consumedCheckpointRef.current;
    if (consumed === null || durableCheckpointKey === null || consumed.key !== durableCheckpointKey ||
        consumed.committedFrameId === null ||
        scanStoragePhase !== 'saved' || scanDurability.durableId === null ||
        scanDurability.durableId !== consumed.committedFrameId ||
        scanDurability.durableId === consumed.baseId) return;
    if (consumed.requiresTags === true) {
      const tagsDone = savedTagWrite?.key === `${objectId}/${scanSessionId}/${scanDurability.durableId}` && savedTagWrite.status === 'ready';
      if (!tagsDone) {
        clientDiagnostics.info('SCAN_CHECKPOINT_CLEANUP_DEFERRED', {
          key: durableCheckpointKey, scanId: scanDurability.durableId, pending: ['tags'],
          tagWriteStatus: savedTagWrite?.key === `${objectId}/${scanSessionId}/${scanDurability.durableId}` ? savedTagWrite.status : 'not_started',
        });
        return;
      }
    }
    consumedCheckpointRef.current = null;
    clientDiagnostics.info('SCAN_CHECKPOINT_CLEANUP_ALLOWED', { key: durableCheckpointKey, scanId: scanDurability.durableId, pending: [] });
    void removeDurableScanCheckpointIfMatch(durableCheckpointKey, consumed).catch((error) => {
      clientDiagnostics.warn('SCAN_CHECKPOINT_CLEANUP_FAILED', { key: durableCheckpointKey, error: error instanceof Error ? error.message : String(error) });
    });
  }, [durableCheckpointKey, scanStoragePhase, scanDurability.durableId, savedTagWrite, objectId, scanSessionId]);
  const [registrationNotice, setRegistrationNotice] = useState<{ translationM: number; yawDeg: number } | null>(null);
  const [scanIntentState, setScanIntentState] = useState<ScanStartIntent>('fresh');
  const applyGeometry = useCallback((geometry: LocalizationSessionGeometry | null): void => {
    geometryGenerationRef.current = geometryGeneration(geometry);
    setLocalizationGeometry(geometry);
  }, []);
  const publishRegistration = useCallback((owner: { objectId: string; sessionId: string } | null, artifact: RegistrationArtifact | null): void => {
    registrationForSession.current = owner === null || artifact === null ? null : { objectId: owner.objectId, sessionId: owner.sessionId, artifact };
    setRegistrationArtifact(owner === null ? null : artifact);
  }, []);
  const onRegistrationChange = useCallback((artifact: RegistrationArtifact | null): void => {
    publishRegistration(objectId === null || sessionId === null ? null : { objectId, sessionId }, artifact);
  }, [objectId, sessionId, publishRegistration]);
  useEffect(() => {
    registrationForSession.current = null;
    registrationStage.current = null;
    geometryGenerationRef.current = null;
    applyGeometry(null);
    setLocalizationRunListing(null);
    setRegistrationArtifact(null);
    setRegistrationStageView('idle');
    setRegistrationNotice(null);
  }, [objectId, sessionId, applyGeometry]);
  /* The registration to embed in a derivative of scanId, or null: same predicate as every other consumer. */
  const registrationEmbedFor = (scanId: string): ReturnType<typeof toOccupancyRegistration> => {
    const current = registrationForSession.current;
    if (current === null || current.objectId !== objectId || current.sessionId !== sessionId) return null;
    return toOccupancyRegistration(current.artifact, { geometryComputedAtMs: geometryGenerationRef.current, scanFrameId: scanId });
  };
  const scanIntent = useRef<ScanStartIntent>('fresh');
  const continuationBase = useRef<ScanPointCloudSnapshot | null>(null);
  const continuationClient = useRef<ContinuationClient | null>(null);
  const continuationOwnerGeneration = useRef(0);
  const continuationPreviousPhase = useRef<ScanStoragePhase | null>(null);
  const continuationActive = useRef(false);
  const cancelScanEncode = useCallback((reason: string): void => {
    scanEncodeOwnerGeneration.current += 1;
    const client = scanEncodeClient.current;
    const wasBusy = client?.busy ?? false;
    client?.cancel(reason);
    if (wasBusy) {
      setScanStoragePhase(scanEncodePreviousPhase.current ?? 'loaded');
      scanEncodePreviousPhase.current = null;
    }
  }, []);
  const cancelScanDecode = useCallback((reason: string): void => {
    scanDecodeOwnerGeneration.current += 1;
    const client = scanDecodeClient.current;
    const wasBusy = client?.busy ?? false;
    client?.cancel(reason);
    if (wasBusy) {
      setScanStoragePhase(scanDecodePreviousPhase.current ?? 'loading');
      scanDecodePreviousPhase.current = null;
    }
  }, []);
  const continuationLedger = useRef<ContinuationLedger | null>(null);
  if (continuationLedger.current === null) {
    continuationLedger.current = new ContinuationLedger((outcome) => {
      try { onContinuationOutcomeRef.current?.(outcome); }
      catch { /* The host's notice can never change the operation's result. */ }
    });
  }
  /* The B cloud of the Continue in flight, kept only until its terminal state so that the diagnostic copy can be taken whatever the outcome. */
  const continuationIncoming = useRef<{ snapshot: ScanPointCloudSnapshot; seed: ScanFinishMeta['relockTransform'];
    relock: RelockSummary | null; baseScanId: string | null; firstDepthLock?: ScanFinishMeta['firstDepthLock'];
    tagCorrespondences?: ScanFinishMeta['tagCorrespondences'] } | null>(null);
  /** The ONE place where a Continue ends: logs its event, takes the bounded diagnostic copy of B and tells the host. Stale or repeated calls are dropped. */
  const settleContinuation = useCallback((token: number | null, outcome: ContinuationOutcome, diagnostics?: unknown): boolean => {
    const ledger = continuationLedger.current!;
    const settled = token === null ? ledger.settleActive(outcome) : ledger.settle(token, outcome);
    if (!settled) return false;
    const incoming = continuationIncoming.current;
    continuationIncoming.current = null;
    if (outcome.state === 'cancelled') clientDiagnostics.warn('SCAN_CONTINUATION_CANCELLED', { objectId, code: outcome.code });
    else if (outcome.state === 'error') clientDiagnostics.warn('SCAN_CONTINUATION_FAILED', { objectId, code: outcome.code, reason: outcome.params?.reason ?? null });
    if (incoming !== null && durableCheckpointKey !== null) {
      /* A deterministic refusal of these exact inputs is remembered, so the draft is not merged again by the checkpoint recovery (run 212551). */
      if (outcome.state === 'rejected' && (outcome.code === 'registration_rejected' || outcome.code === 'transform_shift')) {
        rememberContinuationRejection(durableCheckpointKey, { baseId: incoming.baseScanId, seed: incoming.seed, pointCount: incoming.snapshot.pointCount, acceptedFrames: incoming.snapshot.sampledDepthFrames,
            content: { positions: incoming.snapshot.positions, normals: incoming.snapshot.normals, tentativePositions: incoming.snapshot.tentativePositions,
              tagCorrespondences: incoming.tagCorrespondences, firstDepthLock: incoming.firstDepthLock } },
          outcome.code, String(outcome.params?.reason ?? outcome.params?.detail ?? outcome.code));
      } else if (outcome.state === 'success') forgetContinuationRejection(durableCheckpointKey);
    }
    if (incoming !== null) {
      /* Phone Lab only (no hook in the production bundle): B and what the registration knew, whatever the outcome; bounded to the cloud and a small JSON. */
      capturePhoneLabBytes(outcome.state === 'success' ? 'continuation_b_merged' : 'continuation_b_rejected', () => encodeScanArtifact(incoming.snapshot));
      capturePhoneLabBytes('continuation_seed_json', () => {
        const record = {state:outcome.state,code:outcome.code,reason:outcome.params?.reason??outcome.code,seed:incoming.seed,
          relock:incoming.relock,baseScanId:incoming.baseScanId,firstDepthLock:incoming.firstDepthLock,
          tagCorrespondences:incoming.tagCorrespondences,diagnostics:diagnostics??null};
        const json = JSON.stringify(record);
        return new TextEncoder().encode(json.length<=8192?json:JSON.stringify({...record,diagnostics:null}));
      });
    }
    void clientDiagnostics.flush();
    return true;
  }, [objectId, durableCheckpointKey]);
  const settleContinuationRef = useRef(settleContinuation);
  settleContinuationRef.current = settleContinuation;
  const cancelContinuation = useCallback((reason: string, notify = false): void => {
    continuationOwnerGeneration.current += 1;
    const active = continuationActive.current;
    continuationClient.current?.cancel(reason);
    if (!active) return;
    settleContinuation(null, { state: 'cancelled', code: 'cancelled', messageKey: 'scan.continuation.cancelled' });
    continuationActive.current = false;
    setScanStoragePhase(continuationPreviousPhase.current ?? 'loaded');
    continuationPreviousPhase.current = null;
    setContinuationPhase(null);
    if (notify) setScanStorageError(TranslatedError.fromKey('scan.continuation.cancelled'));
  }, [settleContinuation]);
  const scanPersistenceController = useRef<ScanPersistenceController | null>(null);
  if (scanPersistenceController.current === null) {
    scanPersistenceController.current = new ScanPersistenceController({
      saveScan: saveObjectScanArtifact,
      loadScan: loadObjectScanArtifact,
      saveOccupancy: saveSessionOccupancyArtifact,
      savePreview: saveSessionPreviewArtifact,
      fetchInfo: fetchScanInfo,
    }, (state) => {
      setScanPersistence(state);
      const candidate = activeScanCandidate.current;
      if (state === null) {
        activeScanCandidate.current = null;
        return;
      }
      if (candidate !== null && state.scanId === candidate.id) {
        if (state.scan === 'saving') updateScanDurability((current) => beginProvisionalScan(current, candidate.snapshot, candidate.id));
        else if (state.scan === 'verifying') updateScanDurability(markScanVerifying);
        else if (state.scan === 'unknown' || state.scan === 'derived_stale') updateScanDurability(markScanUnknown);
        else if (state.scan === 'saved') {
          setScanStoragePhase('saved');
          setTagCommitId(candidate.id);
          updateScanDurability((current) => setScanDerivativesReady(confirmScanCommitted(current, candidate.id), state.occupancy === 'ready'));
          /* Registration is a separate stage that starts once the scan is committed and never blocks it. */
          const stage = registrationStage.current;
          if (stage !== null && stage.scanId === candidate.id) persistStageRef.current(stage);
        } else if (state.scan === 'error' && state.outcome === 'confirmed_not_committed') {
          updateScanDurability((current) => confirmScanNotCommitted(current, state.previousKept));
        }
      } else if (state.scan === 'saved' && state.scanId !== null && scanDurabilityRef.current.durableId === state.scanId) {
        updateScanDurability((current) => setScanDerivativesReady(current, state.occupancy === 'ready'));
      }
    }, (prepared) => {
      setEsp32Prepared(prepared);
      if (prepared === null) setRepresentation('mesh');
    });
  }
  const persistenceController = scanPersistenceController.current;
  /* The voxels shown when the operator picks them: the exact prepared bytes, decoded, with a status that never claims more than is verified. */
  const esp32VoxelState = useMemo(() => esp32VoxelPreviewState(esp32Prepared, scanPersistence), [esp32Prepared, scanPersistence]);
  const esp32SolverView = useMemo(() => esp32SolverState(esp32Prepared, scanPersistence), [esp32Prepared, scanPersistence]);
  /* A scan this phone did not just save (a restored session) has no local bytes: the voxels are read back from the device, for the scan on screen only. */
  const savedScanOnDevice = scanPersistence?.scan === 'saved' && scanPersistence.scanId !== null && scanPersistence.scanId === scanDurability.durableId;
  const localBytes = representation === 'esp32-preview' ? esp32Prepared?.preview != null : representation === 'esp32-solver' ? esp32Prepared?.occupancy != null : true;
  const deviceKind = representation === 'esp32-preview' ? 'preview' : 'solver';
  const deviceVoxels = useSavedEsp32Voxels(
    representation !== 'mesh' && !localBytes && savedScanOnDevice && objectId !== null && scanDurability.durableId !== null
      ? { objectId, sessionId: scanSessionId, kind: deviceKind, scanId: scanDurability.durableId, scanSha256: scanShaByFrameId.current.get(scanDurability.durableId) }
      : null,
  );
  const esp32VoxelView = useMemo<Esp32VoxelView | null>(() => {
    if (representation === 'esp32-preview' && esp32VoxelState?.artifact != null) return { kind: 'preview', artifact: esp32VoxelState.artifact, status: esp32VoxelState.status };
    if (representation === 'esp32-solver' && esp32SolverView?.occupancy != null) return { kind: 'solver', occupancy: esp32SolverView.occupancy, status: esp32SolverView.status };
    return representation !== 'mesh' ? deviceVoxels.view : null;
  }, [representation, esp32VoxelState, esp32SolverView, deviceVoxels.view]);

  useEffect(() => () => {
    scanDecodeClient.current?.dispose();
    scanDecodeClient.current = null;
    scanDecodePreviousPhase.current = null;
    scanEncodeOwnerGeneration.current += 1;
    scanEncodeClient.current?.dispose();
    scanEncodeClient.current = null;
    scanEncodePreviousPhase.current = null;
    continuationOwnerGeneration.current += 1;
    /* The scanner is closed while a merge runs: the operation ends here, visibly (cancelled), never in silence (TASK 05). */
    settleContinuationRef.current(null, { state: 'cancelled', code: 'viewer_closed', messageKey: 'scan.continuation.cancelled_viewer_closed' });
    continuationClient.current?.dispose();
    continuationClient.current = null;
    continuationActive.current = false;
  }, []);

  const waitForTagResult = (stage: ScanRegistrationStage): Promise<void> => {
    if (stage.tagFinal) return Promise.resolve();
    return new Promise<void>((resolve) => {
      let done = false;
      const timer = setTimeout(() => finish(), TAG_RESULT_WAIT_MS);
      const finish = (): void => {
        if (done) return;
        done = true;
        clearTimeout(timer);
        resolve();
      };
      stage.waiters.push(finish);
    });
  };

  /* Resolved exactly once per stage: occupancy, preview and the standalone write all use this one answer. */
  const resolveStageRegistration = (stage: ScanRegistrationStage): NonNullable<ScanRegistrationStage['resolution']> => {
    if (stage.resolution === null) {
      stage.resolution = (async () => {
        await waitForTagResult(stage);
        stage.windowClosed = true;
        const tag = stage.tagFinal ? stage.tagResult : null;
        if (stage.intent === 'fresh') {
          if (tag === null) return { artifact: null, conflict: null };
          const bound = bindRegistrationToScan(tag, stage.scanId);
          const binding = registrationBindingApplicability(bound, { geometryComputedAtMs: geometryGenerationRef.current, scanFrameId: stage.scanId });
          if (!binding.ok) {
            clientDiagnostics.warn('SCAN_REGISTRATION_NOT_APPLICABLE', { objectId: stage.objectId, sessionId: stage.sessionId, reason: binding.reason });
            return { artifact: null, conflict: null };
          }
          return { artifact: bound, conflict: null };
        }
        if (stage.extensionToBase === null) return { artifact: null, conflict: null };
        const decision = decideContinuationRegistration({
          base: stage.base, artifactB: tag, savedGeophones: stage.savedGeophones,
          extensionToBase: stage.extensionToBase, mergedScanFrameId: stage.scanId,
        });
        if (decision.kind === 'none') return { artifact: null, conflict: null };
        return { artifact: decision.artifact, conflict: decision.kind === 'conflict' ? decision.agreement : null };
      })();
    }
    return stage.resolution;
  };

  const persistStageRegistration = (stage: ScanRegistrationStage): void => {
    if (stage.persistStarted) return;
    stage.persistStarted = true;
    const owns = (): boolean => registrationStage.current === stage;
    void (async () => {
      const resolved = await resolveStageRegistration(stage);
      if (!owns()) return;
      if (resolved.artifact === null) {
        if (stage.intent === 'fresh') {
          /* The replaced scan frame no longer has a registration: remove the old standalone file. */
          try { await deleteSessionRegistration(stage.objectId, stage.sessionId); }
          catch (reason) {
            clientDiagnostics.warn('SCAN_REGISTRATION_DELETE_FAILED', { objectId: stage.objectId, sessionId: stage.sessionId, error: reason instanceof Error ? reason.message : String(reason) });
          }
        }
        if (owns()) setRegistrationStageView('idle');
        return;
      }
      if (resolved.conflict !== null) {
        setRegistrationNotice({ translationM: resolved.conflict.translationDeltaM, yawDeg: resolved.conflict.yawDeltaDeg });
        clientDiagnostics.warn('SCAN_REGISTRATION_CONFLICT', { objectId: stage.objectId, translationM: resolved.conflict.translationDeltaM, yawDeg: resolved.conflict.yawDeltaDeg });
      }
      setRegistrationStageView('saving');
      try {
        const result = await saveSessionRegistration(stage.objectId, stage.sessionId, encodeRegistrationArtifact(resolved.artifact), stage.scanSha256);
        if (!owns()) return;
        if (result?.ok !== true) throw new Error(result?.error ?? 'registration_rejected');
        publishRegistration({ objectId: stage.objectId, sessionId: stage.sessionId }, resolved.artifact);
        setRegistrationStageView('saved');
      } catch (reason) {
        if (!owns()) return;
        setRegistrationStageView('failed');
        clientDiagnostics.warn('SCAN_REGISTRATION_SAVE_FAILED', { objectId: stage.objectId, sessionId: stage.sessionId, error: reason instanceof Error ? reason.message : String(reason) });
      }
      void clientDiagnostics.flush();
    })();
  };
  persistStageRef.current = persistStageRegistration;

  const onTagRegistrationResult = useCallback((artifact: RegistrationArtifact | null, final: boolean): void => {
    provisionalTag.current = { artifact, final };
    if (!final) return;
    const stage = registrationStage.current;
    if (stage === null) {
      if (rejectedContinuation.current) {
        clientDiagnostics.info('SCAN_CONTINUATION_REGISTRATION_DISCARDED', {
          valid: artifact?.valid ?? null, reason: artifact?.reason ?? null, residualM: artifact?.residual_rms_m ?? null,
        });
      }
      return;
    }
    if (stage.windowClosed || stage.tagFinal) {
      clientDiagnostics.warn('SCAN_REGISTRATION_LATE_RESULT_DISCARDED', { objectId: stage.objectId, scanId: stage.scanId });
      return;
    }
    stage.tagResult = artifact;
    stage.tagFinal = true;
    for (const wake of stage.waiters.splice(0)) wake();
  }, []);

  const reloadSessionRegistration = useCallback((): void => {
    if (objectId === null || sessionId === null) return;
    const generation = storageGeneration.current;
    void loadSessionRegistration(objectId, sessionId).then((json) => {
      if (generation !== storageGeneration.current) return;
      publishRegistration({ objectId, sessionId }, json === null ? null : decodeRegistrationArtifact(json));
    }).catch((reason: unknown) => {
      clientDiagnostics.warn('SENSOR_REGISTRATION_RESTORE_FAILED', { objectId, sessionId, error: reason instanceof Error ? reason.message : String(reason) });
    });
  }, [objectId, sessionId, publishRegistration]);

  useEffect(() => {
    let cancelled = false;
    void deviceComputeProfilePromise.then((profile) => {
      if (cancelled) return;
      setComputeProfile(profile);
      clientDiagnostics.info('DEVICE_COMPUTE_PROFILE', {
        logicalProcessors: profile.reportedLogicalProcessors,
        reservedProcessors: profile.reservedLogicalProcessors,
        liveWorkerBudget: profile.liveWorkerBudget,
        postScanWorkerBudget: profile.postScanWorkerBudget,
        crossOriginIsolated: profile.crossOriginIsolated,
        sharedMemory: profile.sharedMemory,
        wasmThreads: profile.wasmThreads,
        webGpu: profile.webGpu,
        tier: profile.tier,
      });
      void clientDiagnostics.flush();
    });
    return () => { cancelled = true; };
  }, []);

  const selectMode = useCallback((mode: ScanMode): void => {
    const next = scanViewForMode(mode);
    setRepresentation('mesh');
    setScanMode(next.mode);
    setDisplay(next.display);
    clientDiagnostics.info('SCAN_RESULT_MODE', { mode, display: next.display });
  }, []);

  const toggleDisplay = useCallback((key: keyof ScanDisplayOptions): void => {
    setRepresentation('mesh');
    setScanMode(null);
    setDisplay((current) => {
      const next = toggleScanLayer({ mode: null, display: current }, key).display;
      clientDiagnostics.info('SCAN_RESULT_LAYER_TOGGLE', { layer: key, enabled: next[key] });
      return next;
    });
  }, []);

  /* Restore the object-owned scan every time the scanner feature is opened. */
  useEffect(() => {
    cancelScanEncode('Scanner owner changed.');
    cancelScanDecode('Scanner owner changed.');
    storageGeneration.current += 1;
    persistenceController.reset();
    updateScanDurability(() => emptyScanDurability());
    setContinuationPhase(null);
    scanLoadSession.current = null;
    sessionEvidenceLoad.current = null;
    savedTagArtifactRef.current = null;
    setTagCommitId(null);
    setSavedTagView(null);
    setSavedTagLoad(null);
    setSavedTagWrite(null);
    savedTagLayoutRef.current = null;
    setScanReadRetryable(false);
    scanIntent.current = 'fresh';
    continuationBase.current = null;
    continuationBaseRegistration.current = null;
    registrationStage.current = null;
    rejectedContinuation.current = false;
    provisionalTag.current = { artifact: null, final: false };
    setScanStorageError(null);
    applyGeometry(null);
    setLocalizationRunListing(null);
    publishRegistration(null, null);
    setRegistrationStageView('idle');
    setRegistrationNotice(null);

    const abandonScannerOwner = (): void => {
      storageGeneration.current += 1;
      cancelScanEncode('Scanner owner changed.');
      cancelScanDecode('Scanner owner changed.');
      continuationOwnerGeneration.current += 1;
      continuationClient.current?.cancel('Scanner owner changed.');
      continuationActive.current = false;
      continuationPreviousPhase.current = null;
      persistenceController.abandon();
    };

    if (objectId === null) {
      setScanStoragePhase('unbound');
      return abandonScannerOwner;
    }

    setScanStoragePhase('loading');
    return abandonScannerOwner;
  }, [objectId, sessionId, persistenceController, updateScanDurability, applyGeometry, publishRegistration, cancelContinuation, cancelScanEncode, cancelScanDecode]);

  useEffect(() => watchLocalization(objectId, scanSessionId, () => {
    sessionEvidenceLoad.current = null;
    setLocalizationRunListing(null);
    refreshEvidence((value) => value + 1);
  }), [objectId, scanSessionId]);

  useEffect(() => {
    if (objectId === null || storageActionsDisabled) return undefined;      /* a staged scan (no recording yet) is restored from 'staging' like any other */
    const key = `${objectId}/${scanSessionId}`;
    const shouldLoadScan = scanLoadSession.current !== key;
    const shouldLoadEvidence = sessionEvidenceLoad.current !== key;
    if (!shouldLoadScan && !shouldLoadEvidence) return undefined;
    const generation = storageGeneration.current;
    const decodeOwnerGeneration = scanDecodeOwnerGeneration.current;
    let cancelled = false;
    if (shouldLoadEvidence) {
      evidenceReady.current = Promise.all([
        retryPreemptedRead(() => fetchLocalizationRuns(objectId, scanSessionId)).then(
          (listing) => ({ ok: true as const, listing }),
          (reason: unknown) => ({ ok: false as const, reason }),
        ),
        loadSessionRegistration(objectId, scanSessionId).then(
          (json) => ({ ok: true as const, json }),
          (reason: unknown) => ({ ok: false as const, reason }),
        ),
        readScanTags(objectId, scanSessionId, () => cancelled || generation !== storageGeneration.current).then(
          (json) => ({ ok: true as const, json }),
          (reason: unknown) => ({ ok: false as const, reason }),
        ),
      ]).then(([geometryResult, registrationResult, tagsResult]) => {
        if (cancelled || generation !== storageGeneration.current) return;
        /* The saved tag layout is the baseline: after a reload a weaker look must still not replace it, and a continuation inherits it (issue #38). */
        let tagStatus: 'ready' | 'error' = tagsResult.ok ? 'ready' : 'error';
        if (tagsResult.ok && typeof tagsResult.json === 'string') {
          try {
            const artifact = decodeTagPositions(tagsResult.json);
            savedTagArtifactRef.current = { objectId, sessionId: scanSessionId, artifact };
            setSavedTagView(artifact);
            savedTagLayoutRef.current = { scanId: artifact.scan_frame_id ?? '', nodes: artifact.nodes.length, confirmed: artifact.nodes.filter((node) => node.confirmed).length };
            clientDiagnostics.info('SCAN_TAG_ARTIFACT_READBACK', {
              objectId, sessionId: scanSessionId, scanFrameId: artifact.scan_frame_id, durableScanId: scanDurabilityRef.current.durableId,
              matchesDurableScan: artifact.scan_frame_id === scanDurabilityRef.current.durableId, source: 'restored_sidecar',
              markers: artifact.nodes.map((node) => ({ tagId: node.tag_id, nodeId: node.node_id, confirmed: node.confirmed, xyzMm: [node.x_mm, node.y_mm, node.z_mm] })),
            });
          } catch (reason) {
            tagStatus = 'error';
            clientDiagnostics.warn('TAG_POSITIONS_RESTORE_FAILED', { objectId, sessionId: scanSessionId, error: reason instanceof Error ? reason.message : String(reason) });
          }
        }
        setSavedTagLoad({ key, status: tagStatus });
        /* A failed sub-request stays retryable (issue #22): only a fully loaded evidence set is remembered for this screen. */
        if (geometryResult.ok && registrationResult.ok && tagStatus === 'ready') sessionEvidenceLoad.current = key;
        if (geometryResult.ok) {
          applyGeometry(geometryResult.listing.geometry);
          setLocalizationRunListing({ ...geometryResult.listing, ...currentAttempt(geometryResult.listing, objectId, scanSessionId) });
        }
        else if (!isRequestCancellation(geometryResult.reason)) {
          const message = geometryResult.reason instanceof Error ? geometryResult.reason.message : String(geometryResult.reason);
          applyGeometry(null);
          setLocalizationRunListing(null);
          clientDiagnostics.warn('SENSOR_GEOMETRY_RESTORE_FAILED', { objectId, sessionId: scanSessionId, error: message });
        }
        if (!registrationResult.ok) {
          const message = registrationResult.reason instanceof Error ? registrationResult.reason.message : String(registrationResult.reason);
          publishRegistration(null, null);
          clientDiagnostics.warn('SENSOR_REGISTRATION_RESTORE_FAILED', { objectId, sessionId: scanSessionId, error: message });
        } else if (registrationResult.json === null) publishRegistration(null, null);
        else {
          /* Restored into the raw mirror too; every consumer still applies the predicate against the loaded scan. */
          try { publishRegistration({ objectId, sessionId: scanSessionId }, decodeRegistrationArtifact(registrationResult.json)); }
          catch (reason) {
            const message = reason instanceof Error ? reason.message : String(reason);
            publishRegistration(null, null);
            clientDiagnostics.warn('SENSOR_REGISTRATION_RESTORE_FAILED', { objectId, sessionId: scanSessionId, error: message });
          }
        }
        void clientDiagnostics.flush();
      });
    }
    if (!shouldLoadScan) return () => { cancelled = true; };
    void loadObjectScanArtifact(objectId, scanSessionId).then(
      async (artifact) => {
        if (cancelled || generation !== storageGeneration.current || decodeOwnerGeneration !== scanDecodeOwnerGeneration.current) return;
        if (artifact === null) {
          scanLoadSession.current = key;
          setScanStoragePhase('none');
          clientDiagnostics.info('SCAN_RESULT_NOT_SAVED', { objectId, sessionId: scanSessionId });
          void clientDiagnostics.flush();
          void persistenceController.reconcile(objectId, scanSessionId, null);
          return;
        }

        setScanStoragePhase('reading');
        scanDecodePreviousPhase.current = 'loading';
        const decoder = scanDecodeClient.current ?? (scanDecodeClient.current = new ScanDecodeClient());
        let decodedResult: Awaited<ReturnType<ScanDecodeClient['decode']>> | null = null;
        try {
          decodedResult = await decoder.decode(artifact, {
            generation: decodeOwnerGeneration,
            transferInput: true,
            budgetLimitBytes: SCAN_DECODE_TRANSIENT_BUDGET_BYTES,
            onFallback: () => clientDiagnostics.warn('SCAN_RESULT_RESTORE_WORKER_UNAVAILABLE', {
              objectId, sessionId: scanSessionId, reason: 'Worker is unavailable',
            }),
          });
          if (cancelled || generation !== storageGeneration.current || decodeOwnerGeneration !== scanDecodeOwnerGeneration.current) {
            releaseScanDecodeResult(decodedResult);
            return;
          }
          scanDecodePreviousPhase.current = null;
          const resolvedScan = await resolveDeviceScan(decodedResult);
          if (cancelled || generation !== storageGeneration.current || decodeOwnerGeneration !== scanDecodeOwnerGeneration.current) {
            releaseScanDecodeResult(decodedResult);
            return;
          }
          const restored = resolvedScan.snapshot;
          const loadedIdentity = resolvedScan.identity;
          if (restored.pointCount <= 0) {
            releaseScanDecodeResult(decodedResult);
            decodedResult = null;
            throw new Error('scan.error.no_stable_surface');
          }
          const loadedScanId = loadedIdentity.frameId;
          if (loadedIdentity.sha256 !== undefined) scanShaByFrameId.current.set(loadedScanId, loadedIdentity.sha256);
          const restoreSummary = Object.freeze({
            objectId,
            sessionId: scanSessionId,
            bytes: loadedIdentity.byteLength,
            scanId: loadedIdentity.frameId,
            scanCrc32: loadedIdentity.crc32,
            stablePoints: restored.pointCount,
            tentativePoints: restored.tentativePointCount,
            manualPoints: restored.manualControlPoints.length,
            operatorEdges: restored.operatorEdges.length,
            decodeCounters: decodedResult.counters,
          });
          clientDiagnostics.info('SCAN_RESULT_RESTORE_VALIDATED', restoreSummary);
          /* Defer the best-effort flush until reconciliation commits; diagnostics never gate restore authority. */
          let decodedOccupancy: DecodedOccupancyArtifact | null = null;
          /* The restored registration is embedded only if it is bound to exactly this scan and geometry. */
          const buildOccupancy = async () => {
            await evidenceReady.current;
            const bytes = buildSessionOccupancyArtifact(restored, loadedIdentity, Date.now(), registrationEmbedFor(loadedScanId));
            decodedOccupancy = decodeOccupancySolverArtifact(bytes);
            clientDiagnostics.info('SCAN_OCCUPANCY_DERIVED', { scan: loadedIdentity.frameId, ...solverOccupancyDiagnostics(restored, decodedOccupancy) });
            return bytes;
          };
          const buildPreview = async (occupancyArtifact: Uint8Array | null) => {
            await evidenceReady.current;
            if (occupancyArtifact !== null && decodedOccupancy === null) {
              decodedOccupancy = decodeOccupancySolverArtifact(occupancyArtifact);
            }
            return buildVoxelPreviewArtifact(restored, loadedIdentity, {
              occupancyArtifact,
              decodedOccupancy,
              identity: loadedIdentity,
              registration: registrationEmbedFor(loadedScanId),
            });
          };
          void persistenceController.reconcile(objectId, scanSessionId, null, buildOccupancy, buildPreview, loadedScanId, loadedIdentity).then((reconciled) => {
            if (cancelled || generation !== storageGeneration.current || decodeOwnerGeneration !== scanDecodeOwnerGeneration.current) return;
            scanLoadSession.current = key;
            if (reconciled?.scan === 'saved' && reconciled.scanId === loadedScanId) {
              updateScanDurability((current) => reconcileDurableScan(current, restored, loadedScanId, reconciled.occupancy === 'ready'));
            } else {
              updateScanDurability((current) => markScanUnknown(beginProvisionalScan(emptyScanDurability(), restored, loadedScanId)));
            }
            selectMode('quality');
            setScanStoragePhase('loaded');
            clientDiagnostics.info('SCAN_RESULT_RESTORED', {
              objectId,
              sessionId: scanSessionId,
              bytes: restoreSummary.bytes,
              stablePoints: restored.pointCount,
              tentativePoints: restored.tentativePointCount,
              manualPoints: restored.manualControlPoints.length,
              operatorEdges: restored.operatorEdges.length,
            });
            void clientDiagnostics.flush();
          });
          decodedResult = null;
        }
        catch (reason) {
          if (decodedResult !== null) releaseScanDecodeResult(decodedResult);
          scanDecodePreviousPhase.current = null;
          if (cancelled || generation !== storageGeneration.current || decodeOwnerGeneration !== scanDecodeOwnerGeneration.current ||
              reason instanceof ScanDecodeCancelledError) return;
          scanLoadSession.current = key;
          const message = reason instanceof Error ? reason.message : String(reason);
          setScanReadRetryable(message !== 'scan.error.no_stable_surface');
          setScanStorageError(TranslatedError.fromKey(message === 'scan.error.no_stable_surface'
            ? 'scan.error.no_stable_surface'
            : 'scan.error.restore_failed'));
          setScanStoragePhase('error');
          clientDiagnostics.warn('SCAN_RESULT_RESTORE_FAILED', { objectId, sessionId: scanSessionId, error: message });
          void clientDiagnostics.flush();
        }
      },
      (reason) => {
        if (cancelled || generation !== storageGeneration.current || decodeOwnerGeneration !== scanDecodeOwnerGeneration.current) return;
        scanLoadSession.current = key;
        const message = reason instanceof Error ? reason.message : String(reason);
        setScanReadRetryable(true);
        setScanStorageError(reason);
        setScanStoragePhase('error');
        void persistenceController.reconcile(objectId, scanSessionId, null);
        clientDiagnostics.warn('SCAN_RESULT_RESTORE_FAILED', { objectId, sessionId: scanSessionId, error: message });
        void clientDiagnostics.flush();
      },
    );

    return () => {
      cancelled = true;
      cancelScanDecode('Saved scan load effect ended.');
    };
  }, [objectId, scanSessionId, evidenceRevision, scanLoadAttempt, persistenceController, selectMode, storageActionsDisabled, updateScanDurability, applyGeometry, publishRegistration, cancelScanDecode]);

  /* Retry loading the saved scan (and any sensor evidence that failed) without leaving the scanner screen. */
  const retryScanLoad = useCallback((): void => {
    if (objectId === null) return;
    scanLoadSession.current = null;
    setScanReadRetryable(false);
    setScanStorageError(null);
    setScanStoragePhase('loading');
    setScanLoadAttempt((attempt) => attempt + 1);
  }, [objectId, sessionId]);

  const handleScanIntent = useCallback((intent: ScanStartIntent): boolean => {
    cancelScanDecode('A newer scanner intent was requested.');
    cancelScanEncode('A newer scanner intent was requested.');
    cancelContinuation('A newer scanner intent was requested.');
    setScanStorageError(null);
    if (intent === 'continue') {
      const base = authoritativeSnapshot(scanDurability);
      if (!continueAvailable(scanDurability) || base === null || base.pointCount <= 0) {
        setScanStorageError(TranslatedError.fromKey('scan.error.continue_unavailable'));
        return false;
      }
      continuationBase.current = base;
      scanIntent.current = 'continue';
      setScanIntentState('continue');
      /* Keep the base registration only if it is applicable to the durable base scan right now. */
      const baseRegistration = registrationForSession.current;
      continuationBaseRegistration.current = baseRegistration !== null && baseRegistration.objectId === objectId && baseRegistration.sessionId === sessionId &&
        registrationApplicability(baseRegistration.artifact, { geometryComputedAtMs: geometryGenerationRef.current, scanFrameId: scanDurability.durableId }).ok
        ? baseRegistration.artifact
        : null;
      clientDiagnostics.info('SCAN_CONTINUATION_REQUEST', {
        objectId,
        stablePoints: base.pointCount,
        freeVoxels: base.knownFreeVoxelCount,
        unknownVoxels: base.unknownCandidateVoxelCount,
      });
      void clientDiagnostics.flush();
      return true;
    }

    scanIntent.current = 'fresh';
    setScanIntentState('fresh');
    continuationBase.current = null;
    /* MAX-405: the previous registration belongs to the frame being replaced; drop it from memory now. */
    continuationBaseRegistration.current = null;
    registrationStage.current = null;
    freshClearedRegistration.current = true;
    publishRegistration(null, null);
    setRegistrationNotice(null);
    setRegistrationStageView('idle');
    clientDiagnostics.info('SCAN_REPLACEMENT_REQUEST', {
      objectId,
      previousSavedScanKeptUntilCommit: savedScanAvailable(scanDurability),
    });
    void clientDiagnostics.flush();
    return true;
  }, [objectId, sessionId, scanDurability, publishRegistration, cancelContinuation, cancelScanEncode, cancelScanDecode]);

  /*
   * The launch ended and no immersive session is active. If Fresh already dropped the registration from memory but capture never began
   * (WebXR missing, permission denied, requestSession rejected), nothing was replaced: put the saved registration back (issue #23).
   */
  const handleScanLaunchAborted = useCallback((): void => {
    if (scanDurabilityRef.current.captureActive || !freshClearedRegistration.current) return;
    freshClearedRegistration.current = false;
    reloadSessionRegistration();
  }, [reloadSessionRegistration]);

  const handleSessionActiveChange = useCallback((active: boolean): void => {
    clientDiagnostics.crumb('APP_XR_SESSION_ACTIVE', { active });
    setXrSessionActive(active);
    if (!active) {
      cancelScanDecode('Scanner session ended.');
      cancelScanEncode('Scanner session ended.');
      cancelContinuation('Scanner session ended.', true);
    }
    if (!active && scanDurabilityRef.current.captureActive) {
      const stateAtSessionEnd = scanDurabilityRef.current;
      updateScanDurability((current) => captureAborted(current));
      if (stateAtSessionEnd.phase === 'none') setScanStoragePhase(objectId === null ? 'unbound' : 'none');
      if (freshClearedRegistration.current) {
        /* Finish hands a scan over in the same tick; if none arrived the Fresh capture was aborted and the old registration still stands. */
        setTimeout(() => {
          if (!freshClearedRegistration.current) return;
          freshClearedRegistration.current = false;
          reloadSessionRegistration();
        }, 0);
      }
    }
  }, [objectId, updateScanDurability, reloadSessionRegistration, cancelContinuation, cancelScanEncode, cancelScanDecode]);

  /* The B -> A transform the tags of the finished Continue gave (issue #45); it is the registration of the merge. */
  const relockSeed = useRef<{ yaw: number; tx: number; ty: number; tz: number } | null>(null);
  const relockSummaryRef = useRef<RelockSummary | null>(null);
  type ConsumedCheckpointSeed = DurableCheckpointIdentity & { key: string; baseId: string | null; requiresTags?: boolean };
  const handleScanReady = useCallback((incoming: ScanPointCloudSnapshot | null, meta?: ScanFinishMeta, usedDraft?: DraftRecord, usedCheckpoint?: ConsumedCheckpointSeed): void => {
    clientDiagnostics.crumb('APP_HANDLE_SCAN_READY', { step: 'enter', points: incoming?.pointCount ?? null, intent: scanIntent.current, checkpoint: usedCheckpoint !== undefined });
    setScanStorageError(null);
    relockSeed.current = incoming === null ? null : meta?.relockTransform ?? null;
    relockSummaryRef.current = incoming === null ? null : meta?.relock ?? null;

    if (incoming === null) {
      consumedCheckpointRef.current = null;
      setLiveTagAnchors([]); // a new scanner generation: anchors of the previous scan do not carry over
      excludedScanTagsRef.current = new Set();
      setExcludedScanTags(excludedScanTagsRef.current);
      setTagAnchorsDelivered(false);
      setTagCommitId(null);
      activeScanCandidate.current = null;
      tagUploadKeyRef.current = null;
      setTagOwner({ baseId: scanDurabilityRef.current.durableId, frame: scanIntent.current === 'continue' ? 'pending' : 'fresh' });
      /*
       * The null callback marks XR startup. Keep the current durable scan and
       * its storage presentation intact until a replacement candidate exists.
       */
      const current = scanDurabilityRef.current;
      cancelScanDecode('A new scanner generation started.');
      cancelScanEncode('A new scanner generation started.');
      cancelContinuation('A new scanner generation started.');
      provisionalTag.current = { artifact: null, final: false };
      rejectedContinuation.current = false;
      registrationStage.current = null;
      updateScanDurability((state) => captureStarted(state, scanIntent.current));
      if (shouldShowScanningPresentation(current)) {
        setScanStoragePhase(objectId === null ? 'unbound' : 'scanning');
      }
      return;
    }

    freshClearedRegistration.current = false;
    const intentAtFinish = scanIntent.current;
    if (intentAtFinish === 'continue') {
      const base = continuationBase.current;
      if (base === null) {
        setScanStorageError(TranslatedError.fromKey('scan.error.continue_base_missing'));
        setScanStoragePhase('error');
        clientDiagnostics.warn('SCAN_CONTINUATION_REJECTED', { objectId, reason: 'missing durable base' });
        void clientDiagnostics.flush();
        return;
      }

      const previousPhase = scanStoragePhase;
      const seed = relockSeed.current;
      const baseId = scanDurabilityRef.current.durableId;
      const stored = savedTagArtifactRef.current;
      const baseLayout = stored?.objectId === objectId && stored.sessionId === scanSessionId &&
        stored.artifact.scan_frame_id === scanDurabilityRef.current.durableId ? stored.artifact : null;
      const relockSummary = relockSummaryRef.current;
      const token = continuationLedger.current!.begin();
      continuationIncoming.current = { snapshot: incoming, seed, relock: relockSummary, baseScanId:baseId,
        firstDepthLock:meta?.firstDepthLock,tagCorrespondences:meta?.tagCorrespondences };
      /* Overlap refines an existing tag lock. It cannot replace one. */
      const gate = continuationGate(seed, relockSummary);
      clientDiagnostics.info('SCAN_CONTINUATION_STARTED', {
        objectId, operation: token, basePoints: base.pointCount, extensionPoints: incoming.pointCount, locked: gate.ok,
        tagsInSavedScan: relockSummary?.baseTags ?? null, tagsFound: relockSummary?.found ?? null, tagsNeeded: relockSummary?.needed ?? null,
        lockReason: gate.ok ? null : relockSummary?.reason ?? gate.code,
        supportTagIds: relockSummary?.supportTagIds, lastCandidate: relockSummary?.lastCandidate,
      });
      if (!gate.ok) {
        const detailKey = ({
          base_tags_insufficient: 'scan.continuation.tags.base_insufficient',
          tags_not_found: 'scan.continuation.tags.not_found',
          collinear: 'scan.continuation.tags.collinear',
          distance_mismatch: 'scan.continuation.tags.distance_mismatch',
          residual_too_high: 'scan.continuation.tags.residual_too_high',
          tags_not_locked: 'scan.continuation.tags.not_locked',
          origin_reset: 'xr.relock.restart',
          ambiguous: 'xr.relock.reason.ambiguous',
        } as const)[gate.code];
        const detail = translate(localeRef.current, detailKey, { count: relockSummary?.baseTags ?? 0, found: relockSummary?.found ?? 0, needed: relockSummary?.needed ?? 3 });
        setScanStorageError(TranslatedError.fromKey('scan.error.continue_requires_tags', { detail }));
        clientDiagnostics.warn('SCAN_CONTINUATION_REJECTED', { objectId, reason: gate.code, relock: relockSummary });
        settleContinuation(token, { state: 'rejected', code: gate.code, messageKey: 'scan.error.continue_requires_tags', params: { detail } }, { relock: relockSummary });
        scanIntent.current = 'fresh';
        /* The saved scan and its registration stay available for another Continue in the same workflow. */
        rejectedContinuation.current = true;
        return;
      }
      const generation = ++continuationOwnerGeneration.current;
      continuationPreviousPhase.current = previousPhase;
      continuationActive.current = true;
      setContinuationPhase('registration');
      setScanStoragePhase('continuing');
      const client = continuationClient.current ?? (continuationClient.current = new ContinuationClient());
      if (seed !== null) clientDiagnostics.info('SCAN_CONTINUATION_SEEDED', { yawDeg: Math.round(seed.yaw * 5729.578) / 100, tx: Math.round(seed.tx * 1000) / 1000, ty: Math.round(seed.ty * 1000) / 1000, tz: Math.round(seed.tz * 1000) / 1000 });
      clientDiagnostics.beginOperation('continue_merge', { basePoints: base.pointCount, extensionPoints: incoming.pointCount });
      void client.continue(base, incoming, {
        generation,
        seed,
        tagCorrespondences: meta?.tagCorrespondences,
        budgetLimitBytes: computeProfile === null
          ? CONTINUATION_TRANSIENT_BUDGET_BYTES
          : Math.min(CONTINUATION_TRANSIENT_BUDGET_BYTES, computeProfile.postScanMemoryBudgetBytes),
        onPhase: (phase) => {
          if (generation === continuationOwnerGeneration.current) setContinuationPhase(phase);
        },
      }).then((merged) => {
        if (generation !== continuationOwnerGeneration.current) { clientDiagnostics.endOperation('continue_merge', 'CANCELLED'); return; }      /* superseded: whoever superseded it settled it */
        continuationActive.current = false;
        setContinuationPhase(null);
        continuationPreviousPhase.current = null;
        if (!merged.ok) {
          clientDiagnostics.endOperation('continue_merge', 'FAILED', { reason: merged.reason });
          if (usedDraft === undefined && continuationDraftKey !== null && baseId !== null && seed !== null) {
            try {
              const draft = { id:crypto.randomUUID(), baseId, geometryGeneration:meta?.tagEvidence === undefined
                ? geometryGenerationRef.current : meta.tagEvidence.geometryGeneration,
                bytes:encodeScanArtifact(incoming), meta:{
                relockTransform:seed, relock:meta?.relock, firstDepthLock:meta?.firstDepthLock, tagCorrespondences:meta?.tagCorrespondences,
                tagEvidence:meta?.tagEvidence,
              } };
              const record = { key:continuationDraftKey,draft,durable:false };
              setContinuationDraft(record);
              void saveContinuationDraft(continuationDraftKey,draft).then(() => {
                setContinuationDraft(current => current === record ? { ...record,durable:true } : current);
                setDraftStorageError(current => current === continuationDraftKey ? null : current);
              }, error => {
                setDraftStorageError(continuationDraftKey);
                clientDiagnostics.warn('SCAN_CONTINUATION_DRAFT_SAVE_FAILED', { error:String(error) });
              });
            } catch (error) {
              setDraftStorageError(continuationDraftKey);
              clientDiagnostics.warn('SCAN_CONTINUATION_DRAFT_SAVE_FAILED', {error:String(error)});
            }
          }
          setScanStoragePhase(previousPhase);
          /* The cause is shown as its own, localised sentence; the English `reason` stays in the log. */
          const shownReason = merged.refusal === undefined ? merged.reason : translate(localeRef.current, `scan.continuation.refusal.${merged.refusal}`);
          setScanStorageError(TranslatedError.fromKey('scan.error.continue_not_saved', { reason: shownReason }));
          clientDiagnostics.warn('SCAN_CONTINUATION_REJECTED', {
            objectId,
            /* what decided it comes first: should a record ever lose its tail, these stay */
            why: merged.diagnostics?.rejectionReason ?? merged.diagnostics?.failedGates?.join('+') ?? 'input',
            inliers: merged.diagnostics?.inliers ?? null,
            overlapPercent: merged.diagnostics === null ? null : Math.round(merged.diagnostics.overlapRatio * 100),
            rmsMm: merged.diagnostics === null ? null : Math.round(merged.diagnostics.rmsMeters * 1000),
            nearbyAttempt: merged.diagnostics?.nearbyAttempt ?? null,
            reason: merged.reason,
            diagnostics: merged.diagnostics === null ? null : { ...merged.diagnostics, nearbyAttempt: undefined },
            refusal: merged.refusal ?? null,
          });

          settleContinuation(token, { state: 'rejected', code: 'registration_rejected', messageKey: 'scan.error.continue_not_saved', params: { reason: shownReason } }, merged.diagnostics);
          scanIntent.current = 'fresh';
          /* Keep the durable base and its registration available for another Continue attempt. */
          rejectedContinuation.current = true;
          return;
        }
        if (meta?.firstDepthLock !== undefined && !withinRelockBounds(meta.firstDepthLock, merged.extensionToBase)) {
          const detail = translate(localeRef.current, 'xr.relock.lost');
          setScanStoragePhase(previousPhase);
          setScanStorageError(TranslatedError.fromKey('scan.error.continue_requires_tags', { detail }));
          const delta = relockTransformDelta(meta.firstDepthLock, merged.extensionToBase);
          clientDiagnostics.warn('SCAN_CONTINUATION_REJECTED', { objectId, reason: 'transform_shift', ...delta });
          settleContinuation(token, { state: 'rejected', code: 'transform_shift', messageKey: 'scan.error.continue_requires_tags', params: { detail } }, delta);
          scanIntent.current = 'fresh';
          rejectedContinuation.current = true;
          return;
        }
        let savedGeophones: RegistrationGeophonePositions | undefined;
        if (usedDraft !== undefined && usedDraft.draft.geometryGeneration !== geometryGenerationRef.current) {
          setScanStoragePhase(previousPhase);
          setScanStorageError(TranslatedError.fromKey('scan.continuation.draft_geometry_changed'));
          settleContinuation(token,{state:'rejected',code:'draft_geometry_changed',messageKey:'scan.continuation.draft_geometry_changed'});
          scanIntent.current = 'fresh';
          return;
        }
        if (meta?.resolveTags !== undefined) {
          const saved = new Map<number, SavedRelockPosition>();
          const baseRegistration = continuationBaseRegistration.current;
          for (const tag of baseRegistration?.bindings ?? []) {
            const [x,y,z] = tag.position_scan_m;
            saved.set(tag.tag_id, { tagId: tag.tag_id, positionMm: [x*1000,-z*1000,y*1000], confirmed: false });
          }
          if (baseLayout !== null) {
            const [x,y,z] = baseLayout.main_scan_position_mm;
            for (const tag of baseLayout.nodes) {
              saved.set(tag.tag_id, { tagId: tag.tag_id, positionMm: [x+tag.x_mm,y+tag.y_mm,z+tag.z_mm], confirmed: tag.confirmed });
            }
          }
          for (const tag of baseRegistration?.geophone_positions?.positions ?? []) {
            saved.set(tag.tag_id, { tagId: tag.tag_id, positionMm: [tag.x_mm,tag.y_mm,tag.z_mm], confirmed: true });
          }
          const tags = meta.resolveTags(merged.extensionToBase, [...saved.values()]);
          const layoutGeneration = baseLayout?.geometry_computed_at_ms;
          if (tags.remoteOnly && (layoutGeneration == null || layoutGeneration === geometryGenerationRef.current)) {
            const confirmedNow = new Set(tags.anchors.filter(tag => tag.confirmed).map(tag => tag.tagId));
            const positions = [...saved.values()].flatMap(({ tagId, positionMm: [x_mm,y_mm,z_mm], confirmed }) => {
              if ((!confirmed && !confirmedNow.has(tagId)) || tagId < 1 || tagId > 4) return [];
              if (![x_mm,y_mm,z_mm].every(Number.isSafeInteger)) return [];
              const id = tagId as 1|2|3|4;
              return [{ node_id: id, tag_id: id, x_mm, y_mm, z_mm }];
            });
            if (positions.length > 0) savedGeophones = { source:'APRILTAG_CENTER_APPROX',frame:'project_z_up_mm',positions };
          }
          setLiveTagAnchors(tags.anchors);
          setTagAnchorsDelivered(true);
          provisionalTag.current = { artifact: tags.registration, final: true };
        }
        clientDiagnostics.info('SCAN_CONTINUATION_REGISTERED', {
          objectId,
          inliers: merged.diagnostics.inliers,
          overlapPercent: Math.round(merged.diagnostics.overlapRatio * 100),
          rmsMm: Math.round(merged.diagnostics.rmsMeters * 1000),
          yawDegrees: Number((merged.diagnostics.yawRadians * 180 / Math.PI).toFixed(1)),
          translation: merged.diagnostics.translation.map((value) => Number(value.toFixed(3))),
          mergedStablePoints: merged.snapshot.pointCount,
          tagRefinement: merged.diagnostics.tagRefinement,
          annotationsTruncated: merged.diagnostics.annotationsTruncated ?? false,
          nearbyAttempt: merged.diagnostics.nearbyAttempt ?? null,
        });
        const evidenceMerge = merged.diagnostics.evidenceMerge;
        if (evidenceMerge !== undefined) {
          const { tsdf: tsdfMerge, occupancy: occupancyMerge } = evidenceMerge;
          clientDiagnostics.info('SCAN_TSDF_MERGE_INPUT', { baseTsdf: tsdfMerge.baseCount, extensionTsdf: tsdfMerge.extensionCount });
          clientDiagnostics.info('SCAN_TSDF_MERGE_TRANSFORM', {
            gridPreserving: tsdfMerge.gridPreserving, gridReason: tsdfMerge.gridReason,
            yawDegrees: Number((merged.extensionToBase.yaw * 180 / Math.PI).toFixed(2)),
            translation: [merged.extensionToBase.tx, merged.extensionToBase.ty, merged.extensionToBase.tz].map((value) => Number(value.toFixed(3))),
          });
          clientDiagnostics.info('SCAN_TSDF_MERGE_ADMISSION', { admittedBase: tsdfMerge.admittedBase, admittedExtension: tsdfMerge.admittedExtension, duplicates: tsdfMerge.duplicateCount });
          clientDiagnostics.info('SCAN_TSDF_MERGE_OUTPUT', { outputTsdf: tsdfMerge.outputCount, scan: merged.snapshot.pointCount });
          clientDiagnostics.info('SCAN_OCCUPANCY_MERGE_COVERAGE', { ...occupancyMerge });
          /* a merge that kept none of B's certified surface would show the first scan alone under a success banner */
          if (tsdfMerge.extensionCount > 0 && tsdfMerge.admittedExtension === 0) clientDiagnostics.warn('SCAN_TSDF_MERGE_EXTENSION_EXCLUDED', { extensionTsdf: tsdfMerge.extensionCount });
        }
        clientDiagnostics.endOperation('continue_merge', 'COMPLETE', { mergedStablePoints: merged.snapshot.pointCount });
        settleContinuation(token, { state: 'success', code: 'merged', messageKey: null }, merged.diagnostics);
        void clientDiagnostics.flush();
        setTagOwner((owner) => ({ ...owner, frame: merged.extensionToBase, baseLayout }));
        void finalizeScanReady(merged.snapshot, intentAtFinish, merged.extensionToBase, savedGeophones, usedCheckpoint);
      }).catch((reason: unknown) => {
        if (generation !== continuationOwnerGeneration.current) { clientDiagnostics.endOperation('continue_merge', 'CANCELLED'); return; }
        continuationActive.current = false;
        setContinuationPhase(null);
        continuationPreviousPhase.current = null;
        setScanStoragePhase(previousPhase);
        scanIntent.current = 'fresh';
        const message = reason instanceof Error ? reason.message : String(reason);
        clientDiagnostics.endOperation('continue_merge', 'FAILED', { reason: message });
        const budgetParams = reason instanceof ContinuationBudgetExceededError
          ? { estimate: formatNumber(locale, reason.estimate.estimatedBytes), limit: formatNumber(locale, reason.estimate.limitBytes) }
          : null;
        const outcome: ContinuationOutcome = budgetParams !== null
          ? { state: 'rejected', code: 'memory_budget', messageKey: 'scan.continuation.memory_budget_exceeded', params: budgetParams }
          : reason instanceof ContinuationCancelledError
            ? { state: 'cancelled', code: 'cancelled', messageKey: 'scan.continuation.cancelled' }
            : reason instanceof ContinuationTimeoutError
              ? { state: 'error', code: 'worker_timeout', messageKey: 'scan.continuation.timeout' }
              : { state: 'error', code: 'worker_error', messageKey: 'scan.continuation.failed', params: { reason: message } };
        setScanStorageError(TranslatedError.fromKey(outcome.messageKey as 'scan.continuation.cancelled', outcome.params));
        clientDiagnostics.warn('SCAN_CONTINUATION_REJECTED', { objectId, reason: message });
        settleContinuation(token, outcome, { error: message });
        void clientDiagnostics.flush();
      });
      return;
    }

    void finalizeScanReady(incoming, intentAtFinish, null, undefined, usedCheckpoint);

    async function finalizeScanReady(
      snapshot: ScanPointCloudSnapshot,
      intentAtFinish: ScanStartIntent,
      extensionToBase: RigidTransform | null,
      savedGeophones?: RegistrationGeophonePositions,
      usedCheckpoint?: ConsumedCheckpointSeed,
    ): Promise<void> {
    clientDiagnostics.crumb('APP_FINALIZE_SCAN_READY', { step: 'enter', points: snapshot.pointCount, intent: intentAtFinish });
    selectMode('quality');
    clientDiagnostics.info('SCAN_RESULT_READY', {
      stablePoints: snapshot.pointCount,
      tentativePoints: snapshot.tentativePointCount,
      manualPoints: snapshot.manualControlPoints.length,
      operatorEdges: snapshot.operatorEdges.length,
      freeVoxels: snapshot.knownFreeVoxelCount,
      unknownVoxels: snapshot.unknownCandidateVoxelCount,
      occupancyEnvelopeComponents: snapshot.occupancyEnvelopeComponentCount,
      quarantinedSurfaceComponents: snapshot.occupancyQuarantinedSurfaceComponentCount,
      quarantinedSurfacePoints: snapshot.occupancyQuarantinedSurfacePointCount,
      bridgeRescanComponents: snapshot.occupancyBridgeRescanComponentCount,
      bridgeEvidenceTruncated: snapshot.occupancyBridgeEvidenceTruncated,
    });
    void clientDiagnostics.flush();

    if (objectId === null) {
      if (intentAtFinish !== 'continue') {
        updateScanDurability((current) => confirmScanNotCommitted(beginProvisionalScan(current, snapshot, 'unbound'), current.durableSnapshot !== null));
      }
      setScanStorageError(TranslatedError.fromKey('scan.error.no_object_selected'));
      setScanStoragePhase('error');
      return;
    }

    const previousEncodePhase = scanEncodePreviousPhase.current ?? scanStoragePhase;
    cancelScanEncode('A newer scan finish superseded this encode.');
    const encodeGeneration = scanEncodeOwnerGeneration.current;
    const encodeOwner = { objectId, sessionId };
    const generation = ++storageGeneration.current;
    scanEncodePreviousPhase.current = previousEncodePhase;
    setScanStorageError(null);
    setScanStoragePhase('preparing');
    clientDiagnostics.crumb('APP_FINALIZE_SCAN_READY', { step: 'before_encode' });
    const encoder = scanEncodeClient.current ?? (scanEncodeClient.current = new ScanEncodeClient());
    const encodeOpId = clientDiagnostics.beginOperation('scan_encode', { objectId, sessionId: scanSessionId, stablePoints: snapshot.pointCount });
    let encoded: ScanEncodeResult;
    try {
      encoded = await encoder.encode(snapshot, {
        generation: encodeGeneration,
        budgetLimitBytes: computeProfile === null
          ? SCAN_ENCODE_TRANSIENT_COPY_BUDGET_BYTES
          : Math.min(SCAN_ENCODE_TRANSIENT_COPY_BUDGET_BYTES, computeProfile.postScanMemoryBudgetBytes),
        onFallback: () => {
          clientDiagnostics.warn('SCAN_ENCODE_SYNC_FALLBACK', {
            objectId, sessionId: scanSessionId, reason: 'Worker is unavailable',
          });
          void clientDiagnostics.flush();
        },
      });
    }
    catch (reason) {
      const message = reason instanceof Error ? reason.message : String(reason);
      clientDiagnostics.endOperation(encodeOpId, reason instanceof ScanEncodeCancelledError ? 'CANCELLED' : 'FAILED', { error: message });
      if (encodeGeneration !== scanEncodeOwnerGeneration.current ||
          scanEncodeOwner.current.objectId !== encodeOwner.objectId ||
          scanEncodeOwner.current.sessionId !== encodeOwner.sessionId ||
          generation !== storageGeneration.current ||
          reason instanceof ScanEncodeCancelledError) return;
      scanEncodePreviousPhase.current = null;
      if (intentAtFinish !== 'continue') {
        updateScanDurability((current) => confirmScanNotCommitted(beginProvisionalScan(current, snapshot, 'unencoded'), current.durableSnapshot !== null));
      }
      setScanStorageError(TranslatedError.fromKey(message === SCAN_ANNOTATION_CAPACITY_ERROR
        ? SCAN_ANNOTATION_CAPACITY_ERROR
        : 'scan.error.prepare_failed'));
      setScanStoragePhase('error');
      clientDiagnostics.warn('SCAN_RESULT_SAVE_FAILED', { objectId, sessionId: scanSessionId, stage: 'encode', error: message });
      void clientDiagnostics.flush();
      return;
    }

    if (encodeGeneration !== scanEncodeOwnerGeneration.current ||
        scanEncodeOwner.current.objectId !== encodeOwner.objectId ||
        scanEncodeOwner.current.sessionId !== encodeOwner.sessionId ||
        generation !== storageGeneration.current) {
      clientDiagnostics.endOperation(encodeOpId, 'CANCELLED');
      releaseScanEncodeResult(encoded);
      return;
    }
    clientDiagnostics.endOperation(encodeOpId, 'COMPLETE', { scanId: encoded.identity.frameId, bytes: encoded.bytes.byteLength });
    scanEncodePreviousPhase.current = null;
    /* The ESP32 gets the scan only as an identity file; voxels and node positions are bound to it. The points stay on this phone. */
    const deviceUpload = prepareDeviceScanUpload(snapshot, encoded);
    const artifact = deviceUpload.upload.bytes;
    const identity = deviceUpload.upload.identity;
    try { await rememberLocalDenseScan(identity, deviceUpload.localDense.bytes); }
    catch (reason) {
      clientDiagnostics.warn('SCAN_LOCAL_DENSE_COPY_FAILED', { objectId, sessionId: scanSessionId, error: reason instanceof Error ? reason.message : String(reason) });
    }
    clientDiagnostics.info('SCAN_DEVICE_UPLOAD_SLIM', { scanId: identity.frameId, uploadBytes: artifact.byteLength, denseBytes: encoded.bytes.byteLength });
    if (encodeGeneration !== scanEncodeOwnerGeneration.current ||
        scanEncodeOwner.current.objectId !== encodeOwner.objectId ||
        scanEncodeOwner.current.sessionId !== encodeOwner.sessionId ||
        generation !== storageGeneration.current) {
      releaseScanEncodeResult(encoded);
      return;
    }

    const candidateId = identity.frameId;
    if (usedDraft !== undefined) consumedDraft.current = {record:usedDraft,scanId:candidateId};
    if (usedCheckpoint !== undefined) consumedCheckpointRef.current = { ...usedCheckpoint, committedFrameId: candidateId };
    if (identity.sha256 !== undefined) scanShaByFrameId.current.set(candidateId, identity.sha256);
    activeScanCandidate.current = { snapshot, id: candidateId };
    /* MAX-403/405/416: registration for this candidate is resolved after the bounded tag window, never before the upload. */
    const stage: ScanRegistrationStage | null = sessionId === null ? null : {
      objectId, sessionId, intent: intentAtFinish, scanId: candidateId, scanSha256: identity.sha256,
      base: continuationBaseRegistration.current, savedGeophones, extensionToBase,
      tagFinal: provisionalTag.current.final, tagResult: provisionalTag.current.final ? provisionalTag.current.artifact : null,
      windowClosed: false, waiters: [], resolution: null, persistStarted: false,
    };
    registrationStage.current = stage;
    if (intentAtFinish === 'fresh') continuationBaseRegistration.current = null;
    setRegistrationNotice(null);
    setRegistrationStageView(stage === null ? 'idle' : 'pending');
    const embedRegistration = async () => {
      if (stage === null) return null;
      const resolved = await resolveStageRegistration(stage);
      return resolved.artifact === null
        ? null
        : toOccupancyRegistration(resolved.artifact, { geometryComputedAtMs: geometryGenerationRef.current, scanFrameId: candidateId });
    };
    let decodedOccupancy: DecodedOccupancyArtifact | null = null;
    updateScanDurability((current) => beginProvisionalScan(current, snapshot, candidateId));
    setScanStoragePhase('saving');
    const uploadOpId = clientDiagnostics.beginOperation('scan_upload', { objectId, sessionId: scanSessionId, scanId: candidateId, bytes: artifact.byteLength });
    void persistenceController.save(
      objectId,
      scanSessionId,
      artifact,
      async () => {
        const bytes = buildSessionOccupancyArtifact(snapshot, identity, Date.now(), await embedRegistration());
        decodedOccupancy = decodeOccupancySolverArtifact(bytes);
        clientDiagnostics.info('SCAN_OCCUPANCY_DERIVED', { scan: identity.frameId, ...solverOccupancyDiagnostics(snapshot, decodedOccupancy) });
        return bytes;
      },
      async (occupancyArtifact) => {
        if (occupancyArtifact !== null && decodedOccupancy === null) {
          decodedOccupancy = decodeOccupancySolverArtifact(occupancyArtifact);
        }
        return buildVoxelPreviewArtifact(snapshot, identity, {
          occupancyArtifact,
          decodedOccupancy,
          identity,
          registration: await embedRegistration(),
        });
      },
      storageActionsDisabled,
      candidateId,
      identity,
      intentAtFinish === 'continue',
    ).then((state) => {
        if (generation !== storageGeneration.current) { clientDiagnostics.endOperation(uploadOpId, 'CANCELLED', { scanId: candidateId }); return; }
        if (state?.scan !== 'saved') {
          clientDiagnostics.endOperation(uploadOpId, 'FAILED', { scanId: candidateId, error: state?.scanError ?? SCAN_STORAGE_BLOCKED_MESSAGE });
          if (usedCheckpoint !== undefined) consumedCheckpointRef.current = null;
          const message = state?.scanError ?? SCAN_STORAGE_BLOCKED_MESSAGE;
          if (state?.outcome === 'unknown' || state?.scan === 'unknown' || state?.scan === 'derived_stale') {
            setScanStorageError(TranslatedError.fromKey('scan.storage.unknown'));
          } else if (state?.scan === 'blocked_recording') {
            setScanStorageError(TranslatedError.fromKey('scan.storage.paused'));
          } else if (state?.previousKept && previousKeptProvable(scanDurabilityRef.current)) {
            setScanStorageError(TranslatedError.fromKey('scan.storage.previous_kept', { reason: new Error(message) }));
          } else {
            setScanStorageError(TranslatedError.fromKey('scan.storage.not_committed', { reason: new Error(message) }));
          }
          setScanStoragePhase('error');
          if (state?.scan === 'error' && registrationStage.current === stage) {
            registrationStage.current = null;
            setRegistrationStageView('idle');
            if (intentAtFinish === 'continue') continuationBaseRegistration.current = stage?.base ?? continuationBaseRegistration.current;
            if (intentAtFinish === 'fresh' && state?.previousKept) reloadSessionRegistration();
          }
          clientDiagnostics.warn('SCAN_RESULT_SAVE_FAILED', { objectId, sessionId: scanSessionId, stage: 'transport', error: message });
          void clientDiagnostics.flush();
          return;
        }
        if (sessionId === null) rememberStagedScan(objectId, candidateId, artifact);
        clientDiagnostics.endOperation(uploadOpId, 'COMPLETE', { scanId: candidateId, bytes: identity.byteLength });
        setScanStoragePhase('saved');
        setScanStorageError(null);
        scanIntent.current = 'fresh';
        continuationBase.current = null;
        continuationBaseRegistration.current = null;
        clientDiagnostics.info('SCAN_RESULT_SAVED', {
          objectId,
          sessionId: scanSessionId,
          bytes: identity.byteLength,
          stablePoints: snapshot.pointCount,
          manualPoints: snapshot.manualControlPoints.length,
          operatorEdges: snapshot.operatorEdges.length,
        });
        void clientDiagnostics.flush();
        /* each of the voxel records names the state of BOTH derivatives */
        const voxels = { occupancy: state.occupancy, preview: state.preview };
        if (state.occupancy === 'ready') {
          clientDiagnostics.info('SCAN_OCCUPANCY_SAVED', { objectId, sessionId: scanSessionId, ...voxels });
        } else if (state.occupancy === 'failed' || state.occupancy === 'unavailable' || state.occupancy === 'stale') {
          clientDiagnostics.warn('SCAN_OCCUPANCY_SAVE_FAILED', {
            objectId, sessionId: scanSessionId, ...voxels, error: state.occupancyError,
          });
          void clientDiagnostics.flush();
        }
        if (state.preview === 'ready') {
          clientDiagnostics.info('SCAN_VOXEL_PREVIEW_SAVED', { objectId, sessionId: scanSessionId, ...voxels });
        } else if (state.preview === 'unavailable' && state.previewError === VOXEL_PREVIEW_EMPTY_REASON) {
          clientDiagnostics.info('SCAN_VOXEL_PREVIEW_EMPTY', { objectId, sessionId: scanSessionId, ...voxels });
        } else if (state.preview === 'failed' || state.preview === 'unavailable' || state.preview === 'stale') {
          clientDiagnostics.warn('SCAN_VOXEL_PREVIEW_SAVE_FAILED', {
            objectId, sessionId: scanSessionId, ...voxels, error: state.previewError,
          });
          void clientDiagnostics.flush();
        }
    });
    }
  }, [objectId, sessionId, scanSessionId, continuationDraftKey, persistenceController, selectMode, storageActionsDisabled, updateScanDurability, reloadSessionRegistration, cancelContinuation, cancelScanEncode, cancelScanDecode, scanStoragePhase, computeProfile, locale, onScanSaved]);

  const recoveredCheckpointRef = useRef<string | null>(null);
  const refuseCheckpoint = (checkpoint: { scanId: string; generation: number; savedAtMs: number; intent: string; baseId: string | null },
    admission: { reason: string; quarantineReason: string | null; epoch: number | null }, stablePoints: number) => {
    recoveredCheckpointRef.current = durableCheckpointKey;
    reportRefusedCheckpoint(durableCheckpointKey!, checkpoint, admission, stablePoints);
  };
  useEffect(() => {
    if (durableCheckpointKey === null || xrSessionActive || scanDurabilityRef.current.captureActive ||
        (scanStoragePhase !== 'none' && scanStoragePhase !== 'loaded' && scanStoragePhase !== 'saved') ||
        recoveredCheckpointRef.current === durableCheckpointKey) return;
    let active = true;
    void readDurableScanCheckpoint(durableCheckpointKey).then((recovered) => {
      if (!active || recovered === null || recovered.snapshot.pointCount <= 0) return;
      const { checkpoint, snapshot } = recovered;
      if (checkpoint.intent === 'fresh') {
        if (scanStoragePhase !== 'none' || checkpoint.baseId !== null) return;
        const freshAdmission = checkpointMergeAdmission(checkpoint);
        if (!freshAdmission.admitted) { refuseCheckpoint(checkpoint, freshAdmission, snapshot.pointCount); return; }
        if (!handleScanIntent('fresh')) return;
        recoveredCheckpointRef.current = durableCheckpointKey;
        const recoveryIds = {
          key: durableCheckpointKey, generation: checkpoint.generation, sequenceSavedAtMs: checkpoint.savedAtMs,
          kind: checkpoint.finalization === undefined ? 'periodic' : 'finish',
          transactionId: checkpoint.finalization?.transactionId ?? null,
          stablePoints: snapshot.pointCount, tentativePoints: snapshot.tentativePointCount, acceptedFrames: checkpoint.acceptedFrames,
          snapshotBytes: checkpoint.artifactBytes.byteLength,
        };
        clientDiagnostics.info('SCAN_CHECKPOINT_RECOVERY_STARTED', recoveryIds);
        const tagCheck = validateFreshTagEvidence(checkpoint.freshTags, checkpoint);
        if (tagCheck.ok) {
          clientDiagnostics.info('SCAN_CHECKPOINT_RECOVERY_ACCEPTED', {
            ...recoveryIds, tagEvidence: 'accepted', tagIds: tagCheck.evidence.anchors.map(anchor => anchor.tagId),
            confirmedTagIds: tagCheck.evidence.anchors.filter(anchor => anchor.confirmed).map(anchor => anchor.tagId),
            excludedTagIds: tagCheck.evidence.excluded,
          });
        } else {
          clientDiagnostics.warn('SCAN_CHECKPOINT_RECOVERY_REJECTED', { ...recoveryIds, scope: 'tag_evidence', reason: tagCheck.reason, geometryKept: true });
        }
        handleScanReady(snapshot, undefined, undefined, {
          key: durableCheckpointKey,
          scanId: checkpoint.scanId,
          generation: checkpoint.generation,
          savedAtMs: checkpoint.savedAtMs,
          baseId: null,
          requiresTags: tagCheck.ok,
        });
        if (tagCheck.ok) {
          /* The anchors are delivered exactly like a normal Finish: the existing layout/registration pipeline then saves the tags of the recovered scan. */
          excludedScanTagsRef.current = new Set(tagCheck.evidence.excluded);
          setExcludedScanTags(excludedScanTagsRef.current);
          setLiveTagAnchors(tagCheck.evidence.anchors);
          setTagAnchorsDelivered(true);
          clientDiagnostics.info('XR_TAG_EVIDENCE_RESTORED', {
            key: durableCheckpointKey, source: 'checkpoint', generation: checkpoint.generation,
            markers: tagCheck.evidence.anchors.map(anchor => ({ tagId: anchor.tagId, node: anchor.node, confirmed: anchor.confirmed, position: anchor.positionScan })),
            excluded: tagCheck.evidence.excluded,
          });
        }
        clientDiagnostics.info('SCAN_CHECKPOINT_RECOVERY_COMPLETED', { ...recoveryIds, tagsRestored: tagCheck.ok });
        return;
      }
      if (checkpoint.intent === 'continue') {
        if ((scanStoragePhase !== 'loaded' && scanStoragePhase !== 'saved') || checkpoint.baseId === null ||
            checkpoint.baseId !== scanDurabilityRef.current.durableId ||
            checkpoint.relockTransform == null ||
            !continueAvailable(scanDurabilityRef.current) ||
            continuationActive.current) {
          return;
        }
        const admission = checkpointMergeAdmission(checkpoint);
        if (!admission.admitted) { refuseCheckpoint(checkpoint, admission, snapshot.pointCount); return; }
        /* The same draft, saved scan and seed were already refused by this registration algorithm: merging again can only repeat the refusal (run 212551).
           The draft stays in the store untouched; it is tried again when the algorithm, the saved scan, the seed or the draft changes. */
        const alreadyRefused = rememberedContinuationRejection(durableCheckpointKey, { baseId: checkpoint.baseId, seed: checkpoint.relockTransform, pointCount: snapshot.pointCount, acceptedFrames: snapshot.sampledDepthFrames,
          content: { positions: snapshot.positions, normals: snapshot.normals, tentativePositions: snapshot.tentativePositions,
            tagCorrespondences: checkpoint.tagCorrespondences, firstDepthLock: checkpoint.firstDepthLock } });
        if (alreadyRefused !== null) {
          recoveredCheckpointRef.current = durableCheckpointKey;
          clientDiagnostics.info('SCAN_CHECKPOINT_RECOVERY_SKIPPED', { key: durableCheckpointKey, reason: 'same_inputs_already_rejected', code: alreadyRefused.code,
            refusedAtMs: alreadyRefused.atMs, version: alreadyRefused.version, stablePoints: snapshot.pointCount, draftKept: true });
          return;
        }
        if (!handleScanIntent('continue')) return;
        recoveredCheckpointRef.current = durableCheckpointKey;
        clientDiagnostics.info('SCAN_CHECKPOINT_MERGE_ADMISSION', { key: durableCheckpointKey, decision: 'admitted', generation: checkpoint.generation, baseId: checkpoint.baseId, stablePoints: snapshot.pointCount });
        // Issue #45: the tags were seen by the camera; that evidence does not depend on BLE localization geometry.
        // Only the localization registration needs a matching generation (enforced in resolveContinuationTags).
        const evidenceUsable = checkpoint.tagEvidence !== undefined;
        const registrationGenerationMatches = checkpoint.tagEvidence !== undefined &&
          checkpoint.tagEvidence.geometryGeneration !== null && checkpoint.tagEvidence.geometryGeneration === geometryGenerationRef.current;
        clientDiagnostics.info(evidenceUsable ? 'SCAN_CHECKPOINT_RECOVERY_ACCEPTED' : 'SCAN_CHECKPOINT_RECOVERY_REJECTED', {
          key: durableCheckpointKey, scope: 'continue_tag_evidence', generation: checkpoint.generation, baseId: checkpoint.baseId,
          tagEvidencePresent: checkpoint.tagEvidence !== undefined,
          tagIds: checkpoint.tagEvidence === undefined ? [] : Object.keys(checkpoint.tagEvidence.fusion.byTagId).map(Number),
          reason: checkpoint.tagEvidence === undefined ? 'absent' : null, geometryKept: true,
          localizationRegistration: registrationGenerationMatches ? 'available' : 'unavailable_generation_mismatch',
          expectedGeometryGeneration: geometryGenerationRef.current, observedGeometryGeneration: checkpoint.tagEvidence?.geometryGeneration ?? null,
        });
        setTagOwner({ baseId: checkpoint.baseId, frame: 'pending' });
        setLiveTagAnchors([]);
        setTagAnchorsDelivered(true);
        provisionalTag.current = { artifact: null, final: true };
        rejectedContinuation.current = false;
        handleScanReady(snapshot, {
          relockTransform: checkpoint.relockTransform,
          relock: checkpoint.relock ?? null,
          ...(checkpoint.firstDepthLock !== undefined ? { firstDepthLock: checkpoint.firstDepthLock } : {}),
          ...(checkpoint.tagCorrespondences !== undefined ? { tagCorrespondences: checkpoint.tagCorrespondences } : {}),
          ...(checkpoint.tagEvidence !== undefined ? { tagEvidence: checkpoint.tagEvidence } : {}),
          ...(evidenceUsable ? { resolveTags: (transform: NonNullable<ScanFinishMeta['relockTransform']>, saved: Parameters<NonNullable<ScanFinishMeta['resolveTags']>>[1]) =>
            resolveContinuationTags(checkpoint.tagEvidence!, localizationGeometry, transform, saved, geometryGenerationRef.current) } : {}),
        }, undefined, {
          key: durableCheckpointKey,
          scanId: checkpoint.scanId,
          generation: checkpoint.generation,
          savedAtMs: checkpoint.savedAtMs,
          baseId: checkpoint.baseId,
        });
      }
    }).catch((error) => {
      clientDiagnostics.warn('SCAN_CHECKPOINT_RECOVERY_REJECTED', { key: durableCheckpointKey, scope: 'read', reason: 'indexeddb_read_failed', error: error instanceof Error ? error.message : String(error) });
    });
    return () => { active = false; };
  }, [durableCheckpointKey, xrSessionActive, scanStoragePhase, scanDurability, handleScanIntent, handleScanReady]);

  const draftBaseTagStatus = savedTagLoad?.key === `${objectId}/${scanSessionId}` ? savedTagLoad.status : 'loading';
  const draftBaseTagsMatch = savedTagView !== null && savedTagView.scan_frame_id === scanDurability.durableId;
  const retryContinuationDraft = (): void => {
    const record = continuationDraft;
    const stored = savedTagArtifactRef.current;
    if (record === null || record.key !== continuationDraftKey || record.draft.baseId !== scanDurabilityRef.current.durableId ||
        draftBaseTagStatus !== 'ready' || stored === null || stored.objectId !== objectId ||
        stored.sessionId !== scanSessionId || stored.artifact.scan_frame_id !== record.draft.baseId ||
        storageActionsDisabled || continuationActive.current || scanDurabilityRef.current.captureActive) return;
    const evidence = record.draft.meta.tagEvidence;
    if (record.draft.geometryGeneration !== geometryGenerationRef.current ||
        (evidence !== undefined && evidence.geometryGeneration !== record.draft.geometryGeneration)) {
      setScanStorageError(TranslatedError.fromKey('scan.continuation.draft_geometry_changed'));
      return;
    }
    try {
      const snapshot = decodeScanArtifact(record.draft.bytes);
      /* A refusal of exactly these inputs by an unchanged algorithm is deterministic: running it again can only repeat it (run 212551).
         The draft, the saved scan and the seed stay untouched; the user is told why nothing happens. */
      const refused = durableCheckpointKey === null ? null : rememberedContinuationRejection(durableCheckpointKey, {
        baseId: record.draft.baseId, seed: record.draft.meta.relockTransform, pointCount: snapshot.pointCount, acceptedFrames: snapshot.sampledDepthFrames,
        content: { positions: snapshot.positions, normals: snapshot.normals, tentativePositions: snapshot.tentativePositions,
          tagCorrespondences: record.draft.meta.tagCorrespondences, firstDepthLock: record.draft.meta.firstDepthLock } });
      if (refused !== null) {
        clientDiagnostics.info('SCAN_CONTINUATION_RETRY_SKIPPED', { key: durableCheckpointKey, reason: 'same_inputs_already_rejected', code: refused.code,
          refusedAtMs: refused.atMs, version: refused.version, stablePoints: snapshot.pointCount, draftKept: true });
        setScanStorageError(TranslatedError.fromKey('scan.continuation.retry_same_inputs', { reason: refused.reason }));
        return;
      }
      if (!handleScanIntent('continue')) return;
      setTagOwner({baseId:record.draft.baseId,frame:'pending'});
      setLiveTagAnchors([]);
      setTagAnchorsDelivered(true);
      provisionalTag.current = { artifact:null,final:true };
      rejectedContinuation.current = false;
      handleScanReady(snapshot,{...record.draft.meta,resolveTags:evidence === undefined ? undefined :
        (transform,saved) => resolveContinuationTags(evidence,localizationGeometry,transform,saved)},record);
    } catch (error) {
      setScanStorageError(TranslatedError.fromKey('scan.continuation.draft_unreadable'));
      clientDiagnostics.warn('SCAN_CONTINUATION_DRAFT_READ_FAILED', {error:String(error)});
    }
  };

  const retryPersistence = useCallback((): void => {
    if (storageActionsDisabled || objectId === null) return;
    const generation = storageGeneration.current;
    void persistenceController.retry(objectId, scanSessionId).then((state) => {
      if (generation !== storageGeneration.current || state === null) return;
      if (state.scan === 'saved') {
        setScanStoragePhase('saved');
        setScanStorageError(null);
        scanIntent.current = 'fresh';
        continuationBase.current = null;
      } else if (state.scan === 'blocked_recording') {
        setScanStorageError(state.scanError ?? SCAN_STORAGE_BLOCKED_MESSAGE);
      } else if (state.scan === 'error') {
        setScanStorageError(state.previousKept
          && previousKeptProvable(scanDurabilityRef.current)
          ? TranslatedError.fromKey('scan.storage.previous_kept', { reason: new Error(state.scanError ?? '') })
          : TranslatedError.fromKey('scan.storage.not_committed', { reason: new Error(state.scanError ?? '') }));
      } else if (state.scan === 'unknown' || state.scan === 'derived_stale') {
        setScanStorageError(TranslatedError.fromKey('scan.storage.unknown'));
      }
      const event = state.scan === 'blocked_recording' || state.scan === 'error' || state.scan === 'unknown' || state.scan === 'derived_stale'
        ? 'SCAN_RESULT_SAVE_FAILED'
        : state.occupancy === 'ready' ? 'SCAN_OCCUPANCY_SAVED'
          : state.preview === 'ready' ? 'SCAN_VOXEL_PREVIEW_SAVED'
              : state.preview === 'failed' || state.preview === 'unavailable' || state.preview === 'stale' ? 'SCAN_VOXEL_PREVIEW_SAVE_FAILED'
                : 'SCAN_OCCUPANCY_SAVE_FAILED';
      /* one record names the state of BOTH voxel derivatives: which event name it gets only says which was looked at first */
      clientDiagnostics.info(event, { objectId, sessionId: scanSessionId, occupancy: state.occupancy, preview: state.preview, occupancyError: state.occupancyError, previewError: state.previewError });
      void clientDiagnostics.flush();
    });
  }, [objectId, sessionId, scanSessionId, persistenceController, storageActionsDisabled, onScanSaved]);

  const deleteSavedScan = useCallback((): void => {
    if (storageActionsDisabled) return;
    cancelScanDecode('Saved scan deleted.');
    cancelScanEncode('Saved scan deleted.');
    cancelContinuation('Saved scan deleted.');
    scanIntent.current = 'fresh';
    continuationBase.current = null;
    continuationBaseRegistration.current = null;
    registrationStage.current = null;
    publishRegistration(null, null);
    setRegistrationNotice(null);
    setRegistrationStageView('idle');
    persistenceController.reset();
    if (objectId === null) {
      setScanStoragePhase('unbound');
      return;
    }
    const generation = ++storageGeneration.current;
    setScanStoragePhase('deleting');
    setScanStorageError(null);
    void deleteObjectScanArtifact(objectId, scanSessionId).then(
      () => {
        if (generation !== storageGeneration.current) return;
        setScanStoragePhase('none');
        updateScanDurability(() => emptyScanDurability());
        clientDiagnostics.info('SCAN_RESULT_DELETED', { objectId, sessionId: scanSessionId });
        void clientDiagnostics.flush();
      },
      (reason) => {
        if (generation !== storageGeneration.current) return;
        const message = reason instanceof Error ? reason.message : String(reason);
        setScanStorageError(reason);
        setScanStoragePhase('error');
        clientDiagnostics.warn('SCAN_RESULT_DELETE_FAILED', { objectId, sessionId: scanSessionId, error: message });
        void clientDiagnostics.flush();
      },
    );
  }, [objectId, scanSessionId, persistenceController, storageActionsDisabled, updateScanDurability, publishRegistration, cancelContinuation, cancelScanEncode, cancelScanDecode]);

  const hasMeasuredScan = resultControlsAvailable(scanDurability) && scanSnapshot !== null && scanSnapshot.pointCount > 0;
  const durableViewport = scanViewportProvenance === 'durable' && scanAuthority !== null && scanAuthority === scanSnapshot;
  // The active recording can publish its volume before SD admission allows loading the scan.
  const showRecordingSearchVolume = storageActionsDisabled && sessionId !== null && !durableViewport && !xrSessionActive;
  const showSearchVolume = showRecordingSearchVolume || (scanMode === 'search-volume' && durableViewport);
  const searchVolumeKey = objectId === null || sessionId === null ? null : `${objectId}/${sessionId}/${scanDurability.durableId ?? ''}`;
  const [searchVolumeRead, setSearchVolumeRead] = useState<{ key: string; state: SearchVolumeState } | null>(null);
  useEffect(() => {
    if (!showSearchVolume || objectId === null || sessionId === null || searchVolumeKey === null) return undefined;
    let cancelled = false;
    let again: ReturnType<typeof setTimeout> | undefined;
    const read = (): void => {
      void retryPreemptedRead(() => fetchSessionSearchVolume(objectId, sessionId)).then((volume) => {
        if (cancelled) return;
        setSearchVolumeRead({ key: searchVolumeKey, state: { kind: 'read', volume } });
        clientDiagnostics.info('SCAN_SEARCH_VOLUME', { objectId, sessionId, ...volume });
        if (!volume.available && volume.reason === 'recording_active') again = setTimeout(read, SEARCH_VOLUME_RETRY_MS);
      }).catch((reason: unknown) => {
        if (cancelled) return;
        const error = reason instanceof Error ? reason.message : String(reason);
        setSearchVolumeRead({ key: searchVolumeKey, state: { kind: 'failed', error } });
        clientDiagnostics.warn('SCAN_SEARCH_VOLUME_FAILED', { objectId, sessionId, error });
      });
    };
    read();
    return () => {
      cancelled = true;
      if (again !== undefined) clearTimeout(again);
    };
  }, [showSearchVolume, storageActionsDisabled, objectId, sessionId, searchVolumeKey]);
  const searchVolumeState: SearchVolumeState = sessionId === null ? { kind: 'waiting_session' }
    : searchVolumeRead !== null && searchVolumeRead.key === searchVolumeKey ? searchVolumeRead.state : { kind: 'loading' };
  const viewportDurableScanId = scanSnapshot !== null && scanSnapshot === scanDurability.durableSnapshot
    ? scanDurability.durableId
    : null;
  const viewportScanIdentityKey = resultViewportKey({ objectId, durableScanId: viewportDurableScanId }, scanEncodeOwnerGeneration.current);
  const registrationExpected = useMemo<RegistrationExpectation>(
    () => ({ geometryComputedAtMs: geometryGeneration(localizationGeometry), scanFrameId: durableViewport ? scanDurability.durableId : null }),
    [durableViewport, localizationGeometry, scanDurability.durableId],
  );
  const registrationFit = registrationArtifact === null ? null : registrationApplicability(registrationArtifact, registrationExpected);
  const viewerRegistration = durableViewport && registrationFit?.ok === true ? registrationArtifact : null;
  const sensorPlacementScene = useMemo(
    () => buildSensorPlacementScene(durableViewport ? localizationGeometry : null, durableViewport ? registrationArtifact : null, registrationExpected),
    [durableViewport, localizationGeometry, registrationArtifact, registrationExpected],
  );
  /*
   * The tag layout is computed HERE, on the phone, and only the finished result goes to the ESP32 (tag-positions-v1.json beside the session's other
   * artifacts). It is saved once the scan itself is durable, so it can name the scan it belongs to. No layout (no MAIN, fewer than three tags, tags in
   * a line) removes an older file, because a new scan makes the previous positions stale. A failure here never touches the scan.
   */
  const tagAnchorsOwned = tagAnchorsDelivered && durableViewport && scanDurability.durableId !== null
    && tagOwner.frame !== 'pending' && scanDurability.durableId === tagCommitId;
  /* Anchors in the frame of the scan on screen: an accepted continuation moved frame B into A, so they move with the merged cloud. */
  const scanFrameAnchors = useMemo(
    () => tagAnchorsOwned ? tagAnchorsToBaseFrame(liveTagAnchors, tagOwner.frame === 'fresh' || tagOwner.frame === 'pending' ? null : tagOwner.frame) : [],
    [tagAnchorsOwned, liveTagAnchors, tagOwner.frame],
  );
  useEffect(() => {
    if (!tagAnchorsOwned || objectId === null || scanDurability.durableId === null) return;
    const scanId = scanDurability.durableId;
    const relockKey = `${objectId}/${scanSessionId}/${scanId}`;
    const built = buildTagLayout(scanFrameAnchors);
    const artifact = built.layout === null ? null : tagPositionsFromLayout(built.layout, scanId, 0, geometryGenerationRef.current);
    const candidateReadiness = assessRelockBase(artifact, scanId);
    /*
     * An accepted continuation is a new scan id with A's tags still true in frame A: when the extension found nothing better, A's saved layout
     * is carried over (re-stamped with the merged id) instead of being dropped or replaced by a weaker one (issues #37, #38).
     */
    const inheriting = tagOwner.frame !== 'fresh' && tagOwner.frame !== 'pending';
    const stored = savedTagArtifactRef.current;
    const baseline = inheriting ? tagOwner.baseLayout ?? null : null;
    const keepBaseline = baseline !== null;
    const key = `${objectId}/${scanSessionId}/${scanId}/${[...excludedScanTags].join(',')}/${keepBaseline ? 'inherit' : ''}${artifact === null ? `none:${built.reason}` : `${JSON.stringify(artifact.nodes)}@${artifact.geometry_computed_at_ms ?? 'no-epoch'}`}`;
    if (tagUploadKeyRef.current === key) return;
    tagUploadKeyRef.current = key;
    const currentHasExcluded = stored?.objectId === objectId && stored.sessionId === scanSessionId &&
      stored.artifact.scan_frame_id === scanId && stored.artifact.nodes.some(node => excludedScanTags.has(node.tag_id));
    const savedForScan = !currentHasExcluded && savedTagLayoutRef.current?.scanId === scanId ? savedTagLayoutRef.current : null;
    const currentReady = stored !== null && stored.objectId === objectId && stored.sessionId === scanSessionId
      && !currentHasExcluded && assessRelockBase(stored.artifact, scanId).status === 'ready';
    const improvesFreshReadiness = tagOwner.frame === 'fresh' && !currentReady && candidateReadiness.status === 'ready';
    if (!keepBaseline && !improvesFreshReadiness &&
        (!tagLayoutReplaces(built.layout, savedForScan) || (currentReady && candidateReadiness.status !== 'ready'))) {
      setSavedTagWrite({ key: relockKey, status: 'ready' });
      clientDiagnostics.info('TAG_POSITIONS_KEPT', {
        objectId, sessionId: scanSessionId, saved: `${savedForScan?.confirmed}/${savedForScan?.nodes}`,
        candidate: built.layout === null ? `none:${built.reason}` : `${tagLayoutQuality(built.layout).confirmed}/${built.layout.nodes.length}`,
      });
      void clientDiagnostics.flush();
      return;
    }
    setSavedTagWrite({ key: relockKey, status: 'loading' });
    const artifactIds = {
      objectId, sessionId: scanSessionId, scanId, anchors: scanFrameAnchors.map(anchor => ({ tagId: anchor.tagId, confirmed: anchor.confirmed })),
      excludedTagIds: [...excludedScanTags], layoutNodes: built.layout?.nodes.map(node => node.nodeId) ?? [], layoutReason: built.layout === null ? built.reason : null,
      inherit: keepBaseline, continueReadiness: candidateReadiness.status, frame: typeof tagOwner.frame === 'string' ? tagOwner.frame : 'transform',
    };
    clientDiagnostics.info('SCAN_TAG_ARTIFACT_BUILD', artifactIds);
    clientDiagnostics.info('SCAN_TAG_ARTIFACT_SAVE_START', artifactIds);
    void (async () => {
      try {
        if (baseline !== null) {
          const inherited = extendTagPositions(baseline, scanFrameAnchors, scanId);
          const result = await saveSessionTagPositions(objectId, scanSessionId, encodeTagPositions(inherited), scanShaByFrameId.current.get(scanId));
          if (result?.ok !== true) throw new Error(result?.error ?? 'tag_positions_rejected');
          savedTagArtifactRef.current = { objectId, sessionId: scanSessionId, artifact: inherited };
          setSavedTagView(inherited);
          savedTagLayoutRef.current = { scanId, nodes: inherited.nodes.length, confirmed: inherited.nodes.filter(node => node.confirmed).length };
          clientDiagnostics.info('TAG_POSITIONS_INHERITED', { objectId, sessionId: scanSessionId, from: baseline.scan_frame_id, nodes: inherited.nodes.length });
        } else if (built.layout === null) {
          /* A failed delete leaves the previous sidecar behind: that is a failure to retry, never a quiet "no tags". */
          await deleteSessionTagPositions(objectId, scanSessionId);
          if (tagUploadKeyRef.current === key) {
            savedTagArtifactRef.current = null;
            savedTagLayoutRef.current = null;
            setSavedTagView(null);
          }
          clientDiagnostics.info('TAG_POSITIONS_NONE', { objectId, sessionId: scanSessionId, reason: built.reason, anchors: scanFrameAnchors.length, excluded: built.excluded.map((item) => `${item.node}:${item.reason}`).join(',') });
        } else {
          const toSave = tagPositionsFromLayout(built.layout, scanId, Date.now(), geometryGenerationRef.current);
          const result = await saveSessionTagPositions(objectId, scanSessionId, encodeTagPositions(toSave), scanShaByFrameId.current.get(scanId));
          if (result?.ok !== true) throw new Error(result?.error ?? 'tag_positions_rejected');
          savedTagArtifactRef.current = { objectId, sessionId: scanSessionId, artifact: toSave };
          setSavedTagView(toSave);
          savedTagLayoutRef.current = { scanId, ...tagLayoutQuality(built.layout) };
          clientDiagnostics.info('TAG_POSITIONS_SAVED', {
            objectId, sessionId: scanSessionId, nodes: built.layout.nodes.map((node) => `${node.nodeId}${node.confirmed ? '' : '?'}`).join(','),
            continueReadiness: candidateReadiness.status, continueHeightMm: candidateReadiness.heightMm,
            triangles: built.layout.triangles.length, weakestMm: built.layout.weakestMainTriangleHeightMm, excluded: built.excluded.map((item) => `${item.node}:${item.reason}`).join(','),
          });
        }
        if (tagUploadKeyRef.current === key) setSavedTagWrite({ key: relockKey, status: 'ready' });
        clientDiagnostics.info('SCAN_TAG_ARTIFACT_SAVE_COMPLETE', { ...artifactIds, verifiedByCurrentView: tagUploadKeyRef.current === key });
        tagRetryAttempts.current = 0;
      } catch (reason) {
        clientDiagnostics.error('SCAN_TAG_ARTIFACT_SAVE_FAILED', { ...artifactIds, error: reason instanceof Error ? reason.message : String(reason), attempt: tagRetryAttempts.current + 1 });
        clientDiagnostics.warn('TAG_POSITIONS_SAVE_FAILED', { objectId, sessionId: scanSessionId, error: reason instanceof Error ? reason.message : String(reason), attempt: tagRetryAttempts.current + 1 });
        /* Only the owner of the latest attempt may reopen it: a newer key (other scan, anchors or object) keeps its own state. */
        if (tagUploadKeyRef.current === key) {
          setSavedTagWrite({ key: relockKey, status: 'error' });
          tagUploadKeyRef.current = null;
          if (tagRetryAttempts.current < TAG_UPLOAD_MAX_RETRIES) {
            const delayMs = TAG_UPLOAD_RETRY_BASE_MS * 3 ** tagRetryAttempts.current;
            tagRetryAttempts.current += 1;
            if (tagRetryTimer.current !== null) clearTimeout(tagRetryTimer.current);
            tagRetryTimer.current = setTimeout(() => { tagRetryTimer.current = null; setTagRetryTick((tick) => tick + 1); }, delayMs);
          }
        }
      }
      void clientDiagnostics.flush();
    })();
  }, [tagAnchorsOwned, objectId, scanSessionId, scanDurability.durableId, scanFrameAnchors, excludedScanTags, tagRetryTick, tagOwner, localizationGeometry]);
  useEffect(() => () => { if (tagRetryTimer.current !== null) clearTimeout(tagRetryTimer.current); }, []);
  /* Tags confirmed during the live scan appear on the result for this scan; saved registration / geometry markers keep their nodes. */
  const resultSensorMarkers = useMemo(
    () => {
      if (!durableViewport) return [];
      const inherited = tagAnchorsOwned && tagOwner.frame !== 'fresh' && tagOwner.frame !== 'pending' && savedTagView !== null &&
        (savedTagView.scan_frame_id === scanDurability.durableId || savedTagView.scan_frame_id === tagOwner.baseId) ? savedTagView : null;
      const live = mergeLiveTagAnchorMarkers(mergeSavedLayoutMarkers(sensorPlacementScene.markers, inherited), scanFrameAnchors);
      /* Live anchors belong to a scan just made; a scan that came back from the ESP32 shows the layout saved for it. */
      const markers = (scanFrameAnchors.length === 0 || excludedScanTags.size > 0) && savedTagView !== null && savedTagView.scan_frame_id === scanDurability.durableId
        ? mergeSavedLayoutMarkers(live, savedTagView) : live;
      return tagAnchorsOwned && tagOwner.frame === 'fresh' ? markers.filter(marker => !excludedScanTags.has(tagIdForNode(marker.node))) : markers;
    },
    [durableViewport, sensorPlacementScene, scanFrameAnchors, savedTagView, scanDurability.durableId, tagAnchorsOwned, excludedScanTags, tagOwner],
  );
  /* Which device markers the result viewport shows, from which source, and why an expected one is absent (issue #45 P0.4). */
  const markerLogKey = useRef('');
  useEffect(() => {
    if (!durableViewport) return;
    const source = scanFrameAnchors.length > 0 ? 'live_or_checkpoint'
      : savedTagView !== null && savedTagView.scan_frame_id === scanDurability.durableId ? 'restored_sidecar'
        : viewerRegistration !== null ? 'registration' : 'none';
    const shown = resultSensorMarkers.map(marker => `${marker.node}:${marker.status}`).sort().join(',');
    const key = `${scanDurability.durableId}|${source}|${shown}|${[...excludedScanTags].sort().join(',')}|${tagAnchorsOwned}`;
    if (key === markerLogKey.current) return;
    markerLogKey.current = key;
    const present = new Set(resultSensorMarkers.map(marker => marker.node));
    const absent = ['MAIN', 'G1', 'G2', 'G3', 'G4'].filter(node => !present.has(node as never)).map(node => ({
      node,
      reason: excludedScanTags.has(tagIdForNode(node as never)) ? 'excluded_or_rejected'
        : !tagAnchorsOwned && scanFrameAnchors.length === 0 && savedTagView === null ? 'no_tag_evidence_for_this_scan'
          : !tagAnchorsOwned && scanFrameAnchors.length === 0 ? 'sidecar_for_other_scan_or_not_owned'
            : 'not_observed_or_not_in_layout',
    }));
    clientDiagnostics.info('SCAN_VIEWPORT_MARKERS_CHANGED', {
      scanId: scanDurability.durableId, source, tagAnchorsOwned, coordinateFrame: typeof tagOwner.frame === 'string' ? tagOwner.frame : 'merged_into_base',
      sidecarScanFrameId: savedTagView?.scan_frame_id ?? null,
      markers: resultSensorMarkers.map(marker => ({ node: marker.node, status: marker.status, source: marker.source, position: marker.positionScanM, tagId: marker.tagId ?? null })),
      absent,
    });
  }, [durableViewport, resultSensorMarkers, scanFrameAnchors, savedTagView, scanDurability.durableId, excludedScanTags, tagAnchorsOwned, tagOwner.frame, viewerRegistration]);
  /* Distances between the devices recalculated from the scan: only from a registration that applies to the scan on screen. */
  const distanceRefinement = useMemo(
    () => computeScanDistanceRefinement(durableViewport ? localizationGeometry : null, viewerRegistration),
    [durableViewport, localizationGeometry, viewerRegistration],
  );
  const registrationStatusText = registrationStageView === 'pending' ? t('scan.registration.state.pending')
    : registrationStageView === 'saving' ? t('scan.registration.state.saving')
      : registrationStageView === 'failed' ? t('scan.registration.state.failed')
        : registrationFit === null ? t('scan.registration.state.none')
          : registrationFit.ok ? t('scan.registration.state.saved')
            : t('scan.registration.state.stale', { reason: t(REGISTRATION_INAPPLICABLE_KEYS[registrationFit.reason]) });
  const continuationPhaseLabel = continuationPhase === null ? null : ({
    registration: t('scan.continuation.phase.registration'),
    stable: t('scan.continuation.phase.stable'),
    occupancy: t('scan.continuation.phase.occupancy'),
    tsdf: t('scan.continuation.phase.tsdf'),
  } as const)[continuationPhase];
  const httpsReady = xrCapabilities?.secureContext === true;
  const webXrReady = xrCapabilities?.immersiveAr === true;
  const extent = extentFromBounds(scanSnapshot?.bounds ?? null);
  const stableBands = scanSnapshot === null
    ? { weak: 0, improving: 0, stable: 0 }
    : countCoverageQualityBands(scanSnapshot.confidence);
  const tentativeBands = scanSnapshot === null
    ? { weak: 0, improving: 0, stable: 0 }
    : countCoverageQualityBands(scanSnapshot.tentativeConfidence);
  const qualityBands = {
    weak: stableBands.weak + tentativeBands.weak,
    improving: stableBands.improving + tentativeBands.improving,
    stable: stableBands.stable + tentativeBands.stable,
  };
  const transferId = objectId + '/' + scanSessionId + '/' + scanDurability.durableId;
  const tagState = tagAnchorsOwned
    ? (savedTagWrite?.key === transferId ? savedTagWrite.status : 'loading') : undefined;
  const transferSaved = (scanStoragePhase === 'saved' || scanStoragePhase === 'loaded') && durableViewport && scanPersistence !== null &&
    scanPersistence.scanId === scanDurability.durableId && workflowScanSettled(scanPersistence) &&
    scanPersistence.preview !== 'pending' && scanPersistence.preview !== 'saving';
  const unconfirmed = TAG_BINDINGS.filter(binding => !savedTagView ||
    savedTagView.scan_frame_id !== scanDurability.durableId ||
    !savedTagView.nodes.some(node => node.tag_id === binding.tag_id && node.confirmed));
  // SCAN_COMPLETE is a critical request and would cancel an active tag or preview upload.
  useEffect(()=>{
    if (scanStoragePhase !== 'saved' || !transferSaved || sessionId !== null || !onScanSaved || tagState === 'loading' || tagState === 'error') return;
    const event = transferId + '/' + storageGeneration.current;
    if (notifiedScan.current === event) return;
    notifiedScan.current = event;
    void onScanSaved();
  },[scanStoragePhase,transferSaved,sessionId,onScanSaved,transferId,tagState]);
  const storageGood = savedScanAvailable(scanDurability);
  const storageBusy = storageActionsDisabled || scanStoragePhase === 'loading' || scanStoragePhase === 'preparing' || scanStoragePhase === 'saving' || scanStoragePhase === 'deleting';
  const localizationDataReady = localizationReady(scanDurability) &&
    ((scanPersistence?.scan === 'saved' && scanPersistence.occupancy === 'ready') || previousKeptProvable(scanDurability));

  return (
    <main className={!xrSessionActive && hasMeasuredScan ? 'app-shell app-shell--result' : 'app-shell'}>
      {!xrSessionActive && (
        <header className="app-header app-header-compact">
          <div>
            <div className="eyebrow">{t('app.title')}</div>
            <h1>{t('scan.search_volume_title')}</h1>
          </div>
          <div className="header-badges">
            <span className={`badge ${httpsReady ? 'good' : 'warning'}`}>
              HTTPS {httpsReady ? '✓' : '—'}
            </span>
            <span className={`badge ${webXrReady ? 'good' : 'warning'}`}>
              WEBXR {webXrReady ? '✓' : '—'}
            </span>
            <span
              className={`badge ${computeProfile !== null && computeProfile.liveWorkerBudget > 0 ? 'good' : 'warning'}`}
              title={computeProfile === null ? t('scan.compute.negotiating') : computeProfileTitle(computeProfile, locale)}
            >
              {computeProfile === null
                ? 'CPU …'
                : `CPU ${computeProfile.reportedLogicalProcessors} · W${computeProfile.liveWorkerBudget}`}
            </span>
            <span className={`badge ${hasMeasuredScan ? 'good' : 'warning'}`}>
              {hasMeasuredScan ? t('scan.volume.ready') : t('scan.ready')}
            </span>
            <span className={`badge ${storageGood && localizationDataReady ? 'good' : storageGood || scanStoragePhase === 'error' ? 'warning' : ''}`}>
              {persistedScanStorageLabel(scanStoragePhase, objectId, scanPersistence, locale)}
            </span>
          </div>
        </header>
      )}

      {!xrSessionActive && durableViewport && !tagAnchorsOwned && savedTagLoad?.key === `${objectId}/${scanSessionId}` &&
        savedTagLoad.status === 'error' && <div className="xr-runtime-error">
          <p role="alert">{t('xr.recovery.read')}</p>
          <button type="button" disabled={storageActionsDisabled} onClick={() => {
            sessionEvidenceLoad.current = null;
            setSavedTagLoad(null);
            refreshEvidence(n=>n+1);
          }}>{t('xr.recovery.retry')}</button>
        </div>}
      {!xrSessionActive && scanStorageError !== null && (
        <div className="xr-runtime-error" role="alert">
          {formatErrorText(locale, scanStorageError)}
          {scanReadRetryable && (
            <button type="button" className="scan-clear-button" data-testid="retry-scan-load" disabled={storageActionsDisabled} onClick={retryScanLoad}>
              {t('scan.retry.load')}
            </button>
          )}
        </div>
      )}
      {!xrSessionActive && continuationPhaseLabel !== null && (
        <div className="xr-runtime-warning" role="status" aria-live="polite">{continuationPhaseLabel}</div>
      )}
      {!xrSessionActive && draftStorageError !== null && draftStorageError === continuationDraftKey && (
        <div className="xr-runtime-warning" role="status">{t('scan.continuation.draft_storage_error')}</div>
      )}
      {!xrSessionActive && continuationDraft !== null && continuationDraft.key === continuationDraftKey &&
        continuationDraft.draft.baseId === scanDurability.durableId && (
          <div className="xr-runtime-warning" role="status">
            {t(continuationDraft.durable ? 'scan.continuation.draft_saved' : 'scan.continuation.draft_in_memory')}
            {draftBaseTagStatus !== 'ready' && <p>{t(draftBaseTagStatus === 'error' ? 'xr.relock.base_unreadable' : 'xr.relock.base_loading')}</p>}
            {draftBaseTagStatus === 'ready' && !draftBaseTagsMatch && <p>{t('scan.continuation.draft_tags_unavailable')}</p>}
            <button type="button" className="scan-clear-button" data-testid="retry-continuation-draft"
              disabled={draftBaseTagStatus !== 'ready' || !draftBaseTagsMatch || storageBusy || continuationPhaseLabel !== null || scanDurability.captureActive}
              onClick={retryContinuationDraft}>{t('scan.continuation.draft_retry')}</button>
          </div>
      )}
      {xrSessionActive && (scanStoragePhase === 'preparing' || scanStoragePhase === 'reading') && (
        <div className="xr-runtime-warning" role="status" aria-live="polite">
          {scanStorageLabel(scanStoragePhase, objectId, locale)}
        </div>
      )}
      {storageActionsDisabled && (
        <div className="xr-runtime-warning" role="status">{t('scan.storage.paused')}</div>
      )}
      {!xrSessionActive && registrationNotice !== null && (
        <div className="xr-runtime-warning" role="status" data-registration-conflict="true">
          {t('scan.registration.conflict', {
            offset: formatMeters(registrationNotice.translationM, locale),
            rotation: `${formatNumber(locale, Math.round(registrationNotice.yawDeg * 10) / 10)}°`,
          })}
        </div>
      )}

      {showRecordingSearchVolume && (
        <section className="panel-card" aria-label={t('scan.search.heading')} data-search-volume={searchVolumeState.kind}>
          <div className="panel-title">{t('scan.search.heading')}</div>
          <SearchVolumeProjection state={searchVolumeState} />
          <p role={searchVolumeIsProblem(searchVolumeState) ? 'alert' : 'status'}>
            {searchVolumeTexts(searchVolumeState, locale).join(' ')}
          </p>
        </section>
      )}

      {!xrSessionActive && hasMeasuredScan && (
        <section className="toolbar toolbar-compact scan-toolbar" aria-label={t('scan.controls.label')}>
          <div className="scan-mode-controls" aria-label={t('scan.controls.modes')}>
            <button type="button" aria-pressed={scanMode === 'quality'} onClick={() => selectMode('quality')}>{t('scan.mode.quality')}</button>
            <button type="button" aria-pressed={scanMode === 'surface'} onClick={() => selectMode('surface')}>{t('scan.mode.surface')}</button>
            <button type="button" aria-pressed={scanMode === 'search-volume'} onClick={() => selectMode('search-volume')}>{t('scan.mode.search_volume')}</button>
            <ScanRepresentationSelect
              representation={representation}
              meshActive={scanMode === 'mesh'}
              preview={esp32Prepared?.preview != null || (savedScanOnDevice && scanPersistence?.preview === 'ready') ? 'ready' : esp32Prepared === null && (scanPersistence?.scan === 'saving' || scanPersistence?.scan === 'verifying') ? 'preparing' : 'absent'}
              solver={esp32Prepared?.occupancy != null || (savedScanOnDevice && scanPersistence?.occupancy === 'ready') ? 'ready' : esp32Prepared === null && (scanPersistence?.scan === 'saving' || scanPersistence?.scan === 'verifying') ? 'preparing' : 'absent'}
              onChoose={(choice) => {
                if (choice === 'esp32-preview' || choice === 'esp32-solver') {
                  setRepresentation(choice);
                  clientDiagnostics.info('SCAN_RESULT_REPRESENTATION', { representation: choice });
                } else selectMode('mesh');
              }}
            />
          </div>

          <details className="scan-more-controls">
            <summary>{t('scan.controls.more')}</summary>
          <div className="scan-quality-summary" aria-label={t('scan.controls.quality_bands')}>
            <span><i className="coverage-dot coverage-low" />{t('scan.quality.weak')} <strong>{formatNumber(locale, qualityBands.weak)}</strong></span>
            <span><i className="coverage-dot coverage-mid" />{t('scan.quality.improving')} <strong>{formatNumber(locale, qualityBands.improving)}</strong></span>
            <span><i className="coverage-dot coverage-high" />{t('scan.quality.stable')} <strong>{formatNumber(locale, qualityBands.stable)}</strong></span>
            <span>{t('scan.operator_pins')} <strong>{formatNumber(locale, scanSnapshot?.manualControlPoints.length ?? 0)}</strong></span>
            <span>{t('scan.operator_edges')} <strong>{formatNumber(locale, scanSnapshot?.operatorEdges.length ?? 0)}</strong></span>
          </div>

          <div className="scan-toolbar-group scan-layer-controls" aria-label={t('scan.controls.layers')}>
            <button type="button" aria-pressed={display.goodPoints} onClick={() => toggleDisplay('goodPoints')}>{t('scan.layer.stable')}</button>
            <button type="button" aria-pressed={display.badPoints} onClick={() => toggleDisplay('badPoints')}>{t('scan.layer.tentative')}</button>
            <button type="button" aria-pressed={display.mesh} onClick={() => toggleDisplay('mesh')}>{t('scan.layer.mesh')}</button>
            <button type="button" aria-pressed={display.freeAir} onClick={() => toggleDisplay('freeAir')}>{t('scan.layer.free')}</button>
            <button type="button" aria-pressed={display.unknownSpace} onClick={() => toggleDisplay('unknownSpace')}>{t('scan.layer.unknown')}</button>
            <button type="button" aria-pressed={display.manualPoints} onClick={() => toggleDisplay('manualPoints')}>{t('scan.layer.pins')}</button>
            <button type="button" aria-pressed={display.dimensions} onClick={() => toggleDisplay('dimensions')}>{t('scan.layer.dimensions')}</button>
            <button type="button" aria-pressed={meshWireframe} disabled={!display.mesh} onClick={() => { setMeshWireframe(!meshWireframe); clientDiagnostics.info('SCAN_RESULT_LAYER_TOGGLE', { layer: 'wireframe', enabled: !meshWireframe }); }}>{t('scan.layer.wireframe')}</button>
          </div>

          <div className="scan-toolbar-group" role="group" aria-label={t('scan.mesh_method.label')}>
            {(['surface-nets', 'tsdf'] as const).map((method) => (
              <button type="button" key={method} aria-pressed={meshMethod === method} onClick={() => {
                setMeshMethod(method);
                writeReconstructionMethod(method);
                clientDiagnostics.info('SCAN_MESH_METHOD', { method });
              }}>{t('scan.mesh_method.label')}: {t(method === 'tsdf' ? 'scan.mesh_method.tsdf' : 'scan.mesh_method.low_poly')}</button>
            ))}
          </div>
          </details>
        </section>
      )}

      {!xrSessionActive && representation !== 'mesh' && <Esp32VoxelLoadStatus state={deviceVoxels} />}

      <XrRuntimePanel
        objectId={objectId}
        deviceStatus={status}
        sessionId={sessionId}
        savedScanAvailable={storageGood && durableViewport && hasMeasuredScan}
        saveControl={!xrSessionActive && hasMeasuredScan && objectId && <ScanTransfer
          stage={scanPersistence?.scan !== 'saved' ? 1 :
            scanPersistence.occupancy === 'saving' || scanPersistence.occupancy === 'pending' ? 2 :
            scanPersistence.preview === 'saving' || scanPersistence.preview === 'pending' ? 3 : 4}
          saved={transferSaved} tagState={tagState}
          manualNodes={sessionId === null && unconfirmed.length > 0 ? unconfirmed.map(binding => binding.node).join(', ') : undefined}
          busy={storageBusy || scanPersistence?.scan==='verifying' || scanPersistence?.scan==='saving' ||
            scanPersistence?.occupancy==='saving' || scanPersistence?.preview==='saving' ||
            (scanPersistence?.scan==='saved' && scanPersistence.preview==='pending' && !persistenceController.retryAvailable)}
          retryAvailable={persistenceController.retryAvailable}
          retryLabel={scanPersistence?.scan !== 'saved' ? 'scan.retry.scan' :
            scanPersistence.occupancy === 'failed' || scanPersistence.occupancy === 'stale' ? 'scan.retry.occupancy' : 'scan.retry.preview'}
          retry={retryPersistence}
          retryTags={()=>{
            if (tagRetryTimer.current !== null) clearTimeout(tagRetryTimer.current);
            tagRetryTimer.current = null;
            tagRetryAttempts.current = 0;
            setTagRetryTick(value=>value+1);
          }}
          advance={onScanSaved ? ()=>void onScanSaved(true) : undefined}
        />}
        savedScanBusy={storageBusy}
        preparedScan={preparedScan}
        onPreparedScanDiscard={onPreparedScanDiscard}
        preparedScanDecision={savedScanAvailable(scanDurability) || scanStoragePhase === 'error' || storageActionsDisabled
          ? 'discard' : scanStoragePhase === 'none' ? 'ready' : 'waiting'}
        onScanIntent={handleScanIntent}
        onDeleteSavedScan={deleteSavedScan}
        onSessionActiveChange={handleSessionActiveChange}
        onScanLaunchAborted={handleScanLaunchAborted}
        onPointCloudReady={handleScanReady}
        onCapabilitiesChange={setXrCapabilities}
        onRegistrationChange={onRegistrationChange}
        scanIntent={scanIntentState}
        baseScanFrameId={scanDurability.durableId}
        getReferencePoints={() => scanDurability.durableSnapshot?.positions ?? null}
        getReferenceCoverage={() => scanDurability.durableSnapshot}
        getReferenceMesh={() => {
          /* The mesh computed for the saved scan on screen; none if it was never computed (the Mesh layer was not shown) or belongs to another scan. */
          const held = savedScanMeshRef.current;
          return held !== null && held.snapshot === scanDurability.durableSnapshot ? held.trianglePositions : null;
        }}
        getRelockBase={() => {
          const stored = savedTagArtifactRef.current;
          return stored !== null && stored.objectId === objectId && stored.sessionId === scanSessionId ? stored.artifact : null;
        }}
        relockBaseStatus={savedTagView?.scan_frame_id === scanDurability.durableId && savedTagView !== null ? 'ready'
          : scanStoragePhase === 'saved'
            ? savedTagWrite?.key === `${objectId}/${scanSessionId}/${scanDurability.durableId}` ? savedTagWrite.status
              /* No tag anchors were ever delivered for this saved scan (e.g. a recovered checkpoint without valid tag evidence): nothing will write a sidecar, so say so instead of loading forever. */
              : tagAnchorsDelivered ? 'loading' : 'error'
            : savedTagLoad?.key === `${objectId}/${scanSessionId}` ? savedTagLoad.status : 'loading'}
        onTagRegistrationResult={onTagRegistrationResult}
        onTagAnchors={(anchors, excluded) => {
          excludedScanTagsRef.current = new Set(excluded);
          setExcludedScanTags(excludedScanTagsRef.current);
          setLiveTagAnchors(excluded?.length ? anchors.filter(tag => !excluded.includes(tag.tagId)) : anchors);
          setTagAnchorsDelivered(true);
        }}
      />

      {!xrSessionActive && hasMeasuredScan && scanSnapshot !== null && (
        <section className="workspace" data-scan-provenance={scanViewportProvenance}>
          {scanViewportProvenance === 'provisional' && (
            <div className="xr-runtime-warning" role="status" data-scan-provenance="provisional">
              {t('scan.storage.provisional')}
            </div>
          )}
          <ViewportFailureBoundary
            key={viewportScanIdentityKey}
            diagnosticEvent="SCAN_RESULT_RENDERER_LOAD_FAILED"
            renderFailure={({ message, attempts, retry }) => (
              <div className="viewport-shell scan-viewport" role="alert">
                <div>{t('scan.renderer.failed', { error: message })}</div>
                {attempts < VIEWPORT_FAILURE_MAX_ATTEMPTS && (
                  <button type="button" onClick={retry}>{t('scan.renderer.retry')}</button>
                )}
              </div>
            )}
          >
            <Suspense
              fallback={
                <div className="viewport-shell scan-viewport" role="status" aria-live="polite">
                  {t('scan.loading_renderer')}
                </div>
              }
            >
              <ScanPointCloudViewport
                snapshot={scanSnapshot}
                onMeshReady={keepReferenceMesh}
                meshWireframe={meshWireframe}
                meshMethod={meshMethod}
                viewCommand={viewCommand}
                display={display}
                mode={scanMode}
                esp32Voxels={esp32VoxelView}
                voxelsSelected={representation !== 'mesh'}
                sensorMarkers={resultSensorMarkers}
                sensorGeometry={durableViewport ? localizationGeometry : null}
                registrationArtifact={viewerRegistration}
                currentScanId={durableViewport ? scanDurability.durableId : null}
                scanIdentityKey={viewportScanIdentityKey}
                objectId={objectId}
                sessionId={sessionId}
                persistenceBusy={scanStoragePhase === 'preparing' || scanStoragePhase === 'saving'}
                postScanGeneration={storageGeneration.current}
                computeProfile={computeProfile}
                searchVolume={durableViewport && scanMode === 'search-volume' ? searchVolumeSceneBounds(searchVolumeState) : null}
                localizationRuns={durableViewport && localizationRunListing?.object_id === objectId && localizationRunListing.session_id === sessionId
                  ? localizationRunListing.runs
                  : undefined}
              />
            </Suspense>
          </ViewportFailureBoundary>

          <aside className="side-panel scan-result-panel">
            <section className="panel-card">
              <div className="panel-title">{t('scan.search_volume_title')}</div>
              <dl className="status-list scan-result-primary">
                <div><dt>{t('scan.volume.sd_persistence')}</dt><dd>{persistedScanStorageLabel(scanStoragePhase, objectId, scanPersistence, locale)}</dd></div>
                <div><dt>{t('scan.volume.occupancy')}</dt><dd>{occupancyStatusLabel(scanPersistence, locale)}</dd></div>
                <div><dt>{t('scan.volume.preview')}</dt><dd>{previewStatusLabel(scanPersistence, locale)}</dd></div>
                <div><dt>{t('scan.volume.registration')}</dt><dd>{registrationStatusText}</dd></div>
                {scanMode === 'search-volume' && durableViewport && (
                  <div data-search-volume={searchVolumeState.kind}><dt>{t('scan.search.heading')}</dt>
                    <dd className={searchVolumeIsProblem(searchVolumeState) ? 'console-alert' : undefined} role={searchVolumeIsProblem(searchVolumeState) ? 'alert' : undefined}>
                      {searchVolumeTexts(searchVolumeState, locale).join(' ')}
                    </dd></div>
                )}
                <div><dt>{t('scan.volume.stable_points')}</dt><dd>{formatNumber(locale, scanSnapshot.pointCount)}</dd></div>
                <div><dt>{t('scan.volume.tentative_points')}</dt><dd>{formatNumber(locale, scanSnapshot.tentativePointCount)}</dd></div>
                <div><dt>{t('scan.volume.manual_pins')}</dt><dd>{formatNumber(locale, scanSnapshot.manualControlPoints.length)}</dd></div>
                <div><dt>{t('scan.volume.confirmed_edges')}</dt><dd>{formatNumber(locale, scanSnapshot.operatorEdges.length)}</dd></div>
                <div><dt>{t('scan.volume.free_voxels')}</dt><dd>{formatNumber(locale, scanSnapshot.knownFreeVoxelCount)}</dd></div>
                <div><dt>{t('scan.volume.surface_voxels')}</dt><dd>{formatNumber(locale, scanSnapshot.occupiedSurfaceVoxelCount)}</dd></div>
                <div><dt>{t('scan.volume.unknown_voxels')}</dt><dd>{formatNumber(locale, scanSnapshot.unknownCandidateVoxelCount)}</dd></div>
                {scanSnapshot.occupancyCellsSaturated === true && (
                  <div><dt>{t('scan.volume.occupancy_full')}</dt><dd>{t('scan.volume.updates_dropped', { count: formatNumber(locale, scanSnapshot.occupancyDroppedCellUpdates ?? 0) })}</dd></div>
                )}
                {scanSnapshot.occupancyBridgeRescanComponentCount > 0 && (
                  <div><dt>{t('scan.volume.rescan_islands')}</dt><dd>{formatNumber(locale, scanSnapshot.occupancyBridgeRescanComponentCount)}</dd></div>
                )}
                <div><dt>{t('scan.volume.residual')}</dt><dd>{formatNumber(locale, Math.round(scanSnapshot.averageStableResidualMeters * 1000))} mm</dd></div>
                {extent !== null && (
                  <>
                    <div><dt>{t('scan.volume.extent_x')}</dt><dd>{formatMeters(extent[0], locale)}</dd></div>
                    <div><dt>{t('scan.volume.extent_y')}</dt><dd>{formatMeters(extent[1], locale)}</dd></div>
                    <div><dt>{t('scan.volume.height_z')}</dt><dd>{formatMeters(extent[2], locale)}</dd></div>
                  </>
                )}
              </dl>

              {scanPersistence?.scan === 'saved' &&
                (scanPersistence.occupancy === 'failed' || scanPersistence.occupancy === 'unavailable' || scanPersistence.occupancy === 'stale') && (
                <p className="scan-volume-note" role="status">
                  {scanPersistence.occupancy === 'stale'
                    ? t('scan.occupancy.stale')
                    : t('scan.volume.occupancy_not_ready')}
                </p>
              )}

              {scanPersistence?.scan === 'saved' &&
                (scanPersistence.preview === 'failed' || scanPersistence.preview === 'unavailable' || scanPersistence.preview === 'stale') && (
                <p className="scan-volume-note" role="status">
                  {scanPersistence.preview === 'stale'
                    ? t('scan.preview.stale')
                    : scanPersistence.previewError === VOXEL_PREVIEW_EMPTY_REASON
                      ? t('scan.volume.preview_empty')
                      : t('scan.volume.preview_not_ready')}
                </p>
              )}

              {scanSnapshot.occupancyBridgeRescanComponentCount > 0 && (
                <p className="scan-volume-note">
                  {t('scan.volume.bridge_note', { count: formatNumber(locale, scanSnapshot.occupancyBridgeRescanComponentCount) })}
                </p>
              )}

              <p className="scan-volume-note">
                {t('scan.volume.legend')}
              </p>

              <details className="xr-technical-details scan-result-details">
                <summary>{t('scan.details.technical')}</summary>
                <dl className="status-list">
                  <div><dt>{t('scan.details.retained')}</dt><dd>{formatNumber(locale, scanSnapshot.rawPointCount)}</dd></div>
                  <div><dt>{t('scan.details.promoted')}</dt><dd>{formatNumber(locale, scanSnapshot.promotedPointCount)}</dd></div>
                  <div><dt>{t('scan.details.unknown_components')}</dt><dd>{formatNumber(locale, scanSnapshot.occupancyEnvelopeComponentCount)}</dd></div>
                  <div><dt>{t('scan.details.quarantined_components')}</dt><dd>{formatNumber(locale, scanSnapshot.occupancyQuarantinedSurfaceComponentCount)}</dd></div>
                  <div><dt>{t('scan.details.quarantined_points')}</dt><dd>{formatNumber(locale, scanSnapshot.occupancyQuarantinedSurfacePointCount)}</dd></div>
                  <div><dt>{t('scan.details.weak_bridge')}</dt><dd>{formatNumber(locale, scanSnapshot.occupancyBridgeRescanComponentCount)}</dd></div>
                  <div><dt>{t('scan.details.bridge_diagnostic')}</dt><dd>{scanSnapshot.occupancyBridgeEvidenceTruncated ? t('scan.details.bounded_incomplete') : t('scan.details.complete')}</dd></div>
                  <div><dt>{t('scan.details.ready_cells')}</dt><dd>{formatNumber(locale, scanSnapshot.readyCoverageCellCount)}</dd></div>
                  <div><dt>{t('scan.details.keyframes')}</dt><dd>{formatNumber(locale, scanSnapshot.integrationKeyframes)}</dd></div>
                  <div><dt>{t('scan.details.coverage_cells')}</dt><dd>{formatNumber(locale, scanSnapshot.coverageCellCount)}</dd></div>
                  <div><dt>{t('scan.details.coverage_cell')}</dt><dd>{formatNumber(locale, Math.round(scanSnapshot.coverageCellSizeMeters * 1000))} mm</dd></div>
                  <div><dt>{t('scan.details.surface_voxel')}</dt><dd>{formatNumber(locale, Math.round(scanSnapshot.voxelSizeMeters * 1000))} mm</dd></div>
                  <div><dt>{t('scan.details.occupancy_voxel')}</dt><dd>{formatNumber(locale, Math.round(scanSnapshot.occupancyVoxelSizeMeters * 1000))} mm</dd></div>
                  <div><dt>{t('scan.details.adaptive_reps')}</dt><dd>{formatNumber(locale, scanSnapshot.adaptivePointsPerCell)}</dd></div>
                  <div><dt>{t('scan.details.polish_frames')}</dt><dd>{formatNumber(locale, scanSnapshot.polishFrames)}</dd></div>
                  <div><dt>{t('scan.details.residual_rejects')}</dt><dd>{formatNumber(locale, scanSnapshot.residualRejectedSamples)}</dd></div>
                  <div><dt>{t('scan.details.stale_pruned')}</dt><dd>{formatNumber(locale, scanSnapshot.staleTentativePruned)}</dd></div>
                  <div><dt>{t('scan.details.candidate_samples')}</dt><dd>{formatNumber(locale, scanSnapshot.candidateSampleCount)}</dd></div>
                  <div><dt>{t('scan.details.decimated_rejected')}</dt><dd>{formatNumber(locale, scanSnapshot.discardedSampleCount)}</dd></div>
                  <div><dt>{t('scan.details.replacements')}</dt><dd>{formatNumber(locale, scanSnapshot.replacementCount)}</dd></div>
                  <div><dt>{t('scan.details.memory_budget')}</dt><dd>{formatNumber(locale, scanSnapshot.memoryBudgetPoints)}</dd></div>
                  <div><dt>{t('scan.details.coverage_rejects')}</dt><dd>{formatNumber(locale, scanSnapshot.coverageRejectedCount)}</dd></div>
                  <div><dt>{t('scan.details.depth_frames')}</dt><dd>{formatNumber(locale, scanSnapshot.depthFrameCount)}</dd></div>
                  <div><dt>{t('scan.details.integrated_frames')}</dt><dd>{formatNumber(locale, scanSnapshot.sampledDepthFrames)}</dd></div>
                  <div><dt>{t('scan.details.depth_cap')}</dt><dd>{formatMeters(scanSnapshot.maxDepthMeters, locale)}</dd></div>
                </dl>
              </details>

            </section>
            <ScanDistanceRefinementCard refinement={distanceRefinement} locale={locale} />
          </aside>
        </section>
      )}
    </main>
  );
}
