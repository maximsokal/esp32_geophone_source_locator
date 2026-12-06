import { clientDiagnostics } from '../data/clientDiagnostics';
import { ledgerGl, ledgerTypedArray, startResourceSampler } from './resourceTelemetry';
import type { I18nKey } from '../i18n';
import { countCoverageQualityBands } from './coverageQuality';
import { deviceComputeProfilePromise } from './deviceComputeProfile';
import {
  deriveNegotiatedXrDepthCapability,
  isTagReadbackPerformanceSafe,
  probeVideoInputInventory,
  summarizeComputeCapabilities,
  type NegotiatedXrDepthCapability,
  type TagReadbackMode,
} from './xrCapabilityProfile';
import {
  type CpuDepthInformationLike,
  type DepthFusionFrameContext,
  type DepthSampleView,
  type LiveCoverageSnapshot,
  type StructuralGuideSnapshot,
  type ScanPointCloudSnapshot as DepthScanPointCloudSnapshot,
} from './depthPointCloud';
import {
  LiveCoveragePointRenderer,
  type CoverageRenderSnapshot,
  type CoverageRenderView,
  type CoverageRenderViewport,
} from './liveCoverageRenderer';
import { ReferenceCoverageProgress, type ReferenceOverlay } from './fiducial/referenceOverlay';
import { LiveMeshRenderer, REFERENCE_MESH_STYLE } from './liveMeshRenderer';
import type { ReferenceMeshOverlay } from './fiducial/referenceOverlay';
import { LiveMeshClient } from './liveMeshClient';
import { EMPTY_STRUCTURAL_GUIDE, RuntimeFusion } from './depthFusionRuntime';
import type { FusionRecoveryReport } from './depthFusionClient';
import type { WebXrDepthDataFormat } from './cpuDepthSampler';
import { LiveMeshStats } from './liveMeshStats';
import { isLiveMeshBlockResult, isLiveMeshDelta, isUnchangedDelta, mergeBlockResults, type LiveMeshBlockResult } from './liveMeshBlocks';
import { LIVE_MESH_MAX_POINTS, LIVE_MESH_MAX_TRIANGLES } from './liveMeshCore';
import { LIVE_MESH_MIN_INTERVAL_MS } from './liveMeshClient';
import { AdaptiveCadence, COVERAGE_CADENCE, LIVE_MESH_CADENCE, TAG_CADENCE, type CadenceLoad } from './adaptiveCadence';
import { liveComputeScheduler } from './liveComputeScheduler';
import { activeXrPerformancePressure } from './xrPerformanceProfiler';
import {
  ManualControlPointStore,
  ManualPlacementRejectedError,
  type ManualControlPoint,
  type ProjectPoint,
} from './manualControlPoints';
import { previewManualPlacementFromStableSurface } from './manualPlacementPreview';
import { optionalMonocularPrior } from './monocularPriorRuntime';
import { webXrLocalFloorToProject } from './scanViewportScene';
import { OperatorEdgeStore, type OperatorEdge } from './operatorEdges';
import {
  ContinuousRollTracker,
  projectProjectPointToNormalized as projectProjectPointToScreen,
  type NormalizedProjection,
} from './projectionMath';
import {
  RawCameraGuidanceCapture,
  type XrCameraLike,
  type XrWebGlBindingConstructorLike,
  type XrWebGlBindingLike,
} from './rawCameraGuidance';
import { webGl2Context } from './webGlStateGuard';
import { WebGlStateTracker } from './webGlStateTracker';
import { tagCaptureSizeFor } from './tagCaptureSize';
import type { TagCameraFrame } from './fiducial/tagDetectorClient';
import { detectVisualLines } from './visualLineEvidence';
import {
  addVisualEvidenceFrame,
  getFreshRgbGuidance,
  getVisualEvidenceFrameCount,
  releaseXrGuidanceRegistryWorkers,
  resetXrGuidanceRegistry,
  setLatestRgbGuidance,
} from './xrGuidanceRegistry';
import {
  resetLatestProjectionMatrices,
  setLatestProjectionMatrices,
} from './latestProjectionRegistry';
import {
  TagCaptureProfile,
  XrPerformanceProfiler,
  emptyXrPerformanceSnapshot,
  type XrPerformanceSnapshot,
} from './xrPerformanceProfiler';
import {
  WebXrFusionKeyframeSelector,
  type FusionMotionState,
} from './webxrFusionQuality';
import { matrixAngularDistance, validProjection, validRigidMatrix, validTrackedTransform } from './xrSpatialPose';
import { XrPoseTrace, type SpatialInterruption, type XrPoseTraceFrame } from './xrPoseTrace';
import { offsetXrSpace, spatialOffsetsAgree, XrAnchorFrame, type XrAnchorLike } from './xrAnchorFrame';
import {
  depthSensingPauseAction,
  shouldPauseXrScan,
} from './webxrDepthPausePolicy';
import type { XrPlaneFrameLike } from './webxrPlaneGuidance';
import {
  captureLatestStructuralPlanePriors,
  getLatestStructuralPlanePriorCount,
  resetXrPlaneGuidanceRegistry,
} from './xrPlaneGuidanceRegistry';

const FINISH_PREPARE_TIMEOUT_MS=4000;

export type XrRuntimePhase = 'idle'|'starting'|'running'|'stopping'|'ended'|'interrupted'|'error';

export interface ScanPointCloudSnapshot extends DepthScanPointCloudSnapshot {
  manualControlPoints: readonly ManualControlPoint[];
  operatorEdges: readonly OperatorEdge[];
}

export interface WebXrCapabilities {
  secureContext: boolean;
  /** Backward-compatible alias for rawXrRgbApi. */
  cameraApi: boolean;
  /** XRWebGLBinding exists; actual raw RGB is only proven by runtime capture. */
  rawXrRgbApi: boolean;
  tagReadbackMode: TagReadbackMode;
  webGl: boolean;
  xrApi: boolean;
  immersiveAr: boolean;
  wakeLockApi: boolean;
  videoInputEnumeration: boolean;
  videoInputsEnumerated: boolean;
  videoInputCount: number | null;
  videoInputLabelsExposed: boolean;
  /** Browser capability only: physical ToF/LiDAR/IR identity is never inferred. */
  hardwareDepthSensor: 'unknown';
  workerApi: boolean;
  sharedMemory: boolean;
  wasmThreads: boolean;
  webGpu: boolean;
}

export interface WebXrPoseSnapshot {
  position: readonly [number, number, number];
  orientation: readonly [number, number, number, number];
  views: number;
}

export interface WebXrRuntimeState {
  /** The fusion cannot take even a new viewpoint right now: the operator is asked to hold still. */
  fusionCatchingUp:boolean;
  /** Accepted depth frames whose evidence was lost in a fusion restart of this scan (0 normally). */
  fusionLostFrames:number;
  phase: XrRuntimePhase;
  referenceSpace: 'local-floor'|'local'|null;
  domOverlay: boolean;
  environmentBlendMode: string|null;
  frameCount: number;
  tracking: boolean;
  pose: WebXrPoseSnapshot|null;
  scanPaused: boolean;
  /** The tracking origin was reset inside this session (XRReferenceSpace 'reset'): evidence collection is paused so two coordinate frames are never mixed. */
  originReset: boolean;
  spatialEpoch: number;
  evidenceSpatialEpoch?: number;
  spatialInterruption: SpatialInterruption | null;
  recoveryTracking?: boolean;
  recoveryState?: 'recovering' | 'checking' | 'resumed' | 'independent';
  independentFragment?: boolean;
  wakeLockActive: boolean;
  wakeLockError: string|null;
  depthAvailable: boolean;
  depthUsage: string|null;
  depthDataFormat: string|null;
  depthType: string|null;
  depthWidth: number|null;
  depthHeight: number|null;
  depthFrameCount: number;
  sampledDepthFrames: number;
  pointCount: number;
  retainedPointCount: number;
  pointCloudVersion: number;
  keyframeCount: number;
  polishFrameCount: number;
  motionRejectedFrames: number;
  motionState: FusionMotionState|'paused'|null;
  motionQuality: number;
  linearSpeedMetersPerSecond: number;
  angularSpeedRadiansPerSecond: number;
  linearAccelerationMetersPerSecond2: number;
  coverageGuideActive: boolean;
  coverageGuideRenderPoints: number;
  coverageVisibleCells: number;
  coverageReadyCells: number;
  coverageTotalCells: number;
  coverageTargetIndependentViews: number;
  coverageAverageConfidence: number;
  coverageWeakPoints: number;
  coverageImprovingPoints: number;
  coverageStablePoints: number;
  coverageGuideError: string|null;
  manualPointCount: number;
  manualEdgeCount: number;
  manualPointError: string|null;
  manualPointErrorKey: I18nKey|null;
  performance: XrPerformanceSnapshot;
  lightingEstimateAvailable: boolean;
  primaryLightIntensity: number|null;
  rgbGuidanceAvailable: boolean;
  rgbGuidanceWidth: number|null;
  rgbGuidanceHeight: number|null;
  visualEvidenceFrames: number;
  monocularPriorStatus: 'disabled'|'unavailable'|'loading'|'ready'|'error';
  depthError: string|null;
  error: string|null;
}

interface XrPointLike { x:number; y:number; z:number; w?:number; }
interface XrRigidTransformLike { position:XrPointLike; orientation:Required<XrPointLike>; matrix:ArrayLike<number>; }
interface XrViewLike extends DepthSampleView, CoverageRenderView { projectionMatrix:ArrayLike<number>; transform:XrRigidTransformLike; camera?:XrCameraLike|null; }
interface XrReferenceSpaceResetEventLike { transform?: {matrix?:ArrayLike<number>} | null }
interface XrReferenceSpaceLike {
  getOffsetReferenceSpace?(originOffset:object): XrReferenceSpaceLike;
  addEventListener?(type: 'reset', listener: (event: XrReferenceSpaceResetEventLike) => void): void;
  removeEventListener?(type: 'reset', listener: (event: XrReferenceSpaceResetEventLike) => void): void;
}
interface XrLightProbeLike {}
interface XrLightEstimateLike { primaryLightIntensity:XrPointLike; }
interface XrViewerPoseLike { transform:XrRigidTransformLike; views:readonly XrViewLike[]; emulatedPosition?:boolean; }
type XrCpuDepthInformationLike = CpuDepthInformationLike & {
  view?: DepthSampleView;
  normDepthBufferFromNormView?: {matrix:ArrayLike<number>};
};
interface XrFrameLike extends XrPlaneFrameLike {
  session:XrSessionLike;
  createAnchor?(pose:object,space:object):Promise<XrAnchorLike>;
  trackedAnchors?:ReadonlySet<XrAnchorLike>;
  getViewerPose(referenceSpace:XrReferenceSpaceLike):XrViewerPoseLike|null;
  getDepthInformation?(view:XrViewLike):XrCpuDepthInformationLike|null;
  getLightEstimate?(probe:XrLightProbeLike):XrLightEstimateLike|null;
}
type XrFrameCallback=(time:number,frame:XrFrameLike)=>void;
interface XrWebGlLayerLike {
  framebuffer:WebGLFramebuffer|null; framebufferWidth:number; framebufferHeight:number;
  getViewport(view:CoverageRenderView):CoverageRenderViewport;
}
export interface XrSessionLike extends EventTarget {
  enabledFeatures?:readonly string[];
  requestReferenceSpace(type:'local-floor'|'local'):Promise<XrReferenceSpaceLike>;
  requestAnimationFrame(callback:XrFrameCallback):number;
  cancelAnimationFrame?(handle:number):void;
  updateRenderState(state:{baseLayer:XrWebGlLayerLike}):void|Promise<void>;
  end():Promise<void>;
  requestLightProbe?():Promise<XrLightProbeLike>;
  pauseDepthSensing?():void;
  resumeDepthSensing?():void;
  domOverlayState?:{type:string}|null;
  environmentBlendMode?:string;
  visibilityState?:'visible'|'visible-blurred'|'hidden';
  depthUsage?:string; depthDataFormat?:string; depthType?:string|null; depthActive?:boolean|null;
}
interface XrSessionInitLike {
  optionalFeatures?:string[]; domOverlay?:{root:Element};
  depthSensing?:{
    usagePreference:string[]; dataFormatPreference:string[];
    depthTypeRequest?:string[]; matchDepthView?:boolean;
  };
}
interface XrSystemLike {
  isSessionSupported(mode:'immersive-ar'):Promise<boolean>;
  requestSession(mode:'immersive-ar',options?:XrSessionInitLike):Promise<XrSessionLike>;
}
type XrCompatibleGl=(WebGLRenderingContext|WebGL2RenderingContext)&{makeXRCompatible?:()=>Promise<void>};
type XrWebGlLayerConstructor=new(session:XrSessionLike,context:XrCompatibleGl)=>XrWebGlLayerLike;
type NavigatorWithXr=Navigator&{xr?:XrSystemLike};
type WindowWithXr=Window&{XRWebGLLayer?:XrWebGlLayerConstructor;XRWebGLBinding?:XrWebGlBindingConstructorLike};
interface WakeLockSentinelLike extends EventTarget { released:boolean; release():Promise<void>; }
interface WakeLockLike { request(type:'screen'):Promise<WakeLockSentinelLike>; }
type NavigatorWithWakeLock=Navigator&{wakeLock?:WakeLockLike};
type RuntimeListener=(state:WebXrRuntimeState)=>void;
type TagFrameListener=(frame:TagCameraFrame)=>void;
type DepthConfiguration = NegotiatedXrDepthCapability & { enabled:boolean; };

const LIGHT_ESTIMATE_INTERVAL_MS=500;
const CLIENT_TELEMETRY_INTERVAL_MS=5000;
const RGB_CAPTURE_INTERVAL_MS=520;
/* 1280x720, up from 960x540 (board 2026-11-17: a 32 mm tag was lost beyond ~0.6 m on a soft image). The tag detector needs >=12 px per edge,
   so the reach grows with the frame width: x1.33. The busy gate in XrRuntimePanel keeps a slower detection from queueing frames. */
export const TAG_CAPTURE_WIDTH=1280;
export const TAG_CAPTURE_HEIGHT=720;
const TAG_CAPTURE_READBACK_REQUIRED='High-resolution tag capture requires non-blocking WebGL2 readback.';
const VISUAL_EVIDENCE_INTERVAL_MS=760;
/* RGB guidance is read only for depth frames to come: while one was accepted lately, or the camera has moved since the last RGB frame (a new depth frame follows movement). */
const RGB_IDLE_AFTER_MS=1000;
const RGB_MOVED_METERS=0.01;
const RGB_MOVED_RADIANS=2*Math.PI/180;
const PLANE_GUIDANCE_INTERVAL_MS=350;

const initialRuntimeState:WebXrRuntimeState={
  phase:'idle',referenceSpace:null,domOverlay:false,environmentBlendMode:null,frameCount:0,tracking:false,pose:null,
  scanPaused:false,originReset:false,spatialEpoch:0,spatialInterruption:null,recoveryTracking:false,recoveryState:undefined,independentFragment:false,wakeLockActive:false,wakeLockError:null,depthAvailable:false,depthUsage:null,depthDataFormat:null,
  depthType:null,depthWidth:null,depthHeight:null,depthFrameCount:0,sampledDepthFrames:0,pointCount:0,retainedPointCount:0,
  pointCloudVersion:0,keyframeCount:0,polishFrameCount:0,motionRejectedFrames:0,motionState:null,motionQuality:0,
  linearSpeedMetersPerSecond:0,angularSpeedRadiansPerSecond:0,linearAccelerationMetersPerSecond2:0,
  fusionCatchingUp:false,fusionLostFrames:0,coverageGuideActive:false,coverageGuideRenderPoints:0,coverageVisibleCells:0,coverageReadyCells:0,coverageTotalCells:0,
  coverageTargetIndependentViews:3,coverageAverageConfidence:0,coverageWeakPoints:0,coverageImprovingPoints:0,coverageStablePoints:0,
  coverageGuideError:null,manualPointCount:0,manualEdgeCount:0,manualPointError:null,manualPointErrorKey:null,performance:emptyXrPerformanceSnapshot,
  lightingEstimateAvailable:false,primaryLightIntensity:null,rgbGuidanceAvailable:false,rgbGuidanceWidth:null,rgbGuidanceHeight:null,
  visualEvidenceFrames:0,monocularPriorStatus:'disabled',depthError:null,error:null,
};

