import { useEffect, useMemo, useRef, useState } from 'react';

import { clientDiagnostics } from '../data/clientDiagnostics';
import { connectedRelockPods, type DeviceStatus } from '../domain/device';
import { MotionSwitchStats } from '../xr/motionStats';
import { encodeScanArtifact } from '../xr/scanArtifact';
import { readDurableScanCheckpoint, removeDurableScanCheckpoint, saveDurableScanCheckpoint, type DurableFreshTagEvidence, type DurableSpatialValidity } from '../xr/scanCheckpointStore';
import { readUnverifiedSpatialFragments, saveUnverifiedSpatialFragment, spatialFragmentBlob,
  type StoredSpatialFragment, type UnverifiedSpatialFragment } from '../xr/continuationDraft';
import { evaluateSparseRecovery, evaluateSpatialRelocalization, spatialBaseFromFusion, type SpatialBaseTag, type SpatialFit } from '../xr/fiducial/spatialRelocalization';
import { rigidInverse } from '../xr/projectionMath';
import { spatialOffsetsAgree } from '../xr/xrAnchorFrame';
import { findSpatialFragmentPair, mergeSpatialFragments } from '../xr/spatialFragmentMerge';
import { capturePhoneLabBytes } from '../xr/phoneLabCapture';
import { ContinuationClient } from '../xr/continuationClient';
import type { ScanLaunch } from '../xr/scanLaunch';
import type { XrSessionLike } from '../xr/webxrRuntime';
import { formatErrorText, translate, useLazyI18n, useLocale, useT } from '../i18n';
import { formatDistance, formatNumber, formatPercent } from '../i18n/format';
import {
  fetchLocalizationRuns,
  isRequestCancellation,
  loadSessionRegistration,
  retryPreemptedRead,
} from '../api/deviceApi';
import type { LocalizationSessionGeometry } from '../api/deviceApi';
import { StructuralGuideOverlay, type StructuralGuideStatus } from './StructuralGuideOverlay';
import { BleRoughPlacementHud } from './BleRoughPlacementHud';
import { BleRoughPlacement } from '../xr/bleRoughPlacement';
import { bleRssiSupport, describeBleRssiSupport, WebBluetoothRssiSource } from '../xr/bleRssiSource';
import { describeAiPrior } from '../xr/aiPriorUi';
import {
  getCertifiedGuideRegistrySummary,
  subscribeCertifiedGuideRegistry,
} from '../xr/certifiedCornerRegistry';
import { liveComputeScheduler } from '../xr/liveComputeScheduler';
import ContinuationPreviewWorker from '../xr/continuationPreview.worker?worker&inline';
import type { ContinuationPreviewMessage } from '../xr/continuationPreview.worker';
import type { previewContinuationRegistration } from '../xr/scanContinuation';
import {
  manualPlacementErrorLabel,
  manualPreviewLabel,
  previewManualPlacementFromStableSurface,
  type ManualPlacementPreview,
} from '../xr/manualPlacementPreview';
import { optionalMonocularPrior } from '../xr/monocularPriorRuntime';
import { emptyXrPerformanceSnapshot } from '../xr/xrPerformanceProfiler';
import { TagDetectorClient } from '../xr/fiducial/tagDetectorClient';
import { LiveTagTracker, tagSensorAnchorsFromFusion, type TagSensorAnchor } from '../xr/fiducial/liveTagTracker';
import { tagNodeForId } from '../xr/fiducial/tagBindings.gen';
import { LiveTagOverlay } from './LiveTagOverlay';
import { defaultRegistrationTagSizes, decodeRegistrationArtifact, encodeRegistrationArtifact, type RegistrationArtifact } from '../xr/fiducial/registrationArtifact';
import { estimateTagPose } from '../xr/fiducial/tagPose';
import { TAG_CONFIRM_MIN_OBSERVATIONS, TAG_CONFIRM_MIN_POSITIONS, fuseTagObservations, type TagObservation, type TagObservationFusion } from '../xr/fiducial/tagObservationFusion';
import { LIVE_MESH_MODES, readLiveMeshMode, writeLiveMeshMode } from '../xr/liveMeshSetting';
import type { LiveMeshMode } from '../xr/webxrRuntime';
import type { RelockSummary } from '../xr/continuationOutcome';
import { assessRelockBase, consistentRelockTagIds, evaluateRelock, frozenRelockCorrespondences, INITIAL_RELOCK_STATE, relockStillHolds, relockTransformDelta, withinRelockBounds, RELOCK_ADOPT_MAX_SHIFT_MM, RELOCK_ADOPT_MAX_TURN_RAD, RELOCK_MIN_TAGS, RELOCK_MAX_RMS_MM, suggestRelockTag, type SavedRelockPosition, type HeldRelock, type RelockBaseTag, type RelockCorrespondence, type RelockState, type RelockTransform } from '../xr/fiducial/continuationRelocalization';
import { RelockObservations } from '../xr/fiducial/relockObservations';
import { assessFreshRelock, freshRelockAnchors } from '../xr/fiducial/freshRelockEvidence';
import { excludedTagIdSet, spatialRecoveryBase, spatialTagEvidence, type SpatialEvidenceSources } from '../xr/fiducial/tagSpatialEvidence';
import { spatiallyAllowedFusion, TagSpatialIntegrity } from '../xr/fiducial/tagSpatialIntegrity';
import type { TagPositionsArtifact } from '../xr/fiducial/tagPositionsArtifact';
import { buildReferenceMeshOverlay, buildReferenceOverlay, type ReferenceCoverageEvidence } from '../xr/fiducial/referenceOverlay';
import { TagObservationStore } from '../xr/fiducial/tagObservationStore';
import { makeTagRegistration, resolveContinuationTags, type ContinuationTagEvidence } from '../xr/fiducial/continuationTagResult';
import { confirmedTagIds, frameJumpTagIds, mergeTagNotices, newFrameJumpNotices, newTagScanNotices, registrationOutcome, tagModeErrorLabel, tagScanNoticeText, TAG_FINALIZE_WINDOW_MS, type TagScanNotice } from '../xr/fiducial/tagModeState';
import { registrationApplicability, REGISTRATION_INAPPLICABLE_KEYS, type RegistrationInapplicableReason } from '../xr/registrationApplicability';
import {
  canAttemptImmersiveAr,
  launchImmersiveArFromUserGesture,
} from '../xr/xrLaunchPolicy';
import {
  probeWebXrCapabilities,
  WebXrRuntime,
  type ScanPointCloudSnapshot,
  type WebXrCapabilities,
  type WebXrPoseSnapshot,
  type WebXrRuntimeState,
  type XrRuntimePhase,
} from '../xr/webxrRuntime';


export type ScanStartIntent = 'fresh' | 'continue';

const emptyRuntimeState: WebXrRuntimeState = {
  fusionCatchingUp: false, fusionLostFrames: 0,
  phase:'idle',referenceSpace:null,domOverlay:false,environmentBlendMode:null,frameCount:0,tracking:false,pose:null,
  scanPaused:false,originReset:false,spatialEpoch:0,spatialInterruption:null,wakeLockActive:false,wakeLockError:null,depthAvailable:false,depthUsage:null,depthDataFormat:null,depthType:null,
  depthWidth:null,depthHeight:null,depthFrameCount:0,sampledDepthFrames:0,pointCount:0,retainedPointCount:0,pointCloudVersion:0,
  keyframeCount:0,polishFrameCount:0,motionRejectedFrames:0,motionState:null,motionQuality:0,linearSpeedMetersPerSecond:0,
  angularSpeedRadiansPerSecond:0,linearAccelerationMetersPerSecond2:0,coverageGuideActive:false,coverageGuideRenderPoints:0,
  coverageVisibleCells:0,coverageReadyCells:0,coverageTotalCells:0,coverageTargetIndependentViews:3,coverageAverageConfidence:0,
  coverageWeakPoints:0,coverageImprovingPoints:0,coverageStablePoints:0,coverageGuideError:null,manualPointCount:0,manualEdgeCount:0,
  manualPointError:null,manualPointErrorKey:null,performance:emptyXrPerformanceSnapshot,lightingEstimateAvailable:false,primaryLightIntensity:null,
  rgbGuidanceAvailable:false,rgbGuidanceWidth:null,rgbGuidanceHeight:null,visualEvidenceFrames:0,monocularPriorStatus:'disabled',depthError:null,error:null,
};

interface XrRuntimePanelProps {
  deviceStatus?: DeviceStatus | null;
  objectId?: string | null;
  sessionId?: string | null;
  savedScanAvailable?: boolean;
  saveControl?: React.ReactNode;
  savedScanBusy?: boolean;
  /** The saved-scan restore finished and found no scan: a pending one-tap intent may start a Fresh scan now (issue #21). */
  preparedScan?: ScanLaunch;
  preparedScanDecision?: 'waiting' | 'ready' | 'discard';
  onPreparedScanDiscard?: () => void;
  onScanIntent?: (intent: ScanStartIntent) => boolean;
  onDeleteSavedScan?: () => void;
  onSessionActiveChange?: (active:boolean)=>void;
  /** `meta.relockTransform` is the B -> A transform found from known tags (issue #45) for a Continue that locked, else null. */
  onPointCloudReady?: (snapshot:ScanPointCloudSnapshot|null,meta?:ScanFinishMeta)=>void;
  onCapabilitiesChange?: (capabilities:WebXrCapabilities)=>void;
  /** Restores (Continue, only when applicable) or clears the authoritative registration held by the parent. */
  onRegistrationChange?: (artifact:RegistrationArtifact|null)=>void;
  /** Intent of the scan being started; Fresh never restores the previous registration. */
  scanIntent?: ScanStartIntent;
  /** Identity of the durable base scan a Continue extends; the saved registration must be bound to it. */
  baseScanFrameId?: string|null;
  /** The tags saved with the base scan (project frame): a Continue is tied to them before any depth of the new session is used (issue #45). */
  getRelockBase?: ()=>TagPositionsArtifact|null;
  relockBaseStatus?: 'loading' | 'ready' | 'error';
  /** The base scan's measured points (project frame, metres) to show over the camera once the new session is tied to it (issue #45, gate 2). */
  getReferencePoints?: ()=>Float32Array|null;
  getReferenceCoverage?: ()=>ReferenceCoverageEvidence|null;
  /** The saved scan's mesh (project frame triangle soup), when one exists; drawn over the camera after the tag lock. */
  getReferenceMesh?: ()=>Float32Array|null;
  /**
   * Provisional tag result of this AR session (unbound to any scan). final=true is sent exactly once
   * after Finish, always after onPointCloudReady, and is the signal that tag finalization is done.
   */
  onTagRegistrationResult?: (artifact:RegistrationArtifact|null,final:boolean)=>void;
  /** Tags confirmed from several viewpoints during this scan, for the result view (memory only; not part of the registration contract). */
  onTagAnchors?: (anchors:TagSensorAnchor[], excludedTagIds?: readonly number[])=>void;
  /** The launch ended without an immersive session ever starting (preflight rejected, permission denied, unsupported): the intent never took effect. */
  onScanLaunchAborted?: ()=>void;
}
function boundedWait(promise:Promise<boolean>,ms:number):Promise<boolean>{
  return new Promise<boolean>((resolve)=>{const timer=setTimeout(()=>resolve(false),ms);promise.then((accepted)=>{clearTimeout(timer);resolve(accepted);},()=>{clearTimeout(timer);resolve(false);});});
}
type TagStopOptions = {
  discard?: boolean;
  acceptPending?: boolean;
  finalTags?: { fusion: TagObservationFusion; excluded: ReadonlySet<number> } | null;
};

export interface ScanFinishMeta {
  relockTransform: RelockTransform | null;
  relock?: RelockSummary | null;
  firstDepthLock?: RelockTransform;
  tagEvidence?: ContinuationTagEvidence;
  tagCorrespondences?: readonly RelockCorrespondence[];
  resolveTags?: (transform: RelockTransform, saved: readonly SavedRelockPosition[]) => {
    anchors: TagSensorAnchor[];
    registration: RegistrationArtifact | null;
    remoteOnly: boolean;
  };
}
interface ManualPointerState {
  pointerId:number;startX:number;startY:number;startU:number;startV:number;latestX:number;latestY:number;
  dragging:boolean;movePointId:number|null;timer:number|null;captureActive:boolean;
}
type ManualCursorPhase='scan-more'|'edge'|'corner'|'dragging'|'confirmed';
interface ManualCursorState {u:number;v:number;phase:ManualCursorPhase;preview:ManualPlacementPreview|null;distanceMeters:number|null;}
const LONG_PRESS_MS=380;const PREVIEW_UPDATE_MS=110;

function phaseLabel(state:WebXrRuntimeState,locale:'en'|'uk'):string{
  if(state.phase==='starting')return translate(locale,'xr.phase.starting');if(state.phase==='stopping')return translate(locale,'xr.phase.finishing');if(state.phase==='interrupted')return translate(locale,'xr.phase.interrupted');
  if(state.phase==='ended')return translate(locale,state.pointCount>0?'xr.phase.scan_ready':'xr.phase.no_stable_surface');if(state.phase==='error')return translate(locale,'xr.phase.error');if(state.phase!=='running')return translate(locale,'xr.phase.ready');
  if(state.scanPaused)return translate(locale,'xr.phase.paused');if(!state.tracking)return translate(locale,'xr.phase.finding_tracking');if(!state.depthAvailable)return translate(locale,'xr.phase.depth_unavailable');if(state.motionState==='too-fast')return translate(locale,'xr.phase.move_slower');
  if(state.motionState==='stationary'||state.motionState==='redundant')return translate(locale,'xr.phase.new_view');if(!state.coverageGuideActive)return translate(locale,'xr.phase.building_surface');return translate(locale,'xr.phase.scanning');
}
function qualityClass(state:WebXrRuntimeState):string{if(state.phase==='error'||state.phase==='interrupted')return'bad';if(state.phase==='running'&&state.motionState==='too-fast')return'warning';if(state.phase==='running'||state.phase==='ended')return'good';return'';}
function formatMotion(state:WebXrRuntimeState,locale:'en'|'uk'):string{
  if(state.scanPaused)return translate(locale,'xr.phase.paused');switch(state.motionState){case'keyframe':return translate(locale,'xr.motion.new_view');case'polish':return translate(locale,'xr.motion.polishing');case'stationary':return translate(locale,'xr.motion.move_phone');case'redundant':return translate(locale,'xr.motion.new_angle');case'too-fast':return translate(locale,'xr.motion.too_fast');case'initializing':return translate(locale,'xr.motion.initializing');default:return'--';}
}
const SCAN_TAG_FUSION = { minObservations: TAG_CONFIRM_MIN_OBSERVATIONS, minIndependentViews: TAG_CONFIRM_MIN_POSITIONS };
const NO_TAG_IDS: readonly number[] = [];
function pressureLabel(value:string,t:ReturnType<typeof useT>):string{switch(value){case'low':return t('xr.pressure.low');case'medium':return t('xr.pressure.medium');case'high':return t('xr.pressure.high');default:return value;}}
function normalizedPointer(event:React.PointerEvent<HTMLElement>):readonly[number,number]{const rect=event.currentTarget.getBoundingClientRect();const width=Math.max(1,rect.width),height=Math.max(1,rect.height);return[Math.max(0,Math.min(1,(event.clientX-rect.left)/width)),Math.max(0,Math.min(1,(event.clientY-rect.top)/height))];}
function previewPhase(preview:ManualPlacementPreview):ManualCursorPhase{return!preview.resolution.accepted||preview.resolution.position===null?'scan-more':preview.resolution.mode==='corner'?'corner':'edge';}
function previewDistanceMeters(preview:ManualPlacementPreview,state:WebXrRuntimeState):number|null{const target=preview.resolution.position,pose=state.pose;if(target===null||pose===null)return null;return Math.hypot(target[0]-pose.position[0],target[1]+pose.position[2],target[2]-pose.position[1]);}
function cursorLabel(cursor:ManualCursorState,count:number,locale:'en'|'uk',t:ReturnType<typeof useT>):string{if(cursor.phase==='dragging'&&cursor.preview===null)return t('xr.manual.reticle');if(cursor.phase==='confirmed')return t('xr.manual.pin_confirmed',{count:formatNumber(locale,count)});if(cursor.phase==='scan-more'||cursor.preview===null)return t('xr.manual.scan_more');const confidence=formatPercent(locale,cursor.preview.resolution.confidence);const distance=cursor.distanceMeters===null?'':` · ${formatDistance(locale,cursor.distanceMeters)}`;return`${manualPreviewLabel(cursor.preview,locale)} ${confidence}${distance}`;}


/** Unverified fragments are debug evidence: hidden from the operator, handed to the Phone Lab logs on the PC (Issue #45). */
const SHOW_FRAGMENT_DEBUG_UI = false;
/** Tags unseen for this long are reported as out of view (a normal state, never a warning). */
const TAGS_OUT_OF_VIEW_AFTER_MS = 2000;

