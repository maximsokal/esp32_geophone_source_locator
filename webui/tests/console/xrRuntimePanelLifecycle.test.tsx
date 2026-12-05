import { beforeAll, afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { createElement, StrictMode, type ComponentProps } from 'react';
import { act, create, type ReactTestInstance, type ReactTestRenderer } from 'react-test-renderer';

const panelHarness=vi.hoisted(()=>({
  runtimes:[] as any[],workers:[] as any[],
  fetchLocalizationRuns:vi.fn(),loadSessionRegistration:vi.fn(),saveSessionRegistration:vi.fn(),probeCapabilities:vi.fn(),
  makeState:(()=>({})) as (()=>any)|null,runRealGuide:false,guideJobs:[] as string[],guideRenders:0,panelRenders:0,
}));

const previewWorkers = vi.hoisted(() => [] as Array<{
  onmessage: ((event:{data:unknown})=>void)|null; postMessage: ReturnType<typeof vi.fn>; terminate: ReturnType<typeof vi.fn>;
}>);
vi.mock('../../src/xr/continuationPreview.worker?worker&inline', () => ({default:class {
  onmessage = null;
  postMessage = vi.fn();
  terminate = vi.fn();
  constructor() { previewWorkers.push(this); }
}}));
vi.mock('../../src/api/deviceApi',async(importOriginal)=>{
  const original=await importOriginal<typeof import('../../src/api/deviceApi')>();
  return{...original,fetchLocalizationRuns:panelHarness.fetchLocalizationRuns,loadSessionRegistration:panelHarness.loadSessionRegistration,saveSessionRegistration:panelHarness.saveSessionRegistration};
});
vi.mock('../../src/xr/webxrRuntime',()=>({
  WebXrRuntime:class{
    state:any;generation=0;listeners=new Set<(state:any)=>void>();tagListeners=new Set<(frame:any)=>void>();tagUnsubscribes=0;tagCaptureDisables=0;attachCalls=0;attached=false;detachCalls=0;disposed=0;
    finalSnapshot={identity:Symbol('scan snapshot')};
    constructor(){this.state=panelHarness.makeState?.()??{phase:'idle'};panelHarness.runtimes.push(this);}
    detachedAfterStart=0;attach=()=>{this.attachCalls+=1;this.attached=true;};detach=async()=>{this.detachCalls+=1;if(this.generation>0)this.detachedAfterStart+=1;this.attached=false;};getState=()=>this.state;getLifecycleGeneration=()=>this.generation;
    subscribe=(listener:(state:any)=>void)=>{this.listeners.add(listener);listener(this.state);return()=>this.listeners.delete(listener);};
    subscribeTagFrames=(listener:(frame:any)=>void)=>{this.tagListeners.add(listener);return()=>{this.tagListeners.delete(listener);this.tagUnsubscribes+=1;};};
    emitTagFrame=(frame:any)=>{for(const listener of this.tagListeners)listener(frame);};
    tagDecodeReports:number[]=[];reportTagDecode=(durationMs:number)=>{this.tagDecodeReports.push(durationMs);};
    tagCaptureEnables=0;setTagCaptureEnabled=(enabled:boolean)=>{if(enabled)this.tagCaptureEnables+=1;else this.tagCaptureDisables+=1;return null;};
    getPointCloudSnapshot=()=>this.finalSnapshot;getLastManualPointId=()=>null;getStructuralGuideSnapshot=()=>({positions:new Float32Array(),normals:new Float32Array(),confidence:new Float32Array(),pointCount:0,keyframeCount:0,voxelSizeMeters:0});
    projectProjectPointToNormalized=()=>null;addSuggestedManualPoint=()=>null;queueManualPointAtNormalized=()=>undefined;undoLastManualPoint=()=>undefined;
    requestStructuralWorkerSnapshot=vi.fn(async()=>({
      positions:new Float32Array(300),normals:new Float32Array(300),confidence:new Float32Array(100),keyframeCount:20,voxelSizeMeters:0.04,
    }));
    requestStructuralGuideSnapshot=vi.fn();
    setStructuralGuideEnabled=vi.fn();
    setTagCaptureProfiling=vi.fn();
    private publish(phase:string,patch:Record<string,unknown>={}){this.state={...this.state,...patch,phase};for(const listener of this.listeners)listener(this.state);}
    setPhase=(phase:string,patch:Record<string,unknown>={})=>{if(['ended','interrupted','error'].includes(phase)&&this.state.phase!==phase)this.generation+=1;this.publish(phase,patch);};
    depthGate:boolean|null=null;depthGateCalls:boolean[]=[];setDepthGate=(blocked:boolean)=>{this.depthGate=blocked;this.depthGateCalls.push(blocked);};
    referenceMesh:any=null;meshCalls:any[]=[];setReferenceMesh=(mesh:any)=>{this.referenceMesh=mesh;this.meshCalls.push(mesh);};
    liveMeshModes:string[]=[];setLiveMeshMode=(mode:string)=>{this.liveMeshModes.push(mode);};
    referenceOverlay:any=null;overlayCalls:any[]=[];setReferenceOverlay=(overlay:any)=>{this.referenceOverlay=overlay;this.overlayCalls.push(overlay);};
    start=async()=>{this.generation+=1;this.publish('starting');};
    stop=async()=>{this.publish('stopping');this.generation+=1;this.publish('ended',{pointCount:1});};
    freezeCaptureForFinish=vi.fn();
    discardUnstableCapture=vi.fn(()=>this.setPhase('error'));
    quarantineSpatialVeto=vi.fn(()=>this.setPhase('running',{spatialInterruption:'spatial-veto'}));
    dispose=async()=>{this.disposed+=1;};
  },
  probeWebXrCapabilities:()=>panelHarness.probeCapabilities(),
}));
vi.mock('../../src/xr/xrLaunchPolicy',()=>({
  canAttemptImmersiveAr:()=>true,
  launchImmersiveArFromUserGesture:async(options:any)=>options.startRuntime(),
}));
vi.mock('../../src/xr/optionalMonocularPrior',()=>({optionalMonocularPrior:{status:'disabled',error:null,calibrationConfidence:0,calibrationModel:null,hasStagedPostScanFrame:false,isBusy:false,subscribe:()=>()=>undefined,setEnabled:()=>undefined}}));
vi.mock('../../src/components/StructuralGuideOverlay',async(importOriginal)=>{
  const {StructuralGuideOverlay}=await importOriginal<typeof import('../../src/components/StructuralGuideOverlay')>();
  return {StructuralGuideOverlay:(props:ComponentProps<typeof StructuralGuideOverlay>)=>{
    panelHarness.guideRenders+=1;
    return panelHarness.runRealGuide ? createElement(StructuralGuideOverlay,props) : null;
  }};
});
vi.mock('../../src/xr/structuralGuide.worker?worker&inline',()=>({default:class{
  addEventListener(){}
  removeEventListener(){}
  postMessage(message:{type:string}){panelHarness.guideJobs.push(message.type);}
  terminate(){panelHarness.guideJobs.push('terminate');}
}}));
vi.mock('../../src/components/LiveTagOverlay',()=>({LiveTagOverlay:()=>{panelHarness.panelRenders+=1;return null;}}));
vi.mock('../../src/xr/fiducial/tagDetector.worker.ts?worker&inline',()=>({default:class{
  messages:any[]=[];terminated=0;private listeners=new Map<string,Set<(event:any)=>void>>();
  constructor(){panelHarness.workers.push(this);}
  addEventListener(type:string,listener:(event:any)=>void){const bucket=this.listeners.get(type)??new Set();bucket.add(listener);this.listeners.set(type,bucket);}
  removeEventListener(type:string,listener:(event:any)=>void){this.listeners.get(type)?.delete(listener);}
  postMessage(message:any){this.messages.push(message);}
  terminate(){this.terminated+=1;}
  emit(type:string,data:unknown){for(const listener of this.listeners.get(type)??[])listener({data,message:'fake worker error'});}
}}));
vi.mock('../../src/xr/fiducial/tagPose',async(importOriginal)=>{
  const original=await importOriginal<typeof import('../../src/xr/fiducial/tagPose')>();
  return{...original,estimateTagPose:(input:any)=>({ok:true,positionScan:[Number(input.corners[0][0]),2,3+Number(input.corners[0][1])],rotationScan:[1,0,0,0,1,0,0,0,1],distanceM:1,reprojectionErrorNorm:0,capturedAtMs:input.capturedAtMs,cameraPosition:input.cameraPosition,cameraForward:input.cameraForward})};
});
vi.mock('../../src/xr/fiducial/registrationArtifact',async(importOriginal)=>{
  const original=await importOriginal<typeof import('../../src/xr/fiducial/registrationArtifact')>();
  return{...original,decodeRegistrationArtifact:(json:string)=>JSON.parse(json)};
});

import { XrRuntimePanel } from '../../src/components/XrRuntimePanel';
import { LiveTagOverlay } from '../../src/components/LiveTagOverlay';
import phoneLabTags from '../xr/fixtures/phone-lab-230028-tags.json?raw';
import phoneLabRelockTags from '../xr/fixtures/phone-lab-165351-tags.json?raw';
import { decodeTagPositions } from '../../src/xr/fiducial/tagPositionsArtifact';
import { assessFreshRelock } from '../../src/xr/fiducial/freshRelockEvidence';
import { LocaleProvider, translate } from '../../src/i18n';
import { connectedRelockPods } from '../../src/domain/device';
import { fullDeviceStatus } from './fixtures/deviceStatusFull';
import { makeValidScanSnapshot } from '../xr/support/validScanSnapshot';
import type { LocalizationSessionGeometry } from '../../src/api/deviceApi';
import { TagObservationStore } from '../../src/xr/fiducial/tagObservationStore';
import * as tagObservationFusion from '../../src/xr/fiducial/tagObservationFusion';
import { RelockObservations } from '../../src/xr/fiducial/relockObservations';
import * as relocalization from '../../src/xr/fiducial/continuationRelocalization';
import * as tagPose from '../../src/xr/fiducial/tagPose';
import { deferred, FakeXrSession } from '../xr/support/xrFakes';
import { ScanLaunch } from '../../src/xr/scanLaunch';
import { WebXrRuntime, type XrSessionLike } from '../../src/xr/webxrRuntime';
import { clientDiagnostics } from '../../src/data/clientDiagnostics';
import { liveComputeScheduler } from '../../src/xr/liveComputeScheduler';
import { optionalMonocularPrior } from '../../src/xr/monocularPriorRuntime';

const mounted:ReactTestRenderer[]=[];
type BrowserListener=EventListenerOrEventListenerObject;
interface PanelWindowStub{
  location?:{search:string};
  isSecureContext:boolean;
  innerWidth:number;
  innerHeight:number;
  devicePixelRatio:number;
  localStorage:{getItem:(key:string)=>string|null;setItem:(key:string,value:string)=>void};
  setTimeout:(callback:()=>void,delay?:number)=>number;
  clearTimeout:(id:number)=>void;
  setInterval:(callback:()=>void,delay?:number)=>number;
  clearInterval:(id:number)=>void;
  addEventListener:(type:string,listener:BrowserListener|null)=>void;
  removeEventListener:(type:string,listener:BrowserListener|null)=>void;
}
interface PanelDocumentStub{
  querySelector?:(selector:string)=>object|null;
  querySelectorAll?:(selector:string)=>[];
  hidden:boolean;
  visibilityState:string;
  body:object;
  documentElement:{
    dataset:Record<string,string>;
    classList:{add:(name:string)=>void;remove:(name:string)=>void;contains:(name:string)=>boolean;toggle:(name:string,on:boolean)=>boolean};
  };
  addEventListener:(type:string,listener:BrowserListener|null)=>void;
  removeEventListener:(type:string,listener:BrowserListener|null)=>void;
}
let browserWindow:PanelWindowStub;
let browserDocument:PanelDocumentStub;
const validCapabilities={secureContext:true,cameraApi:true,rawXrRgbApi:true,tagReadbackMode:'nonblocking',webGl:true,xrApi:true,immersiveAr:true,wakeLockApi:true,videoInputEnumeration:false,videoInputsEnumerated:false,videoInputCount:null,videoInputLabelsExposed:false,hardwareDepthSensor:'unknown',workerApi:true,sharedMemory:false,wasmThreads:false,webGpu:false};

function runtimeState(phase='idle',patch:Record<string,unknown>={}){
  return{phase,referenceSpace:null,domOverlay:false,environmentBlendMode:null,frameCount:0,tracking:false,pose:null,scanPaused:false,wakeLockActive:false,wakeLockError:null,depthAvailable:false,depthUsage:null,depthDataFormat:null,depthType:null,depthWidth:null,depthHeight:null,depthFrameCount:0,sampledDepthFrames:0,pointCount:0,retainedPointCount:0,pointCloudVersion:0,keyframeCount:0,polishFrameCount:0,motionRejectedFrames:0,motionState:null,motionQuality:0,linearSpeedMetersPerSecond:0,angularSpeedRadiansPerSecond:0,linearAccelerationMetersPerSecond2:0,coverageGuideActive:false,coverageGuideRenderPoints:0,coverageVisibleCells:0,coverageReadyCells:0,coverageTotalCells:0,coverageTargetIndependentViews:3,coverageAverageConfidence:0,coverageWeakPoints:0,coverageImprovingPoints:0,coverageStablePoints:0,coverageGuideError:null,manualPointCount:0,manualEdgeCount:0,manualPointError:null,manualPointErrorKey:null,performance:{pressure:'low',adaptiveCoverageIntervalMs:550,frameDeltaP95Ms:0,fusionP50Ms:0,fusionP95Ms:0,coverageP95Ms:0,longFrames33Ms:0,longFrames50Ms:0},lightingEstimateAvailable:false,primaryLightIntensity:null,rgbGuidanceAvailable:false,rgbGuidanceWidth:null,rgbGuidanceHeight:null,visualEvidenceFrames:0,monocularPriorStatus:'disabled',depthError:null,error:null,...patch};
}
function geometry():LocalizationSessionGeometry{return{available:true,pods:[{pod:1,computed:true,leveled:true,computed_at_ms:1234}]};}
function listing(){return{geometry:geometry()};}
const BASE_ID='scan-crc32:aaaaaaaa';
const CONTINUE={scanIntent:'continue' as const,baseScanFrameId:BASE_ID};
/** The decoder is mocked as JSON.parse here, so the fixture must already satisfy the applicability predicate. */
function registrationFixture(session:string,patch:Record<string,unknown>={}){
  return{session,schema:1,valid:true,geometry_computed_at_ms:1234,scan_frame_id:BASE_ID,sensor_to_scan:[1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1],residual_rms_m:0.01,threshold_m:0.05,tier:'minimum',reason:null,...patch};
}
function registrationJson(session:string,patch:Record<string,unknown>={}):string{return JSON.stringify(registrationFixture(session,patch));}
async function settleReact():Promise<void>{for(let i=0;i<6;i+=1)await Promise.resolve();}
async function mountPanel(props:ComponentProps<typeof XrRuntimePanel>={},strict=false){
  let renderer!:ReactTestRenderer;await act(async()=>{const panel=createElement(LocaleProvider,{initialLocale:'en'},createElement(XrRuntimePanel,props));renderer=create(strict?createElement(StrictMode,null,panel):panel);await settleReact();});mounted.push(renderer);return renderer;
}
function unmount(renderer:ReactTestRenderer):void{act(()=>renderer.unmount());const index=mounted.indexOf(renderer);if(index>=0)mounted.splice(index,1);}
function textOf(node:ReactTestInstance|string):string{return typeof node==='string'?node:node.children.map(textOf).join('');}
function tagButton(renderer:ReactTestRenderer):ReactTestInstance{
  /* The title changes with the state: capture_title while off, tags_on once recognition runs (it now starts with the scan). */const titles=[translate('en','xr.tag.capture_title'),translate('en','xr.tag.tags_on')];const result=renderer.root.findAllByType('button').find((button)=>titles.includes(button.props.title));if(result===undefined)throw new Error('Missing AprilTag button.');return result;
}
function emitTagDetection(worker:any,options:{tagId?:number;positionX?:number;positionZ?:number}={}):void{
  const request=worker.messages.filter((item:any)=>item.type==='detect').at(-1);if(request===undefined)throw new Error('Expected an in-flight tag detection.');
  const x=options.positionX??1;const z=options.positionZ??0;worker.emit('message',{type:'result',requestId:request.requestId,epoch:request.epoch,detections:[{tagId:options.tagId??0,corners:[[x,z],[x+1,z],[x+1,z+1],[x,z+1]],hammingDistance:0}]});
}
function tagFrame(capturedAtMs=1,cameraPosition:readonly[number,number,number]=[0,0,0],cameraForward:readonly[number,number,number]=[0,0,-1]){
  return{width:1,height:1,rgba:new Uint8Array(4),capturedAtMs,cameraPosition,cameraForward,projectionMatrix:new Float32Array(16),worldFromView:new Float32Array(16)};
}
async function startGeometry(runtime:any):Promise<void>{
  await act(async()=>{runtime.setPhase('starting');await settleReact();});
  await act(async()=>{runtime.setPhase('running');await settleReact();});
}

class PanelBluetooth{
  listeners=new Set<EventListenerOrEventListenerObject>();requestCalls=0;scanStops=0;liveScans=0;nextRequest:Promise<{stop():void}>|null=null;
  addEventListener(_type:string,listener:EventListenerOrEventListenerObject|null){if(listener!==null)this.listeners.add(listener);}
  removeEventListener(_type:string,listener:EventListenerOrEventListenerObject|null){if(listener!==null)this.listeners.delete(listener);}
  requestLEScan=async():Promise<{stop():void}>=>{this.requestCalls+=1;if(this.nextRequest!==null)return this.nextRequest;return this.createScan();};
  createScan(){this.liveScans+=1;let stopped=false;return{stop:()=>{if(stopped)return;stopped=true;this.scanStops+=1;this.liveScans-=1;}};}
  advertise(){const event=Object.assign(new Event('advertisementreceived'),{rssi:-60,serviceData:{get:()=>new DataView(new Uint8Array([1]).buffer)}});for(const listener of this.listeners){if(typeof listener==='function')listener.call(this,event);else listener.handleEvent(event);}}
}

beforeEach(()=>{
  panelHarness.runtimes=[];panelHarness.workers=[];panelHarness.makeState=()=>runtimeState();
  panelHarness.runRealGuide=false;panelHarness.guideJobs=[];
  panelHarness.fetchLocalizationRuns.mockReset().mockResolvedValue(listing());panelHarness.loadSessionRegistration.mockReset().mockResolvedValue(null);
  panelHarness.saveSessionRegistration.mockReset().mockResolvedValue({ok:true});panelHarness.probeCapabilities.mockReset().mockResolvedValue(validCapabilities);
  let nextTimerId=0;
  const timers=new Map<number,()=>void>();
  const intervals=new Map<number,()=>void>();
  const listeners=new Map<string,Set<BrowserListener>>();
  const classes=new Set<string>();
  const addListener=(type:string,listener:BrowserListener|null):void=>{
    if(listener===null)return;
    const bucket=listeners.get(type)??new Set<BrowserListener>();
    bucket.add(listener);
    listeners.set(type,bucket);
  };
  const removeListener=(type:string,listener:BrowserListener|null):void=>{
    if(listener===null)return;
    listeners.get(type)?.delete(listener);
  };
  (globalThis as any).__runPanelTimeouts=()=>{for(const [id,callback] of [...timers]){timers.delete(id);callback();}};
  (globalThis as any).__runPanelIntervals=()=>{for(const callback of [...intervals.values()])callback();};
  browserWindow={
    isSecureContext:false,
    innerWidth:1280,
    innerHeight:720,
    devicePixelRatio:1,
    localStorage:{getItem:()=>null,setItem:()=>undefined},
    setTimeout:(callback)=>{const id=++nextTimerId;timers.set(id,callback);return id;},
    clearTimeout:(id)=>{timers.delete(id);},
    setInterval:(callback)=>{const id=++nextTimerId;intervals.set(id,callback);return id;},
    clearInterval:(id)=>{intervals.delete(id);},
    addEventListener:addListener,
    removeEventListener:removeListener,
  };
  browserDocument={
    hidden:false,
    visibilityState:'visible',
    body:{},
    documentElement:{dataset:{},classList:{
      add:(name)=>{classes.add(name);},
      remove:(name)=>{classes.delete(name);},
      contains:(name)=>classes.has(name),
      toggle:(name,on)=>{if(on)classes.add(name);else classes.delete(name);return on;},
    }},
    addEventListener:addListener,
    removeEventListener:removeListener,
  };
  vi.stubGlobal('window',browserWindow);
  vi.stubGlobal('document',browserDocument);
  vi.stubGlobal('navigator',{});
  vi.stubGlobal('IS_REACT_ACT_ENVIRONMENT',true);
});
afterEach(()=>{for(const renderer of [...mounted])unmount(renderer);vi.unstubAllGlobals();vi.clearAllMocks();});


import { loadLazyI18nCatalog as __loadLazyI18nForDirectTest } from '../../src/i18n';
beforeAll(async () => { await __loadLazyI18nForDirectTest(); });
describe('XrRuntimePanel lifecycle',()=>{
  it.each([
    [false, '?tagCaptureProfile=on', false],
    [true, '', false],
    [true, '?tagCaptureProfile=on', true],
  ] as const)('profiles AprilTag capture only on Phone Lab opt-in (lab=%s, query=%s)',async(lab,search,enabled)=>{
    browserWindow.location={search};
    browserDocument.querySelector=(selector)=>lab&&selector==='meta[name="geolocator-phone-lab"]'?{}:null;
    await mountPanel({});
    const runtime=panelHarness.runtimes[0];
    await startGeometry(runtime);
    expect(runtime.setTagCaptureProfiling).toHaveBeenCalledWith(enabled);
  });

  it.each([
    [false, '', false], [false, '?structuralGuide=on', false],
    [true, '?structuralGuide=off', false], [true, '?structuralGuide=on', true],
  ] as const)('mounts Guide only on Phone Lab opt-in (lab=%s, query=%s)',async(lab,search,enabled)=>{
    browserWindow.location={search};
    browserDocument.querySelector=(selector)=>lab&&selector==='meta[name="geolocator-phone-lab"]'?{}:null;
    browserDocument.querySelectorAll=()=>[];
    panelHarness.runRealGuide=true;
    const acquire=vi.spyOn(liveComputeScheduler,'tryAcquire').mockResolvedValue({kind:'structural',release(){}});
    const guideBefore=panelHarness.guideRenders;
    const renderer=await mountPanel({});
    const runtime=panelHarness.runtimes[0];
    await startGeometry(runtime);
    const details=renderer.root.findByType('details');
    act(()=>details.props.onToggle({currentTarget:{open:true}}));
    for(let step=1;step<=3;step++){
      await act(async()=>{
        runtime.setPhase('running',{pointCount:500,keyframeCount:step*10,pose:{position:[step*0.35,0,0],orientation:[0,0,0,1]}});
        await settleReact();
      });
    }
    expect(panelHarness.guideRenders>guideBefore).toBe(enabled);
    expect(runtime.setStructuralGuideEnabled).toHaveBeenCalledWith(enabled);
    expect(runtime.requestStructuralWorkerSnapshot.mock.calls.length>0).toBe(enabled);
    expect(panelHarness.guideJobs.includes('analyze')).toBe(enabled);
    expect(runtime.requestStructuralGuideSnapshot).not.toHaveBeenCalled();
    unmount(renderer);
    expect(panelHarness.guideJobs.includes('terminate')).toBe(enabled);
    acquire.mockRestore();
  });

  it('renders a runtime capacity key as a localized AR overlay warning',async()=>{
    panelHarness.makeState=()=>runtimeState('running',{manualPointErrorKey:'xr.manual.pin_capacity_reached'});
    const renderer=await mountPanel();
    const warnings=renderer.root.findAll((node)=>node.props.className==='xr-overlay-warning').map(textOf);
    expect(warnings).toContain(translate('en','xr.manual.pin_capacity_reached'));
    unmount(renderer);
  });

  it('attaches only a committed runtime through StrictMode and detaches it on cleanup',async()=>{
    const renderer=await mountPanel({objectId:'OBJ_STRICT',sessionId:'SESSION_STRICT'},true);
    const activated=panelHarness.runtimes.filter((runtime:any)=>runtime.attached);
    expect(activated).toHaveLength(1);expect(activated[0].attachCalls).toBeGreaterThan(0);
    const runtime=activated[0];unmount(renderer);
    expect(runtime.attached).toBe(false);expect(runtime.detachCalls).toBeGreaterThan(0);
  });

  it('refuses tag mode without non-blocking readback and disables Finish while stopping',async()=>{
    panelHarness.probeCapabilities.mockResolvedValue({...validCapabilities,tagReadbackMode:'synchronous'});
    const renderer=await mountPanel({objectId:'OBJ_A',sessionId:'SESSION_A'});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);
    expect(tagButton(renderer).props.disabled).toBe(true);
    expect(renderer.root.findAll((node)=>node.props.className==='xr-overlay-hint').map(textOf).join(' ')).toContain(translate('en','xr.tag.readback_unavailable'));
    const finish=renderer.root.findAllByType('button').find((button)=>textOf(button)===translate('en','xr.finish_save'));
    if(finish===undefined)throw new Error('Missing Finish button.');expect(finish.props.disabled).toBe(false);
    await act(async()=>{runtime.setPhase('stopping');await settleReact();});expect(finish.props.disabled).toBe(true);
    unmount(renderer);
  });

  it('starts tag recognition by itself with the scan, needing neither a recording nor localization geometry',async()=>{
    const renderer=await mountPanel({});const runtime=panelHarness.runtimes[0];
    await startGeometry(runtime);await act(async()=>{await settleReact();});
    expect(panelHarness.fetchLocalizationRuns).not.toHaveBeenCalled();
    expect(runtime.tagCaptureEnables).toBe(1);expect(runtime.tagListeners.size).toBe(1);expect(panelHarness.workers).toHaveLength(1);
    expect(tagButton(renderer).props['aria-pressed']).toBe(true);expect(tagButton(renderer).props.disabled).toBe(false);
    const overlayText=renderer.root.findAll((node)=>typeof node.props.className==='string'&&node.props.className.includes('xr-overlay-')).map(textOf).join(' ');
    expect(overlayText).not.toContain(translate('en','xr.tag.open_recording'));expect(overlayText).not.toContain(translate('en','xr.tag.geometry_unavailable'));
    unmount(renderer);
  });

  it('decodes tags for a scan without a recording and finishes it with no tag error and no registration',async()=>{
    const ready=vi.fn();const tagResult=vi.fn();
    const renderer=await mountPanel({onPointCloudReady:ready,onTagRegistrationResult:tagResult});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);
    await act(async()=>{await settleReact();});const worker=panelHarness.workers[0];
    runtime.emitTagFrame(tagFrame());emitTagDetection(worker);await act(async()=>{await settleReact();});
    expect(runtime.tagDecodeReports,'the runtime is told how long the detection took, so tags are not captured faster than they decode').toHaveLength(1);
    expect(runtime.tagDecodeReports[0]).toBeGreaterThanOrEqual(0);
    ready.mockClear();
    await act(async()=>{runtime.setPhase('ended',{pointCount:1});await settleReact();});await act(async()=>{await settleReact();});
    expect(ready).toHaveBeenCalledTimes(1);expect(ready).toHaveBeenCalledWith(runtime.finalSnapshot,{relockTransform:null,relock:null});
    expect(tagResult).toHaveBeenCalledTimes(1);expect(tagResult.mock.calls[0][0]).toBeNull();expect(tagResult.mock.calls[0][1]).toBe(true);
    const warnings=renderer.root.findAll((node)=>node.props.className==='xr-overlay-warning').map(textOf).join(' ');
    expect(warnings).not.toContain(translate('en','xr.tag.error.geometry_unavailable'));
    expect(panelHarness.saveSessionRegistration).not.toHaveBeenCalled();unmount(renderer);
  });

  it('hands every tag position to the result view when the scan has no geometry, flags the unconfirmed ones, and saves no registration',async()=>{
    const tagResult=vi.fn();const anchors=vi.fn();
    const renderer=await mountPanel({onTagRegistrationResult:tagResult,onTagAnchors:anchors});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);
    await act(async()=>{await settleReact();});const worker=panelHarness.workers[0];
    const observe=async(tagId:number,count:number,firstIndex:number)=>{
      for(let index=0;index<count;index+=1){runtime.emitTagFrame(tagFrame(firstIndex+index,[(firstIndex+index)*0.3,0,0]));await act(async()=>{emitTagDetection(worker,{tagId,positionX:tagId+1});await settleReact();});}
    };
    await observe(0,6,1);   /* MAIN: 6 observations from different places -> confirmed */
    await observe(2,2,10);  /* G2: seen twice -> not confirmed */
    expect(anchors).not.toHaveBeenCalled();
    await act(async()=>{runtime.setPhase('ended',{pointCount:1});await settleReact();});await act(async()=>{await settleReact();});
    expect(anchors).toHaveBeenCalledTimes(1);
    expect(anchors.mock.calls[0][0].map((anchor:any)=>[anchor.tagId,anchor.confirmed])).toEqual([[0,true],[2,false]]);
    expect(anchors.mock.calls[0][0][0]).toMatchObject({node:'MAIN',observationCount:6});
    expect(anchors.mock.calls[0][0][1]).toMatchObject({node:'G2',observationCount:2});
    expect(tagResult).toHaveBeenCalledTimes(1);expect(tagResult.mock.calls[0][0]).toBeNull();   /* no geometry: nothing registered */
    expect(panelHarness.saveSessionRegistration).not.toHaveBeenCalled();
    unmount(renderer);
  });

  it('hands over no anchors for a scan that was interrupted',async()=>{
    const anchors=vi.fn();
    const renderer=await mountPanel({onTagAnchors:anchors});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);
    await act(async()=>{await settleReact();});const worker=panelHarness.workers[0];
    for(let index=1;index<=6;index+=1){runtime.emitTagFrame(tagFrame(index,[index*0.3,0,0]));await act(async()=>{emitTagDetection(worker,{tagId:0,positionX:1});await settleReact();});}
    await act(async()=>{runtime.setPhase('interrupted',{pointCount:1});await settleReact();});await act(async()=>{await settleReact();});
    expect(anchors).not.toHaveBeenCalled();
    unmount(renderer);
  });

  it('keeps tags off for the rest of the scan once the operator switches them off, and restores them with the next scan',async()=>{
    const renderer=await mountPanel({});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);
    await act(async()=>{await settleReact();});expect(runtime.tagListeners.size).toBe(1);
    await act(async()=>{tagButton(renderer).props.onClick();await settleReact();});
    expect(tagButton(renderer).props['aria-pressed']).toBe(false);expect(runtime.tagListeners.size).toBe(0);expect(runtime.tagCaptureDisables).toBeGreaterThan(0);
    await act(async()=>{runtime.setPhase('running',{frameCount:50});await settleReact();});
    expect(runtime.tagListeners.size).toBe(0);expect(runtime.tagCaptureEnables).toBe(1);
    await act(async()=>{runtime.setPhase('ended',{pointCount:1});await settleReact();});await startGeometry(runtime);await act(async()=>{await settleReact();});
    expect(runtime.tagListeners.size).toBe(1);expect(runtime.tagCaptureEnables).toBe(2);expect(tagButton(renderer).props['aria-pressed']).toBe(true);
    unmount(renderer);
  });

  it('keeps the Tags switch and every tag status out of the camera view',async()=>{
    const renderer=await mountPanel({});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);await act(async()=>{await settleReact();});
    const worker=panelHarness.workers[0];runtime.emitTagFrame(tagFrame());emitTagDetection(worker);await act(async()=>{await settleReact();});
    const titles=[translate('en','xr.tag.capture_title'),translate('en','xr.tag.tags_on')];
    const overlay=renderer.root.findAll((node)=>node.props.className==='xr-immersive-overlay')[0];
    expect(overlay.findAllByType('button').filter((button)=>titles.includes(button.props.title))).toHaveLength(0);
    expect(renderer.root.findAll((node)=>node.props['aria-label']===translate('en','xr.tag.observations'))).toHaveLength(0);
    const details=renderer.root.findAll((node)=>node.props.className==='xr-technical-details')[0];
    expect(details.findAllByType('button').filter((button)=>titles.includes(button.props.title))).toHaveLength(1);
    expect(tagButton(renderer).props['aria-pressed']).toBe(true);
    unmount(renderer);
  });

  it('lets a device announcement fade by itself instead of staying over the camera',async()=>{
    const renderer=await mountPanel({});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);
    await act(async()=>{await settleReact();});const worker=panelHarness.workers[0];
    const notices=()=>renderer.root.findAll((node)=>node.props.className==='xr-overlay-hint xr-tag-notice');
    for(let index=0;index<6;index+=1){runtime.emitTagFrame(tagFrame(index+1,[(index+1)*0.3,0,0]));await act(async()=>{emitTagDetection(worker,{tagId:0,positionX:1});await settleReact();});}
    expect(notices().length).toBeGreaterThan(0);
    await act(async()=>{(globalThis as any).__runPanelTimeouts();await settleReact();});
    expect(notices()).toHaveLength(0);
    unmount(renderer);
  });

  it('publishes changed fusion counts before confirmation and ignores unchanged counts',async()=>{
    const renderer=await mountPanel({});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);
    await act(async()=>{await settleReact();});const worker=panelHarness.workers[0];
    runtime.emitTagFrame(tagFrame(1,[0.3,0,0]));await act(async()=>{emitTagDetection(worker,{tagId:0,positionX:1});await settleReact();});
    const evidence=()=>renderer.root.findByType(LiveTagOverlay).props.evidence[0];
    expect(evidence()).toMatchObject({inlierCount:1,independentViewCount:1,confirmed:false});
    runtime.emitTagFrame(tagFrame(2,[0.6,0,0]));
    await act(async()=>{emitTagDetection(worker,{tagId:0,positionX:1});await settleReact();});
    expect(evidence()).toMatchObject({inlierCount:2,independentViewCount:2,confirmed:false});
    const before=panelHarness.panelRenders;
    runtime.emitTagFrame(tagFrame(3,[0.6,0,0]));
    await act(async()=>{emitTagDetection(worker,{tagId:0,positionX:1});await settleReact();});
    expect(panelHarness.panelRenders).toBe(before);
    unmount(renderer);
  });

  it('keeps the camera view free of developer figures and of the buttons nobody needs: only Finish is left to press',async()=>{
    const renderer=await mountPanel({});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);await act(async()=>{await settleReact();});
    const overlay=renderer.root.findAll((node)=>node.props.className==='xr-immersive-overlay')[0];
    expect(overlay.findAllByType('button').map((button)=>button.props.className)).toEqual(['xr-finish-button']);
    for(const className of ['xr-overlay-scan-grid xr-overlay-scan-grid-compact','xr-overlay-topline','xr-manual-status','xr-overlay-actions','xr-manual-hit-surface'])
      expect(renderer.root.findAll((node)=>node.props.className===className)).toHaveLength(0);
    const labels=[translate('en','xr.ai_check_on'),translate('en','xr.ai_check_off'),translate('en','xr.manual.mark_corners'),translate('en','xr.manual.undo_pin')];
    expect(renderer.root.findAllByType('button').filter((button)=>labels.includes(textOf(button)))).toHaveLength(0);
    unmount(renderer);
  });

  it('still tells the operator what matters while scanning: paused, too fast, move to a new viewpoint',async()=>{
    const renderer=await mountPanel({});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);
    const warnings=()=>renderer.root.findAll((node)=>node.props.className==='xr-overlay-warning'||node.props.className==='xr-overlay-hint').map(textOf).join(' | ');
    await act(async()=>{runtime.setPhase('running',{motionState:'too-fast'});await settleReact();});
    expect(warnings()).toContain(translate('en','xr.manual.move_slower'));
    await act(async()=>{runtime.setPhase('running',{motionState:'stationary'});await settleReact();});
    expect(warnings()).toContain(translate('en','xr.manual.move_viewpoint'));
    await act(async()=>{runtime.setPhase('running',{motionState:'ok',scanPaused:true});await settleReact();});
    expect(warnings()).toContain(translate('en','xr.manual.paused'));
    unmount(renderer);
  });

  it('arms the AI check by itself, without a switch',async()=>{
    optionalMonocularPrior.setEnabled(false);
    const renderer=await mountPanel({});
    expect(optionalMonocularPrior.isEnabled).toBe(true);
    unmount(renderer);
  });

  it('stages the AI frame only while the phone has headroom, and always allows it again once the scan is over',async()=>{
    const snapshot=(pressure:'low'|'medium'|'high',active:number,degraded=false)=>({budget:2,maximumBudget:2,effectiveBudget:2,pressure,degraded,active,structural:active,visual:0});
    const spy=vi.spyOn(liveComputeScheduler,'snapshot');
    const info=vi.spyOn(clientDiagnostics,'info');
    const renderer=await mountPanel({});const runtime=panelHarness.runtimes[0];
    spy.mockReturnValue(snapshot('low',1));
    await startGeometry(runtime);
    expect(optionalMonocularPrior.isStagingAllowed).toBe(true);       /* 1 of 2 workers busy: exactly half is free */
    spy.mockReturnValue(snapshot('low',2));
    await act(async()=>{(globalThis as any).__runPanelIntervals();await settleReact();});
    expect(optionalMonocularPrior.isStagingAllowed).toBe(false);      /* both busy */
    expect(info).toHaveBeenCalledWith('XR_AI_STAGING',expect.objectContaining({allowed:false,active:2,budget:2}));
    spy.mockReturnValue(snapshot('medium',0));
    await act(async()=>{(globalThis as any).__runPanelIntervals();await settleReact();});
    expect(optionalMonocularPrior.isStagingAllowed).toBe(false);      /* idle workers but the phone is under pressure */
    spy.mockReturnValue(snapshot('low',0,true));
    await act(async()=>{(globalThis as any).__runPanelIntervals();await settleReact();});
    expect(optionalMonocularPrior.isStagingAllowed).toBe(false);      /* throttled */
    spy.mockReturnValue(snapshot('low',0));
    await act(async()=>{(globalThis as any).__runPanelIntervals();await settleReact();});
    expect(optionalMonocularPrior.isStagingAllowed).toBe(true);
    spy.mockReturnValue(snapshot('high',2));
    await act(async()=>{(globalThis as any).__runPanelIntervals();await settleReact();});
    expect(optionalMonocularPrior.isStagingAllowed).toBe(false);
    await act(async()=>{runtime.setPhase('ended',{pointCount:1});await settleReact();});
    expect(optionalMonocularPrior.isStagingAllowed).toBe(true);       /* the result is being processed: no gate any more */
    spy.mockRestore();unmount(renderer);
  });

  it('writes the developer telemetry that used to be on screen: state, load, keyframes and what changed on which frame',async()=>{
    const info=vi.spyOn(clientDiagnostics,'info');
    const renderer=await mountPanel({});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);
    await act(async()=>{await settleReact();});
    const events=(name:string)=>info.mock.calls.filter((call)=>call[0]===name).map((call)=>call[1] as Record<string,unknown>);
    expect(events('XR_STATE_CHANGE').length).toBeGreaterThan(0);
    expect(String(events('XR_STATE_CHANGE')[0].changed)).toContain('tags:');
    await act(async()=>{runtime.setPhase('running',{frameCount:420,scanPaused:true,depthAvailable:true});await settleReact();});
    const change=events('XR_STATE_CHANGE').at(-1)!;
    expect(change.frame).toBe(420);expect(String(change.changed)).toContain('paused:false>true');expect(String(change.changed)).toContain('depth:');
    await act(async()=>{runtime.setPhase('running',{frameCount:530,depthFrameCount:500,sampledDepthFrames:60,pointCount:900,polishFrameCount:7,keyframeCount:12});await settleReact();});
    expect(events('XR_KEYFRAME').at(-1)).toMatchObject({n:12,frame:530,depthFrame:500,integrated:60,points:900,polish:7});
    await act(async()=>{runtime.setPhase('running',{frameCount:600,keyframeCount:13});await settleReact();});
    expect(events('XR_KEYFRAME').map((event)=>event.n)).toEqual([12,13]);
    await act(async()=>{(globalThis as any).__runPanelIntervals();await settleReact();});
    const viewport=events('XR_VIEWPORT_STATE').at(-1);const perf=events('XR_PERF_STATE').at(-1);
    expect(viewport).toMatchObject({f:600,kf:13,pts:900,pol:7,pause:true});
    /* the page times only the hand-off of a depth frame; fusion itself is XR_FUSION_STATS */
    expect(perf).toHaveProperty('handoff95');expect(perf).not.toHaveProperty('fus95');expect(perf).toHaveProperty('heapCoarse',true);
    expect(perf).toMatchObject({f:600});expect(perf).toHaveProperty('cpu');expect(perf).toHaveProperty('p95');expect(perf).toHaveProperty('l33');expect(perf).toHaveProperty('press');
    /* The client log keeps 420 characters per line: a longer record would be cut in the middle of its JSON. */
    for(const record of [viewport,perf,change])expect(JSON.stringify(record).length).toBeLessThan(380);
    unmount(renderer);
  });

  describe('AprilTag diagnostics',()=>{
    const running=async()=>{
      const renderer=await mountPanel({objectId:'OBJ_A',sessionId:'SESSION_A'});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);
      await act(async()=>{await settleReact();expect(tagButton(renderer).props['aria-pressed']).toBe(true);});
      return{renderer,runtime,worker:panelHarness.workers[0]};
    };
    const records=(spy:any,name:string):any[]=>spy.mock.calls.filter((call:any[])=>call[0]===name).map((call:any[])=>call[1]);

    it('a failing detector is logged with its reason and count, at most once per five seconds',async()=>{
      let now=10_000;vi.spyOn(performance,'now').mockImplementation(()=>now);
      const warn=vi.spyOn(clientDiagnostics,'warn');const{renderer,runtime}=await running();
      for(const step of [0,1000,2000,6000]){
        now=10_000+step;
        /* after a failure the client starts a new detector worker with the next frame: the error is that one's */
        await act(async()=>{runtime.emitTagFrame(tagFrame());panelHarness.workers.at(-1).emit('error',{});await settleReact();});
      }
      const failed=records(warn,'XR_TAG_DECODE_FAILED');
      expect(failed.map((record)=>record.failures)).toEqual([1,4]);
      expect(String(failed[0].error)).not.toBe('');
      unmount(renderer);
    });

    it('a detector that stops answering still shows: the camera frames themselves bring the record',async()=>{
      let now=10_000;vi.spyOn(performance,'now').mockImplementation(()=>now);
      const info=vi.spyOn(clientDiagnostics,'info');const{renderer,runtime}=await running();
      for(const step of [0,300,600,900,6000]){now=10_000+step;await act(async()=>{runtime.emitTagFrame(tagFrame());await settleReact();});}
      const stats=records(info,'XR_TAG_STATS').at(-1);
      expect(stats).toMatchObject({frames:1,answered:0,failures:0,final:false});
      expect(stats.busyDrops).toBeGreaterThanOrEqual(3);
      expect(stats.intervalMs).toBeGreaterThanOrEqual(5000);
      unmount(renderer);
    });

    it('the end of the scan logs the last window, which was too short for a periodic record',async()=>{
      let now=10_000;vi.spyOn(performance,'now').mockImplementation(()=>now);
      const info=vi.spyOn(clientDiagnostics,'info');const{renderer,runtime,worker}=await running();
      now=10_100;await act(async()=>{runtime.emitTagFrame(tagFrame());emitTagDetection(worker);await settleReact();});
      expect(records(info,'XR_TAG_STATS')).toHaveLength(0);
      await act(async()=>{tagButton(renderer).props.onClick();await settleReact();});
      const stats=records(info,'XR_TAG_STATS');
      expect(stats).toHaveLength(1);
      expect(stats[0]).toMatchObject({final:true,frames:1,answered:1,detections:1,poses:1});
      expect(stats[0].decodeP50).toBeGreaterThanOrEqual(0);
      unmount(renderer);
    });
  });

  it('counts motion switches into one record per interval instead of a state change per switch, and reports the last window at the end',async()=>{
    let now=50_000;vi.spyOn(performance,'now').mockImplementation(()=>now);
    const info=vi.spyOn(clientDiagnostics,'info');
    const renderer=await mountPanel({});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);await act(async()=>{await settleReact();});
    const events=(name:string)=>info.mock.calls.filter((call)=>call[0]===name).map((call)=>call[1] as Record<string,any>);
    await act(async()=>{runtime.setPhase('running',{motionState:'stable'});await settleReact();});
    await act(async()=>{(globalThis as any).__runPanelIntervals();await settleReact();});
    info.mockClear();
    for(const[at,motionState]of[[51_000,'moving'],[51_400,'stable'],[52_000,'too-fast'],[52_100,'stable']] as const){now=at;await act(async()=>{runtime.setPhase('running',{motionState});await settleReact();});}
    expect(events('XR_STATE_CHANGE'),'motion alone writes no state change').toEqual([]);
    now=55_000;await act(async()=>{(globalThis as any).__runPanelIntervals();await settleReact();});
    expect(events('XR_MOTION_STATS')).toEqual([expect.objectContaining({final:false,switches:4,now:'stable',entered:{moving:1,stable:2,'too-fast':1},ms:{stable:4500,moving:400,'too-fast':100}})]);
    expect(JSON.stringify(events('XR_MOTION_STATS')[0]).length).toBeLessThan(380);
    now=56_000;await act(async()=>{(globalThis as any).__runPanelIntervals();await settleReact();});
    expect(events('XR_MOTION_STATS'),'a quiet interval writes nothing').toHaveLength(1);
    /* a critical change is still its own record, and the window the end of the scan cuts short is not lost */
    now=57_000;await act(async()=>{runtime.setPhase('running',{scanPaused:true,motionState:'moving'});await settleReact();});
    expect(String(events('XR_STATE_CHANGE').at(-1)!.changed)).toBe('paused:false>true');
    now=57_500;await act(async()=>{runtime.setPhase('ended',{pointCount:1});await settleReact();});
    expect(events('XR_MOTION_STATS').at(-1)).toMatchObject({final:true,switches:1,now:'moving'});
    unmount(renderer);
  });

  it('stops the periodic telemetry when the scan ends',async()=>{
    const info=vi.spyOn(clientDiagnostics,'info');
    const renderer=await mountPanel({});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);await act(async()=>{await settleReact();});
    await act(async()=>{runtime.setPhase('ended',{pointCount:1});await settleReact();});
    info.mockClear();
    await act(async()=>{(globalThis as any).__runPanelIntervals();await settleReact();});
    expect(info.mock.calls.filter((call)=>call[0]==='XR_VIEWPORT_STATE'||call[0]==='XR_PERF_STATE')).toHaveLength(0);
    unmount(renderer);
  });

  it('does not start recognition and says why when the phone exposes no camera access',async()=>{
    panelHarness.probeCapabilities.mockResolvedValue({...validCapabilities,rawXrRgbApi:false});
    const renderer=await mountPanel({});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);await act(async()=>{await settleReact();});
    expect(runtime.tagCaptureEnables).toBe(0);expect(runtime.tagListeners.size).toBe(0);expect(panelHarness.workers).toHaveLength(0);
    expect(tagButton(renderer).props.disabled).toBe(true);
    expect(renderer.root.findAll((node)=>node.props.className==='xr-overlay-hint').map(textOf).join(' ')).toContain(translate('en','xr.tag.camera_unavailable'));
    unmount(renderer);
  });

  it('tears down tag worker and subscription on unmount without saving registration',async()=>{
    const renderer=await mountPanel({objectId:'OBJ_A',sessionId:'SESSION_A'});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);
    expect(runtime.attached).toBe(true);
    await act(async()=>{await settleReact();expect(tagButton(renderer).props['aria-pressed']).toBe(true);});/* tags start by themselves with the scan */const worker=panelHarness.workers[0];
    expect(worker).toBeDefined();expect(runtime.tagListeners.size).toBe(1);unmount(renderer);await settleReact();
    expect(worker.terminated).toBe(1);expect(runtime.tagUnsubscribes).toBe(1);expect(runtime.tagListeners.size).toBe(0);
    expect(runtime.tagCaptureDisables).toBeGreaterThan(0);expect(panelHarness.saveSessionRegistration).not.toHaveBeenCalled();
  });

  it('returns tag workers and frame subscribers to baseline through 100 mount/unmount cycles',async()=>{
    for(let index=0;index<100;index+=1){
      const renderer=await mountPanel({objectId:`OBJ_${index}`,sessionId:`SESSION_${index}`});const runtime=panelHarness.runtimes.at(-1);
      await startGeometry(runtime);await act(async()=>{await settleReact();expect(tagButton(renderer).props['aria-pressed']).toBe(true);});/* tags start by themselves with the scan */
      const worker=panelHarness.workers.at(-1);expect(worker).toBeDefined();expect(runtime.tagListeners.size).toBe(1);
      unmount(renderer);expect(worker.terminated).toBe(1);expect(runtime.tagUnsubscribes).toBe(1);expect(runtime.tagListeners.size).toBe(0);
    }
    expect(panelHarness.workers).toHaveLength(100);expect(panelHarness.saveSessionRegistration).not.toHaveBeenCalled();
  });

  it('cancels pending detection on unmount and never publishes its late result',async()=>{
    const registration=vi.fn();const renderer=await mountPanel({objectId:'OBJ_A',sessionId:'SESSION_A',onRegistrationChange:registration});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);
    await act(async()=>{await settleReact();expect(tagButton(renderer).props['aria-pressed']).toBe(true);});/* tags start by themselves with the scan */const worker=panelHarness.workers[0];
    runtime.emitTagFrame(tagFrame());
    expect(worker.messages.some((message:any)=>message.type==='detect')).toBe(true);registration.mockClear();unmount(renderer);
    emitTagDetection(worker);await settleReact();expect(registration).not.toHaveBeenCalled();expect(panelHarness.saveSessionRegistration).not.toHaveBeenCalled();
    expect(worker.terminated).toBe(1);expect(runtime.tagListeners.size).toBe(0);
  });

  it('hands the Finished scan over at once, delivers the tag result separately and never saves registration itself',async()=>{
    const registration=vi.fn();const tagResult=vi.fn();const ready=vi.fn();const renderer=await mountPanel({objectId:'OBJ_A',sessionId:'SESSION_A',onRegistrationChange:registration,onPointCloudReady:ready,onTagRegistrationResult:tagResult});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);
    await act(async()=>{await settleReact();expect(tagButton(renderer).props['aria-pressed']).toBe(true);});/* tags start by themselves with the scan */const worker=panelHarness.workers[0];
    runtime.emitTagFrame(tagFrame());emitTagDetection(worker);await act(async()=>{await settleReact();});
    registration.mockClear();ready.mockClear();
    await act(async()=>{runtime.setPhase('ended',{pointCount:1});await settleReact();});await act(async()=>{await settleReact();});
    expect(ready).toHaveBeenCalledTimes(1);expect(ready).toHaveBeenCalledWith(runtime.finalSnapshot,{relockTransform:null,relock:null});
    expect(tagResult).toHaveBeenCalledTimes(1);expect(tagResult.mock.calls[0][1]).toBe(true);expect(tagResult.mock.calls[0][0]).toMatchObject({schema:1,scan_frame_id:null});
    expect(ready.mock.invocationCallOrder[0]).toBeLessThan(tagResult.mock.invocationCallOrder[0]);
    expect(panelHarness.saveSessionRegistration).not.toHaveBeenCalled();expect(registration).not.toHaveBeenCalled();unmount(renderer);
  });

  it('uses camera pose from the captured frame when detector results arrive after the XR pose changes',async()=>{
    const fusionSpy=vi.spyOn(tagObservationFusion,'fuseTagObservations');
    const renderer=await mountPanel({objectId:'OBJ_A',sessionId:'SESSION_A'});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);
    await act(async()=>{await settleReact();expect(tagButton(renderer).props['aria-pressed']).toBe(true);});/* tags start by themselves with the scan */const worker=panelHarness.workers[0];
    runtime.emitTagFrame(tagFrame(10,[0,0,0]));
    await act(async()=>{runtime.setPhase('running',{tracking:true,pose:{position:[10,0,0],orientation:[0,0,0,1],views:1}});emitTagDetection(worker);await settleReact();});
    expect(fusionSpy.mock.calls[0][0][0]).toMatchObject({capturedAtMs:10,cameraPosition:[0,0,0],cameraForward:[0,0,-1]});
    runtime.emitTagFrame(tagFrame(20,[0,0,0]));
    await act(async()=>{runtime.setPhase('running',{tracking:true,pose:{position:[20,0,0],orientation:[0,0,0,1],views:1}});emitTagDetection(worker);await settleReact();});
    /* Two detections from the same camera position are one independent view: not confirmed yet. (The status chips over the camera are gone.) */
    const latest=fusionSpy.mock.results.at(-1)?.value as any;
    expect(latest.byTagId[0]).toMatchObject({independentViewCount:1,confirmed:false});
    unmount(renderer);
  });

  it('does not let a repeated same-view outlier dominate diverse observations',async()=>{
    const tagResult=vi.fn();const renderer=await mountPanel({objectId:'OBJ_A',sessionId:'SESSION_A',onTagRegistrationResult:tagResult});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);
    await act(async()=>{await settleReact();expect(tagButton(renderer).props['aria-pressed']).toBe(true);});/* tags start by themselves with the scan */const worker=panelHarness.workers[0];
    for(let index=0;index<5;index+=1){runtime.emitTagFrame(tagFrame(index+1,[0.3+index*0.3,0,0]));await act(async()=>{emitTagDetection(worker,{positionX:1});await settleReact();});}
    for(let repeat=0;repeat<20;repeat+=1){runtime.emitTagFrame(tagFrame(100+repeat,[10,0,0]));await act(async()=>{emitTagDetection(worker,{positionX:100});await settleReact();});}
    await act(async()=>{runtime.setPhase('ended',{pointCount:1});await settleReact();});await act(async()=>{await settleReact();});
    expect(tagResult).toHaveBeenCalledTimes(1);
    expect(tagResult.mock.calls[0][0].bindings[0]).toMatchObject({tag_id:0,observation_count:6,inlier_count:5,position_scan_m:[1,2,3]});
    unmount(renderer);
  });

  it('announces a scanned device in the scan record and names the pairs whose distance is recalculated',async()=>{
    const renderer=await mountPanel({objectId:'OBJ_A',sessionId:'SESSION_A'});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);
    await act(async()=>{await settleReact();expect(tagButton(renderer).props['aria-pressed']).toBe(true);});/* tags start by themselves with the scan */const worker=panelHarness.workers[0];
    const notices=()=>renderer.root.findAll((node)=>node.props.className==='xr-overlay-hint xr-tag-notice');
    const observe=async(tagId:number,count:number,firstIndex:number)=>{
      for(let index=0;index<count;index+=1){runtime.emitTagFrame(tagFrame(firstIndex+index,[(firstIndex+index)*0.3,0,0]));await act(async()=>{emitTagDetection(worker,{tagId,positionX:tagId+1});await settleReact();});}
    };
    await observe(0,4,1);
    expect(notices()).toHaveLength(0);                                      /* seen, not confirmed yet: nothing is announced */
    await observe(0,1,5);
    expect(notices().map(textOf)).toEqual([translate('en','xr.tag.notice.first',{node:'MAIN'})]);
    expect(notices()[0].props['data-node']).toBe('MAIN');
    await observe(2,5,10);
    expect(notices().map(textOf)).toEqual([
      translate('en','xr.tag.notice.first',{node:'MAIN'}),
      translate('en','xr.tag.notice.recalculating',{node:'G2',pairs:'G2–MAIN'}),
    ]);
    const region=renderer.root.findAll((node)=>node.props.className==='xr-tag-notices')[0];
    expect(region.props.role).toBe('status');expect(region.props['aria-live']).toBe('polite');
    await observe(2,3,20);
    expect(notices()).toHaveLength(2);                                      /* no repeat for a device that is already announced */
    unmount(renderer);
  });

  it('keeps panel fusion input and retained observations bounded through a long tag session',async()=>{
    const original=TagObservationStore.prototype.getObservations;const retainedCounts:number[]=[];
    vi.spyOn(TagObservationStore.prototype,'getObservations').mockImplementation(function(this:TagObservationStore,tagId?:number){
      const observations=original.call(this,tagId);retainedCounts.push(this.retainedCount);return observations;
    });
    const fuseSpy=vi.spyOn(tagObservationFusion,'fuseTagObservations');
    const renderer=await mountPanel({objectId:'OBJ_A',sessionId:'SESSION_A'});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);
    await act(async()=>{await settleReact();expect(tagButton(renderer).props['aria-pressed']).toBe(true);});/* tags start by themselves with the scan */const worker=panelHarness.workers[0];
    for(let index=0;index<60;index+=1){runtime.emitTagFrame(tagFrame(index*330,[index*0.2,0,0]));await act(async()=>{emitTagDetection(worker,{positionX:1});await settleReact();});}
    expect(retainedCounts).toHaveLength(60);expect(Math.max(...retainedCounts)).toBeLessThanOrEqual(48);
    expect(retainedCounts.slice(-10)).toEqual(Array(10).fill(48));
    const lengthsFor = (minObservations:number) => fuseSpy.mock.calls.filter(([,options])=>options?.minObservations===minObservations).map(([observations])=>observations.length);
    for (const minObservations of [3,5]) {
      const lengths = lengthsFor(minObservations);
      expect(lengths).toHaveLength(60);expect(Math.max(...lengths)).toBeLessThanOrEqual(48);
    }
    expect(lengthsFor(5).slice(-10)).toEqual(Array(10).fill(48));
    unmount(renderer);
  });

  it('never accepts detector results after the runtime reports a terminal phase',async()=>{
    vi.useFakeTimers();
    try{
      const ready=vi.fn();const tagResult=vi.fn();const renderer=await mountPanel({objectId:'OBJ_A',sessionId:'SESSION_A',onPointCloudReady:ready,onTagRegistrationResult:tagResult});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);
      await act(async()=>{await settleReact();expect(tagButton(renderer).props['aria-pressed']).toBe(true);});/* tags start by themselves with the scan */const worker=panelHarness.workers[0];
      runtime.emitTagFrame(tagFrame());
      await act(async()=>{runtime.setPhase('ended',{pointCount:1});await settleReact();});
      expect(ready).toHaveBeenCalledWith(runtime.finalSnapshot,{relockTransform:null,relock:null});
      expect(worker.terminated).toBe(1);expect(tagResult).toHaveBeenCalledTimes(1);expect(tagResult.mock.calls[0][1]).toBe(true);
      emitTagDetection(worker);await act(async()=>{await settleReact();});expect(tagResult).toHaveBeenCalledTimes(1);
      expect(panelHarness.saveSessionRegistration).not.toHaveBeenCalled();unmount(renderer);
    }finally{vi.useRealTimers();}
  });

  it('never promotes an interrupted session: no scan hand-over and no tag result',async()=>{
    const ready=vi.fn();const tagResult=vi.fn();const renderer=await mountPanel({objectId:'OBJ_A',sessionId:'SESSION_A',onPointCloudReady:ready,onTagRegistrationResult:tagResult});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);
    ready.mockClear();await act(async()=>{runtime.setPhase('interrupted',{pointCount:5});await settleReact();});await act(async()=>{await settleReact();});
    expect(ready).not.toHaveBeenCalled();expect(tagResult).not.toHaveBeenCalled();expect(panelHarness.saveSessionRegistration).not.toHaveBeenCalled();unmount(renderer);
  });

  it('does not restore or republish the previous registration for a Fresh scan',async()=>{
    panelHarness.loadSessionRegistration.mockResolvedValue(registrationJson('OLD'));const callback=vi.fn();
    const renderer=await mountPanel({scanIntent:'fresh',baseScanFrameId:BASE_ID,objectId:'OBJ_A',sessionId:'SESSION_A',onRegistrationChange:callback});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);
    expect(panelHarness.loadSessionRegistration).not.toHaveBeenCalled();expect(callback).not.toHaveBeenCalled();unmount(renderer);
  });

  it('republishes a Continue registration only when bound to the base scan and the frozen geometry',async()=>{
    const cases:Array<[string,Record<string,unknown>,string|null]>=[
      ['applicable',{},null],
      ['geometry mismatch',{geometry_computed_at_ms:999},translate('en','xr.tag.registration.reason.geometry_mismatch')],
      ['wrong scan generation',{scan_frame_id:'scan-crc32:bbbbbbbb'},translate('en','xr.tag.registration.reason.scan_mismatch')],
      ['legacy unbound',{scan_frame_id:null},translate('en','xr.tag.registration.reason.scan_unbound')],
      ['over threshold',{residual_rms_m:0.3},translate('en','xr.tag.registration.reason.quality')],
    ];
    for(const [,patch,reason] of cases){
      panelHarness.runtimes=[];panelHarness.loadSessionRegistration.mockResolvedValue(registrationJson('S',patch));const callback=vi.fn();
      const renderer=await mountPanel({...CONTINUE,objectId:'OBJ_A',sessionId:'S',onRegistrationChange:callback});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);
      const notices=renderer.root.findAll((node)=>node.props.role==='status').map(textOf).join(' ');
      expect(callback).toHaveBeenCalledTimes(1);
      if(reason===null){expect(callback.mock.calls[0][0]).toMatchObject({session:'S'});expect(notices).not.toContain('was not applied');}
      else{expect(callback.mock.calls[0][0]).toBeNull();expect(notices).toContain(reason);}
      unmount(renderer);
    }
  });

  it('does not issue a registration request when geometry resolves after unmount',async()=>{
    const pending=deferred<ReturnType<typeof listing>>();panelHarness.fetchLocalizationRuns.mockReturnValue(pending.promise);const callback=vi.fn();
    const renderer=await mountPanel({...CONTINUE,objectId:'OBJ_A',sessionId:'SESSION_A',onRegistrationChange:callback});const runtime=panelHarness.runtimes[0];
    await act(async()=>{runtime.setPhase('starting');await settleReact();});expect(panelHarness.fetchLocalizationRuns).toHaveBeenCalledTimes(1);
    unmount(renderer);pending.resolve(listing());await settleReact();expect(panelHarness.loadSessionRegistration).not.toHaveBeenCalled();expect(callback).not.toHaveBeenCalled();
  });

  it('ignores a deferred registration response after unmount',async()=>{
    const pending=deferred<string|null>();panelHarness.loadSessionRegistration.mockReturnValue(pending.promise);const callback=vi.fn();
    const renderer=await mountPanel({...CONTINUE,objectId:'OBJ_A',sessionId:'SESSION_A',onRegistrationChange:callback});const runtime=panelHarness.runtimes[0];
    await act(async()=>{runtime.setPhase('starting');await settleReact();});expect(panelHarness.loadSessionRegistration).toHaveBeenCalledTimes(1);
    unmount(renderer);callback.mockClear();pending.resolve(registrationJson('A'));await settleReact();expect(callback).not.toHaveBeenCalled();
  });

  it('keeps session B geometry and registration when session A resolves last',async()=>{
    const aGeometry=deferred<ReturnType<typeof listing>>();const callbackA=vi.fn();const callbackB=vi.fn();
    panelHarness.fetchLocalizationRuns.mockImplementation((_objectId:string,sessionId:string)=>sessionId==='A'?aGeometry.promise:Promise.resolve(listing()));
    panelHarness.loadSessionRegistration.mockImplementation(async(_objectId:string,sessionId:string)=>registrationJson(sessionId));
    let renderer=await mountPanel({...CONTINUE,objectId:'OBJ_A',sessionId:'A',onRegistrationChange:callbackA});const runtime=panelHarness.runtimes[0];
    await act(async()=>{runtime.setPhase('starting');await settleReact();});
    await act(async()=>{renderer.update(createElement(LocaleProvider,{initialLocale:'en'},createElement(XrRuntimePanel,{...CONTINUE,objectId:'OBJ_B',sessionId:'B',onRegistrationChange:callbackB})));await settleReact();});
    await act(async()=>{await settleReact();});expect(panelHarness.fetchLocalizationRuns).toHaveBeenCalledTimes(2);
    aGeometry.resolve(listing());await act(async()=>{await settleReact();});
    expect(panelHarness.loadSessionRegistration.mock.calls.map((call)=>call[1])).toEqual(['B']);
    expect(callbackA).not.toHaveBeenCalled();expect(callbackB).toHaveBeenCalledTimes(1);expect(callbackB.mock.calls[0][0]).toMatchObject({session:'B'});
    unmount(renderer);
  });

  it('does not let session A registration reach session B callback when A resolves last',async()=>{
    const aRegistration=deferred<string|null>();const callbackA=vi.fn();const callbackB=vi.fn();
    panelHarness.loadSessionRegistration.mockImplementation((_objectId:string,sessionId:string)=>sessionId==='A'?aRegistration.promise:Promise.resolve(registrationJson(sessionId)));
    let renderer=await mountPanel({...CONTINUE,objectId:'OBJ_A',sessionId:'A',onRegistrationChange:callbackA});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);
    expect(panelHarness.loadSessionRegistration.mock.calls.map((call)=>call[1])).toEqual(['A']);
    await act(async()=>{renderer.update(createElement(LocaleProvider,{initialLocale:'en'},createElement(XrRuntimePanel,{...CONTINUE,objectId:'OBJ_B',sessionId:'B',onRegistrationChange:callbackB})));await settleReact();});
    expect(callbackA).not.toHaveBeenCalled();expect(callbackB).toHaveBeenCalledTimes(1);expect(callbackB.mock.calls[0][0]).toMatchObject({session:'B'});
    aRegistration.resolve(registrationJson('A'));await act(async()=>{await settleReact();});
    expect(callbackA).not.toHaveBeenCalled();expect(callbackB).toHaveBeenCalledTimes(1);unmount(renderer);
  });

  it('does not apply a stale registration error after switching sessions',async()=>{
    const oldRegistration=deferred<string|null>();const callback=vi.fn();
    panelHarness.loadSessionRegistration.mockImplementation((_objectId:string,sessionId:string)=>sessionId==='A'?oldRegistration.promise:Promise.resolve(registrationJson('B')));
    let renderer=await mountPanel({...CONTINUE,objectId:'OBJ_A',sessionId:'A',onRegistrationChange:callback});const runtime=panelHarness.runtimes[0];await startGeometry(runtime);
    await act(async()=>{renderer.update(createElement(LocaleProvider,{initialLocale:'en'},createElement(XrRuntimePanel,{...CONTINUE,objectId:'OBJ_B',sessionId:'B',onRegistrationChange:callback})));await settleReact();});
    expect(callback).toHaveBeenCalledTimes(1);expect(callback.mock.calls[0][0]).toMatchObject({session:'B'});
    oldRegistration.reject(new Error('retired registration response'));await act(async()=>{await settleReact();});
    expect(renderer.root.findAll((node)=>node.props.role==='alert').map(textOf).join(' ')).not.toContain('retired registration');unmount(renderer);
  });

  it('survives 100 delayed open/close/session-change cycles without stale loads or callbacks',async()=>{
    const callback=vi.fn();
    for(let index=0;index<100;index+=1){
      const pendingA=deferred<ReturnType<typeof listing>>();const pendingB=deferred<ReturnType<typeof listing>>();
      panelHarness.fetchLocalizationRuns.mockReturnValueOnce(pendingA.promise).mockReturnValueOnce(pendingB.promise);
      let renderer=await mountPanel({objectId:`OBJ_A_${index}`,sessionId:`SESSION_A_${index}`,onRegistrationChange:callback});const runtime=panelHarness.runtimes.at(-1);
      await act(async()=>{runtime.setPhase('starting');await settleReact();});
      await act(async()=>{renderer.update(createElement(LocaleProvider,{initialLocale:'en'},createElement(XrRuntimePanel,{objectId:`OBJ_B_${index}`,sessionId:`SESSION_B_${index}`,onRegistrationChange:callback})));await settleReact();});
      unmount(renderer);pendingA.reject(new Error('retired geometry A'));pendingB.reject(new Error('retired geometry B'));await settleReact();
    }
    expect(panelHarness.fetchLocalizationRuns).toHaveBeenCalledTimes(200);expect(panelHarness.loadSessionRegistration).not.toHaveBeenCalled();expect(callback).not.toHaveBeenCalled();
  });

  it.each(['ended','interrupted'])('stops BLE on %s and prevents later advertisements',async(phase)=>{
    const bluetooth=new PanelBluetooth();vi.stubGlobal('navigator',{bluetooth});browserWindow.isSecureContext=true;
    const renderer=await mountPanel();const runtime=panelHarness.runtimes[0];await startGeometry(runtime);
    const bleButton=renderer.root.findAllByType('button').find((button)=>textOf(button)===translate('en','xr.ble_hints_off'));
    if(bleButton===undefined)throw new Error('Missing BLE hints button.');await act(async()=>{bleButton.props.onClick();await settleReact();});
    expect(bluetooth.liveScans).toBe(1);expect(bluetooth.listeners.size).toBe(1);
    await act(async()=>{runtime.setPhase(phase);await settleReact();});expect(bluetooth.scanStops).toBe(1);expect(bluetooth.listeners.size).toBe(0);
    bluetooth.advertise();expect(bluetooth.liveScans).toBe(0);unmount(renderer);
  });

  it('keeps BLE disabled outside a live XR session',async()=>{
    const bluetooth=new PanelBluetooth();vi.stubGlobal('navigator',{bluetooth});browserWindow.isSecureContext=true;
    const renderer=await mountPanel();
    const bleButton=renderer.root.findAllByType('button').find((button)=>textOf(button)===translate('en','xr.ble_hints_off'));
    if(bleButton===undefined)throw new Error('Missing BLE hints button.');expect(bleButton.props.disabled).toBe(true);
    await act(async()=>{await bleButton.props.onClick();await settleReact();});expect(bluetooth.requestCalls).toBe(0);unmount(renderer);
  });

  it('stops a pending BLE permission request when the XR session ends',async()=>{
    const bluetooth=new PanelBluetooth();const pending=deferred<{stop():void}>();bluetooth.nextRequest=pending.promise;vi.stubGlobal('navigator',{bluetooth});browserWindow.isSecureContext=true;
    const renderer=await mountPanel();const runtime=panelHarness.runtimes[0];await startGeometry(runtime);
    const bleButton=renderer.root.findAllByType('button').find((button)=>textOf(button)===translate('en','xr.ble_hints_off'));
    if(bleButton===undefined)throw new Error('Missing BLE hints button.');await act(async()=>{bleButton.props.onClick();await settleReact();});expect(bluetooth.requestCalls).toBe(1);
    await act(async()=>{runtime.setPhase('ended');await settleReact();});const late=bluetooth.createScan();pending.resolve(late);await act(async()=>{await settleReact();});
    expect(bluetooth.scanStops).toBe(1);expect(bluetooth.liveScans).toBe(0);expect(bluetooth.listeners.size).toBe(0);unmount(renderer);
  });

  it('returns BLE handles and listeners to baseline through 100 delayed panel unmounts',async()=>{
    browserWindow.isSecureContext=true;
    for(let index=0;index<100;index+=1){
      const bluetooth=new PanelBluetooth();const pending=deferred<{stop():void}>();bluetooth.nextRequest=pending.promise;vi.stubGlobal('navigator',{bluetooth});
      const renderer=await mountPanel();const runtime=panelHarness.runtimes.at(-1);
      await act(async()=>{runtime.setPhase('running');await settleReact();});
      const button=renderer.root.findAllByType('button').find((candidate)=>textOf(candidate)===translate('en','xr.ble_hints_off'));
      if(button===undefined)throw new Error('Missing BLE hints button.');await act(async()=>{button.props.onClick();await settleReact();});
      expect(bluetooth.listeners.size).toBe(1);unmount(renderer);const late=bluetooth.createScan();pending.resolve(late);await settleReact();bluetooth.advertise();
      expect(bluetooth.scanStops).toBe(1);expect(bluetooth.liveScans).toBe(0);expect(bluetooth.listeners.size).toBe(0);
    }
  });
});