function clamp01(value:number):number{return Math.max(0,Math.min(1,value));}
function createWebGlContext():XrCompatibleGl|null{
  const canvas=document.createElement('canvas');
  const attributes:WebGLContextAttributes={alpha:true,antialias:false,depth:true,stencil:false,premultipliedAlpha:true,preserveDrawingBuffer:false};
  const gl2=canvas.getContext('webgl2',attributes);if(gl2!==null){WebGlStateTracker.of(gl2);return gl2 as XrCompatibleGl;}
  const gl=canvas.getContext('webgl',attributes);if(gl===null)return null;WebGlStateTracker.of(gl);return gl as XrCompatibleGl;
}
function releaseWebGlContext(context:XrCompatibleGl|null):void{context?.getExtension('WEBGL_lose_context')?.loseContext();}
function hasWebGl():boolean{const c=createWebGlContext();if(c===null)return false;releaseWebGlContext(c);return true;}
function probeTagReadbackMode():TagReadbackMode{
  let context:XrCompatibleGl|null=null;let capture:RawCameraGuidanceCapture|null=null;
  try{
    context=createWebGlContext();if(context===null)return'unavailable';
    capture=new RawCameraGuidanceCapture(context,1,1);
    return capture.tagReadbackMode;
  }catch{return'unavailable';}
  finally{try{capture?.dispose();}catch{/* capability probe is advisory */}try{releaseWebGlContext(context);}catch{/* capability probe is advisory */}}
}
function errorText(error:unknown):string{return error instanceof Error?error.message:String(error);}
function readDepthConfiguration(session:XrSessionLike):DepthConfiguration{
  try{const negotiated=deriveNegotiatedXrDepthCapability(session);return{...negotiated,enabled:negotiated.cpuDepth};}
  catch{return{enabled:false,active:false,usage:null,dataFormat:null,type:null,rawDepth:false,smoothDepth:false,cpuDepth:false,gpuDepth:false};}
}
function depthGeometry(depth:XrCpuDepthInformationLike,fallbackView:XrViewLike):DepthSampleView|null{
  if(depth.view!==undefined)return depth.view;
  if(depth.projectionMatrix!==undefined||depth.transform!==undefined){
    return depth.projectionMatrix!==undefined&&depth.transform!==undefined?{projectionMatrix:depth.projectionMatrix,transform:depth.transform}:null;
  }
  return fallbackView;
}
function validViewerPose(pose: XrViewerPoseLike | null): pose is XrViewerPoseLike {
  if (pose === null || pose.emulatedPosition === true || pose.views.length === 0) return false;
  return validTrackedTransform(pose.transform) &&
    pose.views.every(view => validTrackedTransform(view.transform) && validProjection(view.projectionMatrix));
}
function projectCameraPosition(pose:XrViewerPoseLike):readonly[number,number,number]{const p=pose.transform.position;return webXrLocalFloorToProject(p.x,p.y,p.z);}

/** Copy snapshot and manual positions once into reusable views for the GPU upload path. */
export function composeCoverageRenderSnapshot(coverage:LiveCoverageSnapshot,manualReferencePositions:Float32Array,reusable?:{positions:Float32Array;confidence:Float32Array}):CoverageRenderSnapshot{
  const coverageCount=Math.min(coverage.pointCount,Math.floor(coverage.positions.length/3),coverage.confidence.length);
  const manualCount=Math.floor(manualReferencePositions.length/3),pointCount=coverageCount+manualCount;
  let positions:Float32Array;let confidence:Float32Array;
  if(reusable===undefined){positions=new Float32Array(pointCount*3);confidence=new Float32Array(pointCount);}
  else{
    if(reusable.positions.length<pointCount*3){let capacity=Math.max(16,reusable.positions.length);while(capacity<pointCount*3)capacity=Math.max(pointCount*3,capacity*2);reusable.positions=new Float32Array(capacity);}
    if(reusable.confidence.length<pointCount){let capacity=Math.max(16,reusable.confidence.length);while(capacity<pointCount)capacity=Math.max(pointCount,capacity*2);reusable.confidence=new Float32Array(capacity);}
    positions=reusable.positions;confidence=reusable.confidence;
  }
  if(coverageCount>0){positions.set(coverage.positions.subarray(0,coverageCount*3),0);confidence.set(coverage.confidence.subarray(0,coverageCount),0);}
  if(manualCount>0){positions.set(manualReferencePositions.subarray(0,manualCount*3),coverageCount*3);confidence.fill(2,coverageCount,pointCount);}
  return{positions:positions.subarray(0,pointCount*3),confidence:confidence.subarray(0,pointCount),pointCount,manualPointCount:manualCount};
}

export async function probeWebXrCapabilities():Promise<WebXrCapabilities>{
  const xr=(navigator as NavigatorWithXr).xr;const xrApi=xr!==undefined;let immersiveAr=false;
  if(xrApi&&window.isSecureContext){try{immersiveAr=await xr.isSessionSupported('immersive-ar');}catch{immersiveAr=false;}}
  const [computeProfile,videoInputs]=await Promise.all([
    deviceComputeProfilePromise,
    probeVideoInputInventory(typeof navigator==='undefined'?undefined:navigator.mediaDevices),
  ]);
  const compute=summarizeComputeCapabilities(computeProfile);
  const rawXrRgbApi=Boolean((window as WindowWithXr).XRWebGLBinding);
  const tagReadbackMode=probeTagReadbackMode();
  clientDiagnostics.info('XR_TAG_READBACK_CAPABILITY',{tagReadbackMode});void clientDiagnostics.flush();
  return{
    secureContext:window.isSecureContext===true,cameraApi:rawXrRgbApi,rawXrRgbApi,tagReadbackMode,webGl:hasWebGl(),xrApi,immersiveAr,
    wakeLockApi:(navigator as NavigatorWithWakeLock).wakeLock!==undefined,
    videoInputEnumeration:videoInputs.enumerationAvailable,videoInputsEnumerated:videoInputs.enumerated,
    videoInputCount:videoInputs.videoInputCount,videoInputLabelsExposed:videoInputs.labelsExposed,
    hardwareDepthSensor:videoInputs.hardwareDepthSensor,...compute,
  };
}

/** Must be called from a trusted tap when acquiring a new immersive session. */
export function requestImmersiveAr(): Promise<XrSessionLike> {
  const xr = (navigator as NavigatorWithXr).xr;
  if (!window.isSecureContext) throw new Error('Trusted HTTPS is required for WebXR.');
  if (xr === undefined || (window as WindowWithXr).XRWebGLLayer === undefined) {
    throw new Error('WebXR is not available in this browser.');
  }
  const depthFormats=['luminance-alpha','unsigned-short','float32'];
  return xr.requestSession('immersive-ar',{
    optionalFeatures:['local-floor','dom-overlay','depth-sensing','light-estimation','camera-access','plane-detection','anchors'],domOverlay:{root:document.body},
    depthSensing:{usagePreference:['cpu-optimized','gpu-optimized'],dataFormatPreference:depthFormats,depthTypeRequest:['raw','smooth'],matchDepthView:true},
  });
}

export type LiveMeshMode='auto'|'on'|'off';

export class WebXrRuntime{
  private state:WebXrRuntimeState=initialRuntimeState;
  private listeners=new Set<RuntimeListener>();
  private session:XrSessionLike|null=null;private referenceSpace:XrReferenceSpaceLike|null=null;private gl:XrCompatibleGl|null=null;
  private lifecycleGeneration=0;private disposed=false;private disposePromise:Promise<void>|null=null;private detachPromise:Promise<void>|null=null;private attached=false;private profilerActivationToken:number|null=null;
  private sessionEndListener:(()=>void)|null=null;private sessionVisibilityListener:(()=>void)|null=null;
  private readonly sessionEndRequests=new WeakMap<object,Promise<void>>();
  private rafHandle:number|null=null;
  private layer:XrWebGlLayerLike|null=null;private coverageRenderer:LiveCoveragePointRenderer|null=null;private referenceRenderer:LiveCoveragePointRenderer|null=null;private referenceOverlay:ReferenceOverlay|null=null;private referenceOverlayDirty=false;private liveMeshMode:LiveMeshMode='auto';private liveMeshRenderer:LiveMeshRenderer|null=null;private liveMeshClient:LiveMeshClient|null=null;private liveMeshPending:{trianglesXr:Float32Array;triangleCount:number}|null=null;private liveMeshPendingBlocks:LiveMeshBlockResult|null=null;private liveMeshOff=false;private liveMeshLoggedActive=false;private liveMeshModeLogged=false;private readonly liveMeshStats=new LiveMeshStats((entry)=>clientDiagnostics.info(entry.event,entry.fields));private referenceMesh:ReferenceMeshOverlay|null=null;private referenceMeshDirty=false;private referenceMeshRenderer:LiveMeshRenderer|null=null;
  private cameraBinding:XrWebGlBindingLike|null=null;private cameraCapture:RawCameraGuidanceCapture|null=null;
  private tagCameraCapture:RawCameraGuidanceCapture|null=null;private tagCaptureEnabled=false;private tagGeometryLogged=false;private tagCaptureWidth=0;private tagCaptureHeight=0;private lastTagCaptureMs=Number.NEGATIVE_INFINITY;
  private tagFrameListeners=new Set<TagFrameListener>();
  private lightProbe:XrLightProbeLike|null=null;private wakeLock:WakeLockSentinelLike|null=null;
  private wakeLockReleaseListener:(()=>void)|null=null;private wakeLockRequest:{generation:number;promise:Promise<void>}|null=null;
  private readonly wakeLockReleases=new Set<Promise<void>>();
  private readonly frameFaultCounts=new Map<string,number>();private readonly loggedFrameFaults=new Set<string>();private frameFaultedGeneration:number|null=null;private fatalFrameTeardown=false;
  private contextCanvas:EventTarget|null=null;private contextLostListener:((event:Event)=>void)|null=null;private contextRestoredListener:(()=>void)|null=null;
  private finalSnapshot:ScanPointCloudSnapshot|null=null;
  private depthGateBlocked=false;private explicitStopRequested=false;private evidenceFrozen=false;private evidenceEpoch=0;private frozenVisualEvidenceFrames=0;private scanPaused=false;private originResetPaused=false;private spatialSuspicionPaused=false;private referenceSpaceResetCleanup:(()=>void)|null=null;private frameCount=0;private lastUiUpdateMs=0;
  private spatialEpoch = 0;
  private spatialInterruption: SpatialInterruption | null = null;
  private hasTrustedPose = false;
  private poseTrace = new XrPoseTrace();
  private readonly anchorFrame = new XrAnchorFrame<XrReferenceSpaceLike>();
  private referenceCoverageProgress: ReferenceCoverageProgress | null = null;
  private recoveryTracking=false;
  private sealedEpoch=0;
  private recoveryBusy=false;
  private independentFragment=false;
  private recoveryAnchorOffset:Float32Array|null=null;
  private fusionLostFrames=0;private lastCoverageGpuUploadMs=Number.NEGATIVE_INFINITY;
  private lastLightEstimateMs=Number.NEGATIVE_INFINITY;private lastClientTelemetryMs=Number.NEGATIVE_INFINITY;
  private lastRgbCaptureMs=Number.NEGATIVE_INFINITY;private lastVisualEvidenceMs=Number.NEGATIVE_INFINITY;private lastPlaneGuidanceMs=Number.NEGATIVE_INFINITY;
  private depthFrameCount=0;private sampledDepthFrames=0;private pointCloudVersion=0;private depthWidth:number|null=null;private depthHeight:number|null=null;
  private depthFailureReported=false;private depthReadyLogged=false;private depthEnabled=false;private depthSensingPausedByApp=false;private motionRejectedFrames=0;
  private motionState:FusionMotionState|'paused'|null=null;private motionQuality=0;private linearSpeedMetersPerSecond=0;
  private angularSpeedRadiansPerSecond=0;private linearAccelerationMetersPerSecond2=0;
  private coverageGuideActive=false;private coverageGuideRenderPoints=0;private coverageVisibleCells=0;private coverageReadyCells=0;
  private coverageTotalCells=0;private coverageTargetIndependentViews=3;private coverageAverageConfidence=0;
  private coverageWeakPoints=0;private coverageImprovingPoints=0;private coverageStablePoints=0;private coverageGuideError:string|null=null;
  private lightingEstimateAvailable=false;private primaryLightIntensity:number|null=null;
  private rgbGuidanceAvailable=false;private rgbGuidanceWidth:number|null=null;private rgbGuidanceHeight:number|null=null;
  private structuralGuideEnabled = false;
  private tagCaptureProfile: TagCaptureProfile | undefined;
  private readonly pointCloud:RuntimeFusion=new RuntimeFusion({onFrameDone:(changed)=>{if(changed>0)this.pointCloudVersion+=1;},onFailure:(reason)=>this.handleFusionFailure(reason),onRecovered:(report)=>this.handleFusionRecovery(report),onRequestTiming:(kind,workMs)=>{if(kind==='coverage')this.coverageWorkerMs=workMs;}});private readonly keyframeSelector=new WebXrFusionKeyframeSelector();
  private readonly manualPoints=new ManualControlPointStore();private readonly operatorEdges=new OperatorEdgeStore();
  private readonly coverageCompositionBuffers={positions:new Float32Array(0),confidence:new Float32Array(0)};
  /* How often the periodic live tasks run: their measured cost, the scheduler's sustained pressure and the fusion's backlog (adaptiveCadence.ts). */
  private readonly computeScheduler=liveComputeScheduler;
  private lastAcceptedDepthMs=Number.NEGATIVE_INFINITY;private lastRgbPose:Float32Array|null=null;
  /** The count of accepted depth frames when the points of the latest live mesh were asked for. */
  private liveMeshInputFrame=-1;
  private readonly meshCadence=new AdaptiveCadence(LIVE_MESH_CADENCE);private readonly coverageCadence=new AdaptiveCadence(COVERAGE_CADENCE);private readonly tagCadence=new AdaptiveCadence(TAG_CADENCE);
  private coverageWorkerMs=0;
  private readonly performanceProfiler=new XrPerformanceProfiler();private readonly latestProjectionMatrix=new Float32Array(16);
  private readonly latestWorldFromView=new Float32Array(16);private readonly rollTracker=new ContinuousRollTracker();private hasLatestProjection=false;