export function XrRuntimePanel({
  deviceStatus=null,
  objectId=null,
  sessionId=null,
  savedScanAvailable=false,
  saveControl,
  savedScanBusy=false,
  preparedScan,
  preparedScanDecision = 'waiting',
  onPreparedScanDiscard,
  onScanIntent,
  onDeleteSavedScan,
  onSessionActiveChange,
  onPointCloudReady,
  onCapabilitiesChange,
  onRegistrationChange,
  scanIntent='fresh',
  baseScanFrameId=null,
  getRelockBase,
  relockBaseStatus = 'ready',
  getReferencePoints,
  getReferenceCoverage,
  getReferenceMesh,
  onTagRegistrationResult,
  onTagAnchors,
  onScanLaunchAborted,
}:XrRuntimePanelProps){
  const {locale}=useLocale();const t=useT();useLazyI18n();
  const [phoneLab] = useState(() =>
    typeof document !== 'undefined' &&
    document.querySelector?.('meta[name="geolocator-phone-lab"]') != null
  );
  const [structuralGuideEnabled] = useState(() => phoneLab && new URLSearchParams(window.location.search).get('structuralGuide') === 'on');
  const connectedRemotes = useMemo(() => connectedRelockPods(deviceStatus), [deviceStatus]);
  const runtime=useMemo(()=>preparedScan?.runtime ?? new WebXrRuntime(),[preparedScan]);const[capabilities,setCapabilities]=useState<WebXrCapabilities|null>(null);const[runtimeState,setRuntimeState]=useState<WebXrRuntimeState>(emptyRuntimeState);const[manualMode,setManualMode]=useState(false);const[aiStagingAllowed,setAiStagingAllowed]=useState(true);const[computePreparing,setComputePreparing]=useState(false);const[activeScanIntent,setActiveScanIntent]=useState<ScanStartIntent>('fresh');const[,setAiPriorRevision]=useState(0);const[,setCertifiedGeometryRevision]=useState(0);
  const[liveMeshMode,setLiveMeshModeState]=useState<LiveMeshMode>(()=>readLiveMeshMode());
  useEffect(()=>{runtime.setLiveMeshMode(liveMeshMode);},[runtime,liveMeshMode]);
  const [relock, setRelock] = useState<RelockState | null>(null);
  const [relockMarkers, setRelockMarkers] = useState<{ confirmed: readonly number[]; support: readonly number[] }>({ confirmed: [], support: [] });
  const [relockLoss, setRelockLoss] = useState<'lost' | 'reset' | null>(null);
  const [relockNeeds, setRelockNeeds] = useState<{ id: number; reason: string }[]>([]);
  const relockEvidence = useRef<RelockObservations | null>(null);
  const relockDecisionKey = useRef('');
  const relockReset = useRef(false);
  const continuationInvalid = useRef(false);
  const relockAmbiguous = useRef(false);
  const finishWithoutMerge = useRef(false);
  const availableRelockBase = assessRelockBase(getRelockBase?.() ?? null, baseScanFrameId);
  const continueAvailable = relockBaseStatus === 'ready' && availableRelockBase.status === 'ready';
  const freshEvidence = useRef<RelockObservations | null>(null);
  const spatialEvidence = useRef<TagSpatialIntegrity | null>(null);
  const corroboratedFreshJumps = useRef(new Set<number>());
  const spatialRejected = useRef(false);
  const lastRejectedCandidatesKey = useRef('[]');
  const suspicionStartedMs = useRef<number | null>(null);
  const preLockExclusions = useRef(new Set<number>());
  const [suspected,setSuspected] = useState(false);
  const [tagsOutOfView,setTagsOutOfView] = useState(false);
  const lastTagSeenMs = useRef<number | null>(null);
  const tagsOutOfViewRef = useRef(false);
  const [captureRejected,setCaptureRejected] = useState<'xr.capture.spatial_shift' | 'xr.capture.tag_timeout' | 'xr.capture.fragment_encode_failed' | null>(null);
  const spatialSources = (): SpatialEvidenceSources => ({ integrity: spatialEvidence.current, corroboratedFreshJumps: corroboratedFreshJumps.current,
    preLockExclusions: preLockExclusions.current, fresh: freshEvidence.current });
  const excludedTagIds = (...fusions: (TagObservationFusion | null)[]) => excludedTagIdSet(spatialSources(), ...fusions);
  const allowedFusion = (fusion: TagObservationFusion, excluded: ReadonlySet<number> = excludedTagIds(fusion)) => spatiallyAllowedFusion(fusion, excluded);
  const spatialTags = (diverse: TagObservationFusion, relock: TagObservationFusion | null) => spatialTagEvidence(spatialSources(), diverse, relock);
  const freshKey = useRef('');
  const [freshReadiness, setFreshReadiness] = useState(() => assessFreshRelock([]));
  const relockBaseCountRef = useRef(0);
  const relockCandidate = useRef<RelockState | null>(null);
  const relockRejection = useRef<string | null>(null);
  const relockHeld = useRef<HeldRelock | null>(null);
  const firstDepthLock = useRef<RelockTransform | null>(null);
  const relockArmedRef=useRef(false);const relockBaseRef=useRef<RelockBaseTag[]>([]);
  const getRelockBaseRef=useRef(getRelockBase);getRelockBaseRef.current=getRelockBase;const getReferencePointsRef=useRef(getReferencePoints);getReferencePointsRef.current=getReferencePoints;const getReferenceMeshRef=useRef(getReferenceMesh);getReferenceMeshRef.current=getReferenceMesh;
  const referenceCoverageRef=useRef(getReferenceCoverage);referenceCoverageRef.current=getReferenceCoverage;
  const placeReferenceMesh=(transform:RelockTransform|null):void=>{const mesh=getReferenceMeshRef.current?.()??null;runtime.setReferenceMesh(mesh===null||transform===null?null:buildReferenceMeshOverlay(mesh,transform));};
  const disarmRelock=():void=>{relockArmedRef.current=false;relockBaseRef.current=[];relockHeld.current=null;runtime.setReferenceOverlay(null);runtime.setReferenceMesh(null);setRelock(null);setRelockMarkers({confirmed:[],support:[]});setRelockLoss(null);setRelockNeeds([]);relockEvidence.current=null;};
  const armRelock=():void=>{
    disarmRelock();
    setActiveScanIntent(scanIntentRef.current);
    relockReset.current = false;
    continuationInvalid.current = false;
    relockAmbiguous.current = false;
    finishWithoutMerge.current = false;
    firstDepthLock.current = null;
    preLockExclusions.current.clear();
    relockDecisionKey.current = '';
    const continuing = scanIntentRef.current === 'continue';
    runtime.setDepthGate(continuing);
    freshEvidence.current = continuing ? null : new RelockObservations();
    corroboratedFreshJumps.current.clear();
    freshKey.current = '';
    setFreshReadiness(assessFreshRelock([]));
    if (!continuing) return;
    const assessment = assessRelockBase(getRelockBaseRef.current?.() ?? null, baseScanFrameIdRef.current);
    const base = assessment.tags;
    relockBaseCountRef.current=base.length;
    relockCandidate.current = null;
    relockRejection.current = null;
    if (assessment.status !== 'ready') {
      clientDiagnostics.info('XR_RELOCK_UNAVAILABLE', { baseTags: base.length, reason: assessment.status, heightMm: assessment.heightMm });
      return;
    }
    relockBaseRef.current=base;relockArmedRef.current=true;setRelock({...INITIAL_RELOCK_STATE});
    relockEvidence.current = new RelockObservations(base);
    clientDiagnostics.info('XR_RELOCK_START',{baseScanFrameId:baseScanFrameIdRef.current,baseTags:base.map((tag)=>tag.tagId).join(',')});
  };
  const dropRelockLock = (cause: string, reset = false, details?: object): void => {
    runtime.setDepthGate(true);
    continuationInvalid.current = true;
    const used = relockHeld.current?.usedTagIds ?? [];
    relockHeld.current = null;
    relockRejection.current = cause;
    relockEvidence.current?.discardEvidence();
    relockDecisionKey.current = '';
    runtime.setReferenceOverlay(null);
    runtime.setReferenceMesh(null);
    setRelockMarkers({ confirmed: [], support: [] });
    setRelock({ ...INITIAL_RELOCK_STATE });
    setRelockNeeds([]);
    setRelockLoss(reset ? 'reset' : 'lost');
    clientDiagnostics.warn(reset ? 'XR_RELOCK_RESET' : 'XR_RELOCK_LOST', { cause, used, ...details });
  };
  const updateRelock=(raw: TagObservationFusion, excluded: ReadonlySet<number>):void=>{
    const evidence = relockEvidence.current;
    if (!relockArmedRef.current || evidence === null || continuationInvalid.current || runtime.getState().originReset || runtime.getState().spatialInterruption || finishWithoutMerge.current) return;
    const first = firstDepthLock.current;
    if (first === null) for (const id of excluded) preLockExclusions.current.add(id);
    if (first !== null && getRelockBaseRef.current?.()?.nodes.some(node => excluded.has(node.tag_id) && !preLockExclusions.current.has(node.tag_id))) {
      dropRelockLock('frame_jump');
      return;
    }
    const fusion = allowedFusion(raw, excluded);
    const next = evaluateRelock(relockBaseRef.current, fusion);
    relockCandidate.current = next;
    relockRejection.current = null;
    const held = relockHeld.current;
    if (next.reason === 'ambiguous' || (relockAmbiguous.current && next.transform === null)) {
      if (!relockAmbiguous.current) {
        runtime.setDepthGate(true);
        runtime.setReferenceOverlay(null);
        runtime.setReferenceMesh(null);
        setRelockMarkers({ confirmed: [], support: [] });
        setRelockNeeds([]);
        relockDecisionKey.current = '';
      }
      relockAmbiguous.current = true;
      setRelock({ ...next, reason: 'ambiguous' });
      return;
    }
    const delta = held !== null && next.transform !== null ? relockTransformDelta(held.transform, next.transform) : null;
    if (held !== null) {
      const jumped = held.usedTagIds.some(id => excluded.has(id));
      const outsideEpoch = first !== null && next.transform !== null && !withinRelockBounds(first, next.transform);
      if (jumped || !relockStillHolds(held.transform, next) || outsideEpoch) {
        dropRelockLock(jumped ? 'frame_jump' : next.reason ?? 'transform_shift', false, {
          candidate: next.usedTagIds, found: next.foundTagIds, candidateReason: next.reason,
          ...delta, exceededShift: delta !== null && delta.shiftMm > RELOCK_ADOPT_MAX_SHIFT_MM,
          exceededTurn: delta !== null && delta.turnRad > RELOCK_ADOPT_MAX_TURN_RAD,
          fromFirstDepthLock: first !== null && next.transform !== null ? relockTransformDelta(first, next.transform) : null,
        });
        return;
      }
    }
    const strongerSupport = held !== null && next.usedTagIds.length > held.usedTagIds.length;
    if (next.transform !== null && (held === null || relockAmbiguous.current || strongerSupport ||
        (delta !== null && (delta.shiftMm > 2 || delta.turnRad > 0.002)))) {
      firstDepthLock.current ??= { ...next.transform };
      relockHeld.current = { transform: next.transform, usedTagIds: next.usedTagIds, seedTagIds: next.seedTagIds, fusion };
      if (held === null || relockAmbiguous.current) runtime.setDepthGate(false);
      relockAmbiguous.current = false;
      relockRejection.current = null;
      setRelockLoss(null);
      const reference = getReferencePointsRef.current?.() ?? null;
      runtime.setReferenceOverlay(reference === null ? null : buildReferenceOverlay(reference, next.transform, undefined, referenceCoverageRef.current?.()));
      placeReferenceMesh(next.transform);
      clientDiagnostics.info(held === null ? 'XR_RELOCK_LOCKED' : 'XR_RELOCK_REFINED', {
        tags: next.usedTagIds.join(','), previous: held?.usedTagIds,
        ...delta, rmsMm: next.rmsMm, transform: next.transform,
      });
    }
    const active = relockHeld.current;
    const support = active?.usedTagIds ?? [];
    const confirmed = active === null ? [] : consistentRelockTagIds(relockBaseRef.current, fusion, active);
    const accepted = active === null ? next.foundTagIds : confirmed;
    const report = evidence.report(fusion, accepted, active === null ? next.usedTagIds : []);
    const stateKey = JSON.stringify([active !== null, support, next.foundTagIds, next.usedTagIds, next.reason,
      next.candidates, next.seedTagIds, confirmed, report.map(({ id, reason }) => [id, reason])]);
    if (stateKey !== relockDecisionKey.current) {
      relockDecisionKey.current = stateKey;
      setRelockMarkers({ confirmed, support });
      setRelock(next);
      setRelockNeeds(report.flatMap(({id, reason}) => reason === 'pose_rejected' || reason === 'more_evidence' || reason === 'frame_jump' ? [{id, reason}] : []));
      clientDiagnostics.info('XR_RELOCK_PROGRESS', { locked: active !== null, support, confirmed, candidate: { found: next.foundTagIds, used: next.usedTagIds, reason: next.reason, ...delta },
        combinations: next.candidates, seedTagIds: next.seedTagIds, tags: report });
    }
  };
  useEffect(()=>{
    /* A reset moves the origin: tags seen before it are in another frame, so the lock and what led to it are void (issue #36 / #45). */
    if (!runtimeState.originReset || relockReset.current || runtimeState.spatialInterruption) return;
    relockReset.current = true;
    if (!relockArmedRef.current) {
      // Fresh can keep the pre-reset epoch: the runtime stops sampling at reset.
      return;
    }
    tagObservationsRef.current.clear();
    dropRelockLock('origin_reset', true);
  },[runtimeState.originReset,runtimeState.spatialInterruption]);
  useEffect(()=>{if((runtimeState.phase==='idle'||runtimeState.phase==='error')&&relockArmedRef.current)disarmRelock();},[runtimeState.phase]);
  useEffect(()=>()=>{runtime.setReferenceOverlay(null);runtime.setReferenceMesh(null);},[runtime]);
  const[tagModeEnabled,setTagModeEnabled]=useState(false);const[guideStatus,setGuideStatus]=useState<StructuralGuideStatus|null>(null);const[technicalOpen,setTechnicalOpen]=useState(false);const[tagGeometry,setTagGeometry]=useState<LocalizationSessionGeometry|null>(null);const[tagGeometryAt,setTagGeometryAt]=useState<number|null>(null);const[tagGeometryLoading,setTagGeometryLoading]=useState(false);const[tagModeError,setTagModeError]=useState<string|null>(null);const [tagEvidence, setTagEvidence] = useState<TagObservationFusion['byTagId']>({});const[tagNotices,setTagNotices]=useState<TagScanNotice[]>([]);const tagConfirmedRef=useRef<number[]>([]);const tagJumpedRef=useRef<number[]>([]);const[tagRegistrationLabel,setTagRegistrationLabel]=useState<Parameters<typeof registrationOutcome>[0]>(null);
  const[manualCursor,setManualCursor]=useState<ManualCursorState>({u:.5,v:.5,phase:'scan-more',preview:null,distanceMeters:null});const manualPointer=useRef<ManualPointerState|null>(null);const lastPreviewUpdateMs=useRef(Number.NEGATIVE_INFINITY);const previousManualCount=useRef(0);const previousRuntimePhase=useRef<XrRuntimePhase>('idle');
  const onSessionActiveChangeRef=useRef(onSessionActiveChange),onPointCloudReadyRef=useRef(onPointCloudReady),onCapabilitiesChangeRef=useRef(onCapabilitiesChange),onRegistrationChangeRef=useRef(onRegistrationChange);
  const tagGeometryRef=useRef<{objectId:string;sessionId:string;geometry:LocalizationSessionGeometry;geometryComputedAtMs:number}|null>(null);const tagObservationsRef=useRef(new TagObservationStore());const tagClientRef=useRef<TagDetectorClient|null>(null);const tagFramesUnsubscribeRef=useRef<(()=>void)|null>(null);const tagTaskRef=useRef<Promise<boolean>|null>(null);const tagModeActiveRef=useRef(false);const tagAcceptPendingRef=useRef(false);const tagStopRef=useRef<(options?:TagStopOptions)=>Promise<RegistrationArtifact|null>>(async()=>null);const tagGeometryEpoch=useRef(0);const tagLiveRef=useRef(new LiveTagTracker());const tagManualOffRef=useRef(false);const tagStatsRef=useRef({frames:0,busy:0,detections:0,poses:0,posesRejected:0,decodeMs:[] as number[],workerMs:[] as number[],fullPasses:0,coarsePasses:0,lastLogMs:0,answered:0,failures:0,lastFailureLogMs:0,loggedActivity:0});const tagEvidenceKeyRef=useRef('');const tagPoseLoggedRef=useRef<Record<number,number>>({});
  const scanIntentRef=useRef<ScanStartIntent>(scanIntent);const baseScanFrameIdRef=useRef<string|null>(baseScanFrameId);baseScanFrameIdRef.current=baseScanFrameId;
  const onTagRegistrationResultRef=useRef(onTagRegistrationResult);const onTagAnchorsRef=useRef(onTagAnchors);onTagAnchorsRef.current=onTagAnchors;const sessionTagResultRef=useRef<RegistrationArtifact|null>(null);const tagSessionToken=useRef(0);
  const lastTagRequest = useRef<{ generation: number; epoch?: number; capturedAtMs: number; verdict: 'pending' | 'verified' | 'failed' } | null>(null);
  const fragmentKey = JSON.stringify([objectId,sessionId]);
  type FragmentEntry={key:string;value:StoredSpatialFragment;status:'saving'|'saved'|'in-tab'};
  const [fragments,setFragments]=useState<FragmentEntry[]>([]);
  const [fragmentMerge,setFragmentMerge]=useState<{key:string;state:'checking'|'incompatible'|'combined'}|null>(null);
  const sparseReasonLogged=useRef('');
  const recoveryEvidence=useRef<{epoch:number;base:SpatialBaseTag[];observations:RelockObservations;proposed:SpatialFit|null;pending:boolean}|null>(null);
  useEffect(()=>{
    if (typeof indexedDB === 'undefined') return;
    let active = true;
    void readUnverifiedSpatialFragments(fragmentKey).then(values=>{
      if(active)setFragments(current=>[...current.filter(entry=>entry.key===fragmentKey||entry.status!=='saved'),
        ...values.filter(value=>!current.some(entry=>entry.key===fragmentKey&&
          (entry.value.id??entry.value.capturedAtMs)===(value.id??value.capturedAtMs))).map(value=>({key:fragmentKey,value,status:'saved' as const}))]);
    },()=>undefined);
    return ()=>{active=false;};
  },[fragmentKey]);
  const captureOwner = useRef<{ runtime: WebXrRuntime; generation: number; fragmentKey:string; segmentId:string } | null>(null);
  async function persistFragment(archiveKey:string,fragment:UnverifiedSpatialFragment):Promise<void>{
    const value={...fragment,bytes:spatialFragmentBlob(fragment.bytes)};
    capturePhoneLabBytes('unverified_fragment', () => fragment.bytes);   // production bundle: no hook, nothing happens
    setFragments(current=>[{key:archiveKey,value,status:'saving'},...current]);
    try {
      await saveUnverifiedSpatialFragment(archiveKey,value);
      setFragments(current=>current.map(entry=>entry.value===value?{...entry,status:'saved'}:entry));
    } catch (error) {
      setFragments(current=>current.map(entry=>entry.value===value?{...entry,status:'in-tab'}:entry));
      throw error;
    }
  }
  const recoveryBase=(sources = spatialSources()):SpatialBaseTag[]=>spatialRecoveryBase(sources,fuseTagObservations(tagObservationsRef.current.getObservations(),SCAN_TAG_FUSION),relockHeld.current);
  async function resumeCapture(epoch:number,fit:SpatialFit|null,base:SpatialBaseTag[]):Promise<boolean>{
    const owner=captureOwner.current;
    if(owner?.runtime!==runtime)return false;
    const rawFromScan=fit===null?null:rigidInverse(fit.scanFromObserved);
    if(fit!==null&&rawFromScan===null)return false;
    try{
      const resumed=await runtime.resumeSpatialCapture(epoch,rawFromScan,async(snapshot,previousEpoch)=>{
        await persistFragment(owner.fragmentKey,{
          id:crypto.randomUUID(),segmentId:owner.segmentId,epoch:previousEpoch,reason:'recovery-checkpoint',
          bytes:encodeScanArtifact(snapshot),capturedAtMs:Date.now(),tags:base,
          ...(fit===null?{}:{alignment:{matrix:Array.from(fit.scanFromObserved),rmsMm:fit.rmsMm,support:fit.support,mode:fit.mode}}),
        });
      });
      if(resumed&&captureOwner.current===owner){
        spatialRejected.current=false;
        suspicionStartedMs.current=null;
        setCaptureRejected(null);
        recoveryEvidence.current=null;
        spatialEvidence.current?.rebase();
        if(fit===null){
          owner.segmentId=crypto.randomUUID();
          disarmRelock();
          setActiveScanIntent('fresh');
          tagObservationsRef.current.clear();
          freshEvidence.current=new RelockObservations();
          spatialEvidence.current=new TagSpatialIntegrity();
          tagLiveRef.current.reset();
          setTagEvidence({});
        }else{
          if(scanIntentRef.current==='continue'){
            const canOpenDepthGate=relockHeld.current!==null&&!continuationInvalid.current&&!relockAmbiguous.current;
            if(canOpenDepthGate)relockReset.current=false;
            runtime.setDepthGate(!canOpenDepthGate);
          }else{
            runtime.setDepthGate(false);
          }
        }
      }
      return resumed;
    }catch(error){
      clientDiagnostics.warn('XR_SPATIAL_RECOVERY_ARCHIVE_FAILED',error);
      setCaptureRejected('xr.capture.fragment_encode_failed');
      return false;
    }
  }
  const geometryGeneration = useRef<{ runtime: WebXrRuntime; generation: number } | null>(null);
  const[staleRegistrationReason,setStaleRegistrationReason]=useState<RegistrationInapplicableReason|null>(null);
  const tagMountedRef=useRef(true);const tagTargetRef=useRef({objectId,sessionId});tagTargetRef.current={objectId,sessionId};const previousTagTargetRef=useRef({objectId,sessionId});
  const bleMountedRef=useRef(true);const bleIntentRef=useRef(0);
  const teardownTagModeForUnmount=():void=>{
    tagModeActiveRef.current=false;tagAcceptPendingRef.current=false;tagFramesUnsubscribeRef.current?.();tagFramesUnsubscribeRef.current=null;runtime.setTagCaptureEnabled(false);
    tagClientRef.current?.dispose();tagClientRef.current=null;tagTaskRef.current=null;tagObservationsRef.current.clear();tagGeometryRef.current=null;
  };
  useEffect(()=>{onSessionActiveChangeRef.current=onSessionActiveChange;},[onSessionActiveChange]);useEffect(()=>{onPointCloudReadyRef.current=onPointCloudReady;},[onPointCloudReady]);useEffect(()=>{onCapabilitiesChangeRef.current=onCapabilitiesChange;},[onCapabilitiesChange]);useEffect(()=>{onRegistrationChangeRef.current=onRegistrationChange;},[onRegistrationChange]);useEffect(()=>{onTagRegistrationResultRef.current=onTagRegistrationResult;},[onTagRegistrationResult]);useEffect(()=>{scanIntentRef.current=scanIntent;},[scanIntent]);
  useEffect(()=>optionalMonocularPrior.subscribe(()=>setAiPriorRevision((revision)=>revision+1)),[]);
  useEffect(()=>subscribeCertifiedGuideRegistry(()=>setCertifiedGeometryRevision((revision)=>revision+1)),[]);
  /* The AI depth check is automatic. It is always armed; the frame it will analyse after the scan is only STAGED while the phone has headroom
     (scheduler pressure low, at most half of the live worker budget busy), so it never competes with the scan. Staging that already happened is kept. */
  useEffect(()=>{optionalMonocularPrior.setEnabled(true);},[]);
  const receiveRuntimeState = useRef<(source: WebXrRuntime, state: WebXrRuntimeState) => void>(() => {});
  receiveRuntimeState.current = (source, state) => {
    if (source !== runtime) return;
    if (state.phase === 'starting' || state.phase === 'running') {
      const generation = runtime.getLifecycleGeneration();
      if (captureOwner.current?.runtime !== runtime || captureOwner.current.generation !== generation) {
        captureOwner.current = {runtime,generation,fragmentKey,segmentId:crypto.randomUUID()};
        recoveryEvidence.current=null;
        lastTagRequest.current = null;
        spatialEvidence.current = new TagSpatialIntegrity();
        lastTagSeenMs.current = null;tagsOutOfViewRef.current = false;setTagsOutOfView(false);setSuspected(false);
        spatialRejected.current = false;
        suspicionStartedMs.current = null;
        setCaptureRejected(null);
        tagManualOffRef.current = false;
        onPointCloudReadyRef.current?.(null);
        runtime.setStructuralGuideEnabled(structuralGuideEnabled);
        runtime.setTagCaptureProfiling(phoneLab && new URLSearchParams(window.location.search).get('tagCaptureProfile') === 'on');
        clientDiagnostics.info('XR_STRUCTURAL_GUIDE_MODE', { enabled: structuralGuideEnabled, intent: scanIntentRef.current, generation });
        armRelock();
      }
    }
    // Issue #45: a rotation veto on a few millimetres is only credible when the runtime itself saw the pose break.
    if (state.phase === 'running' && (!state.tracking || state.originReset || state.spatialInterruption !== null)) spatialEvidence.current?.noteDiscontinuity?.(performance.now());
    setRuntimeState(state);
  };
  useEffect(()=>{if(preparedScan===undefined)runtime.attach();tagMountedRef.current=true;bleMountedRef.current=true;const unsubscribe=runtime.subscribe((state)=>receiveRuntimeState.current(runtime,state));let cancelled=false;void probeWebXrCapabilities().then((result)=>{clientDiagnostics.info('XR_CAPABILITIES',result);void clientDiagnostics.flush();if(!cancelled){setCapabilities(result);onCapabilitiesChangeRef.current?.(result);}});return()=>{cancelled=true;tagMountedRef.current=false;bleMountedRef.current=false;tagGeometryEpoch.current+=1;geometryGeneration.current=null;bleIntentRef.current+=1;teardownTagModeForUnmount();const pointer=manualPointer.current;if(pointer?.timer!=null)window.clearTimeout(pointer.timer);manualPointer.current=null;unsubscribe();if(preparedScan===undefined)void runtime.detach();};},[runtime,preparedScan]);
  useEffect(()=>{tagGeometryEpoch.current+=1;tagGeometryRef.current=null;setTagGeometry(null);setTagGeometryAt(null);setTagGeometryLoading(false);setTagModeError(null);setTagRegistrationLabel(null);return()=>{tagGeometryEpoch.current+=1;};},[objectId,sessionId]);
  useEffect(()=>{const active=runtimeState.phase==='starting'||runtimeState.phase==='running'||runtimeState.phase==='stopping';onSessionActiveChangeRef.current?.(active);if(!active){setManualMode(false);manualPointer.current=null;}},[runtimeState.phase]);
  useEffect(()=>{
    const previous=previousRuntimePhase.current;const previousTarget=previousTagTargetRef.current;const targetChanged=previousTarget.objectId!==objectId||previousTarget.sessionId!==sessionId;
    previousRuntimePhase.current=runtimeState.phase;previousTagTargetRef.current={objectId,sessionId};
    const generation=runtime.getLifecycleGeneration();
    const bootstrapping=(runtimeState.phase==='starting'||runtimeState.phase==='running')&&
      (geometryGeneration.current?.runtime!==runtime||geometryGeneration.current.generation!==generation);
    const retargeting=targetChanged&&(runtimeState.phase==='starting'||runtimeState.phase==='running');
    if(bootstrapping||retargeting){
      if(bootstrapping) geometryGeneration.current={runtime,generation};
      const epoch=++tagGeometryEpoch.current;const runtimeGeneration=runtime.getLifecycleGeneration();tagGeometryRef.current=null;setTagGeometry(null);setTagGeometryAt(null);setTagGeometryLoading(true);setTagModeError(null);setTagRegistrationLabel(null);setStaleRegistrationReason(null);if(bootstrapping)sessionTagResultRef.current=null;
      const ownsRequest=():boolean=>tagMountedRef.current&&epoch===tagGeometryEpoch.current&&tagTargetRef.current.objectId===objectId&&tagTargetRef.current.sessionId===sessionId&&runtime.getLifecycleGeneration()===runtimeGeneration&&['starting','running'].includes(runtime.getState().phase);
      if(objectId===null||sessionId===null){setTagGeometryLoading(false);setTagModeError('Open a recording before using tag registration.');return;}
      void (async()=>{
        try{
          const listing=await retryPreemptedRead(()=>fetchLocalizationRuns(objectId,sessionId));if(!ownsRequest())return;
          const geometry=listing.geometry;const geometryComputedAtMs=Math.max(0,...geometry.pods.filter((pod)=>pod.computed).map((pod)=>pod.computed_at_ms??0));
          tagGeometryRef.current={objectId,sessionId,geometry,geometryComputedAtMs};setTagGeometry(geometry);setTagGeometryAt(geometryComputedAtMs);setTagGeometryLoading(false);
          /* MAX-405: Fresh replaces the scan frame, so the previous registration is never restored for it. */
          if(scanIntentRef.current!=='continue')return;
          try{
            const registrationJson=await loadSessionRegistration(objectId,sessionId);if(!ownsRequest())return;
            const registration=registrationJson===null?null:decodeRegistrationArtifact(registrationJson);
            const applicability=registrationApplicability(registration,{geometryComputedAtMs:geometryComputedAtMs>0?geometryComputedAtMs:null,scanFrameId:baseScanFrameIdRef.current});
            if(registration===null||applicability.ok){onRegistrationChangeRef.current?.(registration);if(registration!==null)setTagRegistrationLabel(registration);}
            else{onRegistrationChangeRef.current?.(null);setStaleRegistrationReason(applicability.reason);}
          }catch(reason){if(!ownsRequest())return;if(isRequestCancellation(reason))return;setTagModeError(`Saved anchor status unavailable: ${reason instanceof Error?reason.message:String(reason)}`);}
        }catch(reason){if(!ownsRequest())return;setTagGeometryLoading(false);if(isRequestCancellation(reason))return;setTagModeError(`Frozen session geometry unavailable: ${reason instanceof Error?reason.message:String(reason)}`);}
      })();
    }else if((runtimeState.phase==='ended'||runtimeState.phase==='interrupted')&&previous!==runtimeState.phase){
      tagGeometryEpoch.current+=1;
      clientDiagnostics.crumb('XR_PANEL_ENDED_EFFECT',{step:'enter',phase:runtimeState.phase,points:runtimeState.pointCount});
      const continuing = scanIntentRef.current === 'continue';
      const interruption = runtimeState.spatialInterruption;
      const unverified = runtimeState.phase==='ended'&&(interruption||runtimeState.independentFragment) ? runtime.getUnverifiedSnapshot() : null;
      if(unverified!==null||interruption||runtimeState.independentFragment){
        const snapshot = unverified;
        const owner=captureOwner.current;
        if(owner?.runtime===runtime&&snapshot!==null&&snapshot.sampledDepthFrames>0){
          try {
            const value:UnverifiedSpatialFragment = {id:crypto.randomUUID(),segmentId:owner.segmentId,
              epoch:runtimeState.evidenceSpatialEpoch??runtimeState.spatialEpoch,
              bytes:encodeScanArtifact(snapshot),capturedAtMs:Date.now(),reason:interruption??'independent',tags:recoveryBase()};
            void persistFragment(owner.fragmentKey,value).catch(()=>undefined);
          }catch(error){clientDiagnostics.warn('XR_SPATIAL_FRAGMENT_ENCODE_FAILED',error);setCaptureRejected('xr.capture.fragment_encode_failed');}
        }
      }
      const held = relockHeld.current;
      const prefixSnapshot = runtimeState.phase==='ended'&&continuing&&Boolean(interruption)&&!runtimeState.independentFragment&&held!==null&&
        !finishWithoutMerge.current&&!continuationInvalid.current&&!relockAmbiguous.current&&!relockReset.current ? unverified : null;
      const certifiedPrefix = prefixSnapshot !== null && prefixSnapshot.sampledDepthFrames > 0;
      const finishedRaw=(runtimeState.phase==='ended'&&(runtimeState.pointCount>0||continuing)&&!spatialRejected.current&&!interruption&&!runtimeState.independentFragment)||certifiedPrefix;
      const candidate = relockCandidate.current;
      const neverLocked=relockArmedRef.current&&held===null;
      const reset = relockReset.current || (runtimeState.originReset && !certifiedPrefix);
      const finished=finishedRaw;
      const evidence = relockEvidence.current;
      const fresh = freshEvidence.current;
      const rawRelock = evidence?.fuse() ?? null;
      clientDiagnostics.crumb('XR_PANEL_ENDED_EFFECT',{step:'before_tag_fusion',finished});
      const finalTags = finished ? spatialTags(fuseTagObservations(tagObservationsRef.current.getObservations(), SCAN_TAG_FUSION), rawRelock) : null;
      clientDiagnostics.crumb('XR_PANEL_ENDED_EFFECT',{step:'tag_fusion_done'});
      const excluded = finalTags?.excluded ?? excludedTagIds(rawRelock);
      const finalFusion = finalTags?.fusion;
      const lockedForMerge=finishWithoutMerge.current || continuationInvalid.current || relockAmbiguous.current || reset || (interruption && !certifiedPrefix) ||
        getRelockBaseRef.current?.()?.nodes.some(node => excluded.has(node.tag_id) && !preLockExclusions.current.has(node.tag_id)) ? null : held;
      const relockSummary: RelockSummary | null = scanIntentRef.current === 'continue' ? {
        baseTags: relockBaseCountRef.current, found: lockedForMerge?.usedTagIds.length ?? (relockRejection.current === null ? candidate?.found ?? 0 : 0), needed: RELOCK_MIN_TAGS,
        reason: reset ? 'origin_reset' : lockedForMerge !== null ? null : relockAmbiguous.current ? 'ambiguous' :
          relockRejection.current ?? candidate?.reason ?? 'need_more_tags',
        ...(lockedForMerge === null ? {} : { supportTagIds: lockedForMerge.usedTagIds }),
        ...(candidate === null ? {} : { lastCandidate: { foundTagIds: candidate.foundTagIds, usedTagIds: candidate.usedTagIds, reason: candidate.reason } }),
      } : null;
      if (evidence !== null && rawRelock !== null) {
        const fusion = allowedFusion(rawRelock, excluded);
        const used = lockedForMerge?.usedTagIds ?? [];
        const confirmed = lockedForMerge === null ? candidate?.foundTagIds ?? [] : consistentRelockTagIds(relockBaseRef.current, fusion, lockedForMerge);
        clientDiagnostics.info('XR_RELOCK_FINAL', { summary: relockSummary, used, confirmed, tags: evidence.report(fusion, confirmed) });
      }
      if(runtimeState.phase==='ended'&&neverLocked)clientDiagnostics.warn('XR_RELOCK_NEVER_LOCKED',{pointCount:runtimeState.pointCount});
      const tagCorrespondences = lockedForMerge === null ? undefined : frozenRelockCorrespondences(relockBaseRef.current, lockedForMerge);
      clientDiagnostics.crumb('XR_PANEL_ENDED_EFFECT',{step:'relock_summary_done'});
      disarmRelock();
      let finishedFreshAnchors: TagSensorAnchor[] | null = null;
      if (finalFusion !== undefined && !continuing) {
        const temporal = finalTags?.temporal ?? null;
        const anchors = temporal === null ? tagSensorAnchorsFromFusion(finalFusion) : freshRelockAnchors(finalFusion, allowedFusion(temporal, excluded));
        if (excluded.size === 0) onTagAnchorsRef.current?.(anchors);
        else onTagAnchorsRef.current?.(anchors, [...excluded]);
        if (scanIntentRef.current === 'fresh') finishedFreshAnchors = anchors;
      }
      clientDiagnostics.crumb('XR_PANEL_ENDED_EFFECT',{step:'anchors_delivered',anchors:finishedFreshAnchors?.length ?? 0});
      freshEvidence.current = null;
      /* MAX-403: the Finished scan is primary evidence and is handed over at once; tag finalization is a separate bounded stage. */
      const bound = tagGeometryRef.current;
      const frozenGeometry = bound?.objectId === objectId && bound.sessionId === sessionId ? bound : null;
      const tagEvidence = continuing && lockedForMerge !== null && finalFusion !== undefined
        ? {fusion:finalFusion,geometryGeneration:frozenGeometry?.geometryComputedAtMs || null} : undefined;
      const resolveTags: ScanFinishMeta['resolveTags'] = tagEvidence === undefined ? undefined :
        (transform,saved) => resolveContinuationTags(tagEvidence,frozenGeometry?.geometry ?? null,transform,saved);
      const finishIds={transactionId:runtime.getLastFinishTransactionId?.() ?? null,pageInstanceId:clientDiagnostics.pageInstanceId(),scanIntent:scanIntentRef.current,objectId,sessionId,
        lifecycleGeneration:runtime.getLifecycleGeneration(),spatialEpoch:runtime.getState().spatialEpoch ?? null,monotonicMs:Math.round(performance.now())};
      if(finished&&tagMountedRef.current){
        clientDiagnostics.crumb('XR_FINAL_TAG_EVIDENCE_READY',{...finishIds,fusedTagIds:finalFusion===undefined?[]:Object.keys(finalFusion.byTagId).map(Number),excluded:[...excluded],
          confirmed:finalFusion===undefined?[]:Object.values(finalFusion.byTagId).filter(tag=>tag?.confirmed).map(tag=>tag!.tagId)});
        clientDiagnostics.crumb('XR_RESULT_HANDOFF_START',finishIds);
      }
      if(certifiedPrefix)clientDiagnostics.warn('XR_CERTIFIED_PREFIX_SAVED',{...finishIds,interruption,points:prefixSnapshot!.pointCount,acceptedFrames:prefixSnapshot!.sampledDepthFrames,
        note:'geometry admitted before the interruption is merged; nothing after it was admitted'});
      if(finished&&tagMountedRef.current)onPointCloudReadyRef.current?.(certifiedPrefix?prefixSnapshot!:runtime.getPointCloudSnapshot(),{
        relockTransform:lockedForMerge?.transform ?? null,relock:relockSummary,
        ...(lockedForMerge === null || firstDepthLock.current === null ? {} : { firstDepthLock: firstDepthLock.current, tagCorrespondences, tagEvidence, resolveTags }),
      });
      if (finishedFreshAnchors !== null) {
        try {
          const readiness = assessFreshRelock(finishedFreshAnchors);
          const ids = readiness.tags.map(({ tagId }) => tagId);
          clientDiagnostics.info('XR_FRESH_RELOCK_FINAL', {
            status: readiness.status, heightMm: readiness.heightMm, eligible: ids, suggested: readiness.suggestedTagIds,
            tags: fresh !== null && finalTags?.temporal != null ? fresh.report(finalTags.temporal, ids).map((tag) => ({ ...tag, diverseRetained: tagObservationsRef.current.retainedCountForTag(tag.id) })) : undefined,
          });
        } catch (error) {
          clientDiagnostics.warn('XR_FRESH_RELOCK_DIAGNOSTICS_FAILED', error);
        }
      }
      const publishTags = finished && !continuing;
      const finishedGeneration = runtime.getLifecycleGeneration();
      if(finished&&tagMountedRef.current)clientDiagnostics.crumb('XR_RESULT_HANDOFF_COMPLETE',{...finishIds,monotonicMs:Math.round(performance.now())});
      void (async()=>{
        let artifact:RegistrationArtifact|null=null;
        if(publishTags)clientDiagnostics.crumb('XR_TAG_FINALIZATION_START',{...finishIds,monotonicMs:Math.round(performance.now())});
        try{artifact=await tagStopRef.current({discard:!publishTags,acceptPending:false,finalTags});}catch(error){artifact=null;if(publishTags)clientDiagnostics.warn('XR_TAG_FINALIZATION_FAILED',{...finishIds,error:error instanceof Error?error.message:String(error)});}
        if(publishTags)clientDiagnostics.crumb('XR_TAG_FINALIZATION_COMPLETE',{...finishIds,registration:artifact!==null,monotonicMs:Math.round(performance.now())});
        if(!tagMountedRef.current||!publishTags||runtime.getLifecycleGeneration()!==finishedGeneration)return;
        onTagRegistrationResultRef.current?.(artifact??(excluded.size === 0 ? sessionTagResultRef.current : null),true);
      })();
    }else if(runtimeState.phase==='error'&&previous!==runtimeState.phase){tagGeometryEpoch.current+=1;void tagStopRef.current({discard:true});}
  },[runtime,runtimeState.phase,runtimeState.pointCount,runtimeState.spatialInterruption,objectId,sessionId,fragmentKey]);
  useEffect(()=>{if(runtimeState.manualPointCount>previousManualCount.current)setManualCursor((current)=>({...current,phase:'confirmed'}));previousManualCount.current=runtimeState.manualPointCount;},[runtimeState.manualPointCount]);
  useEffect(()=>{if(runtimeState.manualPointError!==null||runtimeState.manualPointErrorKey!==null)setManualCursor((current)=>({...current,phase:'scan-more'}));},[runtimeState.manualPointError,runtimeState.manualPointErrorKey]);
  /* MAX-146: optional BLE RSSI node hints. Samples are only taken with a live XR pose and reset per session (new reference frame). */
  const bleNavigator=typeof navigator==='undefined'?undefined:(navigator as unknown as Parameters<typeof bleRssiSupport>[0]);
  const bleSupport=useMemo(()=>bleRssiSupport(bleNavigator,typeof window!=='undefined'&&window.isSecureContext),[bleNavigator]);
  const blePlacement=useMemo(()=>new BleRoughPlacement(),[]);const bleSource=useMemo(()=>new WebBluetoothRssiSource(bleNavigator),[bleNavigator]);
  const[bleActive,setBleActive]=useState(false);const[bleTick,setBleTick]=useState(0);const posePointer=useRef<WebXrPoseSnapshot|null>(null);
  useEffect(()=>{posePointer.current=runtimeState.phase==='running'&&runtimeState.tracking?runtimeState.pose:null;},[runtimeState.phase,runtimeState.tracking,runtimeState.pose]);
  useEffect(()=>()=>bleSource.dispose(),[bleSource]);
  useEffect(()=>{if(runtimeState.phase==='starting')blePlacement.reset();else if(runtimeState.phase==='ended'||runtimeState.phase==='interrupted'||runtimeState.phase==='error'){if(bleSource.active){clientDiagnostics.info('XR_BLE_RSSI_DIAGNOSTICS',blePlacement.diagnostics(Date.now()));void clientDiagnostics.flush();}bleIntentRef.current+=1;bleSource.stop();if(bleMountedRef.current)setBleActive(false);}},[runtimeState.phase,blePlacement,bleSource]);
  useEffect(()=>{if(!bleActive||runtimeState.phase!=='running')return;const id=window.setInterval(()=>setBleTick((tick)=>tick+1),1000);return()=>window.clearInterval(id);},[bleActive,runtimeState.phase]);
  const bleEstimates=useMemo(()=>(bleActive&&bleTick>=0?blePlacement.estimates(Date.now()):[]),[blePlacement,bleActive,bleTick]);
  const toggleBle=async():Promise<void>=>{
    if(runtimeState.phase!=='running')return;
    if(bleSource.active||bleSource.starting){bleIntentRef.current+=1;bleSource.stop();setBleActive(false);clientDiagnostics.info('XR_BLE_RSSI',{enabled:false});return;}
    const intent=++bleIntentRef.current;
    const started=await bleSource.start((advert)=>{const pose=posePointer.current;if(pose===null)return;blePlacement.addSample({...advert,phonePosition:pose.position,timestampMs:Date.now()});});
    if(!bleMountedRef.current||intent!==bleIntentRef.current)return;setBleActive(started);clientDiagnostics.info('XR_BLE_RSSI',{enabled:started,support:bleSupport});void clientDiagnostics.flush();
  };

  const stopTagMode=async(options:TagStopOptions={}):Promise<RegistrationArtifact|null>=>{
    if(!tagModeActiveRef.current)return null;
    tagAcceptPendingRef.current=options.discard!==true&&options.acceptPending!==false;tagModeActiveRef.current=false;setTagModeEnabled(false);runtime.setTagCaptureEnabled(false);tagFramesUnsubscribeRef.current?.();tagFramesUnsubscribeRef.current=null;
    const pending=tagTaskRef.current;
    /* A stalled detector gets a bounded window; its worker is then disposed and a late result is ignored (capture is already inactive). */
    if(pending!==null&&tagAcceptPendingRef.current)await boundedWait(pending,TAG_FINALIZE_WINDOW_MS);
    tagAcceptPendingRef.current=false;tagTaskRef.current=null;
    if(options.discard!==true)logTagStats(performance.now(),true);
    tagClientRef.current?.dispose();tagClientRef.current=null;
    if(!tagMountedRef.current||options.discard===true)return null;
    const {fusion,excluded}=options.finalTags??spatialTags(fuseTagObservations(tagObservationsRef.current.getObservations(), SCAN_TAG_FUSION),relockEvidence.current?.fuse()??null);
    tagObservationsRef.current.recordOutliers(fusion.rejectedCount);tagLiveRef.current.setConfirmed(confirmedTagIds(fusion),excluded);
    const bound=tagGeometryRef.current;
    /* Live recognition needs no recording. Registration does: without frozen geometry for this scan target the observations are kept in memory only, and that is not an operator-facing error. */
    /* Live recognition needs no recording; registration does. Without frozen geometry for this scan target nothing is registered or persisted here (the
       registration contract requires a geometry generation). The tags confirmed during the scan still reach the result view through onTagAnchors above. */
    if(bound===null||bound.objectId!==objectId||bound.sessionId!==sessionId){clientDiagnostics.info('XR_TAG_REGISTRATION_SKIPPED',{reason:'no_localization_geometry',confirmed:confirmedTagIds(fusion).join(','),observations:tagObservationsRef.current.retainedCount});void clientDiagnostics.flush();return null;}
    clientDiagnostics.info('XR_TAG_OBSERVATION_STORE_FINALIZED',{retained:tagObservationsRef.current.retainedCount,rejected:tagObservationsRef.current.rejectedCount,outliers:tagObservationsRef.current.outlierCount,evicted:tagObservationsRef.current.evictedCount});void clientDiagnostics.flush();
    const {artifact,label} = makeTagRegistration(fusion,bound.geometry,bound.geometryComputedAtMs);
    /* Persistence is a separate stage owned by the parent after the scan commit (it needs the committed scan id). */
    try{encodeRegistrationArtifact(artifact);}catch{setTagModeError('Registration artifact was not accepted.');return null;}
    setTagRegistrationLabel(label);setTagModeError(null);
    return artifact;
  };

  tagStopRef.current=stopTagMode;
  /* XR_TAG_STATS: counters of this tag session, decode times of its last 120 frames. Also asked for by every camera frame, so a detector that stopped answering still shows. */
  const logTagStats=(nowMs:number,force=false):void=>{
    const stats=tagStatsRef.current;const activity=stats.frames+stats.busy+stats.failures;
    if(activity===stats.loggedActivity||(!force&&nowMs-stats.lastLogMs<5000))return;
    const pick=(values:number[],q:number)=>{const sorted=[...values].sort((a,b)=>a-b);return sorted.length===0?null:Math.round(sorted[Math.min(sorted.length-1,Math.ceil(q*sorted.length)-1)]);};
    clientDiagnostics.info('XR_TAG_STATS',{final:force,intervalMs:Math.round(nowMs-stats.lastLogMs),frames:stats.frames,busyDrops:stats.busy,failures:stats.failures,answered:stats.answered,captureEveryMs:runtime.tagCaptureEveryMs??null,detections:stats.detections,poses:stats.poses,posesRejected:stats.posesRejected,decodeP50:pick(stats.decodeMs,0.5),decodeP95:pick(stats.decodeMs,0.95),workerP50:pick(stats.workerMs,0.5),workerP95:pick(stats.workerMs,0.95),fullPasses:stats.fullPasses,coarsePasses:stats.coarsePasses,outliers:tagLiveRef.current.outliersRejected,live:tagLiveRef.current.states().map((state)=>`${state.node}:${state.status}`).join(',')});
    stats.lastLogMs=nowMs;stats.loggedActivity=activity;
  };
  const startTagMode=():void=>{
    const captureError=runtime.setTagCaptureEnabled(true);if(captureError!==null){setTagModeError(captureError);return;}
    const client=new TagDetectorClient();
    if(!client.workerBacked){client.dispose();runtime.setTagCaptureEnabled(false);setTagModeError('AprilTag detector worker could not start.');return;}
    tagObservationsRef.current.clear();tagLiveRef.current.reset();tagStatsRef.current={frames:0,busy:0,detections:0,poses:0,posesRejected:0,decodeMs:[],workerMs:[],fullPasses:0,coarsePasses:0,lastLogMs:performance.now(),answered:0,failures:0,lastFailureLogMs:Number.NEGATIVE_INFINITY,loggedActivity:0};tagEvidenceKeyRef.current='';tagPoseLoggedRef.current={};tagAcceptPendingRef.current=false;setTagEvidence({});setTagNotices([]);tagConfirmedRef.current=[];tagJumpedRef.current=[];setTagRegistrationLabel(null);setTagModeError(null);
    clientDiagnostics.info('XR_TAG_LIVE_START',{recording:objectId!==null&&sessionId!==null,geometryBound:tagGeometryRef.current!==null});
    const token=++tagSessionToken.current;
    tagClientRef.current=client;tagModeActiveRef.current=true;setTagModeEnabled(true);
    tagFramesUnsubscribeRef.current=runtime.subscribeTagFrames((frame)=>{
      // The runtime stops admitting readbacks on reset. Only requests issued
      // before it may still complete in the stored capture-time coordinates.
      const state=runtime.getState();
      const recovering=Boolean(state.spatialInterruption);
      if(!tagModeActiveRef.current||frame.spatialEpoch!==state.spatialEpoch||
          (recovering?!state.recoveryTracking||state.recoveryState==='checking':state.originReset||relockReset.current))return;
      if(recovering&&recoveryEvidence.current?.epoch!==state.spatialEpoch){
        const base=recoveryBase();
        recoveryEvidence.current={epoch:state.spatialEpoch,base,observations:new RelockObservations(base),proposed:null,pending:false};
        clientDiagnostics.info('XR_SPATIAL_RECOVERY_START',{epoch:state.spatialEpoch,support:base.map(tag=>tag.tagId)});
      }
      const recovery=recovering?recoveryEvidence.current:null;
      const stats=tagStatsRef.current;
      logTagStats(performance.now());
      if(client.busy){stats.busy+=1;return;}
      const decodeStartedMs=performance.now();stats.frames+=1;
      const request: NonNullable<typeof lastTagRequest.current> = {
        generation: runtime.getLifecycleGeneration(),epoch:frame.spatialEpoch,capturedAtMs:frame.capturedAtMs,verdict:'pending',
      };
      lastTagRequest.current = request;
      const ownsRequest = () => lastTagRequest.current === request &&
        runtime.getLifecycleGeneration() === request.generation && runtime.getState().spatialEpoch===request.epoch && tagSessionToken.current === token;
      // The capture marks its fresh RGBA buffer as owned; detect transfers that buffer to the worker.
      const task=client.detect(frame).then((detected)=>{
        if(detected===null||detected.capturedAtMs!==request.capturedAtMs||detected.spatialEpoch!==request.epoch||(!tagModeActiveRef.current&&!tagAcceptPendingRef.current)||!ownsRequest()||!tagMountedRef.current||(!recovering&&spatialRejected.current))return false;
        const resetAfterCapture = runtime.getState().originReset || relockReset.current;
        const keepTagPositions = !resetAfterCapture || scanIntentRef.current === 'fresh';
        const nowMs=performance.now();stats.answered+=1;stats.decodeMs.push(nowMs-decodeStartedMs);runtime.reportTagDecode(nowMs-decodeStartedMs);if(stats.decodeMs.length>120)stats.decodeMs.shift();
        if(detected.workerMs!==undefined){stats.workerMs.push(detected.workerMs);if(stats.workerMs.length>120)stats.workerMs.shift();}if(detected.pass==='full')stats.fullPasses+=1;else if(detected.pass==='coarse')stats.coarsePasses+=1;
        let newRecoveryEvidence=false;
        for(const detection of detected.detections){
          const size=defaultRegistrationTagSizes()[String(detection.tagId) as '0'|'1'|'2'|'3'|'4'];
          const pose=estimateTagPose({corners:detection.corners,projectionMatrix:detected.projectionMatrix,worldFromView:detected.worldFromView,tagSizeM:size,capturedAtMs:detected.capturedAtMs,cameraPosition:detected.cameraPosition,cameraForward:detected.cameraForward});
          if(recovery!==null){
            const added=recovery.observations.record(detection.tagId,pose.ok?{tagId:detection.tagId,positionScan:pose.positionScan,
              rotationScan:pose.rotationScan,capturedAtMs:pose.capturedAtMs,cameraPosition:pose.cameraPosition,cameraForward:pose.cameraForward}:null,
            pose.ok?null:pose.reason);
            newRecoveryEvidence ||= added;
            continue;
          }
          stats.detections+=1;
          const firstSeen=!resetAfterCapture&&tagLiveRef.current.ingest({tagId:detection.tagId,corners:detection.corners,pose,sizeM:size,capturedAtMs:detected.capturedAtMs});
          if(firstSeen)clientDiagnostics.info('XR_TAG_DETECTED',{tagId:detection.tagId,node:tagNodeForId(detection.tagId),hamming:detection.hammingDistance,pose:pose.ok,distanceM:pose.ok?Math.round(pose.distanceM*1000)/1000:null,reproj:pose.ok?Math.round(pose.reprojectionErrorNorm*10000)/10000:null,reason:pose.ok?null:pose.reason});
          if(pose.ok&&nowMs-(tagPoseLoggedRef.current[detection.tagId]??-1e9)>=2000){tagPoseLoggedRef.current[detection.tagId]=nowMs;const r=(v:number)=>Math.round(v*1000)/1000;clientDiagnostics.info('XR_TAG_POSE',{tagId:detection.tagId,node:tagNodeForId(detection.tagId),x:r(pose.positionScan[0]),y:r(pose.positionScan[1]),z:r(pose.positionScan[2]),dist:r(pose.distanceM),reproj:Math.round(pose.reprojectionErrorNorm*10000)/10000,cam:detected.cameraPosition.map(r).join(','),pass:detected.pass??null,t:Math.round(detected.capturedAtMs)});}
          const observation: TagObservation | null = pose.ok ? {tagId:detection.tagId,positionScan:pose.positionScan,rotationScan:pose.rotationScan,capturedAtMs:pose.capturedAtMs,cameraPosition:pose.cameraPosition,cameraForward:pose.cameraForward} : null;
          if (!resetAfterCapture && !finishWithoutMerge.current) {
            relockEvidence.current?.record(detection.tagId, observation, pose.ok ? null : pose.reason);
          }
          if (keepTagPositions) {
            freshEvidence.current?.record(detection.tagId, observation, pose.ok ? null : pose.reason);
          }
          if(observation!==null){
            stats.poses+=1;
            if(keepTagPositions)tagObservationsRef.current.insert(observation);
            const displacement = spatialEvidence.current?.observe(observation);
            if (displacement !== undefined) clientDiagnostics.info('XR_TAG_SPATIAL_DISPLACEMENT', {tagId:detection.tagId,capturedAtMs:detected.capturedAtMs,displacement});
          }
          else{stats.posesRejected+=1;if(keepTagPositions)tagObservationsRef.current.recordRejected();}
        }
        if(recovery!==null){
          if(!newRecoveryEvidence||recovery.pending)return true;
          const fusion=recovery.observations.fuse(detected.capturedAtMs);
          const full=evaluateSpatialRelocalization(recovery.base,fusion);
          // Fewer than three reliable tags: only a qualified sparse method may propose a fit (never when the three-tag fit is ambiguous).
          const sparse=full.fit===null&&!full.ambiguous?evaluateSparseRecovery(recovery.base,fusion,runtime.getRecoveryAnchorOffset()):null;
          const fit=full.fit??sparse?.fit??null;
          if(sparse!==null&&sparse.fit===null&&sparseReasonLogged.current!==sparse.reason){
            sparseReasonLogged.current=sparse.reason;
            clientDiagnostics.info('XR_SPATIAL_RECOVERY_WAITING',{epoch:recovery.epoch,reliableTags:Object.keys(fusion.byTagId).length,reason:sparse.reason});
          }
          const method=full.fit!==null?'tag-fit':sparse?.method??null;
          const previous=recovery.proposed;
          recovery.proposed=fit;
          if(fit===null||previous===null||!spatialOffsetsAgree(previous.scanFromObserved,fit.scanFromObserved))return true;
          const anchor=runtime.getRecoveryAnchorOffset();
          const rawFromScan=rigidInverse(fit.scanFromObserved);
          const nativeAgrees=anchor!==null&&rawFromScan!==null&&spatialOffsetsAgree(anchor,rawFromScan);
          const diverse=fit.support.filter(id=>(fusion.byTagId[id as keyof typeof fusion.byTagId]?.independentViewCount??0)>=2).length>=3;
          if(method==='tag-fit'&&!nativeAgrees&&!diverse)return true;
          recovery.pending=true;
          clientDiagnostics.info('XR_SPATIAL_RECOVERY_FIT',{epoch:recovery.epoch,mode:fit.mode,rmsMm:fit.rmsMm,
            yawRmsMm:fit.yawRmsMm,rigidRmsMm:fit.rigidRmsMm,support:fit.support,nativeAgrees,method});
          capturePhoneLabBytes('spatial_recovery_json', () => new TextEncoder().encode(JSON.stringify({
            schema:1,generation:request.generation,epoch:recovery.epoch,scanId:baseScanFrameIdRef.current,
            rawFromScanAnchor:anchor===null?null:Array.from(anchor),base:recovery.base,
            observations:recovery.observations.replayObservations(detected.capturedAtMs),
            fit:{...fit,scanFromObserved:Array.from(fit.scanFromObserved)},
          })));
          void resumeCapture(recovery.epoch,fit,recovery.base).then((ok)=>{
            if(!ok&&recoveryEvidence.current===recovery){
              recovery.pending=false;
              recovery.proposed=null;
            }
          });
          return true;
        }
        logTagStats(nowMs);
        {
          const seenNow = detected.detections.length > 0;
          if (seenNow) {
            lastTagSeenMs.current = detected.capturedAtMs;
            if (tagsOutOfViewRef.current) {
              tagsOutOfViewRef.current = false;
              setTagsOutOfView(false);
              clientDiagnostics.info('XR_TAGS_RETURNED', { generation: request.generation, capturedAtMs: detected.capturedAtMs, points: runtime.getState().pointCount, acceptedFrames: runtime.getState().sampledDepthFrames ?? null });
            }
          } else if (lastTagSeenMs.current !== null && !tagsOutOfViewRef.current && detected.capturedAtMs - lastTagSeenMs.current > TAGS_OUT_OF_VIEW_AFTER_MS) {
            tagsOutOfViewRef.current = true;
            setTagsOutOfView(true);
            clientDiagnostics.info('XR_TAGS_OUT_OF_VIEW', { generation: request.generation, capturedAtMs: detected.capturedAtMs, sinceMs: Math.round(detected.capturedAtMs - lastTagSeenMs.current),
              tracking: runtime.getState().tracking, points: runtime.getState().pointCount, acceptedFrames: runtime.getState().sampledDepthFrames ?? null });
          }
        }
        if(detected.detections.length===0){
          // The suspicion stays and the capture stays paused: with the tags out of view nothing can prove the reference again.
          if(spatialEvidence.current?.checkSuspicionTimeout?.(detected.capturedAtMs))
            clientDiagnostics.warn('XR_SPATIAL_SUSPICION_UNRESOLVED',{reason:'timeout_tags_out_of_view',action:'stay_paused_until_tags_verify'});
          return true;
        }
        const phase = runtime.getState().phase;
        const evaluation = phase === 'running' || phase === 'stopping'
          ? spatialEvidence.current?.evaluateSpatialShift(
            detected.capturedAtMs,
            (confirmedShift, evidence) => {
              clientDiagnostics.warn('XR_COMMON_SPATIAL_SHIFT', { generation: request.generation, capturedAtMs: detected.capturedAtMs, shift: confirmedShift, evidence });
            },
            (suspectedShift, evidence) => {
              clientDiagnostics.warn('XR_SPATIAL_SHIFT_SUSPECTED', { generation: request.generation, capturedAtMs: detected.capturedAtMs, shift: suspectedShift, evidence });
            },
          ) ?? null : null;
        const rejectedKey = JSON.stringify((spatialEvidence.current?.rejectedCandidates ?? []).map(candidate => candidate.tagIds));
        if (rejectedKey !== lastRejectedCandidatesKey.current) lastRejectedCandidatesKey.current = rejectedKey;
        else if (rejectedKey !== '[]') spatialEvidence.current!.rejectedCandidates = [];
        if ((spatialEvidence.current?.rejectedCandidates?.length ?? 0) > 0) {
          clientDiagnostics.info('XR_SPATIAL_CANDIDATE_REJECTED', { generation: request.generation, capturedAtMs: detected.capturedAtMs, candidates: spatialEvidence.current!.rejectedCandidates });
        }
        if (evaluation?.status === 'suspected') {
          if (spatialEvidence.current?.checkSuspicionTimeout?.(detected.capturedAtMs))
            clientDiagnostics.warn('XR_SPATIAL_SUSPICION_UNRESOLVED', { generation: request.generation, capturedAtMs: detected.capturedAtMs, reason: 'timeout_without_corroboration', action: 'stay_paused_until_tags_verify' });
          suspicionStartedMs.current ??= performance.now();
          {runtime.setSpatialSuspicion?.(true);setSuspected(true);}
          return true;
        }
        if (evaluation?.status === 'cleared') {
          suspicionStartedMs.current = null;
          {runtime.setSpatialSuspicion?.(false);setSuspected(false);}
          clientDiagnostics.info('XR_SPATIAL_SHIFT_CLEARED', { generation: request.generation, capturedAtMs: detected.capturedAtMs });
        }
        if (evaluation?.status === 'confirmed') {
          suspicionStartedMs.current = null;
          {runtime.setSpatialSuspicion?.(false);setSuspected(false);}
          if (scanIntentRef.current === 'continue') runtime.setDepthGate(true);
          spatialRejected.current = true;
          setCaptureRejected('xr.capture.spatial_shift');
          runtime.quarantineSpatialVeto();
          return true;
        }
        // Continue must not rebuild its cleared observations, lock, or
        // overlay. Fresh's pre-reset observations can still be finalized.
        if (!keepTagPositions) return true;
        const rawFusion=fuseTagObservations(tagObservationsRef.current.getObservations(), SCAN_TAG_FUSION);
        const rawRelock = relockEvidence.current?.fuse() ?? null;
        const fresh = freshEvidence.current;
        const { fusion, excluded, temporal } = spatialTags(rawFusion, rawRelock);
        if(rawRelock !== null)updateRelock(rawRelock, excluded);
        if (fresh !== null && temporal !== null) {
          const readiness = assessFreshRelock(freshRelockAnchors(fusion, allowedFusion(temporal, excluded)));
          const key = JSON.stringify([readiness.status, readiness.tags.map(({ tagId }) => tagId), readiness.suggestedTagIds]);
          if (freshKey.current !== key) {
            freshKey.current = key;
            setFreshReadiness(readiness);
            clientDiagnostics.info('XR_FRESH_RELOCK_READINESS', { status: readiness.status, heightMm: readiness.heightMm, suggested: readiness.suggestedTagIds, tags: fresh.report(temporal, readiness.tags.map(({ tagId }) => tagId)).map((tag) => ({ ...tag, diverseRetained: tagObservationsRef.current.retainedCountForTag(tag.id), diverseViews: fusion.byTagId[tag.id as keyof TagObservationFusion['byTagId']]?.independentViewCount ?? 0 })) });
          }
        }
        const confirmedNow = confirmedTagIds(fusion);
        tagLiveRef.current.setConfirmed(confirmedNow, excluded);

        const evidence = rawRelock === null ? fusion.byTagId : {
          ...Object.fromEntries(Object.entries(fusion.byTagId).filter(([id]) =>
            !relockBaseRef.current.some(({ tagId }) => tagId === Number(id)))),
          ...allowedFusion(rawRelock, excluded).byTagId,
        };
        const evidenceKey = JSON.stringify([
          Object.values(evidence).map(tag => [tag.tagId, tag.inlierCount, tag.independentViewCount]),
          confirmedNow, [...excluded], scanIntentRef.current === 'continue' ? tagLiveRef.current.states().length : 0,
        ]);
        if (evidenceKey !== tagEvidenceKeyRef.current) {
          tagEvidenceKeyRef.current = evidenceKey;
          setTagEvidence(evidence);
        }
        const added = newTagScanNotices(tagConfirmedRef.current, fusion);
        const revoked = new Set<string>(tagConfirmedRef.current.filter(id => !confirmedNow.includes(id)).map(id => tagNodeForId(id)));
        tagConfirmedRef.current = confirmedNow;
        const jumps = newFrameJumpNotices(tagJumpedRef.current, rawFusion);
        tagJumpedRef.current = frameJumpTagIds(rawFusion);
        for (const jump of jumps) clientDiagnostics.warn('XR_TAG_FRAME_JUMP', {
          tagId: jump.tagId, node: jump.node, separationM: Math.round((jump.separationM ?? 0) * 1000) / 1000,
        });
        if (added.length || revoked.size || jumps.length) {
          setTagNotices(previous => mergeTagNotices(previous.filter(notice => notice.kind === 'jump' ||
            (!revoked.has(notice.node) && !notice.others.some(node => revoked.has(node)))), [...added, ...jumps]));
        }
        return true;
      }).catch((reason)=>{
        if(!tagModeActiveRef.current||!ownsRequest())return false;                /* the rejection a stop causes is not a failure */
        const message=reason instanceof Error?reason.message:String(reason);
        stats.failures+=1;const nowMs=performance.now();
        if(nowMs-stats.lastFailureLogMs>=5000){stats.lastFailureLogMs=nowMs;clientDiagnostics.warn('XR_TAG_DECODE_FAILED',{error:message.slice(0,200),failures:stats.failures,frames:stats.frames});}
        setTagModeError(`AprilTag detection failed: ${message}`);
        return false;
      }).then(verified => {
        if (ownsRequest()) request.verdict = verified ? 'verified' : 'failed';
        return verified;
      });
      tagTaskRef.current=task;void task.finally(()=>{if(tagTaskRef.current===task)tagTaskRef.current=null;});
    });
  };

  const toggleTagMode=():void=>{
    if(!tagModeActiveRef.current){tagManualOffRef.current=false;startTagMode();return;}
    tagManualOffRef.current=true;
    if (scanIntentRef.current === 'continue') { void stopTagMode({discard:true}); return; }
    void stopTagMode().then((artifact)=>{if(artifact===null||!tagMountedRef.current)return;sessionTagResultRef.current=artifact;onTagRegistrationResultRef.current?.(artifact,false);});
  };
  /* Announcements fade by themselves: nothing about the tags stays on the camera view. */
  useEffect(()=>{if(tagNotices.length===0)return;const timer=window.setTimeout(()=>setTagNotices([]),7000);return()=>window.clearTimeout(timer);},[tagNotices]);
  /* A device whose tag has just been confirmed by the live scan is announced, with the pairs whose distance is recalculated from the scan. */
  /* Live recognition needs only the phone camera path. A recording and its localization geometry are required later, for registration, not for seeing the tags. */
  const tagUnavailableReason=capabilities?.rawXrRgbApi===false?t('xr.tag.camera_unavailable'):capabilities!==null&&capabilities.tagReadbackMode!=='nonblocking'?t('xr.tag.readback_unavailable'):null;
  /* Tag recognition starts by itself with the scan; the Tags button is only a diagnostic switch. */
  useEffect(()=>{
    if(runtimeState.phase==='starting')tagManualOffRef.current=false;
    if(runtimeState.phase!=='running'||tagModeActiveRef.current||tagManualOffRef.current||capabilities===null||tagUnavailableReason!==null)return;
    startTagMode();
  },[runtimeState.phase,capabilities,tagUnavailableReason]);
  /* AI check staging gate: stage the post-scan frame only while the phone has headroom (pressure low, at most half of the live worker budget busy). */
  useEffect(()=>{
    if(runtimeState.phase!=='running'){optionalMonocularPrior.setStagingAllowed(true);setAiStagingAllowed(true);return;}
    const evaluate=():void=>{
      const snapshot=liveComputeScheduler.snapshot();const budget=snapshot.effectiveBudget??snapshot.maximumBudget??0;
      const allowed=snapshot.pressure==='low'&&!snapshot.degraded&&budget>0&&snapshot.active<=budget*0.5;
      if(optionalMonocularPrior.isStagingAllowed===allowed)return;
      optionalMonocularPrior.setStagingAllowed(allowed);setAiStagingAllowed(allowed);
      clientDiagnostics.info('XR_AI_STAGING',{allowed,pressure:snapshot.pressure,degraded:snapshot.degraded,active:snapshot.active,budget,staged:optionalMonocularPrior.hasStagedPostScanFrame,status:optionalMonocularPrior.status});
    };
    evaluate();const timer=window.setInterval(evaluate,1000);return()=>window.clearInterval(timer);
  },[runtimeState.phase]);
  /* Developer telemetry. Everything the camera overlay used to show (counts, motion, CPU), what is switched on/off and the frame it happened on, and
     the load figures go to the log instead of the screen. Browsers expose no GPU utilisation: frame pacing, long frames and worker pressure stand in for it. */
  const runtimeStateRef=useRef(runtimeState);runtimeStateRef.current=runtimeState;
  const devFlagsRef=useRef<Record<string,string>>({});
  useEffect(()=>{
    if(runtimeState.phase!=='running'){devFlagsRef.current={};return;}
    const flags:Record<string,string>={paused:String(runtimeState.scanPaused),tracking:String(runtimeState.tracking),depth:String(runtimeState.depthAvailable),rgb:String(runtimeState.rgbGuidanceAvailable),
      guide:String(runtimeState.coverageGuideActive),tags:String(tagModeEnabled),ai:String(runtimeState.monocularPriorStatus),aiStaging:String(aiStagingAllowed)};
    const previous=devFlagsRef.current;const changed=Object.keys(flags).filter((key)=>previous[key]!==flags[key]);
    if(changed.length>0){clientDiagnostics.info('XR_STATE_CHANGE',{frame:runtimeState.frameCount,changed:changed.map((key)=>`${key}:${previous[key]??'-'}>${flags[key]}`).join(' ')});devFlagsRef.current=flags;}
  },[runtimeState.phase,runtimeState.scanPaused,runtimeState.tracking,runtimeState.depthAvailable,runtimeState.rgbGuidanceAvailable,runtimeState.coverageGuideActive,runtimeState.monocularPriorStatus,tagModeEnabled,aiStagingAllowed]);
  /* The motion gate is not in XR_STATE_CHANGE: it flips too often, so it is counted here and reported with the periodic records. */
  const motionStatsRef=useRef(new MotionSwitchStats());
  useEffect(()=>{
    if(runtimeState.phase==='running')motionStatsRef.current.observe(String(runtimeState.motionState),performance.now());
  },[runtimeState.phase,runtimeState.motionState]);
  useEffect(()=>{
    if(runtimeState.phase!=='running'||runtimeState.keyframeCount===0)return;
    clientDiagnostics.info('XR_KEYFRAME',{n:runtimeState.keyframeCount,frame:runtimeState.frameCount,depthFrame:runtimeState.depthFrameCount,integrated:runtimeState.sampledDepthFrames,points:runtimeState.pointCount,polish:runtimeState.polishFrameCount});
  },[runtimeState.keyframeCount]);
  useEffect(()=>{
    if(runtimeState.phase!=='running')return;
    const r=(value:number,digits=2)=>Number.isFinite(value)?Math.round(value*10**digits)/10**digits:null;
    const timer=window.setInterval(()=>{
      const s=runtimeStateRef.current;const sch=liveComputeScheduler.snapshot();const p=s.performance;const memory=(performance as unknown as {memory?:{usedJSHeapSize:number}}).memory;
      clientDiagnostics.info('XR_VIEWPORT_STATE',{f:s.frameCount,pause:s.scanPaused,trk:s.tracking,mot:s.motionState,mq:r(s.motionQuality),v:r(s.linearSpeedMetersPerSecond),w:r(s.angularSpeedRadiansPerSecond),acc:r(s.linearAccelerationMetersPerSecond2),
        dep:s.depthWidth&&s.depthHeight?`${s.depthWidth}x${s.depthHeight}`:'-',df:s.depthFrameCount,int:s.sampledDepthFrames,rej:s.motionRejectedFrames,pts:s.pointCount,ret:s.retainedPointCount,kf:s.keyframeCount,pol:s.polishFrameCount,
        cells:`${s.coverageReadyCells}/${s.coverageVisibleCells}/${s.coverageTotalCells}`,weak:s.coverageWeakPoints,imp:s.coverageImprovingPoints,stb:s.coverageStablePoints,
        rgb:s.rgbGuidanceAvailable?`${s.rgbGuidanceWidth}x${s.rgbGuidanceHeight}`:'off',vis:s.visualEvidenceFrames,light:s.lightingEstimateAvailable,wake:s.wakeLockActive,man:`${s.manualPointCount}/${s.manualEdgeCount}`});
      clientDiagnostics.info('XR_PERF_STATE',{f:s.frameCount,p50:r(p.frameDeltaP50Ms,1),p95:r(p.frameDeltaP95Ms,1),max:r(p.frameDeltaMaxMs,1),work95:r(p.frameWorkP95Ms,1),depth95:r(p.depthAccessP95Ms,1),handoff50:r(p.fusionP50Ms,1),handoff95:r(p.fusionP95Ms,1),
        cov95:r(p.coverageP95Ms,1),covState95:r(p.coverageStateP95Ms,1),covDraw95:r(p.coverageSubmitP95Ms,1),rgb95:r(p.rgbCaptureP95Ms,1),tag95:r(p.tagCaptureP95Ms,1),l33:p.longFrames33Ms,l50:p.longFrames50Ms,n:p.sampleCount,press:p.pressure,cpu:`${sch.active}/${sch.effectiveBudget}/${sch.maximumBudget}`,sched:sch.pressure,degr:sch.degraded,
        struct:sch.structural,vis:sch.visual,covInt:p.adaptiveCoverageIntervalMs,covPts:p.adaptiveCoveragePointBudget,heapMb:memory===undefined?null:r(memory.usedJSHeapSize/1048576,1),heapCoarse:globalThis.crossOriginIsolated!==true});
      logMotion(false);
    },5000);
    function logMotion(final:boolean){const motion=motionStatsRef.current.take(performance.now());if(motion!==null)clientDiagnostics.info('XR_MOTION_STATS',{f:runtimeStateRef.current.frameCount,final,...motion});}
    return()=>{window.clearInterval(timer);logMotion(true);motionStatsRef.current.reset();};
  },[runtimeState.phase]);
  /* A tag that stops decoding becomes LOST (its anchored outline stays, dimmed). */
  useEffect(()=>{
    if(!tagModeEnabled)return;
    const timer=window.setInterval(()=>{for(const tagId of tagLiveRef.current.tick(performance.now()))clientDiagnostics.info('XR_TAG_LOST',{tagId,node:tagNodeForId(tagId)});},500);
    return()=>window.clearInterval(timer);
  },[tagModeEnabled]);

  const running=runtimeState.phase==='running',busy=computePreparing||runtimeState.phase==='starting'||runtimeState.phase==='stopping';const canStart=canAttemptImmersiveAr(capabilities)&&!running&&!busy;const readyVisible=`${formatNumber(locale,runtimeState.coverageReadyCells)} / ${formatNumber(locale,runtimeState.coverageVisibleCells)}`;
  const computeScheduler=liveComputeScheduler.snapshot();const computeMaximum=computeScheduler.maximumBudget;const computeEffective=computeScheduler.effectiveBudget;const computeLabel=computeMaximum===null?'W?/?':`W${computeEffective??0}/${computeMaximum}`;
  const certifiedGeometry=getCertifiedGuideRegistrySummary();
  /*
   * Manual marking must be ENTERABLE before a worker happens to certify a target.
   * The placement resolver still rejects release unless EDGE/CORNER LOCK is
   * physically certified by either the global registry or the local robust
   * stable-surface solver, so exposing the button does not weaken geometry safety.
   */
  const showManualToggle=running;
  const clearManualTimer=():void=>{const pointer=manualPointer.current;if(pointer?.timer!=null){window.clearTimeout(pointer.timer);pointer.timer=null;}};
  const computeManualPreview=(u:number,v:number):ManualPlacementPreview=>previewManualPlacementFromStableSurface(u,v,runtime.getStructuralGuideSnapshot(),(point)=>runtime.projectProjectPointToNormalized(point));
  const refreshManualPreview=(u:number,v:number,force=false):ManualPlacementPreview|null=>{const now=performance.now();if(!force&&now-lastPreviewUpdateMs.current<PREVIEW_UPDATE_MS){setManualCursor((current)=>({...current,u,v}));return null;}lastPreviewUpdateMs.current=now;const preview=computeManualPreview(u,v);setManualCursor({u,v,phase:previewPhase(preview),preview,distanceMeters:previewDistanceMeters(preview,runtimeState)});return preview;};

  const handleManualPointerDown=(event:React.PointerEvent<HTMLDivElement>):void=>{
    if(!running||!manualMode)return;event.preventDefault();let captureActive=false;try{event.currentTarget.setPointerCapture(event.pointerId);captureActive=true;}catch(error){clientDiagnostics.warn('XR_MANUAL_POINTER_CAPTURE_UNAVAILABLE',error);}
    const movePointId=runtime.getLastManualPointId();const[startU,startV]=normalizedPointer(event);refreshManualPreview(startU,startV,true);const pointerId=event.pointerId;
    const state:ManualPointerState={pointerId,startX:event.clientX,startY:event.clientY,startU,startV,latestX:event.clientX,latestY:event.clientY,dragging:false,movePointId,timer:null,captureActive};
    state.timer=window.setTimeout(()=>{const current=manualPointer.current;if(current===null||current.pointerId!==pointerId||current.movePointId===null)return;current.dragging=true;const preview=refreshManualPreview(current.startU,current.startV,true);setManualCursor((cursor)=>({...cursor,u:current.startU,v:current.startV,phase:preview?previewPhase(preview):'dragging'}));clientDiagnostics.info('XR_MANUAL_DRAG_BEGIN',{id:current.movePointId});},LONG_PRESS_MS);manualPointer.current=state;
  };
  const handleManualPointerMove=(event:React.PointerEvent<HTMLDivElement>):void=>{const pointer=manualPointer.current;if(pointer===null||pointer.pointerId!==event.pointerId)return;pointer.latestX=event.clientX;pointer.latestY=event.clientY;const[u,v]=normalizedPointer(event);refreshManualPreview(u,v);};
  const handleManualPointerUp=(event:React.PointerEvent<HTMLDivElement>):void=>{
    const pointer=manualPointer.current;
    if(pointer===null||pointer.pointerId!==event.pointerId)return;
    clearManualTimer();
    const [u,v]=normalizedPointer(event);
    if(pointer.captureActive){try{event.currentTarget.releasePointerCapture(event.pointerId);}catch{/*released*/}}
    manualPointer.current=null;
    void runtime.queueManualPointAtNormalized(u,v,pointer.dragging?pointer.movePointId:null);
  };
  const handleManualPointerCancel=(event:React.PointerEvent<HTMLDivElement>):void=>{const pointer=manualPointer.current;clearManualTimer();if(pointer?.captureActive){try{event.currentTarget.releasePointerCapture(event.pointerId);}catch{/*released*/}}manualPointer.current=null;setManualCursor((current)=>({...current,phase:'scan-more'}));clientDiagnostics.info('XR_MANUAL_POINTER_CANCEL');};
  const toggleManualMode=():void=>{setManualMode((value)=>{const next=!value;if(!next){clearManualTimer();manualPointer.current=null;setManualCursor((current)=>({...current,phase:'scan-more',preview:null,distanceMeters:null}));}else refreshManualPreview(.5,.5,true);clientDiagnostics.info('XR_MANUAL_MODE',{enabled:next,points:runtimeState.manualPointCount});void clientDiagnostics.flush();return next;});};
  const startPreparedScan=async(intent:ScanStartIntent,session?: XrSessionLike):Promise<void>=>{
    if(computePreparing||(!canStart && session===undefined)||(intent==='continue'&&!continueAvailable))return;
    if(onScanIntent?.(intent)===false)return;
    setActiveScanIntent(intent);scanIntentRef.current=intent;sessionTagResultRef.current=null;
    setComputePreparing(true);
    try{
      await launchImmersiveArFromUserGesture({beginScan:()=>liveComputeScheduler.beginScan(),startRuntime:()=>session === undefined ? runtime.start() : runtime.start(session),prepareCompute:()=>liveComputeScheduler.prepare(),onPrepared:(prepared)=>{clientDiagnostics.info('XR_COMPUTE_BUDGET_PREPARED',{maximumWorkers:prepared.maximumBudget,effectiveWorkers:prepared.effectiveBudget,pressure:prepared.pressure,degraded:prepared.degraded,scanIntent:intent});void clientDiagnostics.flush();}});
    }finally{
      setComputePreparing(false);
      const phase=runtime.getState().phase;
      if(phase!=='starting'&&phase!=='running'&&phase!=='stopping')onScanLaunchAborted?.();
    }
  };

  useEffect(() => {
    if (preparedScan === undefined || preparedScan.claimed || preparedScanDecision === 'waiting') return;
    if (preparedScanDecision === 'discard' || !preparedScan.active) {
      clientDiagnostics.info('XR_ONE_TAP_SKIPPED', { reason: preparedScan.active ? 'scan_restore' : 'session_already_ended', objectId, sessionId });
      onPreparedScanDiscard?.();
      return;
    }
    const session = preparedScan.claim();
    if (session !== null) void startPreparedScan('fresh', session);
  }, [preparedScan, preparedScanDecision, onPreparedScanDiscard]);

  const usingPreparedScan = preparedScan !== undefined && (!preparedScan.claimed || busy || running);
  const continuing = activeScanIntent === 'continue';
  // Before the first recovery frame, preview names without recording exclusions from render.
  const recoveryNodes = running && runtimeState.spatialInterruption && runtimeState.recoveryTracking
    ? (recoveryEvidence.current?.epoch === runtimeState.spatialEpoch ? recoveryEvidence.current.base
      : recoveryBase({...spatialSources(), corroboratedFreshJumps:new Set(corroboratedFreshJumps.current)}))
      .map(tag => tagNodeForId(tag.tagId)) : [];
  const heldRelock = relockMarkers.support.length > 0 && relockLoss === null && !runtimeState.originReset && !runtimeState.spatialInterruption;
  const noMerge = continuing && !heldRelock;
  const [checkingFinish, setCheckingFinish] = useState(false);
  const [cloudPreview, setCloudPreview] = useState<{
    result: NonNullable<ReturnType<typeof previewContinuationRegistration>['result']>;
    lock: HeldRelock; points: number; keyframes: number;
  } | null>(null);
  const lastPreviewGates = useRef<string | null>(null);
  const previewSessionActive = running && continuing && !checkingFinish && !runtimeState.originReset && !runtimeState.spatialInterruption;
  const previewEnabled = previewSessionActive && heldRelock;
  useEffect(() => {
    setCloudPreview(null);
    if (!previewSessionActive || typeof Worker === 'undefined') return;
    const generation = runtime.getLifecycleGeneration();
    let active = true, pending = false;
    let worker: Worker | null = null;
    let stopWorker: (() => void) | undefined;
    let lastChecked = -Infinity;
    let lastStarted = -Infinity;
    async function check() {
      const lock = relockHeld.current;
      if (lock === null) return;
      const state = runtime.getState();
      const pressure = state.performance.pressure;
      const maxPoints = pressure === 'high' ? 320 : pressure === 'medium' ? 600 : 1800;
      const interval = pressure === 'high' ? 8000 : 4000;
      const started = performance.now();
      if (started-lastChecked > interval+4000) setCloudPreview(null);
      const skipped = (reason:string) => clientDiagnostics.info('XR_CONTINUATION_PREVIEW_SKIPPED',{reason,pressure,maxPoints,elapsedMs:performance.now()-started});
      if (pending) return skipped('in_flight');
      if (state.phase !== 'running' || state.scanPaused) return skipped('capture_paused');
      if (state.fusionCatchingUp) return skipped('fusion_backlog');
      if (state.pointCount < 120) return skipped('insufficient_depth');
      if (pressure === 'high' && started-lastStarted < interval) return skipped('cadence');
      const points = getReferencePointsRef.current?.();
      if (points == null || points.length < 360) return skipped('no_reference');
      pending = true;
      let lease: Awaited<ReturnType<typeof liveComputeScheduler.tryAcquire>> = null;
      try {
        lease = await liveComputeScheduler.tryAcquire('continuation');
        if (lease === null) return skipped('worker_budget');
        if (!active) return;
        const samplingStarted = performance.now();
        const extension = await runtime.requestContinuationSample(maxPoints);
        const snapshotRequestMs = performance.now()-samplingStarted;
        if (!active || runtime.getLifecycleGeneration() !== generation || relockHeld.current !== lock) return skipped('stale_sample');
        if (extension.length < 360) return skipped('sample_unavailable');
        const sampledAt = runtime.getState();
        if (sampledAt.fusionCatchingUp) return skipped('fusion_backlog');
        if (sampledAt.phase !== 'running' || sampledAt.scanPaused) return skipped('capture_paused');
        if ((sampledAt.performance.pressure === 'high' && maxPoints > 320) ||
            (sampledAt.performance.pressure === 'medium' && maxPoints > 600)) return skipped('pressure_increased');
        const baseSamplingStarted = performance.now();
        // A denser saved target reduces sparse-sample residual bias without asking fusion for more points.
        const base = new Float32Array(Math.min(points.length,Math.max(maxPoints,900)*3));
        for (let index=0;index<base.length;index+=3) {
          const offset = 3*Math.floor(index/3*(points.length/base.length));
          base[index]=points[offset]; base[index+1]=points[offset+1]; base[index+2]=points[offset+2];
        }
        const baseSamplingMs = performance.now()-baseSamplingStarted;
        lastStarted = started;
        const cold = worker === null;
        const launchStarted = performance.now();
        const client = worker ??= new ContinuationPreviewWorker();
        const report = await new Promise<Extract<ContinuationPreviewMessage,{type:'result'}> | null>(resolve => {
          let timeout: number;
          const done = (value: Extract<ContinuationPreviewMessage,{type:'result'}> | null) => {
            client.onmessage = null;
            client.onerror = null;
            window.clearTimeout(timeout);
            if (value === null) {
              client.terminate();
              worker = null;
            }
            stopWorker = undefined;
            resolve(value);
          };
          const fail = (reason: string) => { skipped(reason); done(null); };
          const send = () => {
            window.clearTimeout(timeout);
            const latest = runtime.getState();
            if (!active || runtime.getLifecycleGeneration() !== generation || relockHeld.current !== lock ||
                latest.phase !== 'running' || latest.scanPaused || latest.fusionCatchingUp || latest.originReset) return fail('stale_sample');
            if ((latest.performance.pressure === 'high' && maxPoints > 320) ||
                (latest.performance.pressure === 'medium' && maxPoints > 600)) return fail('pressure_increased');
            timeout = window.setTimeout(() => fail('worker_timeout'), pressure === 'high' ? 250 : 1500);
            try {
              client.postMessage({base,extension,seed:lock.transform,sentAt:performance.timeOrigin+performance.now()}, [base.buffer,extension.buffer]);
            } catch { fail('worker_post_failed'); }
          };
          stopWorker = () => done(null);
          client.onmessage = (event: MessageEvent<ContinuationPreviewMessage>) => {
            if (event.data.type === 'ready') {
              clientDiagnostics.info('XR_CONTINUATION_PREVIEW_WORKER_READY',{pressure,startupMs:performance.now()-launchStarted});
              send();
            } else done(event.data);
          };
          client.onerror = () => fail('worker_error');
          if (cold) timeout = window.setTimeout(() => fail('worker_startup_timeout'), 1500);
          else send();
        });
        if (!active || runtime.getLifecycleGeneration() !== generation || runtime.getState().phase !== 'running' || relockHeld.current !== lock) return skipped('stale_result');
        if (report === null) return;
        const {result,workMs,preparationMs,descriptorMs,correspondenceMs,snapshotDeliveryMs,finishedAt} = report;
        lastChecked = performance.now();
        clientDiagnostics.info('XR_CONTINUATION_PREVIEW',{pressure,maxPoints,cold,baseSamplingMs,snapshotRequestMs,snapshotDeliveryMs,
          preparationMs,descriptorMs,correspondenceMs,workMs,resultDeliveryMs:Math.max(0,performance.timeOrigin+lastChecked-finishedAt),
          elapsedMs:lastChecked-started,ready:result?.ready ?? false});
        /* A change of the preview's state is explained once, with the gates that are missed (at most one record per 4 s preview, only on a change). */
        if (result !== null) {
          const blockers = result.blockers ?? [];
          const gates = blockers.map(blocker => blocker.gate).join('+');
          if (gates !== lastPreviewGates.current) {
            clientDiagnostics.info('XR_CONTINUATION_PREVIEW_STATE',{ready:result.ready,previousReady:lastPreviewGates.current === null ? null : lastPreviewGates.current === '',
              blockers:blockers.map(({gate,value,limit}) => ({gate,value:Math.round(value*1e4)/1e4,limit:Math.round(limit*1e4)/1e4})),
              inliers:result.inliers,overlapPercent:Math.round(result.overlapRatio*100),rmsMm:Math.round(result.rmsMeters*1000),keyframes:sampledAt.keyframeCount});
            lastPreviewGates.current = gates;
          }
        }
        setCloudPreview(result === null ? null : { result, lock, points:sampledAt.pointCount, keyframes:sampledAt.keyframeCount });
      } catch { skipped('sample_or_worker_error'); }
      finally { lease?.release(); pending = false; }
    }
    const timer = window.setInterval(() => void check(), 4000);
    return () => { active=false; window.clearInterval(timer); stopWorker?.(); worker?.terminate(); };
  }, [previewSessionActive,runtime,baseScanFrameId]);

  /* Continue availability is explained every time it or its blocking reason changes (MAX issue #45 P0.4). */
  const lastAvailabilityKey = useRef('');
  useEffect(() => {
    const blockingReason = continueAvailable ? null
      : relockBaseStatus !== 'ready' ? `tag_sidecar_${relockBaseStatus}`
      : `relock_base_${availableRelockBase.status}`;
    const key = `${continueAvailable}|${blockingReason}|${baseScanFrameId}|${availableRelockBase.tags.length}|${savedScanBusy}|${runtimeState.phase}`;
    if (key === lastAvailabilityKey.current) return;
    lastAvailabilityKey.current = key;
    clientDiagnostics.info('SCAN_CONTINUE_AVAILABILITY', {
      enabled: continueAvailable, blockingReason, savedScanBusy, phase: runtimeState.phase, durableScanId: baseScanFrameId,
      relockBaseStatus, availableRelockBaseStatus: availableRelockBase.status,
      eligibleTagIds: availableRelockBase.tags.map(tag => tag.tagId), eligibleTagCount: availableRelockBase.tags.length,
      triangleHeightMm: availableRelockBase.heightMm,
    });
  }, [continueAvailable, relockBaseStatus, availableRelockBase.status, availableRelockBase.tags.length, baseScanFrameId, savedScanBusy, runtimeState.phase]);
  const checkpointKey = objectId === null ? null : `${objectId}:${sessionId ?? 'staging'}`;
  /* Checkpoint writes are serialized: a slow periodic write can never land after (and replace) the Finish transaction's final record. */
  const checkpointQueue = useRef<Promise<void>>(Promise.resolve());
  const finalCheckpointGeneration = useRef<number | null>(null);
  /** Fresh scans: the tag anchors exactly as the normal Finish would deliver them, fused from the same capture generation. */
  const collectFreshTagEvidence = (generation: number, source: DurableFreshTagEvidence['source']): DurableFreshTagEvidence | undefined => {
    if (scanIntentRef.current !== 'fresh') return undefined;
    try {
      const tags = spatialTags(fuseTagObservations(tagObservationsRef.current.getObservations(), SCAN_TAG_FUSION), relockEvidence.current?.fuse() ?? null);
      const anchors = (tags.temporal === null ? tagSensorAnchorsFromFusion(tags.fusion) : freshRelockAnchors(tags.fusion, allowedFusion(tags.temporal, tags.excluded)))
        .filter(anchor => Number.isFinite(anchor.spreadM) && anchor.positionScan.every(Number.isFinite));
      clientDiagnostics.info('XR_TAG_CHECKPOINT_SUMMARY', {
        source, generation, spatialEpoch: runtime.getState().spatialEpoch ?? null,
        observed: anchors.map(anchor => anchor.tagId), confirmed: anchors.filter(anchor => anchor.confirmed).map(anchor => anchor.tagId),
        excluded: [...tags.excluded],
        fusionEvidencePresent: anchors.length > 0,
      });
      if (anchors.length === 0 && tags.excluded.size === 0) return undefined;
      return { anchors, excluded: [...tags.excluded], generation, spatialEpoch: runtime.getState().spatialEpoch ?? null, capturedAtMs: Date.now(), source };
    } catch (error) {
      clientDiagnostics.warn('XR_TAG_CHECKPOINT_EVIDENCE_FAILED', error);
      return undefined;
    }
  };
  const writeDurableCheckpoint = async (key: string, snapshot: ScanPointCloudSnapshot, kind: 'periodic' | 'final', transactionId?: string): Promise<void> => {
    const generation = runtime.getLifecycleGeneration();
    const held = relockHeld.current;
    const tagCorrespondences = held === null ? undefined : frozenRelockCorrespondences(relockBaseRef.current, held);
    const freshTags = collectFreshTagEvidence(generation, kind === 'final' ? 'finish' : 'periodic');
    /* Continue: the same fusion evidence the normal Finish hands to resolveContinuationTags, so an interrupted B can still merge A's markers. */
    let continueTagEvidence: ContinuationTagEvidence | undefined;
    if (scanIntentRef.current === 'continue' && held !== null) {
      try {
        const tags = spatialTags(fuseTagObservations(tagObservationsRef.current.getObservations(), SCAN_TAG_FUSION), relockEvidence.current?.fuse() ?? null);
        const bound = tagGeometryRef.current;
        if (Object.keys(tags.fusion.byTagId).length > 0) continueTagEvidence = { fusion: tags.fusion, geometryGeneration: bound?.geometryComputedAtMs || null };
      } catch (error) { clientDiagnostics.warn('XR_TAG_CHECKPOINT_EVIDENCE_FAILED', error); }
    }
    const spatialNow = runtime.getState();
    const spatial: DurableSpatialValidity = {
      state: spatialNow.independentFragment ? 'quarantined' : spatialNow.spatialInterruption === null ? 'valid' : 'certified_prefix',
      reason: spatialNow.spatialInterruption ?? (spatialNow.independentFragment ? 'independent_fragment' : null),
      epoch: spatialNow.spatialEpoch ?? null,
      // The certified prefix is what the operator asked to keep ("Stop and save what was scanned"); only an independent fragment is not mergeable.
      autoMergeEligible: !spatialNow.independentFragment,
    };
    clientDiagnostics.info('SCAN_CHECKPOINT_SPATIAL_VALIDITY', { key, kind, generation, ...spatial });
    const savedAtMs = Date.now();
    const meta = {
      spatial,
      scanId: baseScanFrameIdRef.current ?? key,
      generation,
      intent: scanIntentRef.current,
      baseId: baseScanFrameIdRef.current,
      acceptedFrames: snapshot.sampledDepthFrames,
      stablePoints: snapshot.pointCount,
      savedAtMs,
      ...(freshTags === undefined ? {} : { freshTags }),
      ...(continueTagEvidence === undefined ? {} : { tagEvidence: continueTagEvidence }),
      ...(kind === 'final' && transactionId !== undefined ? { finalization: { transactionId, committedAtMs: savedAtMs } } : {}),
      ...(scanIntentRef.current === 'continue' && held !== null ? {
        relockTransform: held.transform,
        relock: {
          baseTags: relockBaseCountRef.current,
          found: held.usedTagIds.length,
          needed: RELOCK_MIN_TAGS,
          reason: null,
          supportTagIds: held.usedTagIds,
        },
        ...(firstDepthLock.current === null ? {} : { firstDepthLock: firstDepthLock.current }),
        ...(tagCorrespondences === undefined ? {} : { tagCorrespondences }),
      } : {}),
    };
    const ids = { key, kind, generation, transactionId: transactionId ?? null, stablePoints: snapshot.pointCount,
      tentativePoints: snapshot.tentativePointCount, acceptedFrames: snapshot.sampledDepthFrames,
      tagAnchors: freshTags?.anchors.map(anchor => anchor.tagId) ?? [], tagEvidencePresent: freshTags !== undefined || continueTagEvidence !== undefined,
      continueTagIds: continueTagEvidence === undefined ? [] : Object.keys(continueTagEvidence.fusion.byTagId).map(Number),
      relockMetadataPresent: meta.relockTransform !== undefined };
    clientDiagnostics.info('SCAN_CHECKPOINT_CAPTURED', ids);
    clientDiagnostics.info('SCAN_CHECKPOINT_WRITE_STARTED', ids);
    const write = checkpointQueue.current.then(async () => {
      if (kind === 'periodic' && finalCheckpointGeneration.current === generation) return;
      try {
        await saveDurableScanCheckpoint(key, meta, snapshot);
        if (kind === 'final') finalCheckpointGeneration.current = generation;
        clientDiagnostics.info('SCAN_CHECKPOINT_WRITE_COMMITTED', ids);
      } catch (error) {
        clientDiagnostics.warn('SCAN_CHECKPOINT_WRITE_FAILED', { ...ids, error: error instanceof Error ? error.message : String(error) });
        throw error;
      }
    });
    checkpointQueue.current = write.catch(() => undefined);
    await write;
  };
  const finalCheckpointHookRef = useRef<((snapshot: ScanPointCloudSnapshot, transactionId: string) => Promise<void>) | null>(null);
  finalCheckpointHookRef.current = checkpointKey === null ? null
    : (snapshot, transactionId) => snapshot.pointCount <= 0 ? Promise.resolve() : writeDurableCheckpoint(checkpointKey, snapshot, 'final', transactionId);
  useEffect(() => { runtime.setDiagnosticsIntent?.(scanIntentRef.current); }, [runtime, scanIntent]);
  useEffect(() => {
    runtime.setFinishPrepareHook?.((snapshot, transactionId) => finalCheckpointHookRef.current?.(snapshot, transactionId) ?? Promise.resolve());
    return () => runtime.setFinishPrepareHook?.(null);
  }, [runtime]);
  useEffect(() => {
    if (checkpointKey === null || runtimeState.phase !== 'running' || runtimeState.pointCount <= 0) return;
    let cancelled = false;
    let writing = false;
    const writeCheckpoint = async (): Promise<void> => {
      if (cancelled || writing) return;
      writing = true;
      try {
        clientDiagnostics.beginOperation('xr_checkpoint_write', { intent: scanIntentRef.current });
        const snapshot = await runtime.takeCheckpointSnapshot();
        if (cancelled || snapshot === null || snapshot.pointCount <= 0) { clientDiagnostics.endOperation('xr_checkpoint_write', 'CANCELLED'); return; }
        await writeDurableCheckpoint(checkpointKey, snapshot, 'periodic');
        clientDiagnostics.endOperation('xr_checkpoint_write', 'COMPLETE', { stablePoints: snapshot.pointCount });
      } catch {
        clientDiagnostics.endOperation('xr_checkpoint_write', 'FAILED');
        // Bounded checkpoint write failure must never abort live capture; the failure itself is reported by SCAN_CHECKPOINT_WRITE_FAILED.
      } finally {
        writing = false;
      }
    };
    const timer = window.setInterval(() => { void writeCheckpoint(); }, 5000);
    return () => { cancelled = true; window.clearInterval(timer); };
  }, [checkpointKey, runtime, runtimeState.phase, runtimeState.pointCount > 0]);
  const preview = previewEnabled && cloudPreview !== null && relockHeld.current === cloudPreview.lock &&
    runtimeState.keyframeCount-cloudPreview.keyframes <= 12 &&
    Math.abs(runtimeState.pointCount-cloudPreview.points) <= Math.max(200,cloudPreview.points*0.20) ? cloudPreview.result : null;
  const evidencedRelockTags = relock?.foundTagIds ?? NO_TAG_IDS;
  const acceptedRelockTags = heldRelock ? relockMarkers.confirmed : evidencedRelockTags;
  const relockBase = relockBaseRef.current;
  const knownRelockTags = useMemo(() => relockBase.map(({tagId}) => tagId), [relockBase]);
  const missingRelockTags = useMemo(
    () => knownRelockTags.filter(id => !acceptedRelockTags.includes(id)), [knownRelockTags, acceptedRelockTags],
  );
  const relockTargets = missingRelockTags.map(id => tagNodeForId(id));
  const relockProgress = useMemo(() => {
    if (!continuing) return null;
    const available = relockBase.filter(tag => !tagLiveRef.current.isSpatiallyExcluded(tag.tagId));
    const next = heldRelock || relockLoss !== null ? null
      : relock?.distinguishingTagIds?.find(id => available.some(tag => tag.tagId === id)) ??
        suggestRelockTag(available, evidencedRelockTags);
    const n = knownRelockTags.length;
    return {
      next, seen: tagLiveRef.current.states().length, potential: n * (n - 1) * (n - 2) / 6,
      observations: available.reduce((total, tag) =>
        total + (tagEvidence[tag.tagId as keyof typeof tagEvidence]?.inlierCount ?? 0), 0),
    };
  }, [continuing, relockBase, heldRelock, relockLoss, relock?.distinguishingTagIds, evidencedRelockTags, knownRelockTags, tagEvidence]);
  const nextRelockTag = relockProgress?.next ?? null;
  const overlaySuggestions = useMemo(() => nextRelockTag === null ? NO_TAG_IDS : [nextRelockTag], [nextRelockTag]);
  const overlayRelock = useMemo(() => continuing ? {
    known: knownRelockTags,
    evidenced: evidencedRelockTags,
    consistent: heldRelock ? relockMarkers.confirmed : NO_TAG_IDS,
    support: heldRelock ? relockMarkers.support : NO_TAG_IDS,
  } : undefined, [continuing, evidencedRelockTags, heldRelock, knownRelockTags, relockMarkers]);
  const relockCoaching = relockNeeds.find(({reason}) => reason === 'pose_rejected') ?? relockNeeds[0];
  const finishingCapture = useRef<{ runtime: WebXrRuntime; generation: number } | null>(null);
  const finishScan = async (): Promise<void> => {
    const generation = runtime.getLifecycleGeneration();
    if (runtime.getState().recoveryState==='checking'||(spatialRejected.current&&!runtime.getState().spatialInterruption) || runtime.getState().phase !== 'running' ||
        (finishingCapture.current?.runtime === runtime && finishingCapture.current.generation === generation)) return;
    const owner = { runtime, generation };
    finishingCapture.current = owner;
    setCheckingFinish(true);
    try {
      runtime.freezeCaptureForFinish();
      // Issue #45: an interrupted capture that was never turned into an independent fragment holds exactly the geometry
      // admitted before the interruption (admission closes with it), i.e. the certified prefix, which may still merge.
      const prefixState = runtime.getState();
      const certifiedPrefix = Boolean(prefixState.spatialInterruption) && !prefixState.independentFragment;
      finishWithoutMerge.current = continuing && (continuationInvalid.current || relockAmbiguous.current || relockHeld.current === null || relockReset.current ||
        (prefixState.originReset && !certifiedPrefix) || (Boolean(prefixState.spatialInterruption) && !certifiedPrefix));
      const state=runtime.getState();
      const request = !state.spatialInterruption&&!state.independentFragment&&lastTagRequest.current?.generation===generation&&
        lastTagRequest.current.epoch===state.spatialEpoch?lastTagRequest.current:null;
      const pending = request?.verdict === 'pending' ? tagTaskRef.current : null;
      const verified = pending === null ? request?.verdict === 'verified' : await boundedWait(pending, TAG_FINALIZE_WINDOW_MS);
      if (!tagMountedRef.current || (spatialRejected.current&&!runtime.getState().spatialInterruption) || runtime.getLifecycleGeneration() !== generation || runtime.getState().phase !== 'running') return;
      if (request !== null && !verified && !runtime.getState().spatialInterruption) {
        spatialRejected.current = true;
        tagSessionToken.current += 1;
        setCaptureRejected('xr.capture.tag_timeout');
        clientDiagnostics.warn('XR_TAG_FINALIZE_UNVERIFIED', { generation, capturedAtMs: request.capturedAtMs, verdict: request.verdict });
        runtime.discardUnstableCapture();
        return;
      }
      await runtime.stop();
      if (tagMountedRef.current && runtime.getLifecycleGeneration() === generation && runtime.getState().phase === 'running') {
        finishWithoutMerge.current = false;
        if (tagModeActiveRef.current) runtime.setTagCaptureEnabled(true);
      }
    } finally {
      if (finishingCapture.current === owner) {
        finishingCapture.current = null;
        if (tagMountedRef.current) setCheckingFinish(false);
      }
    }
  };

  const availableFragments = useMemo(() => fragments.filter(entry=>entry.key===fragmentKey),[fragments,fragmentKey]);
  const mergeCandidates=useMemo(()=>running?null:findSpatialFragmentPair(availableFragments.filter(entry=>entry.status==='saved').map(entry=>entry.value)),
    [availableFragments,running]);
  const activeFragmentMerge=fragmentMerge?.key===fragmentKey?fragmentMerge.state:null;
  const mergeFragments=async()=>{
    if(mergeCandidates===null||activeFragmentMerge==='checking')return;
    const [base,extension]=mergeCandidates;
    setFragmentMerge({key:fragmentKey,state:'checking'});
    const client=new ContinuationClient();
    try{
      const merged=await mergeSpatialFragments(base,extension,client);
      if(merged===null){setFragmentMerge({key:fragmentKey,state:'incompatible'});return;}
      await persistFragment(fragmentKey,merged);
      setFragmentMerge({key:fragmentKey,state:'combined'});
    }catch(error){
      setFragmentMerge({key:fragmentKey,state:'incompatible'});
      clientDiagnostics.warn('XR_SPATIAL_FRAGMENT_MERGE_FAILED',error);
    }finally{client.dispose();}
  };
  const downloadFragment = (availableFragment:FragmentEntry) => {
    const url = URL.createObjectURL(spatialFragmentBlob(availableFragment.value.bytes));
    const link = document.createElement('a');
    link.href=url;
    link.download=`geolocator-unverified-${availableFragment.value.capturedAtMs}.bin`;
    link.click();
    window.setTimeout(()=>URL.revokeObjectURL(url),1000);
  };

  return <>
    <section className="xr-runtime-card xr-runtime-card-compact" aria-label={t('xr.title')}>
      <div className="xr-runtime-heading"><div><div className="panel-title">{t('xr.heading')}</div></div><span className={`xr-phase ${qualityClass(runtimeState)}`}>{phaseLabel(runtimeState,locale)}</span></div>
      <div className="xr-compact-status"><span className={capabilities?.immersiveAr?'good-text':'bad-text'}>WebXR {capabilities?.immersiveAr?'✓':capabilities===null?t('xr.value.checking'):'—'}</span><span className={runtimeState.depthAvailable?'good-text':''}>{t('xr.label.depth')} {runtimeState.depthAvailable?'✓':runtimeState.phase==='idle'?t('xr.value.on_start'):'—'}</span><span className={runtimeState.rgbGuidanceAvailable?'good-text':''}>{t('xr.label.rgb')} {runtimeState.rgbGuidanceAvailable?'✓':capabilities?.rawXrRgbApi?t('xr.value.on_start'):'—'}</span><span className={runtimeState.wakeLockActive?'good-text':''}>{t('xr.label.screen')} {runtimeState.wakeLockActive?t('xr.value.awake'):capabilities?.wakeLockApi?t('xr.value.wake_ready'):t('xr.value.wake_lock_off')}</span></div>
      <div className="xr-runtime-controls xr-runtime-controls-compact">
        {!usingPreparedScan && saveControl && <div className="scan-transfer">{saveControl}</div>}
        {usingPreparedScan ? <span role="status">{t('xr.starting_ar')}</span> : savedScanAvailable ? <>
          <button type="button" className="xr-start-button" disabled={!canStart||savedScanBusy||!continueAvailable} onClick={()=>void startPreparedScan('continue')}>{computePreparing?t('xr.starting_ar'):t('xr.continue_scan')}</button>
          <button type="button" className="xr-undo-button" disabled={!canStart||savedScanBusy} onClick={()=>void startPreparedScan('fresh')}>{t('xr.scan_again')}</button>
          {onDeleteSavedScan!==undefined&&<button type="button" className="xr-undo-button" disabled={busy||savedScanBusy} onClick={onDeleteSavedScan}>{t('xr.delete_saved_scan')}</button>}
          {continueAvailable && <div className="xr-finish-explainer">{t('xr.continue_description')}</div>}
          {!continueAvailable && <div className="xr-finish-explainer" role="status" data-relock-base={relockBaseStatus}>
            {relockBaseStatus === 'ready' ? availableRelockBase.status === 'collinear' ? t('xr.relock.base_collinear')
              : t('xr.relock.base_insufficient', {found: availableRelockBase.tags.length, needed: RELOCK_MIN_TAGS})
              : t(relockBaseStatus === 'loading' ? 'xr.relock.base_loading' : 'xr.relock.base_unreadable')}
          </div>}
        </> : <>
          <button type="button" className="xr-start-button" disabled={!canStart||savedScanBusy} onClick={()=>void startPreparedScan('fresh')}>{computePreparing?t('xr.starting_ar'):runtimeState.phase==='interrupted'?t('xr.discard_partial_start'):t('xr.start_scan')}</button>
        </>}
        <label className="xr-live-mesh-setting">{t('xr.live_mesh.label')}
          <select value={liveMeshMode} onChange={(event)=>{const next=event.target.value as LiveMeshMode;if(!LIVE_MESH_MODES.includes(next))return;setLiveMeshModeState(next);writeLiveMeshMode(next);clientDiagnostics.info('XR_LIVE_MESH_MODE',{mode:next});}}>
            {LIVE_MESH_MODES.map((mode)=><option key={mode} value={mode}>{t(`xr.live_mesh.${mode}` as 'xr.live_mesh.auto')}</option>)}
          </select>
        </label>
        {bleSupport==='supported'?<button type="button" className={bleActive?'xr-undo-button active':'xr-undo-button'} aria-pressed={bleActive} disabled={runtimeState.phase!=='running'} onClick={()=>void toggleBle()} title={t('xr.ble_hints_title')}>{bleActive?t('xr.ble_hints_on'):t('xr.ble_hints_off')}</button>:<div className="xr-finish-explainer">{describeBleRssiSupport(bleSupport,locale)}</div>}
      </div>
      {runtimeState.phase==='interrupted'&&<div className="xr-runtime-warning" role="status">{t('xr.session_interrupted')}</div>}
      {SHOW_FRAGMENT_DEBUG_UI&&!running&&availableFragments.map((availableFragment,index)=><div className="xr-runtime-warning" role="status" key={availableFragment.value.id??availableFragment.value.capturedAtMs}>
        {availableFragments.length>1&&<span>{index+1} · </span>}
        <span>{t(availableFragment.status==='saving'?'xr.capture.fragment_saving':
          availableFragment.status==='saved'?'xr.capture.fragment_saved':'xr.capture.fragment_in_tab')}</span>
        {availableFragment.value.surfaceOnly&&<span>{t('xr.capture.fragment_surface_only')}</span>}
        <button type="button" onClick={()=>downloadFragment(availableFragment)}>{t('xr.capture.fragment_download')}</button>
      </div>)}
      {SHOW_FRAGMENT_DEBUG_UI&&!running&&mergeCandidates!==null&&<button type="button" disabled={activeFragmentMerge==='checking'} onClick={()=>void mergeFragments()}>
        {t('xr.capture.fragment_check')}
      </button>}
      {SHOW_FRAGMENT_DEBUG_UI&&!running&&activeFragmentMerge!==null&&<div role="status">{t(activeFragmentMerge==='checking'?'xr.capture.recovery_checking':
        activeFragmentMerge==='combined'?'xr.capture.fragment_combined':'xr.capture.fragment_incompatible')}</div>}
      {runtimeState.depthError!==null&&<div className="xr-runtime-warning" role="status">{formatErrorText(locale,runtimeState.depthError)}</div>}{(captureRejected||runtimeState.error!==null)&&<div className="xr-runtime-error" role="alert">{captureRejected?t(captureRejected):formatErrorText(locale,runtimeState.error)}</div>}
      <details className="xr-technical-details" onToggle={(event)=>setTechnicalOpen(event.currentTarget.open)}><summary>{t('scan.details.technical')}</summary><dl className="xr-runtime-values">
        <div><dt>{t('xr.detail.depth_type')}</dt><dd>{runtimeState.depthType??'--'}</dd></div><div><dt>{t('xr.detail.depth_usage')}</dt><dd>{runtimeState.depthUsage??'--'}</dd></div><div><dt>{t('xr.detail.depth_format')}</dt><dd>{runtimeState.depthDataFormat??'--'}</dd></div><div><dt>{t('xr.detail.depth_size')}</dt><dd>{runtimeState.depthWidth&&runtimeState.depthHeight?`${formatNumber(locale,runtimeState.depthWidth)} × ${formatNumber(locale,runtimeState.depthHeight)}`:'--'}</dd></div>
        <div><dt>{t('xr.detail.raw_rgb')}</dt><dd>{capabilities?.rawXrRgbApi?t('scan.compute.available'):'--'}</dd></div><div><dt>{t('xr.detail.rgb_guidance')}</dt><dd>{runtimeState.rgbGuidanceAvailable?`${formatNumber(locale,runtimeState.rgbGuidanceWidth??0)} × ${formatNumber(locale,runtimeState.rgbGuidanceHeight??0)}`:'--'}</dd></div><div><dt>{t('xr.detail.video_inputs')}</dt><dd>{capabilities?.videoInputsEnumerated?formatNumber(locale,capabilities.videoInputCount??0):capabilities?.videoInputEnumeration?t('xr.value.not_exposed'):'--'}</dd></div><div><dt>{t('xr.detail.hardware_depth_sensor')}</dt><dd>{capabilities?.hardwareDepthSensor?.toUpperCase()??t('xr.value.unknown')} · {t('xr.hardware_depth_not_inferred')}</dd></div><div><dt>{t('xr.detail.visual_evidence_frames')}</dt><dd>{formatNumber(locale,runtimeState.visualEvidenceFrames)}</dd></div>
        <div><dt>{t('xr.detail.stable_points')}</dt><dd>{formatNumber(locale,runtimeState.pointCount)}</dd></div><div><dt>{t('xr.detail.retained_hypotheses')}</dt><dd>{formatNumber(locale,runtimeState.retainedPointCount)}</dd></div><div><dt>{t('scan.details.keyframes')}</dt><dd>{formatNumber(locale,runtimeState.keyframeCount)}</dd></div><div><dt>{t('scan.details.polish_frames')}</dt><dd>{formatNumber(locale,runtimeState.polishFrameCount)}</dd></div><div><dt>{t('xr.detail.motion_rejects')}</dt><dd>{formatNumber(locale,runtimeState.motionRejectedFrames)}</dd></div>
        <div><dt>{t('xr.detail.ready_visible_cells')}</dt><dd>{readyVisible}</dd></div><div><dt>{t('xr.detail.coverage_confidence')}</dt><dd>{formatPercent(locale,runtimeState.coverageAverageConfidence)}</dd></div><div><dt>{t('xr.detail.weak_points')}</dt><dd>{formatNumber(locale,runtimeState.coverageWeakPoints)}</dd></div><div><dt>{t('xr.detail.improving_points')}</dt><dd>{formatNumber(locale,runtimeState.coverageImprovingPoints)}</dd></div><div><dt>{t('xr.detail.stable_guide_points')}</dt><dd>{formatNumber(locale,runtimeState.coverageStablePoints)}</dd></div>
        <div><dt>{t('xr.detail.worker_api')}</dt><dd>{capabilities?.workerApi?t('scan.compute.available'):'--'}</dd></div><div><dt>{t('xr.detail.shared_memory')}</dt><dd>{capabilities?.sharedMemory?t('scan.compute.available'):'--'}</dd></div><div><dt>{t('xr.detail.wasm_threads')}</dt><dd>{capabilities?.wasmThreads?t('scan.compute.available'):'--'}</dd></div><div><dt>WebGPU</dt><dd>{capabilities?.webGpu?t('scan.compute.available'):'--'}</dd></div><div><dt>{t('xr.detail.live_cpu_workers')}</dt><dd>{computeLabel} · {pressureLabel(computeScheduler.pressure,t)}{computeScheduler.degraded?` ${t('xr.value.throttled')}`:''}</dd></div><div><dt>{t('xr.detail.active_heavy_jobs')}</dt><dd>{formatNumber(locale,computeScheduler.active)} · S{formatNumber(locale,computeScheduler.structural)} / V{formatNumber(locale,computeScheduler.visual)}</dd></div><div><dt>{t('xr.detail.manual_corners')}</dt><dd>{formatNumber(locale,runtimeState.manualPointCount)}</dd></div><div><dt>{t('xr.detail.confirmed_edges')}</dt><dd>{formatNumber(locale,runtimeState.manualEdgeCount)}</dd></div><div><dt>{t('xr.detail.frame_p95')}</dt><dd>{formatNumber(locale,runtimeState.performance.frameDeltaP95Ms,{minimumFractionDigits:1,maximumFractionDigits:1})} ms</dd></div><div><dt>{t('xr.detail.fusion_p50_p95')}</dt><dd>{formatNumber(locale,runtimeState.performance.fusionP50Ms,{minimumFractionDigits:1,maximumFractionDigits:1})} / {formatNumber(locale,runtimeState.performance.fusionP95Ms,{minimumFractionDigits:1,maximumFractionDigits:1})} ms</dd></div><div><dt>{t('xr.detail.coverage_p95')}</dt><dd>{formatNumber(locale,runtimeState.performance.coverageP95Ms,{minimumFractionDigits:1,maximumFractionDigits:1})} ms</dd></div><div><dt>{t('xr.detail.long_frames')}</dt><dd>{formatNumber(locale,runtimeState.performance.longFrames33Ms)} / {formatNumber(locale,runtimeState.performance.longFrames50Ms)} ms</dd></div><div><dt>{t('xr.detail.live_render_pressure')}</dt><dd>{pressureLabel(runtimeState.performance.pressure,t)} · {formatNumber(locale,runtimeState.performance.adaptiveCoverageIntervalMs)} ms</dd></div>
        <div><dt>{t('xr.detail.linear_speed')}</dt><dd>{formatNumber(locale,runtimeState.linearSpeedMetersPerSecond,{minimumFractionDigits:2,maximumFractionDigits:2})} m/s</dd></div><div><dt>{t('xr.detail.angular_speed')}</dt><dd>{formatNumber(locale,runtimeState.angularSpeedRadiansPerSecond,{minimumFractionDigits:2,maximumFractionDigits:2})} rad/s</dd></div><div><dt>{t('xr.detail.acceleration')}</dt><dd>{formatNumber(locale,runtimeState.linearAccelerationMetersPerSecond2,{minimumFractionDigits:2,maximumFractionDigits:2})} m/s²</dd></div><div><dt>{t('xr.detail.motion_quality')}</dt><dd>{formatPercent(locale,runtimeState.motionQuality)}</dd></div><div><dt>{t('xr.detail.lighting_estimate')}</dt><dd>{runtimeState.lightingEstimateAvailable?t('scan.compute.available'):'--'}</dd></div><div><dt>{t('xr.detail.primary_light')}</dt><dd>{runtimeState.primaryLightIntensity===null?'--':formatNumber(locale,runtimeState.primaryLightIntensity,{minimumFractionDigits:3,maximumFractionDigits:3})}</dd></div><div><dt>{t('xr.detail.wake_lock')}</dt><dd>{runtimeState.wakeLockActive?t('xr.value.active'):runtimeState.wakeLockError??'--'}</dd></div>
        <div><dt>{t('xr.tag.tags')}</dt><dd><button type="button" className={tagModeEnabled?'xr-manual-toggle active':'xr-manual-toggle'} aria-pressed={tagModeEnabled} disabled={!running||(!tagModeEnabled&&tagUnavailableReason!==null)} title={tagModeEnabled?t('xr.tag.tags_on'):t('xr.tag.capture_title')} onClick={toggleTagMode}>{tagModeEnabled?t('xr.tag.tags_on'):t('xr.tag.tags')}</button></dd></div>
        <div><dt>{t('xr.detail.structural_guide')}</dt><dd data-structural-status>{guideStatus===null?'--':`${guideStatus.label} · ${guideStatus.detail}`}</dd></div>
        <div><dt>{t('xr.detail.tag_readback')}</dt><dd>{capabilities?.tagReadbackMode==='nonblocking'?t('xr.value.tag_readback_nonblocking'):capabilities?.tagReadbackMode==='synchronous'?t('xr.value.tag_readback_synchronous'):capabilities?.tagReadbackMode==='unavailable'?t('xr.value.tag_readback_unavailable'):'--'}</dd></div>
      </dl></details>
    </section>
    {structuralGuideEnabled && <StructuralGuideOverlay runtime={runtime} runtimeState={runtimeState} interactionEnabled={running&&!manualMode} tagTracker={tagModeEnabled?tagLiveRef.current:null} onStatus={setGuideStatus} meshReadinessWanted={technicalOpen}/>}
    <LiveTagOverlay runtime={runtime} tracker={tagLiveRef.current}
      active={running&&tagModeEnabled&&!runtimeState.originReset&&!runtimeState.spatialInterruption} evidence={tagEvidence}
      suggestedTagIds={continuing
        ? overlaySuggestions
        : freshReadiness.status === 'ready' ? NO_TAG_IDS : freshReadiness.suggestedTagIds}
      relock={overlayRelock}/>
    <div className="xr-immersive-overlay" aria-live="polite">
      {running&&bleActive&&<BleRoughPlacementHud estimates={bleEstimates} pose={runtimeState.pose}/>}
      <div className="xr-overlay-card xr-overlay-card-compact">{/* developer figures (counts, motion, CPU) are in the log, not over the camera */}
        {captureRejected && <div className="xr-overlay-warning" role="alert" data-spatial-state="confirmed">{t(captureRejected)}</div>}
        {runtimeState.spatialInterruption==='tracking-loss'&&<div className="xr-overlay-warning" role="alert" data-spatial-state="tracking-lost">{t('xr.capture.tracking_lost')}</div>}
        {running&&suspected&&!runtimeState.spatialInterruption&&<div className="xr-overlay-hint" role="status" data-spatial-state="suspected">{t('xr.capture.suspected')}</div>}
        {running && runtimeState.spatialInterruption && <div role="status"
          data-recovery-guide={!runtimeState.recoveryTracking ? 'light' : recoveryNodes.length ? 'tags' : 'no-base'}>
          {!runtimeState.recoveryTracking ? t('xr.recovery.light')
            : runtimeState.recoveryState === 'checking' ? t('xr.capture.recovery_checking')
              : recoveryNodes.length ? <>
                {recoveryNodes.length >= RELOCK_MIN_TAGS && <span>{t('xr.capture.recovering')}</span>}
                <div>{t('xr.recovery.base', {nodes: recoveryNodes.join(', ')})}</div>
              </> : t('xr.recovery.none')}
        </div>}
        {running&&!runtimeState.spatialInterruption&&runtimeState.tracking&&!suspected&&<div role="status" data-spatial-state={runtimeState.recoveryState==='resumed'?'recovered':tagsOutOfView?'tags-out-of-view':'tracking'}>
          {t(runtimeState.recoveryState==='resumed'?'xr.capture.recovered':runtimeState.independentFragment?'xr.capture.fragment_active':tagsOutOfView?'xr.capture.tags_out_of_view':'xr.capture.tracking_active')}
        </div>}
        {running && !continuing && !runtimeState.spatialInterruption && <div className={freshReadiness.status === 'ready' ? 'xr-overlay-hint' : 'xr-overlay-warning'} role="status" data-fresh-relock={freshReadiness.status}>
          <div>{t(`xr.relock.fresh.${freshReadiness.status}`)}</div>
          {freshReadiness.status !== 'ready' && <div>{freshReadiness.suggestedTagIds.length === 0 ? t('xr.relock.fresh.find_wide')
            : freshReadiness.suggestedTagIds.length > 1 ? t('xr.relock.fresh.confirm_alternative', { tag: tagNodeForId(freshReadiness.suggestedTagIds[0]), alternative: tagNodeForId(freshReadiness.suggestedTagIds[1]) })
            : t('xr.relock.fresh.confirm', { tag: tagNodeForId(freshReadiness.suggestedTagIds[0]) })}</div>}
        </div>}
        {running && continuing && !runtimeState.spatialInterruption && <div className={heldRelock ? 'xr-overlay-hint' : 'xr-overlay-warning'} role="status" data-relock={heldRelock ? 'aligned' : runtimeState.originReset ? 'reset' : relockLoss ?? 'searching'} data-relock-found={heldRelock ? RELOCK_MIN_TAGS : Math.min(relock?.found ?? 0, RELOCK_MIN_TAGS)}>
          <div>{heldRelock ? t('xr.relock.aligned_progress', { needed: RELOCK_MIN_TAGS }) : t('xr.relock.find', { found: Math.min(relock?.found ?? 0, RELOCK_MIN_TAGS), needed: RELOCK_MIN_TAGS })}</div>
          {!heldRelock && (runtimeState.originReset || relockLoss === 'reset' ? <div>{t('xr.relock.restart')}</div> : <>
            {relockLoss === 'lost' && <div>{t('xr.relock.lost')}</div>}
            {relockTargets.length > 0 && <div>{t('xr.relock.targets', { tags: relockTargets.join(', ') })}</div>}
            {relock !== null && relock.reason !== null && relock.reason !== 'need_more_tags' && <div>{t(`xr.relock.reason.${relock.reason}`)}</div>}
            {relockCoaching !== undefined && <div>{t(relockCoaching.reason === 'pose_rejected' ? 'xr.relock.hold_steady' : 'xr.relock.show_again', { tag: tagNodeForId(relockCoaching.id) })}</div>}
          </>)}
        </div>}
        {running && relockProgress !== null && <div className="xr-overlay-hint" data-relock-progress>
          <div>{t(phoneLab ? 'xr.relock.progress.simulated' : 'xr.relock.progress.connected', { count: connectedRemotes === null ? '—' : 1 + connectedRemotes.length })}</div>
          <div>{t('xr.relock.progress.tags', { seen: relockProgress.seen, eligible: evidencedRelockTags.length, known: knownRelockTags.length, observations: relockProgress.observations })}</div>
          <div>{t('xr.relock.progress.combinations', { checked: relock?.candidates?.checked ?? 0, potential: relockProgress.potential,
            geometry: relock?.candidates?.geometryPassed ?? 0, passed: relock?.candidates?.passed ?? 0 })}</div>
          {heldRelock && <div>{t('xr.relock.progress.support', {
            seed: (relockHeld.current?.seedTagIds ?? relockMarkers.support).map(id => tagNodeForId(id)).join(', '),
            supports: relockMarkers.support.map(id => tagNodeForId(id)).join(', '),
          })}</div>}
          {nextRelockTag !== null && <div data-relock-next={nextRelockTag}>{t('xr.tag.live.find', { tag: tagNodeForId(nextRelockTag) })}</div>}
        </div>}
        {runtimeState.phase==='running'&&runtimeState.fusionCatchingUp&&<div className="xr-overlay-hint" role="status" data-fusion="catching-up">{t('xr.fusion.catching_up')}</div>}
        {runtimeState.phase==='running'&&runtimeState.fusionLostFrames>0&&<div className="xr-overlay-hint" role="alert" data-fusion="lost">{t('xr.fusion.lost_frames',{count:runtimeState.fusionLostFrames})}</div>}
        {runtimeState.originReset&&<div className="xr-overlay-warning" role="alert" data-origin-reset="true">{t('xr.origin_reset')}</div>}{runtimeState.scanPaused&&!runtimeState.originReset&&!runtimeState.spatialInterruption&&<div className="xr-overlay-warning">{t('xr.manual.paused')}</div>}{runtimeState.motionState==='too-fast'&&<div className="xr-overlay-warning">{t('xr.manual.move_slower')}</div>}{(runtimeState.motionState==='stationary'||runtimeState.motionState==='redundant')&&<div className="xr-overlay-hint">{t('xr.manual.move_viewpoint')}</div>}{runtimeState.manualPointErrorKey!==null&&<div className="xr-overlay-warning" role="status">{t(runtimeState.manualPointErrorKey)}</div>}{runtimeState.manualPointErrorKey===null&&runtimeState.manualPointError!==null&&<div className="xr-overlay-warning">{manualPlacementErrorLabel(runtimeState.manualPointError,locale)}</div>}
        {running&&!tagModeEnabled&&tagUnavailableReason!==null&&<div className="xr-overlay-hint">{t('xr.tag.unavailable',{reason:tagUnavailableReason})}</div>}
        {tagModeEnabled&&tagNotices.length>0&&<div className="xr-tag-notices" role="status" aria-live="polite">{tagNotices.map((notice)=><div key={`${notice.kind??'ok'}-${notice.tagId}`} className={notice.kind==='jump'?'xr-overlay-warning xr-tag-notice':'xr-overlay-hint xr-tag-notice'} data-node={notice.node} data-frame-jump={notice.kind==='jump'?'true':undefined}>{tagScanNoticeText(notice,locale)}</div>)}</div>}
        {tagModeError!==null&&<div className="xr-overlay-warning" role="status">{tagModeErrorLabel(tagModeError,locale)}</div>}
        {staleRegistrationReason!==null&&<div className="xr-overlay-warning" role="status">{t('xr.tag.registration.stale',{reason:t(REGISTRATION_INAPPLICABLE_KEYS[staleRegistrationReason])})}</div>}
        {tagRegistrationLabel!==null&&<div className="xr-overlay-hint" role="status">{registrationOutcome(tagRegistrationLabel,locale)}</div>}
        {previewEnabled && <div className="xr-overlay-hint" role="status" data-merge-preview={preview === null ? 'pending' : preview.ready ? 'ready' : 'weak'}>
          {runtimeState.pointCount < 120 ? t('xr.relock.merge_depth') : preview === null ? t('xr.relock.merge_pending') :
            t(preview.ready ? 'xr.relock.merge_ready' : 'xr.relock.merge_weak', {
              overlap:formatPercent(locale,preview.overlapRatio), rms:Number.isFinite(preview.rmsMeters)
                ? formatNumber(locale,Math.round(preview.rmsMeters*1000)) : '—',
            })}
        </div>}
        <button className="xr-finish-button" data-finish={runtimeState.spatialInterruption||runtimeState.independentFragment||noMerge ? 'without-merge' : continuing ? preview?.ready ? 'merge' : 'check-merge' : undefined} type="button" disabled={!running||runtimeState.recoveryState==='checking'} onClick={()=>void finishScan()}>{t(runtimeState.spatialInterruption||runtimeState.independentFragment ? 'xr.capture.fragment_finish' : noMerge ? 'xr.relock.finish_without_merge' : continuing ? 'xr.relock.finish_check' : 'xr.finish_save')}</button>
      </div>
    </div>
  </>;
}