describe('prepared XR session handoff (issue #21)', () => {
  it('initializes Fresh once and passes real sensor estimates when React skips starting', async () => {
    const runtime: any = new WebXrRuntime();
    runtime.start = async () => { runtime.generation++; runtime.setPhase('starting'); runtime.setPhase('running'); };
    const launch = new ScanLaunch(runtime);
    await launch.reserve(Promise.resolve(new FakeXrSession() as unknown as XrSessionLike));
    const anchors = vi.fn(), points = vi.fn();
    const renderer = await mountPanel({ preparedScan: launch, preparedScanDecision: 'ready', objectId: 'OBJ', sessionId: null, onTagAnchors: anchors, onPointCloudReady: points });
    const worker = panelHarness.workers[0];
    for (const id of [0, 1, 2]) for (let i = 0; i < 5; i++) {
      runtime.emitTagFrame(tagFrame(1000 + id * 100 + i, [i * .2, 0, 0]));
      await act(async () => { emitTagDetection(worker, { tagId: id, positionX: 1 + id * .3, positionZ: id === 2 ? 1 : 0 }); await settleReact(); });
    }
    await act(async () => { runtime.setPhase('ended', { pointCount: 2013 }); await settleReact(); });
    expect(anchors).toHaveBeenCalledExactlyOnceWith(expect.arrayContaining([
      expect.objectContaining({tagId:0,positionScan:[1,2,3]}), expect.objectContaining({tagId:2,positionScan:[1.6,2,4]}),
    ]));
    expect(points.mock.calls.filter(([point]) => point === null)).toHaveLength(1);
    unmount(renderer);
    await launch.close();
  });
  async function reserve() {
    const runtime = new WebXrRuntime();
    const session = new FakeXrSession();
    const preparedScan = new ScanLaunch(runtime);
    await preparedScan.reserve(Promise.resolve(session as unknown as XrSessionLike));
    return { preparedScan, runtime, session };
  }

  it('uses one runtime and does not detach or request again on Strict Mode replay or a remount', async () => {
    const { preparedScan, runtime } = await reserve();
    const props = { preparedScan, preparedScanDecision: 'ready' as const, objectId: 'OBJ_1', sessionId: null };
    let renderer = await mountPanel(props, true);
    expect(runtime.getLifecycleGeneration()).toBe(1);
    expect(panelHarness.runtimes).toEqual([runtime]);
    expect(panelHarness.runtimes[0].attachCalls).toBe(1);
    unmount(renderer);
    renderer = await mountPanel(props, true);
    expect(runtime.getLifecycleGeneration()).toBe(1);
    expect(panelHarness.runtimes[0].detachCalls).toBe(0);
    unmount(renderer);
    await preparedScan.close();
    expect(panelHarness.runtimes[0].disposed).toBe(1);
  });

  it('does not start capture before restore or replace a newly found saved scan', async () => {
    const { preparedScan, runtime, session } = await reserve();
    const waiting = await mountPanel({ preparedScan, preparedScanDecision: 'waiting' }, true);
    expect(runtime.getLifecycleGeneration()).toBe(0);
    unmount(waiting);
    const discard = vi.fn(() => { void preparedScan.close(); });
    const viewer = await mountPanel({ preparedScan, preparedScanDecision: 'discard', savedScanAvailable: true, onPreparedScanDiscard: discard });
    expect(runtime.getLifecycleGeneration()).toBe(0);
    expect(discard).toHaveBeenCalled();
    expect(session.endCalls).toBe(1);
    unmount(viewer);
  });
});