  attach():void{
    if(this.disposed||this.attached)return;
    this.attached=true;
    document.addEventListener('visibilitychange',this.handleDocumentVisibilityChange);
    this.profilerActivationToken=this.performanceProfiler.activate();
  }
  detach():Promise<void>{
    if(this.detachPromise!==null){
      if(!this.attached)return this.detachPromise;
      // A StrictMode replay can re-attach while the first cleanup is still
      // awaiting session or wake-lock completion. A later real unmount must
      // release that replay attachment too.
      this.attached=false;
      document.removeEventListener('visibilitychange',this.handleDocumentVisibilityChange);
      if(this.profilerActivationToken!==null)this.performanceProfiler.deactivate(this.profilerActivationToken);
      this.profilerActivationToken=null;
      this.lifecycleGeneration+=1;this.tagFrameListeners.clear();this.finalSnapshot=null;
      if(!this.disposed)this.state={...initialRuntimeState};
      const pending=this.detachPromise;
      let tracked:Promise<void>;
      tracked=Promise.all([pending,this.waitForWakeLockReleases()]).then(()=>undefined).finally(()=>{if(this.detachPromise===tracked)this.detachPromise=null;});
      this.detachPromise=tracked;
      return tracked;
    }
    if(!this.attached&&this.session===null&&this.gl===null)return Promise.resolve();
    if(this.attached){
      this.attached=false;
      document.removeEventListener('visibilitychange',this.handleDocumentVisibilityChange);
      if(this.profilerActivationToken!==null)this.performanceProfiler.deactivate(this.profilerActivationToken);
      this.profilerActivationToken=null;
    }
    this.lifecycleGeneration+=1;
    const session=this.session;
    this.tagFrameListeners.clear();this.finalSnapshot=null;
    this.cleanupRuntime();
    if(!this.disposed)this.state={...initialRuntimeState};
    const work=(async()=>{if(session!==null)await this.endObsoleteSession(session,true);await this.waitForWakeLockReleases();})();
    let tracked:Promise<void>;
    tracked=work.finally(()=>{if(this.detachPromise===tracked)this.detachPromise=null;});
    this.detachPromise=tracked;
    return tracked;
  }
  subscribe(listener:RuntimeListener):()=>void{if(this.disposed)return()=>undefined;this.listeners.add(listener);listener(this.state);return()=>this.listeners.delete(listener);}
  subscribeTagFrames(listener:TagFrameListener):()=>void{if(this.disposed)return()=>undefined;this.tagFrameListeners.add(listener);return()=>this.tagFrameListeners.delete(listener);}
  setTagCaptureEnabled(enabled:boolean):string|null{
    if(this.disposed)return enabled?'XR camera capture is unavailable for this session.':null;
    if(!enabled){this.tagCaptureEnabled=false;this.tagCameraCapture?.dispose();this.tagCameraCapture=null;this.lastTagCaptureMs=Number.NEGATIVE_INFINITY;return null;}
    if(this.state.phase!=='running'||this.evidenceFrozen||this.originResetPaused||this.spatialInterruption!==null||this.gl===null||this.cameraBinding===null)return'XR camera capture is unavailable for this session.';
    if(webGl2Context(this.gl)===null){clientDiagnostics.warn('XR_TAG_CAPTURE_REFUSED',{tagReadbackMode:'synchronous',width:TAG_CAPTURE_WIDTH,height:TAG_CAPTURE_HEIGHT,reason:'webgl1'});void clientDiagnostics.flush();return TAG_CAPTURE_READBACK_REQUIRED;}
    try{
      this.tagCameraCapture??=new RawCameraGuidanceCapture(this.gl, TAG_CAPTURE_WIDTH, TAG_CAPTURE_HEIGHT, this.tagCaptureProfile);
      if(!isTagReadbackPerformanceSafe(this.tagCameraCapture.tagReadbackMode)){
        const tagReadbackMode=this.tagCameraCapture.tagReadbackMode;this.tagCameraCapture.dispose();this.tagCameraCapture=null;
        clientDiagnostics.warn('XR_TAG_CAPTURE_REFUSED',{tagReadbackMode,width:TAG_CAPTURE_WIDTH,height:TAG_CAPTURE_HEIGHT,reason:'nonblocking-readback-unavailable'});void clientDiagnostics.flush();return TAG_CAPTURE_READBACK_REQUIRED;
      }
      this.tagCaptureEnabled=true;this.tagGeometryLogged=false;this.tagCaptureWidth=TAG_CAPTURE_WIDTH;this.tagCaptureHeight=TAG_CAPTURE_HEIGHT;this.lastTagCaptureMs=Number.NEGATIVE_INFINITY;
      clientDiagnostics.info('XR_TAG_CAPTURE_ENABLED',{tagReadbackMode:this.tagCameraCapture.tagReadbackMode,width:TAG_CAPTURE_WIDTH,height:TAG_CAPTURE_HEIGHT});void clientDiagnostics.flush();
      return null;
    }
    catch(error){this.tagCameraCapture?.dispose();this.tagCameraCapture=null;clientDiagnostics.warn('XR_TAG_CAPTURE_REFUSED',{tagReadbackMode:'unavailable',width:TAG_CAPTURE_WIDTH,height:TAG_CAPTURE_HEIGHT,reason:errorText(error)});void clientDiagnostics.flush();return`High-resolution tag capture unavailable: ${errorText(error)}`;}
  }
  getState():WebXrRuntimeState{return this.state;}
  getPointCloudSnapshot():ScanPointCloudSnapshot{
    if(this.spatialInterruption!==null||this.independentFragment)throw new Error('The interrupted capture is not a publishable scan.');
    const snapshot=this.finalSnapshot??(this.state.phase==='running'?this.createPointCloudSnapshot():null);
    if(snapshot===null)throw new Error('The scan snapshot is only available after Finish.');
    return snapshot;
  }
  getUnverifiedSnapshot(): ScanPointCloudSnapshot | null {
    return this.state.phase === 'ended' && (this.spatialInterruption !== null || this.independentFragment) ? this.finalSnapshot : null;
  }
  getRecoveryAnchorOffset():Float32Array|null{return this.recoveryAnchorOffset;}

  /** The prior snapshot is archived before intake opens. Only the current quarantine epoch can commit. */
  setSpatialSuspicion(paused: boolean): void {
    if (this.spatialSuspicionPaused === paused) return;
    this.spatialSuspicionPaused = paused;
    this.publish({ scanPaused: this.scanPaused || this.originResetPaused || this.spatialSuspicionPaused });
  }

  async resumeSpatialCapture(epoch:number,rawFromScan:Float32Array|null,
    archive:(snapshot:ScanPointCloudSnapshot,epoch:number,reason:SpatialInterruption)=>Promise<void>):Promise<boolean>{
    const session=this.session,reference=this.referenceSpace,reason=this.spatialInterruption;
    if(session===null||reference===null||reason===null||epoch!==this.spatialEpoch||!this.recoveryTracking||
        this.recoveryBusy||this.evidenceFrozen)return false;
    const space=rawFromScan===null?null:offsetXrSpace(reference,rawFromScan);
    if(rawFromScan!==null&&space===null)return false;
    const anchorAtProposal=rawFromScan===null?null:this.recoveryAnchorOffset;
    this.recoveryBusy=true;
    this.publish({recoveryState:'checking'});
    try{
      const lostBefore=this.fusionLostFrames;
      if(this.sampledDepthFrames>0){
        const snapshot=this.pointCloud.mode==='inline'?this.createPointCloudSnapshot():await this.takeFinalSnapshot();
        if(snapshot===null||lostBefore!==this.fusionLostFrames||session!==this.session||epoch!==this.spatialEpoch)return false;
        await archive(snapshot,this.sealedEpoch,reason);
      }
      if(session!==this.session||epoch!==this.spatialEpoch||!this.recoveryTracking||this.evidenceFrozen)return false;
      if(anchorAtProposal!==null&&(this.recoveryAnchorOffset===null||!spatialOffsetsAgree(anchorAtProposal,this.recoveryAnchorOffset))){
        this.blockSpatialEvidence('tracking-loss');
        return false;
      }
      if(rawFromScan===null){
        const depthEnabled=this.depthEnabled;
        this.anchorFrame.dispose();
        this.resetScanState();
        this.depthEnabled=depthEnabled;
        this.independentFragment=true;
        this.depthGateBlocked=false;
        this.setReferenceMesh(null);
        this.setReferenceOverlay(null);
      }else{
        this.spatialEpoch++;
        this.spatialInterruption=null;
        this.originResetPaused=false;
        this.spatialSuspicionPaused=false;
        this.keyframeSelector.reset(true);
        this.pointCloud.resumeSpatialEpoch();
      }
      if(rawFromScan!==null&&space!==null)this.anchorFrame.restartAt(rawFromScan,space);
      this.recoveryTracking=false;
      this.recoveryAnchorOffset=null;
      this.lastRgbPose=null;
      this.lastAcceptedDepthMs=Number.NEGATIVE_INFINITY;
      clientDiagnostics.info('XR_SPATIAL_ADMISSION_RESUMED',{epoch:this.spatialEpoch,independent:this.independentFragment});
      this.publish({spatialEpoch:this.spatialEpoch,evidenceSpatialEpoch:this.spatialEpoch,spatialInterruption:null,originReset:false,scanPaused:this.scanPaused,
        recoveryTracking:false,recoveryState:this.independentFragment?'independent':'resumed',independentFragment:this.independentFragment});
      return true;
    }finally{
      if(session===this.session){this.recoveryBusy=false;if(this.spatialInterruption!==null)this.publish({recoveryState:'recovering'});}
    }
  }
  getLifecycleGeneration():number{return this.lifecycleGeneration;}
  getLastManualPointId():number|null{return this.manualPoints.lastId;}
  /** The accumulated state lives in the fusion worker, so the live structural handoff is asked for, not read. */
  async requestStructuralWorkerSnapshot(){
    const epoch = this.spatialEpoch;
    const generation = this.lifecycleGeneration;
    if (this.spatialInterruption !== null) return EMPTY_STRUCTURAL_GUIDE;
    const result = await this.pointCloud.requestStructuralWorkerSnapshot();
    return epoch === this.spatialEpoch && generation === this.lifecycleGeneration ? result : EMPTY_STRUCTURAL_GUIDE;
  }
  async requestContinuationSample(maxPoints: number): Promise<Float32Array> {
    const epoch = this.spatialEpoch;
    const generation = this.lifecycleGeneration;
    if (this.spatialInterruption !== null) return new Float32Array();
    const result = await this.pointCloud.requestContinuationSample(maxPoints);
    return epoch === this.spatialEpoch && generation === this.lifecycleGeneration ? result : new Float32Array();
  }
  setStructuralGuideEnabled(enabled: boolean): void { this.structuralGuideEnabled = enabled; }
  setTagCaptureProfiling(enabled: boolean): void {
    this.tagCaptureProfile = enabled ? new TagCaptureProfile() : undefined;
  }
  async requestStructuralGuideSnapshot(){
    const epoch = this.spatialEpoch;
    const generation = this.lifecycleGeneration;
    if (this.spatialInterruption !== null) return EMPTY_STRUCTURAL_GUIDE;
    const result = await this.pointCloud.requestStructuralGuideSnapshot();
    return epoch === this.spatialEpoch && generation === this.lifecycleGeneration ? result : EMPTY_STRUCTURAL_GUIDE;
  }
  /** For synchronous pin previews: fresh when the fusion runs inline, otherwise the latest certified snapshot (at most about a second old). */
  getStructuralGuideSnapshot():StructuralGuideSnapshot{return this.spatialInterruption !== null ? EMPTY_STRUCTURAL_GUIDE : this.pointCloud.structuralGuideMirror()??EMPTY_STRUCTURAL_GUIDE;}
  getManualControlPoints():readonly ManualControlPoint[]{return this.manualPoints.snapshot();}
  getOperatorEdges():readonly OperatorEdge[]{return this.operatorEdges.snapshot();}
  projectProjectPointToNormalized(point:ProjectPoint):NormalizedProjection|null{return this.hasLatestProjection?projectProjectPointToScreen(point,this.latestProjectionMatrix,this.latestWorldFromView):null;}
  /** The viewer position of the latest rendered frame (WebXR local-floor metres), unlike the throttled state pose; null before the first frame. */
  getViewPositionXr():readonly[number,number,number]|null{return this.hasLatestProjection?[this.latestWorldFromView[12],this.latestWorldFromView[13],this.latestWorldFromView[14]]:null;}
  getViewRollRadians():number{return this.hasLatestProjection?this.rollTracker.getRollRadians():0;}

  addSuggestedManualPoint(position:ProjectPoint):{point:ManualControlPoint;created:boolean;snapped:boolean}|null{
    if(this.session===null||this.state.phase!=='running'||!this.hasLatestProjection||this.evidenceFrozen||this.originResetPaused||this.spatialSuspicionPaused||this.spatialInterruption!==null)return null;
    try{
      const stored=this.manualPoints.addOrSnap(position);this.lastCoverageGpuUploadMs=Number.NEGATIVE_INFINITY;this.publish({manualPointCount:this.manualPoints.size,manualPointError:null,manualPointErrorKey:null});return stored;
    }catch(error){
      if(error instanceof ManualPlacementRejectedError&&error.i18nKey!==undefined)this.publish({manualPointError:error.message,manualPointErrorKey:error.i18nKey});
      throw error;
    }
  }
  addOperatorEdge(start:ProjectPoint,end:ProjectPoint,confidence=1):OperatorEdge|null{
    if(this.session===null||this.state.phase!=='running'||!this.hasLatestProjection||this.evidenceFrozen||this.originResetPaused||this.spatialSuspicionPaused||this.spatialInterruption!==null)return null;const stored=this.operatorEdges.add(start,end,confidence);
    if(stored!==null)this.publish({manualEdgeCount:this.operatorEdges.size,manualPointError:null,manualPointErrorKey:null});
    else if(this.operatorEdges.lastAddRejectionReason==='capacity')this.publish({manualPointError:null,manualPointErrorKey:'xr.manual.edge_capacity_reached'});
    return stored;
  }

  /** Robust manual placement only. No screen coordinate is ever converted from one raw depth texel. */
  async queueManualPointAtNormalized(u:number,v:number,pointId:number|null=null):Promise<ManualControlPoint|null>{
    if(this.session===null||this.state.phase!=='running'||!this.hasLatestProjection||this.evidenceFrozen||this.originResetPaused||this.spatialSuspicionPaused||this.spatialInterruption!==null){this.publish({manualPointError:'Manual point can only be placed during an active AR scan.',manualPointErrorKey:null});return null;}
    const generation = this.lifecycleGeneration;
    const epoch = this.spatialEpoch;
    const session = this.session;
    const projection = this.hasLatestProjection ? this.latestProjectionMatrix.slice() : null;
    const worldFromView = this.latestWorldFromView.slice();
    const isCurrent = () => session === this.session && generation === this.lifecycleGeneration && epoch === this.spatialEpoch &&
      this.state.phase === 'running' && !this.evidenceFrozen && !this.originResetPaused && !this.spatialSuspicionPaused && this.spatialInterruption === null;
    try{
      const snapshot = await this.pointCloud.manualPlacementSnapshot();
      if (!isCurrent()) return null;
      const preview=previewManualPlacementFromStableSurface(clamp01(u),clamp01(v),snapshot??EMPTY_STRUCTURAL_GUIDE,
        point=>projection===null?null:projectProjectPointToScreen(point,projection,worldFromView));
      const resolution=preview.resolution;if(!resolution.accepted||resolution.position===null){this.publish({manualPointError:resolution.message,manualPointErrorKey:null});return null;}
      const stored=pointId===null?this.manualPoints.addOrSnap(resolution.position):this.manualPoints.update(pointId,resolution.position);
      if(stored===null){this.publish({manualPointError:'The selected manual point no longer exists.',manualPointErrorKey:null});return null;}
      this.lastCoverageGpuUploadMs=Number.NEGATIVE_INFINITY;this.publish({manualPointCount:this.manualPoints.size,manualPointError:null,manualPointErrorKey:null});
      clientDiagnostics.info(pointId===null?'XR_MANUAL_CERTIFIED_POINT_ADDED':'XR_MANUAL_CERTIFIED_POINT_MOVED',{id:stored.id,mode:resolution.mode,confidence:Number(resolution.confidence.toFixed(3)),x:Number(stored.position[0].toFixed(3)),y:Number(stored.position[1].toFixed(3)),z:Number(stored.position[2].toFixed(3))});
      return stored;
    }catch(error){
      if(isCurrent()){
        this.publish({manualPointError:errorText(error),manualPointErrorKey:error instanceof ManualPlacementRejectedError?error.i18nKey??null:null});
        clientDiagnostics.warn('XR_MANUAL_CERTIFIED_POINT_FAILED',error);
      }
      return null;
    }
  }
  undoLastManualPoint():void{if(this.evidenceFrozen||this.spatialInterruption!==null)return;const removed=this.manualPoints.removeLast();if(removed===null)return;this.lastCoverageGpuUploadMs=Number.NEGATIVE_INFINITY;this.publish({manualPointCount:this.manualPoints.size,manualPointError:null,manualPointErrorKey:null});clientDiagnostics.info('XR_MANUAL_POINT_UNDO',{id:removed.id,remaining:this.manualPoints.size});void clientDiagnostics.flush();}

  async start(preparedSession?: XrSessionLike):Promise<void>{
    if(this.disposed||!this.attached||this.detachPromise!==null||this.fatalFrameTeardown||this.session!==null||this.state.phase==='starting'){
      if(preparedSession!==undefined&&preparedSession!==this.session)await this.endObsoleteSession(preparedSession);
      return;
    }
    if(preparedSession===undefined){clientDiagnostics.info('XR_START_REQUEST');void clientDiagnostics.flush();}
    const generation=++this.lifecycleGeneration;
    const ownsAttempt=():boolean=>!this.disposed&&this.lifecycleGeneration===generation;
    const xr=(navigator as NavigatorWithXr).xr;const Layer=(window as WindowWithXr).XRWebGLLayer;
    let session:XrSessionLike|null=preparedSession ?? null;
    try{
      if(!window.isSecureContext)throw new Error('Trusted HTTPS is required for WebXR.');
      if(xr===undefined)throw new Error('WebXR is not available in this browser.');
      if(Layer===undefined)throw new Error('XRWebGLLayer is unavailable.');
      this.finalSnapshot=null;this.depthGateBlocked=false;this.resetScanState();this.publish({...initialRuntimeState,phase:'starting',spatialEpoch:this.spatialEpoch,
        evidenceSpatialEpoch:this.spatialEpoch,monocularPriorStatus:optionalMonocularPrior.status});
      if(!ownsAttempt()){if(session!==null)await this.endObsoleteSession(session);return;}
      session=preparedSession ?? await requestImmersiveAr();
      if(!ownsAttempt()){await this.endObsoleteSession(session);return;}
      this.attachSession(session,generation);
      const gl=createWebGlContext();if(gl===null)throw new Error('Unable to create WebGL for WebXR.');this.gl=gl;this.attachWebGlContextHandlers(gl,session,generation);
      await gl.makeXRCompatible?.();if(!ownsAttempt())return;
      const layer=new Layer(session,gl);this.layer=layer;await session.updateRenderState({baseLayer:layer});if(!ownsAttempt())return;
      let referenceSpaceType:'local-floor'|'local'='local-floor';let referenceSpace:XrReferenceSpaceLike;
      try{referenceSpace=await session.requestReferenceSpace('local-floor');if(!ownsAttempt())return;}
      catch(error){if(!ownsAttempt())return;referenceSpaceType='local';referenceSpace=await session.requestReferenceSpace('local');if(!ownsAttempt())return;}
      this.referenceSpace=referenceSpace;this.watchReferenceSpaceReset(referenceSpace,session,generation);
      try{this.coverageRenderer=new LiveCoveragePointRenderer(gl);}catch(error){this.coverageRenderer=null;this.coverageGuideError=`Coverage renderer unavailable: ${errorText(error)}`;}
      const Binding=(window as WindowWithXr).XRWebGLBinding;
      if(Binding!==undefined){try{this.cameraBinding=new Binding(session,gl);this.cameraCapture=new RawCameraGuidanceCapture(gl);}catch(error){this.cameraBinding=null;this.cameraCapture=null;clientDiagnostics.warn('XR_RAW_CAMERA_UNAVAILABLE',error);}}
      if(typeof session.requestLightProbe==='function'){try{const lightProbe=await session.requestLightProbe();if(!ownsAttempt())return;this.lightProbe=lightProbe;}catch{if(!ownsAttempt())return;this.lightProbe=null;}}
      if(!ownsAttempt())return;
      document.documentElement.classList.add('xr-session-active');
      if(session.environmentBlendMode==='alpha-blend'||session.environmentBlendMode==='additive')document.documentElement.classList.add('xr-passthrough-active');
      const depthConfiguration=readDepthConfiguration(session);this.depthEnabled=depthConfiguration.enabled;void this.acquireWakeLock(generation);
      this.publish({phase:'running',referenceSpace:referenceSpaceType,domOverlay:session.domOverlayState!=null,environmentBlendMode:session.environmentBlendMode??null,
        depthAvailable:depthConfiguration.enabled,depthUsage:depthConfiguration.usage,depthDataFormat:depthConfiguration.dataFormat,depthType:depthConfiguration.type,
        coverageGuideError:this.coverageGuideError,wakeLockActive:this.wakeLock!==null&&!this.wakeLock.released,monocularPriorStatus:optionalMonocularPrior.status,
        depthError:depthConfiguration.enabled?null:depthConfiguration.gpuDepth?'WebXR negotiated GPU-optimized depth, but metric surfel fusion currently requires CPU depth access.':'WebXR tracking is running, but CPU depth was not enabled.',error:null});
      clientDiagnostics.info('XR_SESSION_RUNNING',{referenceSpace:referenceSpaceType,domOverlay:session.domOverlayState!=null,environmentBlendMode:session.environmentBlendMode??null,depthEnabled:depthConfiguration.enabled,depthActive:depthConfiguration.active,depthUsage:depthConfiguration.usage,depthFormat:depthConfiguration.dataFormat,depthType:depthConfiguration.type,rawDepth:depthConfiguration.rawDepth,smoothDepth:depthConfiguration.smoothDepth,cpuDepth:depthConfiguration.cpuDepth,gpuDepth:depthConfiguration.gpuDepth,cameraAccessRequested:true,rawXrRgbApi:Binding!==undefined,planeDetectionRequested:true,rgbReadback:this.cameraCapture?.usesNonBlockingReadback?'pbo-fence':'sync-or-unavailable',monocularPriorStatus:optionalMonocularPrior.status});
      if(!ownsAttempt())return;void clientDiagnostics.flush();this.rafHandle=session.requestAnimationFrame(this.handleFrame);
    }catch(error){
      if(!ownsAttempt())return;
      const failedSession=session;this.cleanupRuntime();if(failedSession!==null)await this.endObsoleteSession(failedSession,true);await this.waitForWakeLockReleases();
      const message=errorText(error);clientDiagnostics.error('XR_START_FAILED',message);void clientDiagnostics.flush();
      if(this.disposed)return;
      this.publish({phase:'error',referenceSpace:null,domOverlay:false,environmentBlendMode:null,tracking:false,pose:null,scanPaused:false,depthAvailable:false,monocularPriorStatus:optionalMonocularPrior.status,error:message});
    }
  }

  private frozenFusionLostFrames = 0;
  private finishingGeneration: number | null = null;

  freezeCaptureForFinish(): void {
    if (this.session === null || this.disposed || this.evidenceFrozen) return;
    this.evidenceFrozen = true;
    this.frozenVisualEvidenceFrames = getVisualEvidenceFrameCount();
    this.frozenFusionLostFrames = this.fusionLostFrames;
    this.tagCaptureEnabled = false;
  }

  /**
   * Finish transaction ownership: one transaction id per Finish. The prepare hook runs after the accepted final snapshot exists and BEFORE any
   * destructive XR teardown, so the owner can persist a recoverable finalization record while every source of truth is still alive.
   */
  private finishTransactionId:string|null=null;
  private finishPrepareHook:((snapshot:ScanPointCloudSnapshot,transactionId:string)=>Promise<void>)|null=null;
  setFinishPrepareHook(hook:((snapshot:ScanPointCloudSnapshot,transactionId:string)=>Promise<void>)|null):void{this.finishPrepareHook=hook;}
  getFinishTransactionId():string|null{return this.finishTransactionId;}
  private lastFinishTransactionId:string|null=null;
  getLastFinishTransactionId():string|null{return this.finishTransactionId??this.lastFinishTransactionId;}
  private diagnosticsIntent:string|null=null;
  setDiagnosticsIntent(intent:string|null):void{this.diagnosticsIntent=intent;}
  private stopResourceSampler:(()=>void)|null=null;
  private finishEvent(name:string,extra:Record<string,unknown>={}):void{
    clientDiagnostics.crumb(name,{transactionId:this.finishTransactionId,pageInstanceId:clientDiagnostics.pageInstanceId(),scanIntent:this.diagnosticsIntent,lifecycleGeneration:this.lifecycleGeneration,
      spatialEpoch:this.spatialEpoch,evidenceEpoch:this.evidenceEpoch,monotonicMs:Math.round(performance.now()),...extra});
  }
  private async runFinishPrepareHook(snapshot:ScanPointCloudSnapshot,transactionId:string):Promise<void>{
    const hook=this.finishPrepareHook;if(hook===null)return;
    this.finishEvent('XR_FINAL_CHECKPOINT_START',{stablePoints:snapshot.pointCount});
    let timer:ReturnType<typeof setTimeout>|undefined;
    try{
      await Promise.race([hook(snapshot,transactionId),new Promise<never>((_,reject)=>{timer=setTimeout(()=>reject(new Error('final checkpoint timeout')),FINISH_PREPARE_TIMEOUT_MS);})]);
      this.finishEvent('XR_FINAL_CHECKPOINT_COMMITTED',{stablePoints:snapshot.pointCount});
    }catch(error){
      /* A failed durable write must not trap the operator in a running session; the periodic checkpoint remains the fallback. */
      clientDiagnostics.warn('XR_FINAL_CHECKPOINT_FAILED',{transactionId,error:errorText(error)});
    }finally{if(timer!==undefined)clearTimeout(timer);}
    void clientDiagnostics.flush();
  }
  async stop():Promise<void>{
    const session=this.session;const generation=this.lifecycleGeneration;
    if(session===null||this.state.phase==='stopping'||this.disposed||this.recoveryBusy||this.finishingGeneration===generation)return;
    this.finishingGeneration = generation;
    this.finishTransactionId=`fin-${Date.now().toString(36)}-${generation}`;
    this.finishEvent('XR_FINISH_CLICK');this.finishEvent('XR_FINISH_TRANSACTION_START');
    this.freezeCaptureForFinish();
    const ownsFinish = () => this.session === session && this.lifecycleGeneration === generation && !this.disposed;
    try {
      const snapshot=this.finalSnapshot??(this.pointCloud.mode==='inline'?this.createPointCloudSnapshot():await this.takeFinalSnapshot());
      if(!ownsFinish())return;
      if (this.fusionLostFrames > this.frozenFusionLostFrames) {
        this.finalSnapshot = null;
        this.handleFatalFrameFault(session, generation, 'The depth worker lost accepted frames while finishing the scan.', 'depth-finalization-loss');
        return;
      }
      this.finalSnapshot=snapshot;
      if(snapshot!==null){
        this.finishEvent('XR_FINAL_SNAPSHOT_READY',{stablePoints:snapshot.pointCount,tentativePoints:snapshot.tentativePointCount});
        await this.runFinishPrepareHook(snapshot,this.finishTransactionId);
        if(!ownsFinish())return;
      }
      if(snapshot===null){this.evidenceFrozen=false;if(this.spatialInterruption===null)this.pointCloud.client.resumeIntake();this.publish({error:'The scan could not be finished: the depth fusion did not answer. Nothing was saved; the scan is still running.'});return;}
      this.explicitStopRequested=true;
      clientDiagnostics.info('XR_FINISH_REQUEST',{evidenceEpoch:this.evidenceEpoch,depthFrames:snapshot.depthFrameCount,integratedFrames:snapshot.sampledDepthFrames,stablePoints:snapshot.pointCount,retainedPoints:snapshot.rawPointCount,keyframes:snapshot.integrationKeyframes,polishFrames:snapshot.polishFrames,manualPoints:snapshot.manualControlPoints.length,operatorEdges:snapshot.operatorEdges.length,visualEvidenceFrames:this.frozenVisualEvidenceFrames});void clientDiagnostics.flush();this.publish({phase:'stopping',error:null});
      try{this.finishEvent('XR_END_REQUESTED');await this.requestSessionEnd(session);if(ownsFinish()){this.finishEvent('XR_END_EVENT');this.handleSessionEnd(session,generation);}await this.waitForWakeLockReleases();}
      catch(error){if(!ownsFinish())return;this.explicitStopRequested=false;this.publish({phase:'running',error:errorText(error)});}
    } finally {
      if (this.finishingGeneration === generation) this.finishingGeneration = null;
      if (this.finishTransactionId!==null) { this.finishEvent('XR_FINISH_TRANSACTION_COMPLETE'); this.lastFinishTransactionId=this.finishTransactionId; this.finishTransactionId=null; }
    }
  }

  discardUnstableCapture(): void {
    if (this.session === null) return;
    this.explicitStopRequested = false;
    this.evidenceFrozen = true;
    this.finalSnapshot = null;
    this.handleFatalFrameFault(this.session, this.lifecycleGeneration, 'Inconsistent spatial evidence. Scan discarded.', 'spatial-integrity');
  }

  quarantineSpatialVeto(): void {
    if (this.session === null) return;
    this.spatialSuspicionPaused = false;
    this.recordFrameFault('spatial-integrity','Inconsistent spatial evidence. Capture quarantined.');
    this.blockSpatialEvidence('spatial-veto');
  }

  private blockSpatialEvidence(reason: SpatialInterruption): void {
    if(this.spatialInterruption!==null){
      const escalated=reason==='spatial-veto'&&this.spatialInterruption!==reason;
      if(!this.recoveryTracking&&!escalated)return;
      if(escalated)this.spatialInterruption=reason;
      this.recoveryTracking=false;
      this.recoveryAnchorOffset=null;
      this.spatialEpoch++;
      this.publish({spatialEpoch:this.spatialEpoch,spatialInterruption:this.spatialInterruption,recoveryTracking:false});
      return;
    }
    this.poseTrace.begin(reason,this.frameCount);
    this.spatialInterruption = reason;
    this.sealedEpoch=this.spatialEpoch;
    this.spatialEpoch += 1;
    this.pointCloud.sealSpatialEpoch();
    this.recoveryTracking=false;
    this.hasLatestProjection = false;
    this.disposeLiveMesh();
    resetLatestProjectionMatrices();
    resetXrPlaneGuidanceRegistry();
    releaseXrGuidanceRegistryWorkers();
    optionalMonocularPrior.reset();
    this.rgbGuidanceAvailable = false;
    clientDiagnostics.warn('XR_SPATIAL_ADMISSION_CLOSED',{reason,epoch:this.spatialEpoch,frame:this.frameCount,acceptedDepth:this.sampledDepthFrames});
    this.publish({spatialEpoch:this.spatialEpoch,spatialInterruption:reason,recoveryTracking:false,recoveryState:'recovering',tracking:false,pose:null,scanPaused:true,
      motionState:'paused',rgbGuidanceAvailable:false});
  }

  dispose():Promise<void>{
    if(this.disposePromise!==null)return this.disposePromise;
    this.disposed=true;this.lifecycleGeneration+=1;
    this.disposePromise=(async()=>{await this.detach();this.pointCloud.dispose();this.listeners.clear();})();
    return this.disposePromise;
  }
  private publish(patch:Partial<WebXrRuntimeState>):void{this.state={...this.state,...patch};for(const listener of this.listeners)listener(this.state);}

  private recordFrameFault(faultClass:string,error:unknown):number{
    const count=(this.frameFaultCounts.get(faultClass)??0)+1;this.frameFaultCounts.set(faultClass,count);
    if(!this.loggedFrameFaults.has(faultClass)){
      this.loggedFrameFaults.add(faultClass);
      clientDiagnostics.warn('XR_FRAME_FAULT',{faultClass,generation:this.lifecycleGeneration,count,message:errorText(error)});
      void clientDiagnostics.flush();
    }
    return count;
  }

  private disableCoverageGuide(error:unknown):void{
    const faultClass='coverage-render';this.recordFrameFault(faultClass,error);
    try{this.coverageRenderer?.dispose();}catch{/* a failed optional renderer is already unusable */}
    this.coverageRenderer=null;this.coverageGuideActive=false;this.coverageGuideRenderPoints=0;
    this.coverageGuideError=`Coverage guide disabled: ${errorText(error)}`;
    this.publish({coverageGuideActive:false,coverageGuideRenderPoints:0,coverageGuideError:this.coverageGuideError});
  }

  private disableCameraGuidance(kind:'rgb'|'tag',error:unknown,faultClass:string):void{
    this.recordFrameFault(faultClass,error);
    const capture=kind==='rgb'?this.cameraCapture:this.tagCameraCapture;
    if(kind==='rgb'){
      this.cameraCapture=null;setLatestRgbGuidance(null);this.rgbGuidanceAvailable=false;this.rgbGuidanceWidth=null;this.rgbGuidanceHeight=null;
    }else{this.tagCameraCapture=null;this.tagCaptureEnabled=false;this.lastTagCaptureMs=Number.NEGATIVE_INFINITY;}
    try{capture?.dispose();}catch{/* optional camera resources may already be invalid */}
    this.coverageGuideError=`${kind==='rgb'?'RGB':'Tag'} camera guidance disabled: ${errorText(error)}`;
    this.publish({coverageGuideError:this.coverageGuideError,rgbGuidanceAvailable:this.rgbGuidanceAvailable,rgbGuidanceWidth:this.rgbGuidanceWidth,rgbGuidanceHeight:this.rgbGuidanceHeight});
  }