/* Issue #45, gate 1: a Continue scan is tied to the saved scan by known tags before any depth of the new session is used. */
describe('tag-locked Continue (issue #45)',()=>{
  it('blocks Continue before XR for the real Phone Lab G1/G3/G4 collinear base', async () => {
    const base = decodeTagPositions(phoneLabTags);
    const renderer = await mountPanel({ savedScanAvailable: true, baseScanFrameId: base.scan_frame_id, getRelockBase: () => base });
    const buttons = renderer.root.findAllByType('button');
    expect(buttons.find((button) => textOf(button) === translate('en', 'xr.continue_scan'))?.props.disabled).toBe(true);
    expect(buttons.find((button) => textOf(button) === translate('en', 'xr.scan_again'))?.props.disabled).toBe(false);
    unmount(renderer);
  });
  /* The mocked pose puts a tag at WebXR (x, 2, 3 + z), i.e. project (x, -(3 + z), 2) metres; the saved layout below is that same placement, so B = A. */
  const TAGS=[{tagId:0,x:1,z:0},{tagId:1,x:2.5,z:0.4},{tagId:2,x:1.6,z:-1.1}];
  const projectMm=(tag:{x:number;z:number}):[number,number,number]=>[tag.x*1000,-(3+tag.z)*1000,2000];
  const node=(tag:typeof TAGS[number],confirmed=true)=>{const [x,y,z]=projectMm(tag);const [mx,my,mz]=projectMm(TAGS[0]);return{node_id:tag.tagId,tag_id:tag.tagId,x_mm:x-mx,y_mm:y-my,z_mm:z-mz,uncertainty_mm:3,confirmed,observations:confirmed?9:1,views:confirmed?4:1};};
  const artifact=(confirmedCount=3)=>({schema:1,kind:'tag-positions',frame:'sensor_z_up',scan_frame_id:BASE_ID,created_at_ms:1,geometry_computed_at_ms:null,
    main_scan_position_mm:projectMm(TAGS[0]),weakest_main_triangle_height_mm:400,nodes:TAGS.map((tag,index)=>node(tag,index<confirmedCount))} as any);
  const props=(extra:Record<string,unknown>={})=>({objectId:'OBJ_A',sessionId:'SESSION_A',scanIntent:'continue' as const,baseScanFrameId:BASE_ID,getRelockBase:()=>artifact(),...extra});
  const hint=(renderer:ReactTestRenderer,kind:string)=>renderer.root.findAll((n)=>n.props['data-relock']===kind);
  const finish=(renderer:ReactTestRenderer)=>renderer.root.findAllByType('button').find((button)=>button.props.className==='xr-finish-button')!;
  const observe=async(runtime:any,worker:any,tag:typeof TAGS[number],count:number,firstIndex:number,at?:{x:number;z:number})=>{
    for(let i=0;i<count;i+=1){runtime.emitTagFrame(tagFrame(firstIndex+i,[(firstIndex+i)*0.3,0,0]));await act(async()=>{emitTagDetection(worker,{tagId:tag.tagId,positionX:(at??tag).x,positionZ:(at??tag).z});await settleReact();});}
  };
  async function startContinue(extra:Record<string,unknown>={}){
    const renderer=await mountPanel(props(extra));const runtime=panelHarness.runtimes[0];await startGeometry(runtime);
    await act(async()=>{await settleReact();});const worker=panelHarness.workers[0];return{renderer,runtime,worker};
  }

  async function observeGroup(runtime:any, worker:any, tags:readonly {tagId:number;x:number;z:number}[], time:number, count:number, shiftX=0, independentViews=false){
    for(let i=0;i<count;i++){
      runtime.emitTagFrame(tagFrame(time+i,[independentViews ? i*0.2 : 0,0,0]));
      const request=worker.messages.filter((item:any)=>item.type==='detect').at(-1);
      const detections=tags.map(({tagId,x,z})=>({tagId,corners:[[x+shiftX,z],[x+shiftX+1,z],[x+shiftX+1,z+1],[x+shiftX,z+1]],hammingDistance:0}));
      await act(async()=>{worker.emit('message',{type:'result',requestId:request.requestId,epoch:request.epoch,detections});await settleReact();});
    }
  }

  it('filters actual finalFusion centres against the accepted worker transform before making any Continue tag result', async () => {
    const base = decodeTagPositions(phoneLabRelockTags);
    const measured = [[212,-474,839],[-327,416,802],[-126,421,809],[-411,340,898],[-380,275,890]];
    const saved = relocalization.relockBaseTags(base,base.scan_frame_id).map(tag => ({ ...tag, confirmed: true }));
    const pose = vi.spyOn(tagPose,'estimateTagPose').mockImplementation(input => {
      const [x,y,z] = measured[input.corners[0][0]];
      return { ok:true, positionScan:[x/1000,z/1000,-y/1000],rotationScan:[1,0,0,0,1,0,0,0,1],
        distanceM:1,reprojectionErrorNorm:0,capturedAtMs:input.capturedAtMs,cameraPosition:input.cameraPosition,cameraForward:input.cameraForward };
    });
    panelHarness.fetchLocalizationRuns.mockResolvedValue({geometry:{...geometry(),provenance:{topology_mode:'remote_only'}}});
    const ready=vi.fn(), registration=vi.fn(), anchors=vi.fn();
    try {
      const {renderer,runtime,worker}=await startContinue({baseScanFrameId:base.scan_frame_id,getRelockBase:()=>base,
        onPointCloudReady:ready,onTagAnchors:anchors,onTagRegistrationResult:registration});
      await observeGroup(runtime,worker,measured.map((_,tagId)=>({tagId,x:tagId,z:0})),100,6,0,true);
      await act(async()=>{await finish(renderer).props.onClick();await settleReact();});
      const meta=ready.mock.lastCall![1] as NonNullable<Parameters<NonNullable<ComponentProps<typeof XrRuntimePanel>['onPointCloudReady']>>[1]>;
      expect(meta).toMatchObject({relock:{supportTagIds:[0,1,2]},firstDepthLock:{yaw:0,tx:0,ty:0,tz:0}});
      expect(meta.tagCorrespondences?.map(({ tagId, a, b }) => ({ tagId, a, b }))).toEqual(
        measured.slice(0,3).map((position,tagId) => ({ tagId, a: position, b: position })),
      );
      const result=meta.resolveTags!(meta.relockTransform!,saved);
      expect(result.anchors.map(tag=>tag.tagId)).toEqual([0,1,2]);
      expect(result.registration?.bindings.map(tag=>tag.tag_id)).toEqual([0,1,2]);
      expect(result.registration?.geophone_positions?.positions.map(tag=>tag.tag_id)).toEqual([1,2]);
      const withoutG4=meta.resolveTags!(meta.relockTransform!,saved.filter(tag=>tag.tagId!==4));
      expect(withoutG4.anchors.map(tag=>tag.tagId)).toEqual([0,1,2,4]);
      expect(withoutG4.registration?.geophone_positions?.positions.map(tag=>tag.tag_id)).toEqual([1,2,4]);
      // Same fit IDs, yet none of their actual centres pass a 30 mm change from the worker.
      const refined=meta.resolveTags!({...meta.relockTransform!,tx:0.03},saved);
      expect(refined.anchors).toEqual([]);
      expect(refined.registration?.bindings).toEqual([]);
      expect(refined.registration?.geophone_positions).toBeUndefined();
      expect(anchors).not.toHaveBeenCalled();
      expect(registration).not.toHaveBeenCalled();
    } finally { pose.mockRestore(); }
  });

  it.each([false,true])('allows an alternate lock only if the historical exclusion predates depth (already open: %s)', async alreadyOpen => {
    const base = decodeTagPositions(phoneLabRelockTags);
    const points = relocalization.relockBaseTags(base,base.scan_frame_id);
    const pose = vi.spyOn(tagPose,'estimateTagPose').mockImplementation(input => {
      const tagId = input.corners[0][0];
      const [x,y,z] = points.find(point=>point.tagId===tagId)!.positionMm;
      return { ok:true, positionScan:[x/1000+input.corners[0][1],z/1000,-y/1000],rotationScan:[1,0,0,0,1,0,0,0,1],distanceM:1,reprojectionErrorNorm:0,capturedAtMs:input.capturedAtMs,cameraPosition:input.cameraPosition, cameraForward:input.cameraForward };
    });
    try {
      const ready=vi.fn();
      const {renderer,runtime,worker}=await startContinue({baseScanFrameId:base.scan_frame_id,getRelockBase:()=>base,onPointCloudReady:ready});
      const alternative=[0,1,2].map(tagId=>({tagId,x:tagId,z:0}));
      if (alreadyOpen) await observeGroup(runtime,worker,alternative,10,6,0,true);
      await observeGroup(runtime,worker,[{tagId:3,x:3,z:0}],100,4,0,true);
      // the reference position was held for several seconds, so it is established and a later departure is a real move
      await observeGroup(runtime,worker,[{tagId:3,x:3,z:0}],4000,1,0,true);
      await observeGroup(runtime,worker,[{tagId:3,x:3,z:0.12}],5000,4,0,true);
      expect(runtime.depthGateCalls).toEqual(alreadyOpen?[true,false,true]:[true]);
      await observeGroup(runtime,worker,alternative,6000,6,0,true);
      expect(runtime.depthGateCalls).toEqual(alreadyOpen?[true,false,true]:[true,false]);
      await act(async()=>{await finish(renderer).props.onClick();await settleReact();});
      expect(ready.mock.lastCall?.[1]).toMatchObject(alreadyOpen
        ? {relockTransform:null,relock:{reason:'frame_jump'}}
        : {relockTransform:{yaw:0,tx:0,ty:0,tz:0},relock:{supportTagIds:[0,1,2]}});
    } finally { pose.mockRestore(); }
  });

  it('rejects cumulative refinements measured from the first depth lock', async () => {
    const points = [[0,1667,800],[55,1667,800],[0,1722,800]];
    const base = {...artifact(), main_scan_position_mm:points[0], nodes:points.map(([x,y,z],id)=>({
      ...node(TAGS[id]), x_mm:x-points[0][0],y_mm:y-points[0][1],z_mm:z-points[0][2]
    }))};
    const pose = vi.spyOn(tagPose,'estimateTagPose').mockImplementation(input => {
      const step = Math.floor((input.capturedAtMs!-100)/16000);
      const [x,y,z] = points[input.corners[0][0]];
      const dx=x/1000-0.025*step, dy=y/1000, c=Math.cos(0.015*step), s=Math.sin(0.015*step);
      return {ok:true,positionScan:[c*dx+s*dy,z/1000,s*dx-c*dy],rotationScan:[1,0,0,0,1,0,0,0,1],distanceM:1,reprojectionErrorNorm:0,capturedAtMs:input.capturedAtMs,cameraPosition:input.cameraPosition};
    });
    try {
      const ready=vi.fn();
      const {renderer,runtime,worker}=await startContinue({getRelockBase:()=>base,onPointCloudReady:ready});
      for (let i=0;i<=5;i++) {
        await observeGroup(runtime,worker,[0,1,2].map(tagId=>({tagId,x:tagId,z:0})),100+i*16000,4,0,true);
        expect(runtime.depthGate).toBe(i>=4);
      }
      expect(runtime.depthGateCalls).toEqual([true,false,true]);
      expect(runtime.discardUnstableCapture).not.toHaveBeenCalled();
      await act(async()=>{await finish(renderer).props.onClick();await settleReact();});
      expect(ready.mock.lastCall?.[1]).toMatchObject({relockTransform:null,relock:{reason:'transform_shift'}});
    } finally { pose.mockRestore(); }
  });

  it.each(['fresh','continue'] as const)('%s: an interrupted Finish ignores a pending tag from the previous spatial epoch (Fresh quarantines, Continue keeps the certified prefix)', async intent=>{
    const ready=vi.fn();
    const anchors=vi.fn();
    const register=vi.fn();
    const callbacks={onPointCloudReady:ready,onTagAnchors:anchors,onTagRegistrationResult:register};
    const renderer=await mountPanel(intent==='continue' ? props(callbacks) : callbacks);
    const runtime=panelHarness.runtimes[0];
    await startGeometry(runtime);
    const worker=panelHarness.workers[0];
    await observeGroup(runtime,worker,TAGS,100,5,0,true);
    if(intent==='continue') expect(hint(renderer,'aligned')).toHaveLength(1);
    const estimate=vi.spyOn(tagPose,'estimateTagPose');
    runtime.emitTagFrame(tagFrame(1001));
    const request=worker.messages.filter((item:any)=>item.type==='detect').at(-1);
    await act(async()=>{runtime.setPhase('running',{originReset:true,spatialEpoch:2,spatialInterruption:'reference-reset'});await settleReact();});
    expect(renderer.root.findByType(LiveTagOverlay).props.active).toBe(false);
    runtime.getUnverifiedSnapshot=vi.fn(()=>({...makeValidScanSnapshot(),sampledDepthFrames:4}));
    const uploads:string[]=[];
    (globalThis as {__phoneLab?:unknown}).__phoneLab={capture:(name:string)=>{uploads.push(name);}};
    await act(async()=>{
      worker.emit('message',{type:'result',requestId:request.requestId,epoch:request.epoch,detections:TAGS.map(({tagId,x,z})=>({
        tagId,corners:[[x+0.46,z],[x+1.46,z],[x+1.46,z+1],[x+0.46,z+1]],hammingDistance:0,
      }))});
      await settleReact();
      expect(estimate.mock.calls.filter(([input])=>input.capturedAtMs===1001)).toHaveLength(0);
      await finish(renderer).props.onClick();
      await settleReact();
    });
    if(intent==='fresh') expect(ready.mock.calls).toEqual([[null]]);
    else {
      // Issue #45: Continue hands over the certified prefix (everything admitted before the interruption) with its relock transform;
      // the obsolete-epoch tag result above still contributed nothing.
      expect(ready.mock.calls).toHaveLength(2);
      expect(ready.mock.lastCall?.[0]).toMatchObject({sampledDepthFrames:4});
      expect(ready.mock.lastCall?.[1]).toMatchObject({relockTransform:expect.anything()});
    }
    expect(anchors).not.toHaveBeenCalled();
    expect(register).not.toHaveBeenCalled();
    expect(runtime.getUnverifiedSnapshot).toHaveBeenCalledOnce();
    // Issue #45: the unverified fragment is debug evidence. The operator sees no download button; the bytes go to the PC log folder.
    expect(renderer.root.findAllByType('button').map(textOf)).not.toContain(translate('en','xr.capture.fragment_download'));
    expect(uploads).toContain('unverified_fragment');
    delete (globalThis as {__phoneLab?:unknown}).__phoneLab;
    estimate.mockRestore();
  });
  it('Fresh revokes confirmation as soon as spatial evidence excludes a marker',async()=>{
    const anchors=vi.fn();
    const renderer=await mountPanel({onTagAnchors:anchors});
    const runtime=panelHarness.runtimes[0];
    await startGeometry(runtime);
    const worker=panelHarness.workers[0];
    await observeGroup(runtime,worker,TAGS,100,5,0,true);
    const tracker=renderer.root.findByType(LiveTagOverlay).props.tracker;
    const g2=()=>tracker.states().find(({tagId}: {tagId:number})=>tagId===2);
    expect(g2().status).toBe('CONFIRMED_3D');
    const notices=()=>renderer.root.findAllByProps({className:'xr-overlay-hint xr-tag-notice'}).map(textOf);
    expect(notices().some(line=>line.includes('G2'))).toBe(true);
    await observeGroup(runtime,worker,TAGS,4000,1,0,true);
    await observeGroup(runtime,worker,[TAGS[2]],5000,2,0.12,true);
    await observeGroup(runtime,worker,[TAGS[0]],5200,1,0,true);
    const liveStatus=g2().status;
    expect(notices().some(line=>line.includes('G2'))).toBe(false);
    expect(renderer.root.findByType(LiveTagOverlay).props.evidence[2]).toBeUndefined();
    await act(async()=>{finish(renderer).props.onClick();await settleReact();});
    const excluded=anchors.mock.lastCall?.[1];
    expect(excluded).toEqual([2]);
    expect(liveStatus).toBe('POSE_ESTIMATED');
  });

  it('excludes a moved support from the relock fit and invalidates any transform that used it', async () => {
    const fit = vi.spyOn(relocalization, 'evaluateRelock');
    const { renderer, runtime, worker } = await startContinue();
    await observeGroup(runtime, worker, TAGS, 100, 3);
    expect(hint(renderer, 'aligned')).toHaveLength(1);
    await observeGroup(runtime, worker, [TAGS[1]], 1000, 4, 0.12, true);
    expect(runtime.depthGate).toBe(true);
    const fitted = fit.mock.calls.length;
    await observeGroup(runtime, worker, TAGS, 20000, 4);
    expect(fit.mock.calls.length).toBe(fitted);
    expect(hint(renderer, 'aligned')).toHaveLength(0);
    fit.mockRestore();
  });

  it.each(['standard', 'remote_only'])('excludes a moved tag from %s registration and reports its exclusion', async topology => {
    if (topology === 'remote_only') panelHarness.fetchLocalizationRuns.mockResolvedValue({
      geometry: { ...geometry(), provenance: { topology_mode: topology } },
    });
    const anchors = vi.fn();
    const registration = vi.fn();
    const renderer = await mountPanel({ objectId: 'OBJ_A', sessionId: 'SESSION_A', onTagAnchors: anchors, onTagRegistrationResult: registration });
    const runtime = panelHarness.runtimes[0];
    await startGeometry(runtime);
    const worker = panelHarness.workers[0];
    await observeGroup(runtime, worker, [...TAGS,{tagId:3,x:2,z:-1}], 100, 6, 0, true);
    await observeGroup(runtime, worker, [...TAGS,{tagId:3,x:2,z:-1}], 4000, 1, 0, true);
    await observeGroup(runtime, worker, [TAGS[1]], 5000, 4, 0.12, true);
    await act(async () => { finish(renderer).props.onClick(); await settleReact(); });
    expect(registration.mock.lastCall?.[0]?.bindings.map((binding: { tag_id: number }) => binding.tag_id)).toEqual([0, 2, 3]);
    expect(anchors.mock.lastCall?.[1]).toEqual([1]);
    if (topology === 'remote_only') expect(registration.mock.lastCall?.[0]?.geophone_positions.positions).toEqual([
      { node_id: 2, tag_id: 2, x_mm: 1600, y_mm: -1900, z_mm: 2000 },
      { node_id: 3, tag_id: 3, x_mm: 2000, y_mm: -2000, z_mm: 2000 },
    ]);
  });

  it('rejects Finish when the final detector frame times out, before handing off geometry', async () => {
    vi.useFakeTimers();
    try {
      const ready = vi.fn();
      const renderer = await mountPanel({ onPointCloudReady: ready });
      const runtime = panelHarness.runtimes[0];
      await startGeometry(runtime);
      const worker = panelHarness.workers[0];
      await observeGroup(runtime, worker, TAGS, 100, 3);
      await observeGroup(runtime, worker, TAGS, 1000, 1, 0.46);
      runtime.emitTagFrame(tagFrame(1001));
      await act(async () => {
        finish(renderer).props.onClick();
        await vi.advanceTimersByTimeAsync(3001);
        await settleReact();
      });
      expect(ready.mock.calls).toEqual([[null]]);
      expect(runtime.discardUnstableCapture).toHaveBeenCalledOnce();
      emitTagDetection(worker);
      await act(async () => { await settleReact(); });
      expect(ready.mock.calls).toEqual([[null]]);
    } finally { vi.useRealTimers(); }
  });

  it('Fresh ranks G2 then MAIN, counts separate same-view frames, and saves the assessed anchors at Finish', async () => {
    const sent = vi.fn();
    const renderer = await mountPanel({onTagAnchors:sent});
    const runtime = panelHarness.runtimes[0];
    await startGeometry(runtime);
    const worker = panelHarness.workers[0];
    const base = decodeTagPositions(phoneLabTags);
    const tags = base.nodes.map((node) => ({tagId:node.tag_id,x:node.x_mm/1000,z:-node.y_mm/1000}));
    const state = (name:string) => renderer.root.findByProps({'data-fresh-relock':name});
    expect(textOf(state('insufficient_tags'))).toContain(translate('en','xr.relock.fresh.insufficient_tags'));
    await observeGroup(runtime,worker,tags,1000,2);
    await observeGroup(runtime,worker,[tags[1],tags[3],tags[4]],1330,1);
    expect(textOf(state('collinear'))).toContain(translate('en','xr.relock.fresh.confirm_alternative',{tag:'G2',alternative:'MAIN'}));
    await observeGroup(runtime,worker,[tags[2]],1001,1); // replay of the already counted capture
    expect(state('collinear')).toBeDefined();
    await observeGroup(runtime,worker,[tags[2]],1660,1);
    expect(textOf(state('ready'))).toContain(translate('en','xr.relock.fresh.ready'));
    expect(sent).not.toHaveBeenCalled();
    await act(async()=>{finish(renderer).props.onClick();await settleReact();});
    const anchors = sent.mock.calls[0][0];
    expect(anchors.find((anchor:any)=>anchor.tagId===2)).toMatchObject({observationCount:3,independentViewCount:1,confirmed:false});
    expect(assessFreshRelock(anchors).status).toBe('ready');
  });

  it('offers ordinary Finish for useful Fresh points before the tags are ready', async () => {
    const ready = vi.fn();
    const sent = vi.fn();
    const renderer = await mountPanel({onPointCloudReady:ready,onTagAnchors:sent});
    const runtime = panelHarness.runtimes[0];
    await startGeometry(runtime);
    await act(async()=>{runtime.setPhase('running',{pointCount:2013});await settleReact();});
    expect(renderer.root.findByProps({'data-fresh-relock':'insufficient_tags'})).toBeDefined();
    expect(textOf(finish(renderer))).toBe(translate('en','xr.finish_save'));
    expect(finish(renderer).props.disabled).toBe(false);
    await act(async()=>{finish(renderer).props.onClick();await settleReact();});
    expect(ready).toHaveBeenLastCalledWith(runtime.finalSnapshot,{relockTransform:null,relock:null});
    expect(sent).toHaveBeenCalledWith([]);
  });

  it('adopts stronger support, keeps new MAIN out of the fit and separates final collinear refinement',async()=>{
    const remote=[{tagId:1,x:1,z:0},{tagId:2,x:1.1,z:0.5},{tagId:3,x:1.5,z:0},{tagId:4,x:2,z:0}];
    const [g1,g2,g3,g4]=remote;
    const ready=vi.fn();
    const {renderer,runtime,worker}=await startContinue({onPointCloudReady:ready,getRelockBase:()=>({...artifact(),nodes:[node(TAGS[0],false),...remote.map((tag)=>node(tag))]})});
    const markers=()=>renderer.root.findByType(LiveTagOverlay).props.relock;
    await observeGroup(runtime,worker,[g1,g2,g4],1,3);
    await observeGroup(runtime,worker,[g3,TAGS[0]],10,3);
    expect(markers()).toEqual({known:[1,2,3,4],evidenced:[1,2,3,4],consistent:[1,2,3,4],support:[1,2,3,4]});
    const evidence=()=>renderer.root.findByType(LiveTagOverlay).props.evidence[0];
    expect(evidence()).toMatchObject({inlierCount:1,independentViewCount:1,confirmed:false});
    await observeGroup(runtime,worker,[TAGS[0]],100,5,0,true);
    expect(evidence()).toMatchObject({inlierCount:5,independentViewCount:5,confirmed:true});
    expect(markers().evidenced).not.toContain(0);

    await observeGroup(runtime,worker,[g1],20000,1,0.006);
    await observeGroup(runtime,worker,[g2,g3,g4],20010,3,0.006);
    expect(markers().support).toEqual([2,3,4]);
    await observeGroup(runtime,worker,[g1],20020,3,0.006);
    expect(markers()).toEqual({known:[1,2,3,4],evidenced:[1,2,3,4],consistent:[1,2,3,4],support:[1,2,3,4]});

    await observeGroup(runtime,worker,[g2],40000,1,0.006);
    expect(markers().support).toEqual([1,2,3,4]);
    expect(hint(renderer,'aligned')).toHaveLength(1);
    await act(async()=>{runtime.setPhase('ended',{pointCount:100});await settleReact();});
    expect(ready.mock.calls.at(-1)?.[1]).toMatchObject({
      relockTransform: {tx:expect.closeTo(-0.006,5)},
      relock: {reason:null,supportTagIds:[1,2,3,4],lastCandidate:{reason:'collinear',foundTagIds:[1,3,4],usedTagIds:[]}},
    });
  });

  it('discards a rigid rotation of the same three supports even without a reference-space reset',async()=>{
    const warn=vi.spyOn(clientDiagnostics,'warn');
    const {runtime,worker}=await startContinue();
    await observeGroup(runtime,worker,TAGS,1,3);
    const turn=0.08;
    const rotated=TAGS.map(({tagId,x,z})=>({tagId,x:x*Math.cos(turn)-(3+z)*Math.sin(turn),z:x*Math.sin(turn)+(3+z)*Math.cos(turn)-3}));
    await observeGroup(runtime,worker,rotated,20000,3);
    expect(runtime.quarantineSpatialVeto).toHaveBeenCalledOnce();
    expect(warn).toHaveBeenCalledWith('XR_COMMON_SPATIAL_SHIFT',expect.objectContaining({shift:expect.arrayContaining([{tagId:2,displacement:expect.any(Array)}])}));
    warn.mockRestore();
  });

  it('discards a confirmed common translation of the same three supports before Finish',async()=>{
    const warn=vi.spyOn(clientDiagnostics,'warn');
    const points=vi.fn();
    const {renderer,runtime,worker}=await startContinue({onPointCloudReady:points});
    await observeGroup(runtime,worker,TAGS,1,3);
    await observeGroup(runtime,worker,TAGS,20000,2,0.12);
    expect(runtime.quarantineSpatialVeto).toHaveBeenCalledOnce();
    expect(points.mock.calls).toEqual([[null]]);
    expect(renderer.root.findAllByProps({role:'alert'}).map(textOf)).toContain(translate('en','xr.capture.spatial_shift'));
    expect(warn).toHaveBeenCalledWith('XR_COMMON_SPATIAL_SHIFT',expect.objectContaining({
      evidence:expect.objectContaining({kind:'translation',witnesses:expect.arrayContaining([expect.objectContaining({tagId:0,ageMs:0})])}),
      shift:TAGS.map(({tagId})=>({tagId,displacement:[expect.closeTo(0.12,8),expect.closeTo(0,8),expect.closeTo(0,8)]})),
    }));
    warn.mockRestore();
  });

  describe('the live mesh setting',()=>{
    const selectOf=(renderer:ReactTestRenderer)=>renderer.root.findAll((node)=>node.type==='select'&&node.parent?.props.className==='xr-live-mesh-setting')[0];
    it('offers Auto, Always on and Off, defaults to Auto and tells the runtime',async()=>{
      const{renderer,runtime}=await startContinue();
      const select=selectOf(renderer);
      expect(select.props.value).toBe('auto');
      expect(select.findAllByType('option').map((option)=>[option.props.value,textOf(option)])).toEqual([
        ['auto',translate('en','xr.live_mesh.auto')],['on',translate('en','xr.live_mesh.on')],['off',translate('en','xr.live_mesh.off')]]);
      expect(runtime.liveMeshModes.at(-1)).toBe('auto');
      unmount(renderer);
    });
    it('a choice reaches the runtime and is remembered; an unknown value is refused',async()=>{
      const stored:Record<string,string>={};
      browserWindow.localStorage={getItem:(key)=>stored[key]??null,setItem:(key,value)=>{stored[key]=value;}};
      const{renderer,runtime}=await startContinue();
      await act(async()=>{selectOf(renderer).props.onChange({target:{value:'off'}});await settleReact();});
      expect(runtime.liveMeshModes.at(-1)).toBe('off');
      expect(stored['geolocator.liveMesh']).toBe('off');
      await act(async()=>{selectOf(renderer).props.onChange({target:{value:'bogus'}});await settleReact();});
      expect(runtime.liveMeshModes.at(-1)).toBe('off');
      expect(stored['geolocator.liveMesh']).toBe('off');
      unmount(renderer);
      panelHarness.runtimes=[];panelHarness.workers=[];
      const again=await startContinue();                                              /* a later visit starts from the stored choice */
      expect(selectOf(again.renderer).props.value).toBe('off');
      unmount(again.renderer);
    });
  });

  it('blocks depth until three known tags produce a lock',async()=>{
    const{renderer,runtime,worker}=await startContinue();
    expect(runtime.depthGateCalls).toEqual([true]);
    expect(textOf(hint(renderer,'searching')[0])).toContain(translate('en','xr.relock.find',{needed:3,found:0}));
    expect(finish(renderer).props['data-finish']).toBe('without-merge');
    await observe(runtime,worker,TAGS[0],1,1);
    expect(textOf(hint(renderer,'searching')[0])).toContain(translate('en','xr.relock.show_again',{tag:'MAIN'}));
    expect(hint(renderer,'searching')[0].props['data-relock-found']).toBe(0);
    await observe(runtime,worker,TAGS[0],3,2);
    expect(textOf(hint(renderer,'searching')[0])).toContain(translate('en','xr.relock.find',{needed:3,found:1}));
    await observe(runtime,worker,TAGS[0],6,10);                                    /* the same tag again is still one tag */
    expect(textOf(hint(renderer,'searching')[0])).toContain(translate('en','xr.relock.find',{needed:3,found:1}));
    await observe(runtime,worker,TAGS[1],4,20);
    expect(textOf(hint(renderer,'searching')[0])).toContain(translate('en','xr.relock.find',{needed:3,found:2}));
    await observe(runtime,worker,TAGS[2],4,30);
    expect(runtime.depthGateCalls).toEqual([true,false]);
    expect(hint(renderer,'searching')).toHaveLength(0);
    await act(async()=>{(globalThis as any).__runPanelTimeouts();await settleReact();});
    expect(textOf(hint(renderer,'aligned')[0])).toBe(translate('en','xr.relock.aligned_progress',{needed:3}));
    expect(textOf(finish(renderer))).toBe(translate('en','xr.relock.finish_check'));
    expect(renderer.root.findByProps({'data-merge-preview':'pending'})).toBeDefined();
    const progress = renderer.root.findByProps({'data-relock-progress':true});
    expect(textOf(progress)).toContain('Triples 1/1');
    expect(textOf(progress)).toContain('supports MAIN, G1, G2');
    unmount(renderer);
  });

  it.each(['low','high'])('reports bounded preliminary overlap under %s pressure and ignores an old result', async pressure => {
    previewWorkers.length=0;
    vi.stubGlobal('Worker', class {});
    const lease=vi.spyOn(liveComputeScheduler,'tryAcquire').mockResolvedValue({kind:'continuation',release:vi.fn()});
    let now=10000;
    const clock=vi.spyOn(performance,'now').mockImplementation(()=>now);
    const diagnostics=vi.spyOn(clientDiagnostics,'info');
    try {
      const {renderer,runtime,worker}=await startContinue({getReferencePoints:()=>new Float32Array(900)});
      runtime.requestContinuationSample=vi.fn(async()=>new Float32Array(600));
      await observeGroup(runtime,worker,TAGS,100,4);
      await act(async()=>{runtime.setPhase('running',{pointCount:200,keyframeCount:12,performance:{
        ...runtime.getState().performance,pressure,frameDeltaP95Ms:pressure==='high'?72:28,
      }});await settleReact();});
      const tick=()=>act(async()=>{(globalThis as any).__runPanelIntervals();await settleReact();});
      await tick();
      await tick();
      expect(previewWorkers).toHaveLength(1);
      const previewWorker = previewWorkers[0];
      expect(previewWorker.postMessage).not.toHaveBeenCalled();
      now += 300; // A cold start can outlast the HIGH work budget.
      await act(async()=>{previewWorker.onmessage?.({data:{type:'ready'}});await settleReact();});
      expect(previewWorkers[0].postMessage).toHaveBeenCalledOnce();
      expect(runtime.requestContinuationSample).toHaveBeenCalledWith(pressure==='high'?320:1800);
      expect(lease).toHaveBeenCalledWith('continuation');
      expect(finish(renderer).props.disabled).toBe(false);
      const reply = (ready:boolean) => act(async()=>{
        previewWorker.onmessage?.({data:{type:'result',workMs:4,preparationMs:1,descriptorMs:0,correspondenceMs:3,
          snapshotDeliveryMs:1,finishedAt:performance.timeOrigin+now,result:{ready,inliers:100,overlapRatio:0.15,rmsMeters:ready?0.055:0.086,blockers:ready?[]:[{gate:'rms',value:0.086,limit:0.07}]}}});
        await settleReact();
      });
      await reply(false);
      expect(renderer.root.findByProps({'data-merge-preview':'weak'})).toBeDefined();
      expect(finish(renderer).props['data-finish']).toBe('check-merge');
      expect(diagnostics).toHaveBeenCalledWith('XR_CONTINUATION_PREVIEW',expect.objectContaining({pressure,workMs:4}));
      expect(diagnostics).toHaveBeenCalledWith('XR_CONTINUATION_PREVIEW_STATE',expect.objectContaining({ready:false,previousReady:null,blockers:[expect.objectContaining({gate:'rms'})]}));
      if (pressure==='high') {
        await tick();
        expect(previewWorkers).toHaveLength(1);
        expect(diagnostics).toHaveBeenCalledWith('XR_CONTINUATION_PREVIEW_SKIPPED',expect.objectContaining({reason:'cadence'}));
        await act(async()=>{runtime.setPhase('running',{fusionCatchingUp:true});await settleReact();});
        now+=8000;
        await tick();
        expect(previewWorkers).toHaveLength(1);
        expect(diagnostics).toHaveBeenCalledWith('XR_CONTINUATION_PREVIEW_SKIPPED',expect.objectContaining({reason:'fusion_backlog'}));
        await act(async()=>{runtime.setPhase('running',{fusionCatchingUp:false});await settleReact();});
      }
      await tick();
      expect(previewWorkers).toHaveLength(1);
      expect(previewWorker.postMessage).toHaveBeenCalledTimes(2);
      await reply(true);
      expect(finish(renderer).props['data-finish']).toBe('merge');
      await act(async()=>{runtime.setPhase('running',{pointCount:450,keyframeCount:26});await settleReact();});
      expect(finish(renderer).props['data-finish']).toBe('check-merge');
      now+=8000;
      await tick();
      await act(async()=>{(globalThis as any).__runPanelTimeouts();await settleReact();});
      expect(previewWorker.terminate).toHaveBeenCalledOnce();
      expect(diagnostics).toHaveBeenCalledWith('XR_CONTINUATION_PREVIEW_SKIPPED',expect.objectContaining({reason:'worker_timeout'}));
      now+=8000;
      await tick();
      expect(previewWorkers).toHaveLength(2);
      expect(previewWorkers[1].postMessage).not.toHaveBeenCalled();
      await act(async()=>{runtime.setPhase('running',{originReset:true});await settleReact();});
      expect(previewWorkers[1].terminate).toHaveBeenCalledOnce();
      expect(finish(renderer).props['data-finish']).toBe('without-merge');
      expect(finish(renderer).props.disabled).toBe(false);
    } finally { lease.mockRestore(); clock.mockRestore(); diagnostics.mockRestore(); }
  });

  it('counts G4 by pod ID without using node_links and distinguishes stale inventory', () => {
    const status = fullDeviceStatus();
    const pod = status.pods[0];
    status.pods = [
      {...pod,id:1,state:'READY',node_link_status:'NOT_CONNECTED'},
      {...pod,id:2,state:'READY',node_link_status:'STALE'},
      {...pod,id:4,state:'READY',node_link_status:'MEASURING'},
    ];
    status.node_links = [{channel:2,node:'G1',status:'READY'}];
    expect(connectedRelockPods(status)).toEqual([4]);
    status.pods[2].node_link_status = 'NOT_CONNECTED';
    expect(connectedRelockPods(status)).toEqual([]);
    status.topology = {valid:true,stale:true,age_ms:1000};
    expect(connectedRelockPods(status)).toBeNull();
  });

  it('keeps the camera view free of new buttons: the lock is a hint line and a status, nothing to press',async()=>{
    const{renderer}=await startContinue();
    const labels=renderer.root.findAllByType('button').map((button)=>textOf(button));
    expect(labels.some((label)=>/relock|lock|find tags|guided/i.test(label))).toBe(false);
    unmount(renderer);
  });

  it('does not show relock guidance for a Fresh scan',async()=>{
    const started=await startContinue({scanIntent:'fresh'});
    expect(started.runtime.depthGateCalls).toEqual([false]);
    expect(hint(started.renderer,'searching')).toHaveLength(0);
    unmount(started.renderer);
  });

  it.each([
    ['loading','xr.relock.base_loading'],
    ['error','xr.relock.base_unreadable'],
  ] as const)('explains an %s base independently of the number of tags',async(status,key)=>{
    const renderer=await mountPanel(props({savedScanAvailable:true,relockBaseStatus:status,getRelockBase:()=>null}));
    const warning=renderer.root.findByProps({'data-relock-base':status});
    expect(textOf(warning)).toBe(translate('en',key));
    const button=renderer.root.findAllByType('button').find((item)=>textOf(item)===translate('en','xr.continue_scan'));
    expect(button?.props.disabled).toBe(true);
    unmount(renderer);
  });

  it('voids the lock on a reference-space reset and refuses further relock until a new Continue',async()=>{
    const ready=vi.fn();
    const{renderer,runtime,worker}=await startContinue({onPointCloudReady:ready});
    for(let k=0;k<3;k+=1)await observe(runtime,worker,TAGS[k],4,1+k*10);
    expect(hint(renderer,'aligned')).toHaveLength(1);
    await act(async()=>{runtime.setPhase('running',{originReset:true});await settleReact();});
    expect(hint(renderer,'aligned')).toHaveLength(0);
    expect(textOf(hint(renderer,'reset')[0])).toContain(translate('en','xr.relock.restart'));
    expect(textOf(finish(renderer))).toBe(translate('en','xr.relock.finish_without_merge'));
    await act(async()=>{runtime.setPhase('running',{originReset:false});await settleReact();});
    for(let k=0;k<3;k+=1)await observe(runtime,worker,TAGS[k],4,100+k*10);
    expect(hint(renderer,'aligned')).toHaveLength(0);
    await act(async()=>{runtime.setPhase('ended',{pointCount:4334});await settleReact();});
    expect(ready.mock.calls.at(-1)?.[1]).toMatchObject({relockTransform:null,relock:{reason:'origin_reset'}});
    expect(runtime.depthGateCalls).toEqual([true,false,true]);
    unmount(renderer);
  });

  it('ends the lock when a tag it relied on jumps (the frame shifted without a reset event)',async()=>{
    const ready=vi.fn(), anchors=vi.fn();
    const{renderer,runtime,worker}=await startContinue({onPointCloudReady:ready,onTagAnchors:anchors});
    for(let k=0;k<3;k+=1)await observe(runtime,worker,TAGS[k],4,1+k*10);
    expect(hint(renderer,'aligned')).toHaveLength(1);
    await observe(runtime,worker,TAGS[2],5,200,{x:9,z:2});                          /* the same tag, 8 m away */
    expect(hint(renderer,'aligned')).toHaveLength(0);
    expect(textOf(hint(renderer,'lost')[0])).toContain(translate('en','xr.relock.lost'));
    expect(finish(renderer).props['data-finish']).toBe('without-merge');
    for(let k=0;k<3;k+=1)await observe(runtime,worker,TAGS[k],4,16000+k*10);
    // Recent sightings alone cannot clear a frame jump that still exists in the diverse store for this pass.
    await observe(runtime,worker,TAGS[2],4,32000);
    expect(hint(renderer,'aligned')).toHaveLength(0);
    expect(finish(renderer).props['data-finish']).toBe('without-merge');
    expect(runtime.depthGateCalls).toEqual([true,false,true]);
    await act(async()=>{runtime.setPhase('ended',{pointCount:80});await settleReact();});
    expect(ready.mock.calls.at(-1)?.[1]).toMatchObject({relockTransform:null});
    expect(anchors).not.toHaveBeenCalled();
    unmount(renderer);
  });

  it('shows 3/3 but keeps the warning if the three tags fail geometry',async()=>{
    const{renderer,runtime,worker}=await startContinue();
    for(let k=0;k<2;k+=1)await observe(runtime,worker,TAGS[k],4,1+k*10);
    await observe(runtime,worker,TAGS[2],4,30,{x:9,z:-3});
    expect(hint(renderer,'searching')[0].props['data-relock-found']).toBe(3);
    expect(textOf(hint(renderer,'searching')[0])).toContain(translate('en','xr.relock.reason.distance_mismatch'));
    expect(finish(renderer).props['data-finish']).toBe('without-merge');
    unmount(renderer);
  });

  it('pauses depth and withholds the seed while an existing lock has equal competing fits', async () => {
    const ready = vi.fn(), anchors = vi.fn();
    const {renderer,runtime,worker} = await startContinue({onPointCloudReady:ready,onTagAnchors:anchors});
    await observeGroup(runtime,worker,TAGS,100,4);
    expect(runtime.depthGate).toBe(false);
    const evaluate = relocalization.evaluateRelock;
    const solver = vi.spyOn(relocalization,'evaluateRelock').mockImplementation((base,fusion)=>({
      ...evaluate(base,fusion),reason:'ambiguous',phase:'relocalizing',transform:null,usedTagIds:[],
    }));
    await observeGroup(runtime,worker,TAGS,200,1);
    expect(runtime.depthGate).toBe(true);
    expect(finish(renderer).props['data-finish']).toBe('without-merge');
    await act(async()=>{runtime.setPhase('ended',{pointCount:80});await settleReact();});
    expect(ready.mock.calls.at(-1)?.[1]).toMatchObject({relockTransform:null,relock:{reason:'ambiguous'}});
    expect(anchors).not.toHaveBeenCalled();
    solver.mockRestore();
    unmount(renderer);
  });

  it('does not promote a late detection after clicking Finish without merging',async()=>{
    const ready=vi.fn();
    const{renderer,runtime,worker}=await startContinue({onPointCloudReady:ready});
    for(let k=0;k<2;k+=1)await observe(runtime,worker,TAGS[k],3,1+k*10);
    await observe(runtime,worker,TAGS[2],2,30);
    runtime.emitTagFrame(tagFrame(33));
    const stop=deferred<void>();
    runtime.stop=()=>stop.promise;
    await act(async()=>{finish(renderer).props.onClick();emitTagDetection(worker,{tagId:2,positionX:TAGS[2].x,positionZ:TAGS[2].z});await settleReact();});
    expect(hint(renderer,'aligned')).toHaveLength(0);
    await act(async()=>{runtime.setPhase('ended',{pointCount:4334});stop.resolve();await settleReact();});
    expect(ready.mock.calls.at(-1)?.[1]).toMatchObject({relockTransform:null});
    unmount(renderer);
  });

  describe('the saved scan mesh over the camera after the lock',()=>{
    /* Triangles of A (project metres); with B = A the lock is the identity, so project (x, y, z) must be drawn at WebXR (x, z, -y). */
    const MESH=Float32Array.from([1,-3,2, 2,-3,2, 1,-2,2, 2.5,-3.4,2, 3,-3.4,2, 2.5,-2.9,2.1]);
    const lockedWithMesh=async(extra:Record<string,unknown>={})=>{
      const started=await startContinue({getReferenceMesh:()=>MESH,...extra});
      for(let k=0;k<3;k+=1)await observe(started.runtime,started.worker,TAGS[k],4,1+k*10);
      return started;
    };

    it('shows nothing before the lock, then hands the runtime the triangles of A in the frame of this session',async()=>{
      const{renderer,runtime,worker}=await startContinue({getReferenceMesh:()=>MESH});
      expect(runtime.referenceMesh).toBeNull();
      await observe(runtime,worker,TAGS[0],4,1);await observe(runtime,worker,TAGS[1],4,10);
      expect(runtime.referenceMesh).toBeNull();                                                  /* two tags: still searching */
      await observe(runtime,worker,TAGS[2],4,20);
      expect(runtime.referenceMesh).not.toBeNull();
      expect(runtime.referenceMesh.triangleCount).toBe(2);
      const expected=[1,2,3, 2,2,3, 1,2,2, 2.5,2,3.4, 3,2,3.4, 2.5,2.1,2.9];
      for(let i=0;i<expected.length;i+=1)expect(runtime.referenceMesh.trianglesXr[i]).toBeCloseTo(expected[i],3);
      unmount(renderer);
    });

    it('moves with a refined lock and goes when the lock goes: reset of the reference space, a jumped tag, the panel going away',async()=>{
      let started=await lockedWithMesh();
      const placed=Array.from(started.runtime.referenceMesh.trianglesXr);
      await observe(started.runtime,started.worker,TAGS[2],20,100,{x:TAGS[2].x+0.010,z:TAGS[2].z});
      expect(started.runtime.referenceMesh).not.toBeNull();
      expect(Array.from(started.runtime.referenceMesh.trianglesXr)).not.toEqual(placed);          /* re-placed by the refined lock */
      await act(async()=>{started.runtime.setPhase('running',{originReset:true});await settleReact();});
      expect(started.runtime.referenceMesh).toBeNull();
      unmount(started.renderer);

      panelHarness.runtimes=[];panelHarness.workers=[];
      started=await lockedWithMesh();
      await observe(started.runtime,started.worker,TAGS[2],5,200,{x:9,z:2});
      expect(started.runtime.referenceMesh).toBeNull();
      unmount(started.renderer);

      panelHarness.runtimes=[];panelHarness.workers=[];
      started=await lockedWithMesh();
      expect(started.runtime.referenceMesh).not.toBeNull();
      unmount(started.renderer);
      expect(started.runtime.referenceMesh).toBeNull();
    });

    it('draws nothing when there is no mesh for the saved scan (never computed, or another scan), and nothing for a Fresh scan',async()=>{
      let started=await lockedWithMesh({getReferenceMesh:()=>null,getReferencePoints:()=>Float32Array.from([1,-3,2, 2.5,-3.4,2, 1.6,-1.9,2.5])});
      expect(started.runtime.referenceMesh).toBeNull();
      expect(started.runtime.referenceOverlay).not.toBeNull();                                    /* the points are still drawn */
      unmount(started.renderer);
      panelHarness.runtimes=[];panelHarness.workers=[];
      started=await startContinue({scanIntent:'fresh',getReferenceMesh:()=>MESH});
      for(let k=0;k<3;k+=1)await observe(started.runtime,started.worker,TAGS[k],4,1+k*10);
      expect(started.runtime.meshCalls.some((mesh:any)=>mesh!==null)).toBe(false);
      unmount(started.renderer);
    });
  });

  it('keeps the lock when more sightings refine it a little, adopts the better fit and moves the saved scan with it (phone run 2026-11-22: the lock was dropped 2 s after it was found)',async()=>{
    const{renderer,runtime,worker}=await startContinue({getReferencePoints:()=>Float32Array.from([1,-3,2, 2.5,-3.4,2, 1.6,-1.9,2.5])});
    for(let k=0;k<3;k+=1)await observe(runtime,worker,TAGS[k],4,1+k*10);
    expect(hint(renderer,'aligned')).toHaveLength(1);
    const lockedOverlay=runtime.referenceOverlay;
    const callsBefore=runtime.overlayCalls.length;
    await observe(runtime,worker,TAGS[2],20,100,{x:TAGS[2].x+0.010,z:TAGS[2].z});                  /* 1 cm of drift in one tag (the real run: 9 mm), many more sightings */
    expect(hint(renderer,'searching')).toHaveLength(0);                                            /* not lost */
    expect(runtime.referenceOverlay).not.toBeNull();
    expect(runtime.overlayCalls.length).toBeGreaterThan(callsBefore);                              /* the overlay was re-placed by the refined lock */
    expect(Array.from(runtime.referenceOverlay.positions)).not.toEqual(Array.from(lockedOverlay.positions));
    unmount(renderer);
  });

  it('does not use a later cluster to overwrite a confirmed incompatible cluster from the same capture',async()=>{
    const{renderer,runtime,worker}=await startContinue();
    await observe(runtime,worker,TAGS[2],4,1,{x:TAGS[2].x+0.2,z:TAGS[2].z});                      /* early, in a frame that has since drifted by 20 cm */
    await observe(runtime,worker,TAGS[0],4,10);
    await observe(runtime,worker,TAGS[1],4,20);
    expect(hint(renderer,'aligned')).toHaveLength(0);                                             /* the early tag is wrong, no lock yet */
    await observe(runtime,worker,TAGS[2],4,30000);                                                /* 30 s later: the same tag at its right place */
    await observe(runtime,worker,TAGS[0],4,30010);
    await observe(runtime,worker,TAGS[1],4,30020);
    expect(hint(renderer,'aligned')).toHaveLength(0);
    unmount(renderer);
  });

  it('hands the scan over whether or not the tags locked: a lock seeds the merge, no lock carries the lock summary so the App can reject it with a concrete reason (phone run 2026-11-22 lost a whole scan by withholding it)',async()=>{
    const ready=vi.fn();
    let started=await startContinue({onPointCloudReady:ready});
    expect(ready.mock.calls).toEqual([[null]]);                                     /* only the startup notice */
    await act(async()=>{started.runtime.setPhase('ended',{pointCount:50});await settleReact();});
    expect(ready).toHaveBeenCalledTimes(2);
    expect(ready.mock.calls[1][0]).not.toBeNull();
    expect(ready.mock.calls[1][1]).toEqual({relockTransform:null,relock:{baseTags:3,found:0,needed:3,reason:'need_more_tags'}});   /* nothing locked: no seed, and the reason travels with the scan (the App rejects it with that reason) */
    expect(hint(started.renderer,'never-locked')).toHaveLength(0);
    unmount(started.renderer);

    panelHarness.runtimes=[];panelHarness.workers=[];
    const lockedReady=vi.fn();
    started=await startContinue({onPointCloudReady:lockedReady});
    for(let k=0;k<3;k+=1)await observe(started.runtime,started.worker,TAGS[k],4,1+k*10);
    await act(async()=>{started.runtime.setPhase('ended',{pointCount:50});await settleReact();});
    expect(lockedReady).toHaveBeenCalledTimes(2);
    expect(lockedReady.mock.calls[1][0]).not.toBeNull();
    expect(lockedReady.mock.calls[1][1].relockTransform).not.toBeNull();           /* locked: the merge is registered by it */
    unmount(started.renderer);
  });

  describe('the saved scan drawn over the camera once locked (gate 2)',()=>{
    /* A's measured points (project metres). With B = A the lock is the identity, so project (x, y, z) must be drawn at WebXR (x, z, -y). */
    const REFERENCE=Float32Array.from([1,-3,2, 2.5,-3.4,2, 1.6,-1.9,2.5]);
    const lockedPanel=async(extra:Record<string,unknown>={})=>{
      const started=await startContinue({getReferencePoints:()=>REFERENCE,...extra});
      for(let k=0;k<3;k+=1)await observe(started.runtime,started.worker,TAGS[k],4,1+k*10);
      return started;
    };

    it('shows nothing before the lock, then hands the runtime A\'s points in this session\'s frame',async()=>{
      const{renderer,runtime,worker}=await startContinue({getReferencePoints:()=>REFERENCE});
      expect(runtime.referenceOverlay).toBeNull();
      await observe(runtime,worker,TAGS[0],4,1);await observe(runtime,worker,TAGS[1],4,20);
      expect(runtime.referenceOverlay).toBeNull();                                  /* two tags: still searching */
      await observe(runtime,worker,TAGS[2],4,30);
      const overlay=runtime.referenceOverlay;
      expect(overlay).not.toBeNull();
      expect(overlay.pointCount).toBe(3);
      const expected=[1,2,3, 2.5,2,3.4, 1.6,2.5,1.9];
      for(let i=0;i<expected.length;i+=1)expect(overlay.positions[i]).toBeCloseTo(expected[i],3);
      expect(Array.from(overlay.confidence)).toHaveLength(3);
      unmount(renderer);
    });

    it('removes it when the lock goes: a reset of the reference space, a jumped tag, the end of the session, the panel going away',async()=>{
      let started=await lockedPanel();
      await act(async()=>{started.runtime.setPhase('running',{originReset:true});await settleReact();});
      expect(started.runtime.referenceOverlay).toBeNull();
      unmount(started.renderer);

      panelHarness.runtimes=[];panelHarness.workers=[];
      started=await lockedPanel();
      expect(started.runtime.referenceOverlay).not.toBeNull();
      await observe(started.runtime,started.worker,TAGS[2],5,200,{x:9,z:2});
      expect(started.runtime.referenceOverlay).toBeNull();
      unmount(started.renderer);

      panelHarness.runtimes=[];panelHarness.workers=[];
      started=await lockedPanel();
      await act(async()=>{started.runtime.setPhase('ended',{pointCount:50});await settleReact();});
      expect(started.runtime.referenceOverlay).toBeNull();
      unmount(started.renderer);

      panelHarness.runtimes=[];panelHarness.workers=[];
      started=await lockedPanel();
      expect(started.runtime.referenceOverlay).not.toBeNull();
      unmount(started.renderer);
      expect(started.runtime.referenceOverlay).toBeNull();
    });

    it('draws nothing when the parent has no points to give, and nothing for a Fresh scan',async()=>{
      let started=await lockedPanel({getReferencePoints:()=>null});
      expect(started.runtime.referenceOverlay).toBeNull();
      unmount(started.renderer);
      panelHarness.runtimes=[];panelHarness.workers=[];
      started=await startContinue({scanIntent:'fresh',getReferencePoints:()=>REFERENCE});
      for(let k=0;k<3;k+=1)await observe(started.runtime,started.worker,TAGS[k],4,1+k*10);
      expect(started.runtime.overlayCalls.some((overlay:any)=>overlay!==null)).toBe(false);
      unmount(started.renderer);
    });
  });

  it('starts each fresh capture with an open gate after a blocked Continue',async()=>{
    const{renderer,runtime}=await startContinue();
    await act(async()=>{runtime.setPhase('interrupted');await settleReact();});
    const fresh=renderer.root.findAllByType('button').find(button=>textOf(button)===translate('en','xr.discard_partial_start'));
    expect(fresh).toBeDefined();
    await act(async()=>{fresh!.props.onClick();await settleReact();});
    expect(runtime.depthGateCalls.at(-1)).toBe(false);
    unmount(renderer);
  });
});