  private handleFatalFrameFault(session:XrSessionLike,generation:number,error:unknown,faultClass:string):void{
    if(this.disposed||this.session!==session||this.lifecycleGeneration!==generation||this.frameFaultedGeneration===generation)return;
    this.frameFaultedGeneration=generation;this.recordFrameFault(faultClass,error);this.fatalFrameTeardown=true;
    const message=`XR frame failed (${faultClass}): ${errorText(error)}`;
    try{this.publish({phase:'stopping',tracking:false,pose:null,scanPaused:false,error:null});}catch{/* continue deterministic teardown if a subscriber fails */}
    this.cleanupRuntime();
    const teardownGeneration=this.lifecycleGeneration;
    void (async()=>{
      try{await this.endObsoleteSession(session,true);await this.waitForWakeLockReleases();}
      finally{
        this.fatalFrameTeardown=false;
        if(!this.disposed&&this.lifecycleGeneration===teardownGeneration){
          try{this.publish({phase:'error',referenceSpace:null,domOverlay:false,environmentBlendMode:null,tracking:false,pose:null,scanPaused:false,wakeLockActive:false,depthAvailable:false,error:message});}
          catch{/* terminal state is already stored before listeners are called */}
        }
      }
    })();
  }

  private attachWebGlContextHandlers(gl:XrCompatibleGl,session:XrSessionLike,generation:number):void{
    const canvas=gl.canvas as unknown as EventTarget|null;
    if(canvas===null||typeof canvas.addEventListener!=='function')return;
    const onLost=(event:Event):void=>{
      // A lost XR context invalidates the renderer and readback resources, so this session is torn down as fatal.
      event.preventDefault();
      clientDiagnostics.error('XR_WEBGL_CONTEXT_LOST',{current:this.gl===gl&&this.session===session&&this.lifecycleGeneration===generation,generation,frameCount:this.frameCount,transactionId:this.finishTransactionId,pageInstanceId:clientDiagnostics.pageInstanceId()});void clientDiagnostics.flush();
      if(this.gl!==gl||this.session!==session||this.lifecycleGeneration!==generation)return;
      this.handleFatalFrameFault(session,generation,new Error('WebGL context was lost.'),'webgl-context-lost');
    };
    const onRestored=():void=>{
      clientDiagnostics.warn('XR_WEBGL_CONTEXT_RESTORED',{generation,current:this.gl===gl});
      // Context restoration after fatal teardown is intentionally ignored. The
      // XR session and its GL resources have already been released.
      if(this.gl!==gl||this.session!==session||this.lifecycleGeneration!==generation)return;
    };
    this.contextCanvas=canvas;this.contextLostListener=onLost;this.contextRestoredListener=onRestored;
    canvas.addEventListener('webglcontextlost',onLost);canvas.addEventListener('webglcontextrestored',onRestored);
  }

  private detachWebGlContextHandlers():void{
    if(this.contextCanvas!==null){
      try{if(this.contextLostListener!==null)this.contextCanvas.removeEventListener('webglcontextlost',this.contextLostListener);}catch{/* continue teardown */}
      try{if(this.contextRestoredListener!==null)this.contextCanvas.removeEventListener('webglcontextrestored',this.contextRestoredListener);}catch{/* continue teardown */}
    }
    this.contextCanvas=null;this.contextLostListener=null;this.contextRestoredListener=null;
  }

  private resetScanState():void{
    this.poseTrace.flush();
    this.recoveryTracking=false;this.recoveryBusy=false;this.independentFragment=false;this.recoveryAnchorOffset=null;
    this.spatialEpoch += 1;this.spatialInterruption=null;this.hasTrustedPose=false;this.poseTrace=new XrPoseTrace();
    this.finalSnapshot=null;this.evidenceEpoch+=1;this.evidenceFrozen=false;this.frozenVisualEvidenceFrames=0;this.frameFaultCounts.clear();this.loggedFrameFaults.clear();this.frameFaultedGeneration=null;this.pointCloud.reset();this.keyframeSelector.reset();this.manualPoints.reset();this.operatorEdges.reset();this.performanceProfiler.reset();this.meshCadence.reset();this.coverageCadence.reset();this.tagCadence.reset();this.coverageWorkerMs=0;resetXrGuidanceRegistry();resetXrPlaneGuidanceRegistry();resetLatestProjectionMatrices();
    this.hasLatestProjection=false;this.rollTracker.reset();this.explicitStopRequested=false;this.scanPaused=false;this.originResetPaused=false;this.spatialSuspicionPaused=false;this.depthSensingPausedByApp=false;this.frameCount=0;this.lastUiUpdateMs=0;this.fusionLostFrames=0;
    this.lastCoverageGpuUploadMs=Number.NEGATIVE_INFINITY;this.lastLightEstimateMs=Number.NEGATIVE_INFINITY;this.lastClientTelemetryMs=Number.NEGATIVE_INFINITY;
    this.lastAcceptedDepthMs=Number.NEGATIVE_INFINITY;this.lastRgbPose=null;this.lastRgbCaptureMs=Number.NEGATIVE_INFINITY;this.lastVisualEvidenceMs=Number.NEGATIVE_INFINITY;this.lastPlaneGuidanceMs=Number.NEGATIVE_INFINITY;this.depthFrameCount=0;this.sampledDepthFrames=0;this.pointCloudVersion=0;
    this.depthWidth=null;this.depthHeight=null;this.depthFailureReported=false;this.depthReadyLogged=false;this.depthEnabled=false;this.motionRejectedFrames=0;this.motionState=null;
    this.motionQuality=0;this.linearSpeedMetersPerSecond=0;this.angularSpeedRadiansPerSecond=0;this.linearAccelerationMetersPerSecond2=0;
    this.coverageGuideActive=false;this.coverageGuideRenderPoints=0;this.coverageVisibleCells=0;this.coverageReadyCells=0;this.coverageTotalCells=0;
    this.coverageTargetIndependentViews=3;this.coverageAverageConfidence=0;this.coverageWeakPoints=0;this.coverageImprovingPoints=0;this.coverageStablePoints=0;this.coverageGuideError=null;
    this.lightProbe=null;this.lightingEstimateAvailable=false;this.primaryLightIntensity=null;this.rgbGuidanceAvailable=false;this.rgbGuidanceWidth=null;this.rgbGuidanceHeight=null;
  }

  private cleanupRuntime():void{
    const finishTx=this.finishTransactionId!==null;
    if(finishTx)this.finishEvent('XR_CLEANUP_START');
    try{this.cleanupRuntimeResources();}finally{if(finishTx)this.finishEvent('XR_CLEANUP_COMPLETE');}
  }
  /** One teardown step: its start and its outcome are delivered separately, so a renderer lost inside it names the culprit. */
  private cleanupStep(resource:string,action:()=>void):void{
    const started=performance.now();
    clientDiagnostics.crumb('XR_CLEANUP_RESOURCE',{resource,phase:'start',transactionId:this.finishTransactionId,pageInstanceId:clientDiagnostics.pageInstanceId(),generation:this.lifecycleGeneration,monotonicMs:Math.round(started)});
    try{action();clientDiagnostics.crumb('XR_CLEANUP_RESOURCE',{resource,phase:'done',ms:Math.round(performance.now()-started),transactionId:this.finishTransactionId,generation:this.lifecycleGeneration});}
    catch(error){clientDiagnostics.warn('XR_CLEANUP_RESOURCE',{resource,phase:'failed',ms:Math.round(performance.now()-started),error:errorText(error),transactionId:this.finishTransactionId,generation:this.lifecycleGeneration});}
  }
  private cleanupRuntimeResources():void{
    const alreadyReleased=this.gl===null&&this.session===null;
    if(alreadyReleased)clientDiagnostics.warn('XR_CLEANUP_DOUBLE',{transactionId:this.finishTransactionId,generation:this.lifecycleGeneration});
    this.stopResourceSampler?.();this.stopResourceSampler=null;
    this.cleanupStep('pose_trace',()=>this.poseTrace.flush());
    /* The session is already over here: its anchors go with it. XRAnchor.delete() now would crash the renderer (phone run 2026-12-05_113652). */
    this.cleanupStep('anchor_frame',()=>this.anchorFrame.dispose({sessionEnded:true}));
    this.lifecycleGeneration+=1;
    this.cleanupStep('session_listeners',()=>{this.detachSessionListeners(this.session);this.unwatchReferenceSpaceReset();});
    this.originResetPaused=false;this.spatialSuspicionPaused=false;
    this.cleanupStep('animation_frame',()=>{if(this.session!==null&&this.rafHandle!==null){try{this.session.cancelAnimationFrame?.(this.rafHandle);}catch{/* session ended */}}this.rafHandle=null;});
    this.cleanupStep('webgl_context_handlers',()=>{this.detachWebGlContextHandlers();try{document.documentElement.classList.remove('xr-session-active','xr-passthrough-active');}catch{/* document is already tearing down */}});
    this.cleanupStep('coverage_renderer',()=>{try{this.coverageRenderer?.dispose();}catch{/* continue releasing the remaining XR resources */}this.coverageRenderer=null;});
    this.cleanupStep('reference_renderer',()=>{try{this.referenceRenderer?.dispose();}catch{/* continue releasing the remaining XR resources */}this.referenceRenderer=null;this.referenceOverlay=null;this.referenceOverlayDirty=false;this.referenceCoverageProgress=null;});
    this.cleanupStep('live_mesh',()=>{this.disposeLiveMesh();this.liveMeshOff=false;});
    this.cleanupStep('fusion_worker',()=>this.pointCloud.park());
    this.cleanupStep('reference_mesh',()=>{try{this.referenceMeshRenderer?.dispose();}catch{/* continue releasing the remaining XR resources */}this.referenceMeshRenderer=null;this.referenceMesh=null;this.referenceMeshDirty=false;});
    this.cleanupStep('camera_capture',()=>{try{this.cameraCapture?.dispose();}catch{/* continue releasing the remaining XR resources */}this.cameraCapture=null;});
    this.cleanupStep('tag_camera_capture',()=>{try{this.tagCameraCapture?.dispose();}catch{/* continue releasing the remaining XR resources */}this.tagCameraCapture=null;});
    this.tagCaptureEnabled=false;this.lastTagCaptureMs=Number.NEGATIVE_INFINITY;this.cameraBinding=null;
    this.cleanupStep('guidance_registries',()=>{setLatestRgbGuidance(null);resetXrPlaneGuidanceRegistry();resetLatestProjectionMatrices();this.lightProbe=null;});
    this.cleanupStep('wake_lock',()=>{void this.releaseWakeLock();});
    this.cleanupStep('webgl_context',()=>{try{releaseWebGlContext(this.gl);clientDiagnostics.info('XR_WEBGL_CONTEXT_RELEASED',{generation:this.lifecycleGeneration});}catch{/* context loss can make WEBGL_lose_context unavailable */}});
    this.session=null;this.referenceSpace=null;this.gl=null;this.layer=null;
    this.scanPaused=false;this.depthEnabled=false;this.depthSensingPausedByApp=false;this.coverageGuideActive=false;this.coverageGuideRenderPoints=0;this.rgbGuidanceAvailable=false;
  }

  /*
   * A reset moves the tracking origin: points, tags and voxels collected before it and the ones after it use different coordinate frames (issue #36).
   * The event transform is not used to re-base anything: the scan fails closed instead. Depth, tag, visual and RGB evidence stop, the operator is told,
   * and Finish keeps what was scanned before the reset. A reset of a stale session or reference space is ignored.
   */
  private watchReferenceSpaceReset(referenceSpace:XrReferenceSpaceLike,session:XrSessionLike,generation:number):void{
    this.unwatchReferenceSpaceReset();
    if(typeof referenceSpace.addEventListener!=='function')return;
    const onReset=(event:XrReferenceSpaceResetEventLike):void=>{
      if(this.session!==session||this.referenceSpace!==referenceSpace||this.lifecycleGeneration!==generation||
          (this.originResetPaused&&!this.recoveryTracking))return;
      this.originResetPaused=true;
      const resetMatrix=event?.transform?.matrix;
      clientDiagnostics.warn('XR_REFERENCE_SPACE_RESET',{transformAvailable:event?.transform!==undefined&&event.transform!==null,
        transformValid:resetMatrix!==undefined&&validRigidMatrix(resetMatrix),
        matrix:resetMatrix?.length===16?Array.from(resetMatrix):null,
        frameCount:this.frameCount,depthFrames:this.depthFrameCount,evidenceEpoch:this.evidenceEpoch,action:'evidence_paused'});
      void clientDiagnostics.flush();
      this.blockSpatialEvidence('reference-reset');
      this.publish({originReset:true,scanPaused:true,motionState:'paused'});
    };
    referenceSpace.addEventListener('reset',onReset);
    this.referenceSpaceResetCleanup=():void=>{try{referenceSpace.removeEventListener?.('reset',onReset);}catch{/* the space is already gone */}};
  }

  private unwatchReferenceSpaceReset():void{const cleanup=this.referenceSpaceResetCleanup;this.referenceSpaceResetCleanup=null;cleanup?.();}

  private attachSession(session:XrSessionLike,generation:number):void{
    this.session=session;const onEnd=():void=>this.handleSessionEnd(session,generation);const onVisibility=():void=>this.handleSessionVisibilityChange(session,generation);
    this.sessionEndListener=onEnd;this.sessionVisibilityListener=onVisibility;session.addEventListener('end',onEnd);session.addEventListener('visibilitychange',onVisibility);
    this.stopResourceSampler?.();
    ledgerGl('contextsLive',1);
    this.stopResourceSampler=startResourceSampler(()=>{
      ledgerTypedArray('fusion_points_estimate',this.pointCloud.pointCount*16);
      return{generation,phase:this.state.phase,frameCount:this.frameCount,depthFrames:this.depthFrameCount,integratedFrames:this.sampledDepthFrames,
        stablePoints:this.pointCloud.promotedCount,retainedPoints:this.pointCloud.pointCount,transactionId:this.finishTransactionId,
        pageInstanceId:clientDiagnostics.pageInstanceId(),scanIntent:this.diagnosticsIntent};
    });
  }

  private detachSessionListeners(session:XrSessionLike|null):void{
    if(session!==null){try{if(this.sessionEndListener!==null)session.removeEventListener('end',this.sessionEndListener);}catch{/* continue teardown */}try{if(this.sessionVisibilityListener!==null)session.removeEventListener('visibilitychange',this.sessionVisibilityListener);}catch{/* continue teardown */}}
    this.sessionEndListener=null;this.sessionVisibilityListener=null;
  }

  private async endObsoleteSession(session:XrSessionLike,retryOnce=false):Promise<void>{
    try{await this.requestSessionEnd(session);}catch{
      if(retryOnce){try{await this.requestSessionEnd(session);}catch{/* best-effort cleanup of an unowned browser session */}}
    }
  }

  private requestSessionEnd(session:XrSessionLike):Promise<void>{
    const existing=this.sessionEndRequests.get(session);if(existing!==undefined)return existing;
    let request:Promise<void>;
    try{request=Promise.resolve(session.end());}catch(error){return Promise.reject(error);}
    const tracked=request.catch((error:unknown)=>{if(this.sessionEndRequests.get(session)===tracked)this.sessionEndRequests.delete(session);throw error;});
    this.sessionEndRequests.set(session,tracked);return tracked;
  }

  /** Synchronous only while the fusion runs inline; with the worker the snapshot comes from {@link takeFinalSnapshot}. */
  private createPointCloudSnapshot():ScanPointCloudSnapshot|null{
    const base=this.pointCloud.inlineSnapshot(this.depthFrameCount,this.sampledDepthFrames);
    return base===null?null:this.withAnnotations(base);
  }
  private withAnnotations(base:DepthScanPointCloudSnapshot):ScanPointCloudSnapshot{return{...base,manualControlPoints:this.manualPoints.snapshot(),operatorEdges:this.operatorEdges.snapshot()};}
  /** Finish: no more frames, the accepted ones are finished (bounded), then the snapshot of the worker-owned state; null when that could not be had. */
  private async takeFinalSnapshot():Promise<ScanPointCloudSnapshot|null>{
    const epoch = this.evidenceEpoch;
    clientDiagnostics.beginOperation('xr_finish_drain', { epoch });
    try{
      const result=await this.pointCloud.finish(this.depthFrameCount,this.sampledDepthFrames);
      if (epoch !== this.evidenceEpoch) { clientDiagnostics.endOperation('xr_finish_drain', 'CANCELLED', { epoch }); return null; }
      clientDiagnostics.info('XR_FUSION_FINISH_DRAIN',{drained:result.drained,outstandingFrames:result.outstandingFrames,outstandingKeyframes:result.outstandingKeyframes,mode:this.pointCloud.mode,droppedKeyframes:this.pointCloud.client.counters.droppedKeyframes,droppedOptional:this.pointCloud.client.counters.droppedOptional});
      clientDiagnostics.endOperation('xr_finish_drain', 'COMPLETE', { stablePoints: result.snapshot.pointCount });
      return this.withAnnotations(result.snapshot);
    }catch(error){clientDiagnostics.endOperation('xr_finish_drain', 'FAILED', { error: errorText(error) });clientDiagnostics.error('XR_FUSION_FINISH_FAILED',errorText(error));return null;}
  }
  async takeCheckpointSnapshot():Promise<ScanPointCloudSnapshot|null>{
    const epoch=this.evidenceEpoch;
    if(this.state.phase!=='running'&&this.state.phase!=='stopping')return null;
    const base=await this.pointCloud.checkpointSnapshot(this.depthFrameCount,this.sampledDepthFrames);
    if(base===null||epoch!==this.evidenceEpoch)return null;
    return this.withAnnotations(base);
  }
  private handleFusionRecovery(report:FusionRecoveryReport):void{
    clientDiagnostics.warn('XR_FUSION_RECOVERED',{...report,reason:report.reason.slice(0,120)});void clientDiagnostics.flush();
    this.fusionLostFrames+=report.lostFrames;
    if(this.state.phase==='running')this.publish({fusionLostFrames:this.fusionLostFrames});
  }
  private handleFusionFailure(reason:string):void{
    clientDiagnostics.error('XR_FUSION_WORKER_FAILED',reason);void clientDiagnostics.flush();
    if(this.state.phase==='running')this.publish({error:`Depth fusion stopped: ${reason}`});
  }

  /** Must only be called from the active XR animation-frame callback. */
  private syncDepthSensingPauseInsideFrame():void{
    const session=this.session;if(session===null)return;
    const action=depthSensingPauseAction(this.depthEnabled,this.scanPaused||this.spatialInterruption!==null,this.depthSensingPausedByApp);if(action===null)return;
    try{
      if(action==='pause'){
        if(typeof session.pauseDepthSensing!=='function')return;
        session.pauseDepthSensing();this.depthSensingPausedByApp=true;clientDiagnostics.info('XR_DEPTH_SENSING_PAUSED');
      }else{
        if(typeof session.resumeDepthSensing!=='function')return;
        session.resumeDepthSensing();this.depthSensingPausedByApp=false;clientDiagnostics.info('XR_DEPTH_SENSING_RESUMED');
      }
    }catch(error){this.recordFrameFault('depth-pause-control',error);}
  }

  private acquireWakeLock(generation:number):Promise<void>{
    const ownsAttempt=():boolean=>!this.disposed&&this.lifecycleGeneration===generation&&this.session!==null;
    if(!ownsAttempt()||document.visibilityState!=='visible'||(this.wakeLock!==null&&!this.wakeLock.released))return Promise.resolve();
    if(this.wakeLockRequest?.generation===generation)return this.wakeLockRequest.promise;
    const api=(navigator as NavigatorWithWakeLock).wakeLock;if(api===undefined){this.publish({wakeLockActive:false,wakeLockError:'Screen Wake Lock API unavailable.'});return Promise.resolve();}
    const request={generation,promise:Promise.resolve()};this.wakeLockRequest=request;
    request.promise=(async()=>{
      try{
        const sentinel=await api.request('screen');
        if(!ownsAttempt()||document.visibilityState!=='visible'){if(!sentinel.released){try{await sentinel.release();}catch{/*obsolete wake lock*/}}return;}
        this.wakeLock=sentinel;const onRelease=():void=>{if(this.wakeLock!==sentinel)return;this.wakeLock=null;this.wakeLockReleaseListener=null;this.publish({wakeLockActive:false});};
        this.wakeLockReleaseListener=onRelease;sentinel.addEventListener('release',onRelease);this.publish({wakeLockActive:true,wakeLockError:null});
      }catch(error){if(ownsAttempt())this.publish({wakeLockActive:false,wakeLockError:errorText(error)});}
      finally{if(this.wakeLockRequest===request)this.wakeLockRequest=null;}
    })();
    return request.promise;
  }
  private releaseWakeLock():Promise<void>{
    const sentinel=this.wakeLock;this.wakeLock=null;if(sentinel===null)return Promise.resolve();
    if(this.wakeLockReleaseListener!==null)sentinel.removeEventListener('release',this.wakeLockReleaseListener);this.wakeLockReleaseListener=null;
    if(sentinel.released)return Promise.resolve();
    const releasing=(async()=>{try{await sentinel.release();}catch{/*released*/}})();this.wakeLockReleases.add(releasing);
    void releasing.finally(()=>this.wakeLockReleases.delete(releasing));return releasing;
  }
  private async waitForWakeLockReleases():Promise<void>{while(this.wakeLockReleases.size>0)await Promise.all([...this.wakeLockReleases]);}
  private readonly handleDocumentVisibilityChange=():void=>{
    const hidden=document.visibilityState!=='visible';if(this.session!==null){this.scanPaused=shouldPauseXrScan(document.visibilityState,this.session.visibilityState);const paused=this.scanPaused||this.spatialInterruption!==null;this.publish({scanPaused:paused,motionState:paused?'paused':this.motionState,wakeLockActive:hidden?false:this.state.wakeLockActive});if(hidden)void this.releaseWakeLock();else void this.acquireWakeLock(this.lifecycleGeneration);}
  };
  private handleSessionVisibilityChange(session:XrSessionLike,generation:number):void{
    if(this.session!==session||this.lifecycleGeneration!==generation)return;this.scanPaused=shouldPauseXrScan(document.visibilityState,session.visibilityState);const paused=this.scanPaused||this.spatialInterruption!==null;this.publish({scanPaused:paused,motionState:paused?'paused':this.motionState});
    if(this.scanPaused)void this.releaseWakeLock();else void this.acquireWakeLock(generation);
  }

  private handleSessionEnd(session:XrSessionLike,generation:number):void{
    if(this.session!==session||this.lifecycleGeneration!==generation)return;
    clientDiagnostics.crumb('XR_SESSION_END_HANDLER',{step:'enter',explicit:this.explicitStopRequested,transactionId:this.finishTransactionId});
    const normalFinish=this.explicitStopRequested;const snapshot=normalFinish?(this.finalSnapshot??this.createPointCloudSnapshot()):(this.finalSnapshot??(this.pointCloud.mode==='inline'&&this.sampledDepthFrames>0?this.createPointCloudSnapshot():null));this.finalSnapshot=snapshot;const performance=this.performanceProfiler.snapshot();
    const visualEvidenceFrames=normalFinish?this.frozenVisualEvidenceFrames:getVisualEvidenceFrameCount();
    const pointCount=snapshot?.pointCount??this.pointCloud.promotedCount;const retainedPointCount=snapshot?.rawPointCount??this.pointCloud.pointCount;
    const keyframeCount=snapshot?.integrationKeyframes??this.pointCloud.keyframeCount;const polishFrameCount=snapshot?.polishFrames??this.pointCloud.polishFrameCount;
    clientDiagnostics.crumb('XR_SESSION_END_HANDLER',{step:'snapshot_taken',points:snapshot?.pointCount??null,normalFinish});
    this.cleanupRuntime();this.explicitStopRequested=false;
    clientDiagnostics.crumb('XR_SESSION_END_HANDLER',{step:'before_publish_ended'});
    this.publish({phase:normalFinish?'ended':'interrupted',referenceSpace:null,domOverlay:false,environmentBlendMode:null,tracking:false,pose:null,scanPaused:false,wakeLockActive:false,
      depthFrameCount:this.depthFrameCount,sampledDepthFrames:this.sampledDepthFrames,pointCount,retainedPointCount,keyframeCount,
      polishFrameCount,pointCloudVersion:this.pointCloudVersion,coverageGuideActive:false,coverageGuideRenderPoints:0,coverageVisibleCells:this.coverageVisibleCells,
      coverageReadyCells:this.coverageReadyCells,coverageTotalCells:this.coverageTotalCells,coverageTargetIndependentViews:this.coverageTargetIndependentViews,coverageAverageConfidence:this.coverageAverageConfidence,
      coverageWeakPoints:this.coverageWeakPoints,coverageImprovingPoints:this.coverageImprovingPoints,coverageStablePoints:this.coverageStablePoints,manualPointCount:this.manualPoints.size,manualEdgeCount:this.operatorEdges.size,
      performance,lightingEstimateAvailable:this.lightingEstimateAvailable,primaryLightIntensity:this.primaryLightIntensity,rgbGuidanceAvailable:this.rgbGuidanceAvailable,rgbGuidanceWidth:this.rgbGuidanceWidth,
      rgbGuidanceHeight:this.rgbGuidanceHeight,visualEvidenceFrames,monocularPriorStatus:optionalMonocularPrior.status,motionState:normalFinish?this.motionState:'paused',error:null});
    const diagnostics={evidenceEpoch:this.evidenceEpoch,depthFrames:snapshot?.depthFrameCount??this.depthFrameCount,integratedFrames:snapshot?.sampledDepthFrames??this.sampledDepthFrames,stablePoints:pointCount,retainedPoints:retainedPointCount,keyframes:keyframeCount,polishFrames:polishFrameCount,weak:this.coverageWeakPoints,improving:this.coverageImprovingPoints,stable:this.coverageStablePoints,manualPoints:snapshot?.manualControlPoints.length??this.manualPoints.size,operatorEdges:snapshot?.operatorEdges.length??this.operatorEdges.size,visualEvidenceFrames,monocularPriorStatus:optionalMonocularPrior.status,monocularPriorCalibration:Number(optionalMonocularPrior.calibrationConfidence.toFixed(3)),performance};
    if(snapshot!==null)Object.assign(diagnostics,{tentativePoints:snapshot.tentativePointCount,residualMm:Math.round(snapshot.averageStableResidualMeters*1000)});
    clientDiagnostics.crumb('XR_SESSION_END_HANDLER',{step:'published'});
    /* both ways of finishing (worker and inline fusion), and an interrupted scan, end here */
    this.logFusionStats(true);
    this.logTagCaptureProfile(true, generation);
    clientDiagnostics.info(normalFinish?(this.spatialInterruption===null&&!this.independentFragment?'XR_SCAN_FINISHED':'XR_SCAN_QUARANTINED'):'XR_SCAN_INTERRUPTED',
      {...diagnostics,spatialEpoch:this.spatialEpoch,spatialInterruption:this.spatialInterruption});void clientDiagnostics.flush();
  }

  private refreshCoverageGuide(time:number,force=false):void{
    /* The coverage snapshot is built by the fusion worker; one asked for earlier is applied here, in the frame, and the next one is asked for when due. */
    const arrived=this.pointCloud.takeCoverage();
    if(arrived!==null)this.applyCoverageSnapshot(arrived);
    const adaptiveIntervalMs=Math.max(this.coverageCadence.intervalMs(time,this.cadenceLoad()),this.performanceProfiler.recommendedCoverageIntervalMs());if(!force&&time-this.lastCoverageGpuUploadMs<adaptiveIntervalMs)return;
    this.lastCoverageGpuUploadMs=time;
    try{
      const manualPositions=this.manualPoints.xrReferencePositions();const pointBudget=this.performanceProfiler.renderPolicy().pointBudget;
      const regularBudget=Math.max(0,pointBudget-Math.floor(manualPositions.length/3));
      this.pointCloud.requestCoverage(regularBudget);
      if(this.pointCloud.mode==='inline'){const inlineResult=this.pointCloud.takeCoverage();if(inlineResult!==null)this.applyCoverageSnapshot(inlineResult);}
    }catch(error){this.disableCoverageGuide(error);}
  }
  private applyCoverageSnapshot(coverage:LiveCoverageSnapshot):void{
    const started=performance.now();
    try{
      const updated=this.referenceCoverageProgress?.update(coverage.positions,coverage.confidence);
      if(updated!=null){this.referenceOverlay=updated;this.referenceOverlayDirty=true;}
      const manualPositions=this.manualPoints.xrReferencePositions();
      const counts=countCoverageQualityBands(coverage.confidence.subarray(0,coverage.pointCount));
      this.coverageGuideActive=coverage.active&&this.coverageRenderer!==null;this.coverageVisibleCells=coverage.visibleCoverageCells;this.coverageReadyCells=coverage.readyCoverageCells;this.coverageTotalCells=coverage.totalCoverageCells;
      this.coverageTargetIndependentViews=coverage.targetFrameHits;this.coverageAverageConfidence=coverage.averageCoverageConfidence;this.coverageWeakPoints=counts.weak;this.coverageImprovingPoints=counts.improving;this.coverageStablePoints=counts.stable;
      if(this.coverageRenderer!==null){const renderSnapshot=composeCoverageRenderSnapshot(coverage,manualPositions,this.coverageCompositionBuffers);if(renderSnapshot.pointCount>0)this.coverageRenderer.update(renderSnapshot);else this.coverageRenderer.clear();this.coverageGuideRenderPoints=coverage.pointCount;}else this.coverageGuideRenderPoints=0;
      const applyMs=performance.now()-started;this.performanceProfiler.record('coverage',applyMs);
      this.coverageCadence.recordCost(this.coverageWorkerMs+applyMs);this.coverageWorkerMs=0;
    }catch(error){this.disableCoverageGuide(error);}
  }

  private updateLightEstimate(time:number,frame:XrFrameLike):void{
    if(this.lightProbe===null||typeof frame.getLightEstimate!=='function'||time-this.lastLightEstimateMs<LIGHT_ESTIMATE_INTERVAL_MS)return;this.lastLightEstimateMs=time;
    try{const estimate=frame.getLightEstimate(this.lightProbe);if(estimate===null)return;const i=estimate.primaryLightIntensity;const magnitude=Math.sqrt((i.x*i.x+i.y*i.y+i.z*i.z)/3);if(Number.isFinite(magnitude)){this.lightingEstimateAvailable=true;this.primaryLightIntensity=magnitude;}}catch{/*advisory*/}
  }

  private acceptRgbGuidance(guidance:ReturnType<RawCameraGuidanceCapture['pollReady']>):void{
    if(guidance===null||this.spatialInterruption!==null||guidance.spatialEpoch!==this.spatialEpoch)return;setLatestRgbGuidance(guidance);this.rgbGuidanceAvailable=true;this.rgbGuidanceWidth=guidance.width;this.rgbGuidanceHeight=guidance.height;
  }

  /** Whether a new RGB frame would have a reader: a depth frame to be fused with it. Paired by pose as before (rgbGuidanceMatchesView). */
  private rgbGuidanceWanted(time:number,view:XrViewLike):boolean{
    if(this.scanPaused||this.originResetPaused||this.spatialInterruption!==null)return false;
    const last=this.lastRgbPose;
    if(last===null||time-this.lastAcceptedDepthMs<=RGB_IDLE_AFTER_MS)return true;
    const now=view.transform.matrix;
    if(Math.hypot(now[12]-last[12],now[13]-last[13],now[14]-last[14])>RGB_MOVED_METERS)return true;
    return matrixAngularDistance(now,last)>RGB_MOVED_RADIANS;
  }

  private captureRgbGuidance(time:number,view:XrViewLike,deferred=false):void{
    const capture=this.cameraCapture;if(capture===null)return;
    // WebGL2 PBO readback is polled every RAF with timeout=0, independently of
    // the lower capture cadence. This avoids both GPU stalls and a 520 ms
    // artificial delivery delay.
    try{this.acceptRgbGuidance(capture.pollReady());}catch(error){this.disableCameraGuidance('rgb',error,'rgb-camera-readback');return;}
    /* `deferred`: the tag frame was read this XR frame; RGB takes the next one, so one frame never pays for both. */
    if(deferred||this.cameraBinding===null||view.camera==null||time-this.lastRgbCaptureMs<RGB_CAPTURE_INTERVAL_MS||!this.rgbGuidanceWanted(time,view))return;this.lastRgbCaptureMs=time;this.lastRgbPose=Float32Array.from(view.transform.matrix);
    try{this.acceptRgbGuidance(capture.capture(this.cameraBinding,view,time,this.spatialEpoch));}
    catch(error){this.disableCameraGuidance('rgb',error,'rgb-camera-capture');}
  }