describe('Finish evidence boundary (#45)', () => {
  it('speaks the same admissibility verdict in Fresh readiness and final anchors', async () => {
    const anchors = vi.fn();
    const renderer = await mountPanel({onTagAnchors: anchors});
    const runtime = panelHarness.runtimes[0];
    await startGeometry(runtime);
    const worker = panelHarness.workers[0];
    for (const [tagId, x, z] of [[0, 1, 0], [1, 2, 0], [2, 1, 1]]) {
      for (let i=0; i<5; i++) {
        runtime.emitTagFrame(tagFrame(100 + tagId*20 + i, [i*0.2,0,0]));
        await act(async () => { emitTagDetection(worker,{tagId,positionX:x,positionZ:z}); await settleReact(); });
      }
    }
    expect(renderer.root.findByProps({'data-fresh-relock':'ready'})).toBeDefined();
    const temporal = vi.spyOn(RelockObservations.prototype,'fuse');
    const diverse = vi.spyOn(tagObservationFusion,'fuseTagObservations');
    for (let i=0; i<4; i++) {
      runtime.emitTagFrame(tagFrame(200+i,[5,0,0]));
      await act(async () => { emitTagDetection(worker,{tagId:2,positionX:4,positionZ:1}); await settleReact(); });
    }
    const recentTag = temporal.mock.results.at(-1)?.value.byTagId[2];
    const diverseTag = diverse.mock.results.findLast((_,i)=>diverse.mock.calls[i][1]?.minObservations===5)?.value.byTagId[2];
    expect(recentTag?.frameJump).toBe(true);
    expect(diverseTag?.frameJump).toBe(false);
    const status = renderer.root.findAll(node=>node.props['data-fresh-relock']!==undefined)[0].props['data-fresh-relock'];
    const finish = renderer.root.findByProps({className:'xr-finish-button'});
    await act(async () => { finish.props.onClick(); await settleReact(); });
    const delivered = anchors.mock.lastCall![0].map((tag: {tagId:number})=>tag.tagId);
    expect({status, delivered}).toEqual({status:'ready', delivered:[0,1,2]});
    temporal.mockRestore();
    diverse.mockRestore();
  });
  it.each(['complete', 'unmount', 'interrupt'])('freezes once for two Finish taps before %s', async ending => {
    const ready = vi.fn();
    const renderer = await mountPanel({onPointCloudReady: ready});
    const runtime = panelHarness.runtimes[0];
    await startGeometry(runtime);
    const worker = panelHarness.workers[0];
    const stop = vi.spyOn(runtime, 'stop');
    runtime.emitTagFrame(tagFrame(301));
    act(() => {
      const click = renderer.root.findByProps({className:'xr-finish-button'}).props.onClick;
      click();
      click();
      expect(runtime.freezeCaptureForFinish).toHaveBeenCalledOnce();
      expect(stop).not.toHaveBeenCalled();
      if (ending === 'interrupt') runtime.setPhase('interrupted');
    });
    if (ending === 'unmount') unmount(renderer);
    await act(async () => {
      emitTagDetection(worker);
      await settleReact();
    });
    expect(stop).toHaveBeenCalledTimes(ending === 'complete' ? 1 : 0);
    expect(ready.mock.calls.filter(([cloud]) => cloud !== null)).toHaveLength(ending === 'complete' ? 1 : 0);
  });
  it.each(['result','error'])('ignores an old detector %s after a new capture generation starts', async kind => {
    const ready = vi.fn();
    const renderer = await mountPanel({onPointCloudReady: ready});
    const runtime = panelHarness.runtimes[0];
    await startGeometry(runtime);
    const obsolete = panelHarness.workers[0];
    runtime.emitTagFrame(tagFrame(301));
    await act(async () => { runtime.setPhase('interrupted'); await settleReact(); });
    await startGeometry(runtime);
    const worker = panelHarness.workers.at(-1);
    await act(async () => {
      runtime.emitTagFrame(tagFrame(1));
      if(kind==='error') obsolete.emit('error',{});
      else emitTagDetection(obsolete,{tagId:4,positionX:9});
      emitTagDetection(worker);
      await settleReact();
      renderer.root.findByProps({className:'xr-finish-button'}).props.onClick();
      await settleReact();
    });
    expect(ready.mock.calls.filter(([cloud])=>cloud!==null)).toHaveLength(1);
    expect(runtime.discardUnstableCapture).not.toHaveBeenCalled();
    expect(renderer.root.findByType(LiveTagOverlay).props.tracker.states().map(({tagId}:{tagId:number})=>tagId)).toEqual([0]);
  });
  it.each(['pending timeout','worker error during Finish','settled worker error','no request','settled valid result','recovered with newer frame'])('records Finish outcome for %s', async mode => {
    vi.useFakeTimers();
    try {
      const ready=vi.fn();
      const renderer=await mountPanel({onPointCloudReady:ready});
      const runtime=panelHarness.runtimes[0];
      await startGeometry(runtime);
      if(mode!=='no request') runtime.emitTagFrame(tagFrame());
      if(mode==='settled worker error'||mode==='recovered with newer frame') await act(async()=>{panelHarness.workers[0].emit('error',{});await settleReact();});
      if(mode==='recovered with newer frame') await act(async()=>{
        runtime.emitTagFrame(tagFrame(200));
        emitTagDetection(panelHarness.workers.at(-1));
        await settleReact();
      });
      if(mode==='settled valid result') await act(async()=>{emitTagDetection(panelHarness.workers[0]);await settleReact();});
      await act(async()=>{
        renderer.root.findByProps({className:'xr-finish-button'}).props.onClick();
        if(mode==='worker error during Finish') panelHarness.workers[0].emit('error',{});
        await vi.advanceTimersByTimeAsync(3001);
        await settleReact();
      });
      const published=ready.mock.calls.some(([cloud])=>cloud!==null);
      expect(published).toBe(mode==='no request'||mode==='settled valid result'||mode==='recovered with newer frame');
    } finally {vi.useRealTimers();}
  });
});