  private acceptTagFrame(frame:TagCameraFrame|null):void{
    if(frame===null||this.evidenceFrozen||(this.spatialInterruption!==null&&!this.recoveryTracking)||frame.spatialEpoch!==this.spatialEpoch)return;
    const listeners=[...this.tagFrameListeners];
    // Transferring the first owned frame detaches its ArrayBuffer. Prepare one
    // explicit copy per additional subscriber before any listener can transfer.
    const copyStarted = this.tagCaptureProfile === undefined ? 0 : performance.now();
    const values=listeners.map((_,index)=>index===0||frame.rgbaOwnership!=='owned'?frame:{...frame,rgba:frame.rgba.slice()});
    if (listeners.length > 1 && frame.rgbaOwnership === 'owned') this.tagCaptureProfile?.record('fanoutCopy', performance.now() - copyStarted);
    const handoffStarted = this.tagCaptureProfile === undefined ? 0 : performance.now();
    for(let index=0;index<listeners.length;index+=1)listeners[index](values[index]);
    if (listeners.length > 0) this.tagCaptureProfile?.record('handoff', performance.now() - handoffStarted);
  }

  /** True when a new tag frame was read from the camera in this XR frame. */
  private captureTagGuidance(time:number,view:XrViewLike):boolean{
    if(this.evidenceFrozen||(this.spatialInterruption!==null&&!this.recoveryTracking)||!this.tagCaptureEnabled)return false;
    const capture=this.tagCameraCapture;if(capture===null)return false;
    try{this.acceptTagFrame(capture.pollReadyTag());}catch(error){this.disableCameraGuidance('tag',error,'tag-camera-readback');return false;}
    if(this.cameraBinding===null||view.camera==null){
      this.tagCaptureProfile?.record('cameraUnavailable');
      return false;
    }
    if(time-this.lastTagCaptureMs<this.tagCadence.intervalMs(time,this.cadenceLoad())){
      this.tagCaptureProfile?.record('cadenceSkipped');
      return false;
    }
    this.lastTagCaptureMs=time;
    /* The capture target follows the camera image aspect (same pixel budget), so tags are not stretched. */
    const wanted=tagCaptureSizeFor(view.camera.width,view.camera.height);
    if(wanted.width!==this.tagCaptureWidth||wanted.height!==this.tagCaptureHeight){
      try{
        const gl=this.gl;if(gl===null)throw new Error('No WebGL context for the tag capture.');
        const resizeStarted = this.tagCaptureProfile === undefined ? 0 : performance.now();
        const next=new RawCameraGuidanceCapture(gl,wanted.width,wanted.height,this.tagCaptureProfile);
        if(!isTagReadbackPerformanceSafe(next.tagReadbackMode)){next.dispose();this.disableCameraGuidance('tag',new Error('Non-blocking readback is unavailable at the camera-matched tag capture size.'),'tag-camera-resize');return false;}
        capture.dispose();this.tagCameraCapture=next;
        clientDiagnostics.info('XR_TAG_CAPTURE_RESIZED',{fromWidth:this.tagCaptureWidth,fromHeight:this.tagCaptureHeight,width:wanted.width,height:wanted.height,cameraWidth:view.camera.width,cameraHeight:view.camera.height});void clientDiagnostics.flush();
        this.tagCaptureWidth=wanted.width;this.tagCaptureHeight=wanted.height;
        this.tagCaptureProfile?.record('resize', performance.now() - resizeStarted);
      }catch(error){this.disableCameraGuidance('tag',error,'tag-camera-resize');}
      return false;
    }
    if(!this.tagGeometryLogged){
      /* Once per session: does the camera image share the aspect/FOV of the view the pose maths assumes? A mismatch would offset anchored tags. */
      this.tagGeometryLogged=true;
      const projection=view.projectionMatrix;const p00=projection===undefined?NaN:Number(projection[0]);const p11=projection===undefined?NaN:Number(projection[5]);
      const round=(value:number,digits:number)=>Number.isFinite(value)?Math.round(value*10**digits)/10**digits:null;
      clientDiagnostics.info('XR_TAG_CAMERA_GEOMETRY',{cameraWidth:view.camera.width,cameraHeight:view.camera.height,cameraAspect:round(view.camera.width/view.camera.height,4),
        captureWidth:this.tagCaptureWidth,captureHeight:this.tagCaptureHeight,projectionAspect:round(p11/p00,4),fovYDeg:round(2*Math.atan(1/p11)*180/Math.PI,2),fovXDeg:round(2*Math.atan(1/p00)*180/Math.PI,2),
        window:typeof window!=='undefined'?`${window.innerWidth}x${window.innerHeight}`:null,orientation:typeof screen!=='undefined'&&screen.orientation?screen.orientation.type:null});void clientDiagnostics.flush();
    }
    this.tagCaptureProfile?.record('scheduled');
    try{this.acceptTagFrame(capture.captureTag(this.cameraBinding,view,time,this.spatialEpoch));}
    catch(error){this.disableCameraGuidance('tag',error,'tag-camera-capture');}
    return true;
  }

  private captureNativePlaneGuidance(time:number,frame:XrFrameLike,referenceSpace:XrReferenceSpaceLike):void{
    if(time-this.lastPlaneGuidanceMs<PLANE_GUIDANCE_INTERVAL_MS)return;
    this.lastPlaneGuidanceMs=time;
    try{captureLatestStructuralPlanePriors(frame,referenceSpace);}
    catch(error){resetXrPlaneGuidanceRegistry();this.recordFrameFault('native-plane-guidance',error);}
  }

  private maybeRecordVisualEvidence(time:number,keyframeId:number,view:XrViewLike):void{
    if (!this.structuralGuideEnabled) return;
    if(time-this.lastVisualEvidenceMs<VISUAL_EVIDENCE_INTERVAL_MS)return;const guidance=getFreshRgbGuidance(time,300);if(guidance===null)return;
    const detected=detectVisualLines(guidance);this.lastVisualEvidenceMs=time;
    addVisualEvidenceFrame({keyframeId,capturedAtMs:guidance.capturedAtMs,lines:detected.lines,junctions:detected.junctions,
      projectionMatrix:guidance.projectionMatrix??Float32Array.from(view.projectionMatrix),
      worldFromView:guidance.worldFromView??Float32Array.from(view.transform.matrix)});
  }

  /**
   * Issue #45: a Continue scan must not feed depth into the saved scan before the new session is tied to it by known tags. While the gate is closed
   * depth frames are dropped (tag detection, tracking and the camera keep running, so the tags can still be found). The owner opens it on a lock.
   */
  setDepthGate(blocked:boolean):void{this.depthGateBlocked=blocked;}

  /**
   * The translucent mesh over the camera while scanning. 'auto' runs it only while the phone has headroom (low performance pressure); 'on' runs it whatever
   * the pressure; 'off' never. The worker build is throttled and never queued, so a busy phone gets a slower preview, not a slower scan.
   */
  setLiveMeshMode(mode:LiveMeshMode):void{
    if(mode!==this.liveMeshMode||!this.liveMeshModeLogged){this.liveMeshModeLogged=true;clientDiagnostics.info('XR_LIVE_MESH_MODE_SET',{mode});}
    this.liveMeshMode=mode;
    if(mode==='off')this.stopLiveMesh();
  }
  /**
   * The saved scan's mesh, already in this session's WebXR frame (Continue, once the tags tie the sessions together). A view only; null removes it.
   * Drawn in amber, below the blue mesh being built now. Not drawn while an origin reset is pending: it would be in the wrong frame.
   */
  setReferenceMesh(mesh:ReferenceMeshOverlay|null):void{
    this.referenceMesh=mesh;this.referenceMeshDirty=mesh!==null;
    if(mesh===null)this.referenceMeshRenderer?.clear();
  }
  private liveMeshWanted():boolean{
    if(this.liveMeshOff||this.liveMeshMode==='off'||this.scanPaused||this.originResetPaused||this.gl===null)return false;
    return true;
  }
  /** 'on' follows only what a build costs. 'auto' also follows the phone: the busier it is, the less often (never switched off by pressure alone: a phone that is busy while scanning is the normal case). */
  private liveMeshIntervalMs():number{
    if(this.liveMeshMode==='on')return Math.max(LIVE_MESH_MIN_INTERVAL_MS,this.meshCadence.target({pressure:'low',fusionBehind:false}));
    return this.meshCadence.intervalMs(performance.now(),this.cadenceLoad());
  }
  private cadenceLoad():CadenceLoad{return{pressure:this.computeScheduler.sustainedPressure(),fusionBehind:this.pointCloud.behind};}
  /** The AprilTag detector's time for one frame (capture to answer): frames are not captured faster than they can be decoded. */
  reportTagDecode(durationMs:number):void{this.tagCadence.recordCost(durationMs);}
  /** The interval at which camera frames are currently offered to the tag detector. */
  get tagCaptureEveryMs():number{return Math.round(this.tagCadence.currentMs);}
  private logFusionStats(final=false):void{const record=this.pointCloud.takeStats(final);if(record!==null)clientDiagnostics.info('XR_FUSION_STATS',record);}
  private logTagCaptureProfile(final = false, generation = this.lifecycleGeneration): void {
    const record = this.tagCaptureProfile?.take();
    if (record === undefined || record === null) return;
    clientDiagnostics.info('XR_TAG_CAPTURE_PROFILE', { final, generation,
      width: this.tagCaptureWidth, height: this.tagCaptureHeight, ...record });
  }
  private tickReferenceMesh(layer:XrWebGlLayerLike,views:readonly CoverageRenderView[]):void{
    const mesh=this.referenceMesh;
    if(mesh===null||this.originResetPaused||this.gl===null)return;
    try{
      if(this.referenceMeshRenderer===null)this.referenceMeshRenderer=new LiveMeshRenderer(this.gl,{style:REFERENCE_MESH_STYLE});
      if(this.referenceMeshDirty){this.referenceMeshRenderer.update(mesh.trianglesXr,mesh.triangleCount);this.referenceMeshDirty=false;}
      this.referenceMeshRenderer.render(layer as never,views);
      if(this.referenceMeshRenderer.triangleCount>0){this.liveMeshStats.recordReferenceFrame(this.referenceMeshRenderer.lastTiming);this.liveMeshStats.maybeFlush(performance.now(),{mode:this.liveMeshMode});}
    }catch(error){
      this.referenceMesh=null;try{this.referenceMeshRenderer?.dispose();}catch{/* already unusable */}this.referenceMeshRenderer=null;clientDiagnostics.warn('XR_REFERENCE_MESH_FAILED',error);
    }
  }
  private livePerformancePressure():'low'|'medium'|'high'{return activeXrPerformancePressure();}
  private stopLiveMesh():void{
    this.liveMeshStats.flush(performance.now(),{mode:this.liveMeshMode});
    this.liveMeshPending=null;this.liveMeshPendingBlocks=null;this.liveMeshRenderer?.clear();this.liveMeshLoggedActive=false;this.liveMeshInputFrame=-1;this.pointCloud.invalidateLiveMesh();
  }
  private disposeLiveMesh():void{
    this.liveMeshStats.flush(performance.now(),{mode:this.liveMeshMode});
    try{this.liveMeshClient?.dispose();}catch{/* already gone */}this.liveMeshClient=null;
    try{this.liveMeshRenderer?.dispose();}catch{/* already unusable */}this.liveMeshRenderer=null;this.liveMeshPending=null;this.liveMeshPendingBlocks=null;this.liveMeshLoggedActive=false;this.liveMeshInputFrame=-1;this.pointCloud.invalidateLiveMesh();
  }
  /** A block result of the mesh worker: kept until the next frame applies it (two that arrive between frames are joined). A build over the triangle budget is dropped and the cell made coarser. */
  private acceptLiveMeshBlocks(result:LiveMeshBlockResult,elapsedMs:number):void{
    if(result.totalTriangles>LIVE_MESH_MAX_TRIANGLES&&this.pointCloud.coarsenLiveMesh()){clientDiagnostics.info('XR_LIVE_MESH_COARSENED',{triangles:result.totalTriangles});return;}
    this.liveMeshPendingBlocks=this.liveMeshPendingBlocks===null?result:mergeBlockResults(this.liveMeshPendingBlocks,result);
    this.liveMeshStats.recordBuild(elapsedMs,result.totalTriangles,result.acceptedCells);this.liveMeshStats.recordBlockBuild(result.counters);
    if(!this.liveMeshLoggedActive){this.liveMeshLoggedActive=true;clientDiagnostics.info('XR_LIVE_MESH_ACTIVE',{triangles:result.totalTriangles,points:result.acceptedCells,buildMs:Math.round(elapsedMs),mode:this.liveMeshMode});}
  }
  private tickLiveMesh(layer:XrWebGlLayerLike,views:readonly CoverageRenderView[]):void{
    /* a cleared mesh is built again from the surface there is, even if the phone has not moved since */
    if(!this.liveMeshWanted()){if(this.liveMeshRenderer!==null&&this.liveMeshRenderer.triangleCount>0){this.liveMeshRenderer.clear();this.liveMeshPendingBlocks=null;this.liveMeshInputFrame=-1;this.pointCloud.invalidateLiveMesh();}return;}
    try{
      if(this.liveMeshClient===null){
        this.liveMeshClient=new LiveMeshClient({
          onResult:(result,elapsedMs)=>{if(this.spatialInterruption!==null){this.pointCloud.invalidateLiveMesh();return;}this.meshCadence.recordCost(elapsedMs);if(isLiveMeshBlockResult(result)){this.acceptLiveMeshBlocks(result,elapsedMs);return;}this.liveMeshPending={trianglesXr:result.trianglesXr,triangleCount:result.triangleCount};this.liveMeshStats.recordBuild(elapsedMs,result.triangleCount,result.acceptedPointCount);if(!this.liveMeshLoggedActive){this.liveMeshLoggedActive=true;clientDiagnostics.info('XR_LIVE_MESH_ACTIVE',{triangles:result.triangleCount,points:result.acceptedPointCount,buildMs:Math.round(elapsedMs),mode:this.liveMeshMode});}},
          onDisabled:(reason)=>{this.liveMeshOff=true;this.stopLiveMesh();clientDiagnostics.warn('XR_LIVE_MESH_DISABLED',{reason});},
          onFailed:()=>{this.pointCloud.invalidateLiveMesh();},
        });
      }
      const meshIntervalMs=this.liveMeshIntervalMs();
      /* only a new surface is built: without a newly accepted depth frame the points are the ones already meshed */
      if(this.sampledDepthFrames!==this.liveMeshInputFrame&&this.liveMeshClient.acceptsAt(meshIntervalMs)&&this.pointCloud.requestLiveMeshInput(LIVE_MESH_MAX_POINTS))this.liveMeshInputFrame=this.sampledDepthFrames;
      this.liveMeshClient.request(()=>{const input=this.pointCloud.takeLiveMeshInput();if(isLiveMeshDelta(input)&&isUnchangedDelta(input)){this.liveMeshStats.recordCacheHit();return null;}return input;},meshIntervalMs);
      if(this.liveMeshRenderer===null&&this.gl!==null)this.liveMeshRenderer=new LiveMeshRenderer(this.gl,{wire:true});
      const renderer=this.liveMeshRenderer;
      if(renderer===null)return;
      const blocks=this.liveMeshPendingBlocks;
      if(blocks!==null){this.liveMeshPendingBlocks=null;const uploadStarted=performance.now();const report=renderer.applyBlocks(blocks);this.liveMeshStats.recordUpload(performance.now()-uploadStarted);this.liveMeshStats.recordUploadedBytes(report.uploadedBytes,renderer.blockCount);}
      const pending=this.liveMeshPending;
      if(pending!==null){this.liveMeshPending=null;const uploadStarted=performance.now();renderer.update(pending.trianglesXr,pending.triangleCount);this.liveMeshStats.recordUpload(performance.now()-uploadStarted);}
      const renderStarted=performance.now();
      renderer.render(layer as never,views);
      if(renderer.triangleCount>0){const done=performance.now();this.liveMeshStats.recordFrame(done-renderStarted,renderer.lastTiming);this.liveMeshStats.maybeFlush(done,{mode:this.liveMeshMode});}
    }catch(error){
      this.liveMeshOff=true;this.disposeLiveMesh();clientDiagnostics.warn('XR_LIVE_MESH_FAILED',error);
    }
  }

  /**
   * Issue #45 gate 2: the saved scan's measured points, already in this session's WebXR frame, drawn over the camera after the live coverage. Null removes it.
   * It is a view only: nothing is added to the scan. It is not drawn while an origin reset is pending (it would be in the wrong frame).
   */
  setReferenceOverlay(overlay:ReferenceOverlay|null):void{
    this.referenceOverlay=overlay;this.referenceOverlayDirty=overlay!==null;
    this.referenceCoverageProgress=overlay?.rescanRadiusMeters===undefined?null:new ReferenceCoverageProgress(overlay);
    if(overlay===null)this.referenceRenderer?.clear();
  }

  private captureDepth(time:number,frame:XrFrameLike,pose:XrViewerPoseLike,trace?:XrPoseTraceFrame):void{
    if(this.depthGateBlocked||this.scanPaused||this.originResetPaused||this.spatialSuspicionPaused||this.spatialInterruption!==null||!this.depthEnabled||pose.views.length===0)return;
    if(typeof frame.getDepthInformation!=='function'){if(!this.depthFailureReported){this.depthFailureReported=true;this.publish({depthError:'XRFrame.getDepthInformation() is unavailable.'});}return;}
    const view=pose.views[0];
    try{
      const depthStarted=performance.now();const depth=frame.getDepthInformation(view);this.performanceProfiler.record('depthAccess',performance.now()-depthStarted);if(depth===null)return;
      const geometry=depthGeometry(depth,view);
      if(geometry===null){this.blockSpatialEvidence('tracking-loss');return;}
      const depthMapping=depth.normDepthBufferFromNormView?.matrix;
      if(trace!==undefined)trace.depth={width:depth.width,height:depth.height,worldFromView:Array.from(geometry.transform.matrix),
        projection:Array.from(geometry.projectionMatrix),normDepthFromNormView:depthMapping===undefined?null:Array.from(depthMapping)};
      if (!validRigidMatrix(geometry.transform.matrix) || !validProjection(geometry.projectionMatrix) ||
          (depthMapping!==undefined&&!validProjection(depthMapping))) {
        this.blockSpatialEvidence('tracking-loss');
        return;
      }
      this.depthFrameCount+=1;this.depthWidth=depth.width;this.depthHeight=depth.height;
      if(!this.depthReadyLogged){this.depthReadyLogged=true;clientDiagnostics.info('XR_DEPTH_STREAM_READY',{width:depth.width,height:depth.height,usage:this.state.depthUsage,format:this.state.depthDataFormat,type:this.state.depthType});void clientDiagnostics.flush();}
      /* Rate and admission are decided before anything is captured: the interval follows the fusion worker's measured speed, each kind of frame may use only its share of the bounded queue, and a deferred viewpoint stays a candidate. */
      const step=this.pointCloud.captureStep(time,pose.transform,this.keyframeSelector);
      if(step.action==='not-due'||step.action==='no-slot')return;
      const decision=step.decision;this.motionState=decision.state;this.motionQuality=decision.motionQuality;this.linearSpeedMetersPerSecond=decision.linearSpeedMetersPerSecond;this.angularSpeedRadiansPerSecond=decision.angularSpeedRadiansPerSecond;this.linearAccelerationMetersPerSecond2=decision.linearAccelerationMetersPerSecond2;
      if(step.action==='skip'||decision.kind==='skip'){if(decision.state==='too-fast')this.motionRejectedFrames+=1;return;}
      if(step.action==='deferred')return;
      if(decision.kind==='keyframe')this.maybeRecordVisualEvidence(time,decision.keyframeId,view);
      const context:DepthFusionFrameContext={keyframeId:decision.keyframeId,evidenceKeyframe:decision.kind==='keyframe',frameWeight:decision.frameWeight,cameraProjectPosition:projectCameraPosition(pose)};
      const fusionStarted=performance.now();const outcome=this.pointCloud.submitFrame(depth,geometry,context,this.state.depthDataFormat as WebXrDepthDataFormat,time,this.spatialEpoch);this.performanceProfiler.record('fusion',performance.now()-fusionStarted);if(outcome==='accepted'){this.sampledDepthFrames+=1;this.lastAcceptedDepthMs=time;if(trace!==undefined)trace.acceptedDepth={ordinal:this.sampledDepthFrames,keyframeId:decision.keyframeId};}else this.pointCloud.captureRefused(step,this.keyframeSelector);this.refreshCoverageGuide(time);
    }catch(error){if(!this.depthFailureReported){this.depthFailureReported=true;const message=`Depth access failed: ${errorText(error)}`;clientDiagnostics.error('XR_DEPTH_ACCESS_FAILED',message);this.publish({depthError:message});}}
  }

  private reportClientTelemetry(time:number):void{
    if(time-this.lastClientTelemetryMs<CLIENT_TELEMETRY_INTERVAL_MS)return;this.lastClientTelemetryMs=time;
    this.logTagCaptureProfile();
    clientDiagnostics.info('XR_PROGRESS',{frames:this.frameCount,depthFrames:this.depthFrameCount,integratedFrames:this.sampledDepthFrames,stablePoints:this.pointCloud.promotedCount,retainedPoints:this.pointCloud.pointCount,keyframes:this.pointCloud.keyframeCount,polishFrames:this.pointCloud.polishFrameCount,readyCells:this.coverageReadyCells,visibleCells:this.coverageVisibleCells,weak:this.coverageWeakPoints,improving:this.coverageImprovingPoints,stable:this.coverageStablePoints,manualPoints:this.manualPoints.size,operatorEdges:this.operatorEdges.size,motion:this.motionState,rgbGuidance:this.rgbGuidanceAvailable,rgbReadback:this.cameraCapture?.usesNonBlockingReadback?'pbo-fence':'sync-or-unavailable',visualEvidenceFrames:getVisualEvidenceFrameCount(),nativePlanePriors:getLatestStructuralPlanePriorCount(),monocularPriorStatus:optionalMonocularPrior.status,monocularPriorCalibration:Number(optionalMonocularPrior.calibrationConfidence.toFixed(3)),cadenceMs:{depth:Math.round(this.pointCloud.governor.intervalMs),coverage:Math.round(this.coverageCadence.currentMs),mesh:Math.round(this.meshCadence.currentMs),tag:Math.round(this.tagCadence.currentMs)},cadenceChanges:{coverage:this.coverageCadence.changes,mesh:this.meshCadence.changes,tag:this.tagCadence.changes},sustainedPressure:this.computeScheduler.sustainedPressure(),performance:this.performanceProfiler.snapshot()});void clientDiagnostics.flush();
  }

  private readonly handleFrame:XrFrameCallback=(time,frame):void=>{
    const session=this.session,referenceSpace=this.referenceSpace,gl=this.gl,layer=this.layer;if(session===null||referenceSpace===null||gl===null||layer===null||frame.session!==session)return;
    this.rafHandle=null;
    const generation=this.lifecycleGeneration;let faultClass='xr-frame-body';
    try{
      if(this.evidenceFrozen&&this.spatialInterruption===null){
        faultClass='xr-core-gl';gl.bindFramebuffer(gl.FRAMEBUFFER,layer.framebuffer);gl.viewport(0,0,layer.framebufferWidth,layer.framebufferHeight);gl.clearColor(0,0,0,0);gl.clearDepth(1);gl.clear(gl.COLOR_BUFFER_BIT|gl.DEPTH_BUFFER_BIT);
        if(this.session===session&&this.lifecycleGeneration===generation&&(this.state.phase==='stopping'||this.state.phase==='running')){faultClass='raf-schedule';this.rafHandle=session.requestAnimationFrame(this.handleFrame);}
        return;
      }
      this.performanceProfiler.recordFrameTimestamp(time);const frameWorkStarted=performance.now();
      this.computeScheduler.observeRuntimePressure(this.livePerformancePressure());   /* sampled by the scheduler at its own bounded cadence */
      faultClass='xr-core-gl';
      gl.bindFramebuffer(gl.FRAMEBUFFER,layer.framebuffer);gl.viewport(0,0,layer.framebufferWidth,layer.framebufferHeight);gl.clearColor(0,0,0,0);gl.clearDepth(1);gl.clear(gl.COLOR_BUFFER_BIT|gl.DEPTH_BUFFER_BIT);
      faultClass='viewer-pose';
      const rawPose=frame.getViewerPose(referenceSpace);
      const rawValid=validViewerPose(rawPose);
      const scanSpace=rawValid&&!this.evidenceFrozen&&this.spatialInterruption===null&&!this.scanPaused
        ?this.anchorFrame.sample(frame,referenceSpace,rawPose.transform,session.enabledFeatures):referenceSpace;
      const reportedPose=scanSpace===referenceSpace?rawPose:scanSpace===null?null:frame.getViewerPose(scanSpace);
      const poseValid=validViewerPose(reportedPose);
      if (!poseValid && this.hasTrustedPose) this.blockSpatialEvidence('tracking-loss');
      if (poseValid) this.hasTrustedPose=true;
      if(this.spatialInterruption!==null&&rawValid&&!this.scanPaused&&!this.evidenceFrozen&&scanSpace!==null){
        this.recoveryAnchorOffset=this.anchorFrame.candidateOffset(frame,referenceSpace);
        if(!this.recoveryTracking){
          this.recoveryTracking=true;
          this.publish({recoveryTracking:true});
        }
        this.captureTagGuidance(time,rawPose.views[0]);
      }
      const trace: XrPoseTraceFrame = {
        xrTimeMs:time,generation,epoch:this.spatialEpoch,frame:this.frameCount+1,tracking:poseValid,
        emulatedPosition:reportedPose?.emulatedPosition??null,
        xyz:reportedPose===null?null:[reportedPose.transform.position.x,reportedPose.transform.position.y,reportedPose.transform.position.z],
        quaternion:reportedPose===null?null:[reportedPose.transform.orientation.x,reportedPose.transform.orientation.y,reportedPose.transform.orientation.z,reportedPose.transform.orientation.w],
        worldFromView:reportedPose?.views[0]===undefined?null:Array.from(reportedPose.views[0].transform.matrix),
        projection:reportedPose?.views[0]===undefined?null:Array.from(reportedPose.views[0].projectionMatrix),
      };
      // The browser method is only callable inside the active animation frame.
      this.syncDepthSensingPauseInsideFrame();
      const pose=poseValid&&!this.evidenceFrozen&&this.spatialInterruption===null?reportedPose:null;
      faultClass='xr-frame-body';
      if(pose!==null&&scanSpace!==null&&!this.scanPaused){this.captureNativePlaneGuidance(time,frame,scanSpace);const view=pose.views[0];for(let index=0;index<16;index+=1){this.latestProjectionMatrix[index]=Number(view.projectionMatrix[index]);this.latestWorldFromView[index]=Number(view.transform.matrix[index]);}this.hasLatestProjection=true;this.rollTracker.update(this.latestWorldFromView);setLatestProjectionMatrices(this.latestProjectionMatrix,this.latestWorldFromView);
        const tagStarted=performance.now();const tagRead=this.captureTagGuidance(time,view);const rgbStarted=performance.now();if(!this.spatialSuspicionPaused)this.captureRgbGuidance(time,view,tagRead);
        this.performanceProfiler.record('tagCapture',rgbStarted-tagStarted);this.performanceProfiler.record('rgbCapture',performance.now()-rgbStarted);}
      this.frameCount+=1;this.updateLightEstimate(time,frame);
      if(pose!==null&&!this.scanPaused)this.captureDepth(time,frame,pose,trace);
      trace.epoch=this.spatialEpoch;
      this.poseTrace.record(trace);
      if(pose!==null&&!this.scanPaused&&this.spatialInterruption===null){
        /* The meshes write their pixels directly (no blending), saved scan first, so the live one wins where they overlap; the guide points go on top. */
        this.tickReferenceMesh(layer,pose.views);
        this.tickLiveMesh(layer,pose.views);
        const renderer=this.coverageRenderer;if(renderer!==null){try{renderer.render(layer,pose.views);}catch(error){this.disableCoverageGuide(error);}}
        const overlay=this.referenceOverlay;
        if(overlay!==null&&!this.originResetPaused&&this.gl!==null){
          try{
            if(this.referenceRenderer===null)this.referenceRenderer=new LiveCoveragePointRenderer(this.gl);
            if(this.referenceOverlayDirty){this.referenceRenderer.update(overlay);this.referenceOverlayDirty=false;}
            this.referenceRenderer.render(layer,pose.views);
          }catch(error){this.referenceOverlay=null;try{this.referenceRenderer?.dispose();}catch{/* already unusable */}this.referenceRenderer=null;clientDiagnostics.warn('XR_REFERENCE_OVERLAY_FAILED',error);}
        }
      }
      this.logFusionStats();this.performanceProfiler.record('frameWork',performance.now()-frameWorkStarted);this.reportClientTelemetry(time);
      if(time-this.lastUiUpdateMs>=100||this.frameCount<=1){
        this.lastUiUpdateMs=time;
        const commonPatch={fusionCatchingUp:this.pointCloud.catchingUp,frameCount:this.frameCount,scanPaused:this.scanPaused||this.originResetPaused||this.spatialSuspicionPaused,originReset:this.originResetPaused,wakeLockActive:this.wakeLock!==null&&!this.wakeLock.released,depthWidth:this.depthWidth,depthHeight:this.depthHeight,depthFrameCount:this.depthFrameCount,sampledDepthFrames:this.sampledDepthFrames,pointCount:this.pointCloud.promotedCount,retainedPointCount:this.pointCloud.pointCount,pointCloudVersion:this.pointCloudVersion,keyframeCount:this.pointCloud.keyframeCount,polishFrameCount:this.pointCloud.polishFrameCount,motionRejectedFrames:this.motionRejectedFrames,motionState:this.scanPaused?'paused' as const:this.motionState,motionQuality:this.motionQuality,linearSpeedMetersPerSecond:this.linearSpeedMetersPerSecond,angularSpeedRadiansPerSecond:this.angularSpeedRadiansPerSecond,linearAccelerationMetersPerSecond2:this.linearAccelerationMetersPerSecond2,coverageGuideActive:this.coverageGuideActive,coverageGuideRenderPoints:this.coverageGuideRenderPoints,coverageVisibleCells:this.coverageVisibleCells,coverageReadyCells:this.coverageReadyCells,coverageTotalCells:this.coverageTotalCells,coverageTargetIndependentViews:this.coverageTargetIndependentViews,coverageAverageConfidence:this.coverageAverageConfidence,coverageWeakPoints:this.coverageWeakPoints,coverageImprovingPoints:this.coverageImprovingPoints,coverageStablePoints:this.coverageStablePoints,coverageGuideError:this.coverageGuideError,manualPointCount:this.manualPoints.size,manualEdgeCount:this.operatorEdges.size,performance:this.performanceProfiler.snapshot(),lightingEstimateAvailable:this.lightingEstimateAvailable,primaryLightIntensity:this.primaryLightIntensity,rgbGuidanceAvailable:this.rgbGuidanceAvailable,rgbGuidanceWidth:this.rgbGuidanceWidth,rgbGuidanceHeight:this.rgbGuidanceHeight,visualEvidenceFrames:getVisualEvidenceFrameCount(),monocularPriorStatus:optionalMonocularPrior.status};
        if(pose===null||this.spatialInterruption!==null)this.publish({...commonPatch,
          ...(this.spatialInterruption===null?{}:{scanPaused:true,motionState:'paused' as const}),tracking:false,pose:null});
        else{const{position,orientation}=pose.transform;this.publish({...commonPatch,tracking:true,pose:{position:[position.x,position.y,position.z],orientation:[orientation.x,orientation.y,orientation.z,orientation.w],views:pose.views.length}});}
      }
      if(this.session===session&&this.lifecycleGeneration===generation&&this.state.phase==='running'){
        faultClass='raf-schedule';this.rafHandle=session.requestAnimationFrame(this.handleFrame);
      }
    }catch(error){this.handleFatalFrameFault(session,generation,error,faultClass);}
  };
}
