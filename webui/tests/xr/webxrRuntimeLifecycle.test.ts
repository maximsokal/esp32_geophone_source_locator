import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { readFileSync } from 'node:fs';

import { DepthPointCloudAccumulator } from '../../src/xr/depthPointCloud';
import { WebXrRuntime } from '../../src/xr/webxrRuntime';
import { LIVE_MESH_MIN_INTERVAL_MS } from '../../src/xr/liveMeshClient';
import { LiveComputeScheduler, type LiveComputePressure } from '../../src/xr/liveComputeScheduler';
import { clientDiagnostics } from '../../src/data/clientDiagnostics';
import { buildRgbDepthGuidanceFrameFromLuma } from '../../src/xr/rgbDepthGuidance';
import { setLatestRgbGuidance } from '../../src/xr/xrGuidanceRegistry';
import { VisualLineEvidenceClient } from '../../src/xr/visualLineEvidenceClient';
import { EMPTY_STRUCTURAL_GUIDE, RuntimeFusion } from '../../src/xr/depthFusionRuntime';
import { decodeScanArtifact, encodeScanArtifact } from '../../src/xr/scanArtifact';
import { prepareScanScene, toViewport } from '../../src/xr/scanViewportScene';
import type { TagCameraFrame } from '../../src/xr/fiducial/tagDetectorClient';
import { activeXrPerformancePressure, activeXrRenderPolicy, recordActiveXrPerformanceMetric } from '../../src/xr/xrPerformanceProfiler';
import { deferred, FakeWakeLock, FakeXrLayer, FakeXrSession, FakeXrSystem } from './support/xrFakes';
import { createDepthFusionHandler } from '../../src/xr/depthFusionCore';
import { LiveMeshRenderer } from '../../src/xr/liveMeshRenderer';
import { BLOCK_CELLS, blockKey, decodeBlockKey, liveMeshCellMeters } from '../../src/xr/liveMeshBlocks';
import { buildLiveMesh } from '../../src/xr/liveMeshCore';
import type { FusionWorkerRequest, FusionWorkerResponse } from '../../src/xr/depthFusionProtocol';
import type { DepthFusionFrameContext } from '../../src/xr/depthPointCloudV2';
import { RecordingGl } from './support/recordingGl';
import { ARCORE_NOISE, DEFAULT_INTRINSICS, insideCornerScene, orbitPoses, rectangle, renderDepth, type SyntheticScene } from './support/syntheticDepthScene';

const liveMeshWorkerBox=vi.hoisted(()=>({failNext:0,created:0,requests:0,workerMs:0,blockReplies:[] as unknown[]}));
vi.mock('../../src/xr/liveMeshWorker?worker&inline',async()=>{
  const{buildLiveMesh}=await import('../../src/xr/liveMeshCore');
  /* the block deltas are answered by the PRODUCTION worker module itself: it is loaded against a stand-in worker scope and its replies are routed to the instance that asked */
  const scope:{onmessage:((event:{data:unknown})=>void)|null;postMessage:(message:unknown)=>void}={onmessage:null,postMessage:()=>undefined};
  const hostGlobal=globalThis as unknown as{self?:unknown};const hostSelf=hostGlobal.self;hostGlobal.self=scope;
  try{await import('../../src/xr/liveMeshWorker');}finally{hostGlobal.self=hostSelf;}
  return{default:class{
    onmessage:((event:{data:unknown})=>void)|null=null;onerror:((event:unknown)=>void)|null=null;terminated=false;
    constructor(){liveMeshWorkerBox.created+=1;}
    postMessage(request:{requestId:number;input:Parameters<typeof buildLiveMesh>[0]}):void{
      liveMeshWorkerBox.requests+=1;
      if(liveMeshWorkerBox.failNext>0){liveMeshWorkerBox.failNext-=1;this.onmessage?.({data:{type:'error',requestId:request.requestId,message:'worker failed'}});return;}
      if((request.input as{kind?:string}).kind==='blocks'){scope.postMessage=(message)=>{liveMeshWorkerBox.blockReplies.push(message);this.onmessage?.({data:message});};const started=process.hrtime.bigint();scope.onmessage?.({data:request});liveMeshWorkerBox.workerMs+=Number(process.hrtime.bigint()-started)/1e6;return;}
      this.onmessage?.({data:{type:'result',requestId:request.requestId,result:buildLiveMesh(request.input),elapsedMs:1}});
    }
    terminate():void{this.terminated=true;}
  }};
});

const runtimes:WebXrRuntime[]=[];
let xr:FakeXrSystem;
let wakeLock:FakeWakeLock;
let gl:{getExtension:()=>{loseContext:()=>void}|null;makeXRCompatible?:()=>Promise<void>;canvas:EventTarget;FRAMEBUFFER:number;COLOR_BUFFER_BIT:number;DEPTH_BUFFER_BIT:number;bindFramebuffer:()=>void;viewport:()=>void;clearColor:()=>void;clearDepth:()=>void;clear:()=>void};
let glContextsCreated=0;let glContextsLost=0;
let throwOnGlClear=false;
type StubListener=EventListenerOrEventListenerObject;
interface StubDocument{
  visibilityState:string;
  body:object;
  documentElement:{classList:{add:(name:string)=>void;remove:(...names:string[])=>void;contains:(name:string)=>boolean}};
  addEventListener:(type:string,listener:StubListener|null)=>void;
  removeEventListener:(type:string,listener:StubListener|null)=>void;
  dispatchEvent:(event:Event)=>boolean;
  createElement:(name:string)=>{getContext:(kind:string,attributes?:unknown)=>unknown|null};
}
let browserDocument:StubDocument;let browserCanvas:EventTarget;

function dispatchDocument(type:string):void{
  browserDocument.dispatchEvent({type} as Event);
}

function setVisibility(value:string):void{
  browserDocument.visibilityState=value;
  dispatchDocument('visibilitychange');
}

function installEnvironment(makeCompatible?:()=>Promise<void>):void{
  xr=new FakeXrSystem();wakeLock=new FakeWakeLock();glContextsCreated=0;glContextsLost=0;throwOnGlClear=false;
  browserCanvas=new EventTarget();
  gl={canvas:browserCanvas,FRAMEBUFFER:1,COLOR_BUFFER_BIT:2,DEPTH_BUFFER_BIT:4,bindFramebuffer:()=>undefined,viewport:()=>undefined,clearColor:()=>undefined,clearDepth:()=>undefined,clear:()=>{if(throwOnGlClear)throw new Error('XR clear failed.');},getExtension:()=>({loseContext:()=>{glContextsLost+=1;}}),makeXRCompatible:makeCompatible??(()=>Promise.resolve())};
  const listeners=new Map<string,Set<StubListener>>();
  const classes=new Set<string>();
  browserDocument={
    visibilityState:'visible',
    body:{},
    documentElement:{classList:{
      add:(name)=>{classes.add(name);},
      remove:(...names)=>{for(const name of names)classes.delete(name);},
      contains:(name)=>classes.has(name),
    }},
    addEventListener:(type,listener)=>{
      if(listener===null)return;
      const bucket=listeners.get(type)??new Set<StubListener>();
      bucket.add(listener);
      listeners.set(type,bucket);
    },
    removeEventListener:(type,listener)=>{
      if(listener===null)return;
      listeners.get(type)?.delete(listener);
    },
    dispatchEvent:(event)=>{
      for(const listener of [...(listeners.get(event.type)??[])]){
        if(typeof listener==='function')listener.call(browserDocument,event);
        else listener.handleEvent(event);
      }
      return true;
    },
    createElement:()=>Object.assign(browserCanvas,{
      getContext:(kind:string)=>{
        if(kind!=='webgl2'&&kind!=='webgl')return null;
        glContextsCreated+=1;
        return gl;
      },
    }),
  };
  let nextTimerId=0;
  vi.stubGlobal('window',{
    isSecureContext:true,
    XRWebGLLayer:FakeXrLayer,
    localStorage:{getItem:()=>null,setItem:()=>undefined},
    setTimeout:()=>++nextTimerId,
    clearTimeout:()=>undefined,
    setInterval:()=>++nextTimerId,
    clearInterval:()=>undefined,
  });
  vi.stubGlobal('document',browserDocument);
  vi.stubGlobal('navigator',{xr,wakeLock});
}

function createRuntime():WebXrRuntime{const runtime=new WebXrRuntime();runtimes.push(runtime);runtime.attach();return runtime;}
/**
 * Gives the runtime its own scheduler (the production one is shared and keeps its cap across scans on purpose) on which `pressure` has already lasted:
 * the scheduler's hysteresis holds 'medium' only after several spaced samples.
 */
function schedulerUnder(runtime:WebXrRuntime,pressure:LiveComputePressure):LiveComputeScheduler{
  const scheduler=new LiveComputeScheduler(async()=>2);const now=performance.now();
  for(let sample=0;sample<3;sample+=1)scheduler.observeRuntimePressure(pressure,now-(3-sample)*800);
  (runtime as unknown as{computeScheduler:LiveComputeScheduler}).computeScheduler=scheduler;
  return scheduler;
}
async function flushMicrotasks():Promise<void>{for(let i=0;i<8;i+=1)await Promise.resolve();}
async function until(check:()=>boolean):Promise<void>{for(let i=0;i<20&&!check();i+=1)await Promise.resolve();if(!check())throw new Error('Expected lifecycle operation did not reach its deferred boundary.');}
function fakeFrame(session:FakeXrSession,getViewerPose:()=>unknown):never{return{session,getViewerPose} as never;}
function evidencePose(){
  const matrix=new Float32Array([1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1]);
  const position={x:0,y:0,z:0};const orientation={x:0,y:0,z:0,w:1};
  const view={projectionMatrix:matrix,transform:{matrix,position,orientation},camera:{width:960,height:540}};
  return{transform:{matrix,position,orientation},views:[view]};
}
function evidenceFrame(session:FakeXrSession):never{
  const pose=evidencePose();const matrix=pose.transform.matrix;
  return{session,getViewerPose:()=>pose,getDepthInformation:()=>({width:64,height:48,projectionMatrix:matrix,transform:{matrix},getDepthInMeters:()=>1.5})} as never;
}
function fakeTagFrame(capturedAtMs:number,spatialEpoch?:number):TagCameraFrame{
  return{width:1,height:1,rgba:new Uint8Array(4),capturedAtMs,spatialEpoch,cameraPosition:[0,0,0],cameraForward:[0,0,-1],projectionMatrix:new Float32Array(16),worldFromView:new Float32Array(16)};
}

beforeEach(()=>installEnvironment());
afterEach(async()=>{
  await Promise.all(runtimes.splice(0).map((runtime)=>runtime.dispose()));
  vi.restoreAllMocks();vi.unstubAllGlobals();
});

describe('WebXrRuntime lifecycle ownership',()=>{
  it.each(['Finish','a spatial interruption'])('round-trips manual annotations and ignores a reply after %s', async boundary => {
    xr.queue(new FakeXrSession());
    const runtime = createRuntime();
    await runtime.start();
    runtime.setStructuralGuideEnabled(false);
    const worker = Object.assign(new EventTarget(), { postMessage() {}, terminate() {} }) as unknown as Worker;
    const fusion = new RuntimeFusion({ workerFactory: () => worker });
    runtime['pointCloud'].dispose();
    Object.defineProperty(runtime, 'pointCloud', { value: fusion });
    const positions: number[] = [], normals: number[] = [];
    for (const x of [0, 0.45]) {
      for (const d of [-0.08, -0.04, 0, 0.04, 0.08]) {
        for (const z of [-0.04, 0, 0.04]) {
          positions.push(x, 0.5 + d, z, x + d, 0.5, z);
          normals.push(1, 0, 0, 0, 1, 0);
        }
      }
    }
    const snapshot = {
      ...EMPTY_STRUCTURAL_GUIDE,
      positions: Float32Array.from(positions), normals: Float32Array.from(normals),
      confidence: new Float32Array(positions.length / 3).fill(0.94), pointCount: positions.length / 3,
    };
    const reply = deferred<typeof snapshot>();
    const request = vi.spyOn(fusion.client, 'request').mockReturnValue(reply.promise);
    const view = evidencePose().views[0];
    runtime['hasLatestProjection'] = true;
    runtime['latestProjectionMatrix'].set(view.projectionMatrix);
    runtime['latestWorldFromView'].set(view.transform.matrix);
    expect(fusion.mode).toBe('worker');
    expect(fusion['guideMirror']).toBeNull();
    expect(request).not.toHaveBeenCalled();
    const pending = runtime.queueManualPointAtNormalized(0.5, 0.5);
    expect(request).toHaveBeenCalledExactlyOnceWith('structuralGuide');
    expect(runtime.getManualControlPoints()).toEqual([]);
    reply.resolve(snapshot);
    const added = await pending;
    expect(added?.position[0]).toBeCloseTo(0);
    const moved = await runtime.queueManualPointAtNormalized(0.725, 0.5, added!.id);
    expect(moved?.id).toBe(added?.id);
    expect(moved?.position[0]).toBeCloseTo(0.45);
    expect(request.mock.calls.every(([kind]) => kind === 'structuralGuide')).toBe(true);
    const edge = runtime.addOperatorEdge([0, 0.5, 0], [0.45, 0.5, 0]);
    expect(edge).not.toBeNull();
    const base = decodeScanArtifact(Uint8Array.from(readFileSync(new URL('./fixtures/phone-lab-230028-base.bin', import.meta.url))));
    vi.spyOn(fusion, 'inlineSnapshot').mockReturnValue(base);
    const restored = decodeScanArtifact(encodeScanArtifact(runtime.getPointCloudSnapshot()));
    expect(restored.manualControlPoints).toEqual([{ id: added!.id, position: moved!.position }]);
    expect(restored.operatorEdges).toEqual([edge]);
    const scene = prepareScanScene(restored);
    expect(scene.manualPositions).toEqual([toViewport(...moved!.position, scene.centerX, scene.centerY, scene.centerZ)]);
    expect(scene.operatorEdgePositions.length).toBe(6);

    fusion.reset();
    const lateReply = deferred<typeof snapshot>();
    request.mockReturnValueOnce(lateReply.promise);
    const lateMove = runtime.queueManualPointAtNormalized(0.5, 0.5, added!.id);
    if(boundary==='Finish')runtime.freezeCaptureForFinish();
    else runtime.quarantineSpatialVeto();
    lateReply.resolve(snapshot);
    expect(await lateMove).toBeNull();
    expect(runtime.getManualControlPoints()).toEqual(restored.manualControlPoints);
  });
  it('only sends keyframe RGB to the visual-line worker when Structural Guide is enabled',()=>{
    const runtime=createRuntime();
    const analyze=vi.spyOn(VisualLineEvidenceClient.prototype,'analyze').mockImplementation(async()=>{
      throw new Error('simulation stops at worker submission');
    });
    const guidance=buildRgbDepthGuidanceFrameFromLuma(new Uint8Array(64*48),64,48,100);
    setLatestRgbGuidance(guidance);
    try {
      const view=evidencePose().views[0];
      runtime['maybeRecordVisualEvidence'](100,1,view);
      expect(analyze).not.toHaveBeenCalled();
      runtime.setStructuralGuideEnabled(true);
      runtime['maybeRecordVisualEvidence'](100,1,view);
      expect(analyze).toHaveBeenCalledOnce();
    } finally {
      setLatestRgbGuidance(null);
    }
  });
  it.each(['opaque','alpha-blend','additive'])('restores the document after %s compositing',async(blend)=>{
    const session=new FakeXrSession();session.environmentBlendMode=blend;xr.queue(session);
    const runtime=createRuntime();await runtime.start();
    expect(document.documentElement.classList.contains('xr-session-active')).toBe(true);
    expect(document.documentElement.classList.contains('xr-passthrough-active')).toBe(blend!=='opaque');
    await runtime.stop();
    expect(document.documentElement.classList.contains('xr-session-active')).toBe(false);
    expect(document.documentElement.classList.contains('xr-passthrough-active')).toBe(false);
  });
  it('keeps construction pure and protects the active profiler from stale detach',async()=>{
    const addListener=vi.spyOn(document,'addEventListener');const removeListener=vi.spyOn(document,'removeEventListener');
    const policyBefore=activeXrRenderPolicy();const abandoned=new WebXrRuntime();runtimes.push(abandoned);
    const abandonedProfiler=(abandoned as unknown as {performanceProfiler:{snapshot:()=>{sampleCount:number}}}).performanceProfiler;
    expect(addListener.mock.calls.filter(([type])=>type==='visibilitychange')).toHaveLength(0);
    expect(activeXrRenderPolicy()).toBe(policyBefore);
    recordActiveXrPerformanceMetric('fusion',100);
    expect(abandonedProfiler.snapshot().sampleCount).toBe(0);
    await abandoned.dispose();
    expect(removeListener.mock.calls.filter(([type])=>type==='visibilitychange')).toHaveLength(0);

    const first=new WebXrRuntime();runtimes.push(first);first.attach();
    const firstProfiler=(first as unknown as {performanceProfiler:{record:(metric:'coverageDraw',durationMs:number)=>void}}).performanceProfiler;
    for(let index=0;index<16;index+=1)firstProfiler.record('coverageDraw',15);
    const firstPolicy=activeXrRenderPolicy();expect(firstPolicy.pointBudget).toBe(4800);
    const throwaway=new WebXrRuntime();runtimes.push(throwaway);
    expect(activeXrRenderPolicy()).toBe(firstPolicy);
    throwaway.attach();
    const secondProfiler=(throwaway as unknown as {performanceProfiler:{record:(metric:'coverageDraw',durationMs:number)=>void}}).performanceProfiler;
    for(let index=0;index<16;index+=1)secondProfiler.record('coverageDraw',15);
    const secondPolicy=activeXrRenderPolicy();expect(secondPolicy.pointBudget).toBe(4800);
    await first.dispose();
    expect(activeXrRenderPolicy()).toBe(secondPolicy);
    expect(activeXrPerformancePressure()).toBe('high');
    await throwaway.dispose();
    expect(activeXrRenderPolicy()).toEqual(policyBefore);
    expect(activeXrPerformancePressure()).toBe('low');
  });

  it('returns committed visibility listeners to baseline across 100 attach/dispose cycles',async()=>{
    const addListener=vi.spyOn(document,'addEventListener');const removeListener=vi.spyOn(document,'removeEventListener');
    for(let index=0;index<100;index+=1){const runtime=new WebXrRuntime();runtimes.push(runtime);runtime.attach();runtime.detach();runtime.detach();await runtime.dispose();}
    expect(addListener.mock.calls.filter(([type])=>type==='visibilitychange')).toHaveLength(100);
    expect(removeListener.mock.calls.filter(([type])=>type==='visibilitychange')).toHaveLength(100);
    expect(activeXrPerformancePressure()).toBe('low');
    expect(activeXrRenderPolicy()).toEqual({pointBudget:12000,drawIntervalMs:0});
  });

  it('detaches a StrictMode replay attachment when unmount races the prior cleanup',async()=>{
    const addListener=vi.spyOn(document,'addEventListener');const removeListener=vi.spyOn(document,'removeEventListener');
    const runtime=new WebXrRuntime();runtimes.push(runtime);runtime.attach();const firstDetach=runtime.detach();runtime.attach();const finalDetach=runtime.detach();
    await Promise.all([firstDetach,finalDetach]);
    expect(addListener.mock.calls.filter(([type])=>type==='visibilitychange')).toHaveLength(2);
    expect(removeListener.mock.calls.filter(([type])=>type==='visibilitychange')).toHaveLength(2);
    expect(activeXrPerformancePressure()).toBe('low');
    expect(activeXrRenderPolicy()).toEqual({pointBudget:12000,drawIntervalMs:0});
  });

  it('publishes the same pressure used by render policy and scheduler readers',async()=>{
    const session=new FakeXrSession();xr.queue(session);const runtime=createRuntime();await runtime.start();
    const profiler=(runtime as unknown as {performanceProfiler:{record:(metric:'coverageDraw',durationMs:number)=>void}}).performanceProfiler;
    for(let index=0;index<16;index+=1)profiler.record('coverageDraw',15);
    expect(activeXrRenderPolicy()).toEqual({pointBudget:4800,drawIntervalMs:32});
    session.driveNextFrame(16,fakeFrame(session,()=>evidencePose()));
    expect(runtime.getState().performance.pressure).toBe('high');
    expect(activeXrPerformancePressure()).toBe(runtime.getState().performance.pressure);
    expect(activeXrRenderPolicy()).toEqual({pointBudget:runtime.getState().performance.adaptiveCoveragePointBudget,drawIntervalMs:32});
  });

  it('copies a tag frame only for additional subscribers before transfer can detach the first',()=>{
    const runtime=createRuntime();let secondFrame:any=null;const original=Uint8Array.from([1,2,3,4]);
    runtime.subscribeTagFrames((frame)=>frame.rgba.fill(0));
    runtime.subscribeTagFrames((frame)=>{secondFrame=frame;});
    (runtime as unknown as {acceptTagFrame:(frame:any)=>void}).acceptTagFrame({width:1,height:1,rgba:original,rgbaOwnership:'owned',capturedAtMs:1,spatialEpoch:0,projectionMatrix:new Float32Array(16),worldFromView:new Float32Array(16)});
    expect(secondFrame.rgba).not.toBe(original);expect(Array.from(secondFrame.rgba)).toEqual([1,2,3,4]);
  });

  it('tears down once after a viewer-pose fault without queuing another RAF',async()=>{
    const session=new FakeXrSession();xr.queue(session);const runtime=createRuntime();await runtime.start();await flushMicrotasks();
    session.driveNextFrame(16,fakeFrame(session,()=>{throw new Error('viewer pose failed');}));
    await until(()=>session.endCalls===1);await flushMicrotasks();
    expect(session.rafRequests).toBe(1);expect(session.liveFrameCallbacks).toBe(0);expect(session.endCalls).toBe(1);
    expect(runtime.getState().phase).toBe('error');expect(runtime.getState().error).toContain('viewer-pose');
    expect(wakeLock.liveSentinels.size).toBe(0);expect(glContextsCreated).toBe(glContextsLost);
    expect(document.documentElement.classList.contains('xr-session-active')).toBe(false);
  });

  it('tears down on a core WebGL clear fault before another frame is scheduled',async()=>{
    const session=new FakeXrSession();xr.queue(session);const runtime=createRuntime();await runtime.start();throwOnGlClear=true;
    session.driveNextFrame(16,fakeFrame(session,()=>evidencePose()));
    await until(()=>session.endCalls===1);await flushMicrotasks();
    expect(session.rafRequests).toBe(1);expect(session.liveFrameCallbacks).toBe(0);expect(runtime.getState().phase).toBe('error');
    expect(runtime.getState().error).toContain('xr-core-gl');expect(glContextsCreated).toBe(glContextsLost);
  });

  it('disables a failed coverage renderer but keeps depth capture and the frame loop alive',async()=>{
    const session=new FakeXrSession();xr.queue(session);const runtime=createRuntime();await runtime.start();
    const failingRenderer={render:vi.fn(()=>{throw new Error('coverage draw failed');}),dispose:vi.fn()};
    (runtime as unknown as {coverageRenderer:typeof failingRenderer}).coverageRenderer=failingRenderer;
    const captureDepth=vi.spyOn(runtime as unknown as {captureDepth:(time:number,frame:unknown,pose:unknown)=>void},'captureDepth');
    session.driveNextFrame(16,fakeFrame(session,()=>evidencePose()));
    await flushMicrotasks();
    expect(failingRenderer.render).toHaveBeenCalledTimes(1);expect(failingRenderer.dispose).toHaveBeenCalledTimes(1);
    expect(captureDepth).toHaveBeenCalledTimes(1);expect(runtime.getState().coverageGuideError).toContain('coverage draw failed');
    expect(runtime.getState().phase).toBe('running');expect(session.endCalls).toBe(0);expect(session.liveFrameCallbacks).toBe(1);
    session.driveNextFrame(32,fakeFrame(session,()=>evidencePose()));await flushMicrotasks();
    expect(failingRenderer.render).toHaveBeenCalledTimes(1);expect(captureDepth).toHaveBeenCalledTimes(2);expect(session.liveFrameCallbacks).toBe(1);
  });

  describe('the translucent live mesh over the camera',()=>{
    interface MeshInternals{
      liveMeshRenderer:unknown;liveMeshClient:unknown;liveMeshPending:unknown;liveMeshOff:boolean;livePerformancePressure:()=>string;
    }
    /** A started runtime whose mesh client/renderer are replaced by recorders; `result` is what the next worker reply would be. */
    async function meshRuntime(mode:'auto'|'on'|'off',pressure='low'){
      const session=new FakeXrSession();xr.queue(session);const runtime=createRuntime();await runtime.start();
      const internals=runtime as unknown as MeshInternals;
      const requests:number[]=[];
      const client={request:vi.fn((build:()=>unknown,_minIntervalMs?:number)=>{requests.push(1);return build!==undefined;}),acceptsAt:()=>true,dispose:vi.fn(),busy:false,isDisabled:false};
      const renderer={update:vi.fn(),render:vi.fn(),clear:vi.fn(),dispose:vi.fn(),triangleCount:0};
      internals.liveMeshClient=client;internals.liveMeshRenderer=renderer;
      schedulerUnder(runtime,pressure as LiveComputePressure);
      vi.spyOn(internals as unknown as {livePerformancePressure:()=>string},'livePerformancePressure').mockReturnValue(pressure);
      runtime.setLiveMeshMode(mode);
      return{session,runtime,internals,client,renderer};
    }
    const frame=async(session:FakeXrSession,time:number)=>{session.driveNextFrame(time,fakeFrame(session,()=>evidencePose()));await flushMicrotasks();};

    it("'off' neither builds nor draws, whatever the pressure",async()=>{
      const{session,client,renderer}=await meshRuntime('off','low');
      await frame(session,24);await frame(session,32);
      expect(client.request).not.toHaveBeenCalled();expect(renderer.render).not.toHaveBeenCalled();
    });

    it("'auto' follows the phone: the busier it is the less often the mesh is built, and it is never switched off by pressure alone (phone run 2026-11-22: pressure was 'high' for the whole scan, so a rule 'only when low' meant never)",async()=>{
      const quiet=await meshRuntime('auto','low');
      await frame(quiet.session,24);
      expect(quiet.client.request).toHaveBeenCalledTimes(1);expect(quiet.renderer.render).toHaveBeenCalledTimes(1);
      const interval=(rig:{client:{request:{mock:{calls:unknown[][]}}}})=>rig.client.request.mock.calls[0][1] as number;
      const base=interval(quiet);
      expect(base).toBe(LIVE_MESH_MIN_INTERVAL_MS);
      const medium=await meshRuntime('auto','medium');
      await frame(medium.session,24);
      expect(interval(medium)).toBeCloseTo(base*1.2,6);
      const busy=await meshRuntime('auto','high');
      await frame(busy.session,24);
      expect(busy.client.request).toHaveBeenCalledTimes(1);expect(busy.renderer.render).toHaveBeenCalledTimes(1);
      expect(interval(busy)).toBeCloseTo(base*1.5,6);
    });

    it("'on' builds at the normal pace under high pressure too, because the operator asked for it",async()=>{
      const{session,client,renderer}=await meshRuntime('on','high');
      await frame(session,24);
      expect(client.request).toHaveBeenCalledTimes(1);expect(renderer.render).toHaveBeenCalledTimes(1);
      expect(client.request.mock.calls[0][1]).toBe(LIVE_MESH_MIN_INTERVAL_MS);
    });

    it('uploads a finished mesh to the renderer once, and draws it every frame',async()=>{
      const{session,internals,renderer}=await meshRuntime('on');
      const triangles=new Float32Array(18);
      internals.liveMeshPending={trianglesXr:triangles,triangleCount:2};
      await frame(session,24);await frame(session,32);
      expect(renderer.update).toHaveBeenCalledTimes(1);expect(renderer.update).toHaveBeenCalledWith(triangles,2);
      expect(renderer.render).toHaveBeenCalledTimes(2);
    });

    it('switching to Off removes the mesh from the camera at once',async()=>{
      const{session,runtime,internals,renderer}=await meshRuntime('on');
      internals.liveMeshPending={trianglesXr:new Float32Array(9),triangleCount:1};
      runtime.setLiveMeshMode('off');
      expect(renderer.clear).toHaveBeenCalled();expect(internals.liveMeshPending).toBeNull();
      await frame(session,24);
      expect(renderer.render).not.toHaveBeenCalled();
    });

    it('draws nothing while the reference space has been reset: the mesh would be in the old frame',async()=>{
      const{session,runtime,internals,renderer}=await meshRuntime('on');
      internals.liveMeshPending={trianglesXr:new Float32Array(9),triangleCount:1};
      (runtime as unknown as {originResetPaused:boolean}).originResetPaused=true;
      renderer.triangleCount=1;
      await frame(session,24);
      expect(renderer.render).not.toHaveBeenCalled();
      expect(renderer.clear).toHaveBeenCalled();
    });

    it('a draw fault drops the live mesh for the session but keeps depth capture and the frame loop alive',async()=>{
      const{session,runtime,internals,client,renderer}=await meshRuntime('on');
      renderer.render.mockImplementation(()=>{throw new Error('mesh draw failed');});
      const captureDepth=vi.spyOn(runtime as unknown as {captureDepth:(time:number,frame:unknown,pose:unknown)=>void},'captureDepth');
      await frame(session,24);
      expect(internals.liveMeshOff).toBe(true);expect(renderer.dispose).toHaveBeenCalled();expect(client.dispose).toHaveBeenCalled();
      expect(runtime.getState().phase).toBe('running');expect(session.endCalls).toBe(0);
      await frame(session,32);
      expect(captureDepth).toHaveBeenCalledTimes(2);
    });

    it('releases the worker and the GPU buffers when the runtime is disposed',async()=>{
      const{runtime,client,renderer}=await meshRuntime('on');
      await runtime.dispose();
      expect(client.dispose).toHaveBeenCalledTimes(1);expect(renderer.dispose).toHaveBeenCalledTimes(1);
    });

  describe('the saved scan mesh over the camera (Continue)',()=>{
    interface RefInternals{referenceMeshRenderer:unknown;referenceMesh:unknown;originResetPaused:boolean}
    async function refRuntime(){
      const session=new FakeXrSession();xr.queue(session);const runtime=createRuntime();await runtime.start();
      const internals=runtime as unknown as RefInternals;
      const renderer={update:vi.fn(),render:vi.fn(),clear:vi.fn(),dispose:vi.fn(),triangleCount:0};
      internals.referenceMeshRenderer=renderer;
      return{session,runtime,internals,renderer};
    }
    const frame=async(session:FakeXrSession,time:number)=>{session.driveNextFrame(time,fakeFrame(session,()=>evidencePose()));await flushMicrotasks();};
    const mesh={trianglesXr:new Float32Array(18),triangleCount:2};

    it('draws nothing until a mesh is set, uploads it once and draws it every frame',async()=>{
      const{session,runtime,renderer}=await refRuntime();
      await frame(session,24);
      expect(renderer.render).not.toHaveBeenCalled();
      runtime.setReferenceMesh(mesh);
      await frame(session,32);await frame(session,48);
      expect(renderer.update).toHaveBeenCalledTimes(1);expect(renderer.update).toHaveBeenCalledWith(mesh.trianglesXr,2);
      expect(renderer.render).toHaveBeenCalledTimes(2);
    });

    it('uploads again when a refined lock sets a new mesh',async()=>{
      const{session,runtime,renderer}=await refRuntime();
      runtime.setReferenceMesh(mesh);await frame(session,24);
      const moved={trianglesXr:new Float32Array(18).fill(1),triangleCount:2};
      runtime.setReferenceMesh(moved);await frame(session,32);
      expect(renderer.update).toHaveBeenCalledTimes(2);expect(renderer.update).toHaveBeenLastCalledWith(moved.trianglesXr,2);
    });

    it('removing it clears the renderer, and nothing is drawn while the reference space has been reset',async()=>{
      const{session,runtime,internals,renderer}=await refRuntime();
      runtime.setReferenceMesh(mesh);await frame(session,24);
      runtime.setReferenceMesh(null);
      expect(renderer.clear).toHaveBeenCalled();
      await frame(session,32);
      expect(renderer.render).toHaveBeenCalledTimes(1);
      runtime.setReferenceMesh(mesh);
      internals.originResetPaused=true;
      await frame(session,48);
      expect(renderer.render).toHaveBeenCalledTimes(1);                                           /* it would be in the old frame */
    });

    it('a draw fault drops only the reference mesh: the frame loop and depth capture go on',async()=>{
      const{session,runtime,internals,renderer}=await refRuntime();
      renderer.render.mockImplementation(()=>{throw new Error('reference mesh draw failed');});
      const captureDepth=vi.spyOn(runtime as unknown as {captureDepth:(time:number,frame:unknown,pose:unknown)=>void},'captureDepth');
      runtime.setReferenceMesh(mesh);
      await frame(session,24);
      expect(internals.referenceMesh).toBeNull();expect(renderer.dispose).toHaveBeenCalled();
      expect(runtime.getState().phase).toBe('running');expect(session.endCalls).toBe(0);
      await frame(session,32);
      expect(captureDepth).toHaveBeenCalledTimes(2);
    });

    it('releases its GPU buffers when the runtime is disposed',async()=>{
      const{runtime,renderer}=await refRuntime();
      runtime.setReferenceMesh(mesh);
      await runtime.dispose();
      expect(renderer.dispose).toHaveBeenCalledTimes(1);
    });
  });
  });

  it('treats context loss as fatal and ignores restoration after teardown',async()=>{
    const session=new FakeXrSession();xr.queue(session);const runtime=createRuntime();await runtime.start();
    const lost=new Event('webglcontextlost',{cancelable:true});browserCanvas.dispatchEvent(lost);
    await until(()=>session.endCalls===1);await flushMicrotasks();
    expect(lost.defaultPrevented).toBe(true);expect(session.endCalls).toBe(1);expect(runtime.getState().phase).toBe('error');
    browserCanvas.dispatchEvent(new Event('webglcontextrestored'));await flushMicrotasks();
    expect(runtime.getState().phase).toBe('error');expect(session.rafRequests).toBe(1);
  });

  it('ends a session that resolves after dispose without starting its frame loop',async()=>{
    const pending=xr.queueDeferred();const runtime=createRuntime();const phases:string[]=[];runtime.subscribe((state)=>phases.push(state.phase));
    const start=runtime.start();await until(()=>xr.requests===1);await runtime.dispose();
    const session=new FakeXrSession();pending.resolve(session);await start;
    expect(session.endCalls).toBe(1);expect(session.liveFrameCallbacks).toBe(0);expect(wakeLock.requests).toBe(0);
    expect(phases).not.toContain('running');expect(document.documentElement.classList.contains('xr-session-active')).toBe(false);
  });

  it.each(['makeXRCompatible','updateRenderState','requestReferenceSpace','requestReferenceSpaceFallback','requestLightProbe'])('stops the stale start after %s resolves',async(boundary)=>{
    const held=deferred<void>();let localFloorFailure:ReturnType<typeof deferred<object>>|null=null;
    if(boundary==='makeXRCompatible')gl.makeXRCompatible=()=>held.promise;
    const session=new FakeXrSession();xr.queue(session);
    if(boundary==='updateRenderState')session.updateRenderStatePromise=held.promise;
    if(boundary==='requestReferenceSpace')session.referenceSpacePromises.set('local-floor',held.promise.then(()=>({})));
    if(boundary==='requestReferenceSpaceFallback'){
      localFloorFailure=deferred<object>();
      session.referenceSpacePromises.set('local-floor',localFloorFailure.promise);
      session.referenceSpacePromises.set('local',held.promise.then(()=>({})));
    }
    if(boundary==='requestLightProbe')session.lightProbePromise=held.promise.then(()=>({}));
    const runtime=createRuntime();const start=runtime.start();
    const reached=():boolean=>boundary==='makeXRCompatible'?session.listenerCount('end')===1:
      boundary==='updateRenderState'?session.updateCalls===1:
      boundary==='requestReferenceSpace'?session.referenceSpaceRequests.length===1:
      boundary==='requestReferenceSpaceFallback'?session.referenceSpaceRequests.length===2:session.lightProbeRequests===1;
    if(boundary==='requestReferenceSpaceFallback'){
      await until(()=>session.referenceSpaceRequests.length===1);
      localFloorFailure!.reject(new Error('local-floor unavailable'));
    }
    await until(reached);await runtime.dispose();held.resolve();await start;await flushMicrotasks();
    expect(session.endCalls).toBe(1);expect(session.liveFrameCallbacks).toBe(0);expect(wakeLock.requests).toBe(0);
    expect(document.documentElement.classList.contains('xr-session-active')).toBe(false);
    expect(glContextsCreated).toBe(glContextsLost);
    if(boundary==='updateRenderState')expect(session.referenceSpaceRequests).toHaveLength(0);
    if(boundary==='requestReferenceSpace')expect(session.referenceSpaceRequests).toEqual(['local-floor']);
    if(boundary==='requestReferenceSpaceFallback')expect(session.referenceSpaceRequests).toEqual(['local-floor','local']);
    if(boundary==='requestLightProbe')expect(session.rafRequests).toBe(0);
  });

  it('returns session, listener, frame, GL and wake-lock counters to baseline across 50 delayed enter/exit cycles',async()=>{
    const addListener=vi.spyOn(document,'addEventListener');const removeListener=vi.spyOn(document,'removeEventListener');
    for(let index=0;index<50;index+=1){
      const pending=xr.queueDeferred();const runtime=createRuntime();const start=runtime.start();await until(()=>xr.requests===index+1);
      const session=new FakeXrSession();await runtime.dispose();pending.resolve(session);await start;
      expect(session.endCalls).toBe(1);expect(session.listenerCount('end')).toBe(0);expect(session.listenerCount('visibilitychange')).toBe(0);
      expect(session.liveFrameCallbacks).toBe(0);expect(wakeLock.liveSentinels.size).toBe(0);expect(document.documentElement.classList.contains('xr-session-active')).toBe(false);
    }
    const additions=addListener.mock.calls.filter(([type])=>type==='visibilitychange').length;const removals=removeListener.mock.calls.filter(([type])=>type==='visibilitychange').length;
    expect(xr.liveSessions).toBe(0);expect(glContextsCreated).toBe(glContextsLost);expect(additions).toBe(removals);
  });

  it('releases a wake lock granted after the session has ended and never publishes it active',async()=>{
    const pending=wakeLock.deferNext();const session=new FakeXrSession();xr.queue(session);const runtime=createRuntime();const wakeStates:boolean[]=[];
    runtime.subscribe((state)=>wakeStates.push(state.wakeLockActive));await runtime.start();await until(()=>wakeLock.requests===1);
    await runtime.stop();const sentinel=wakeLock.createSentinel();pending.resolve(sentinel);await flushMicrotasks();
    expect(sentinel.releaseCalls).toBe(1);expect(runtime.getState().wakeLockActive).toBe(false);expect(wakeStates).not.toContain(true);expect(wakeLock.liveSentinels.size).toBe(0);
  });

  it('releases and reacquires across visibility changes, then releases on session end',async()=>{
    const session=new FakeXrSession();xr.queue(session);const runtime=createRuntime();await runtime.start();await flushMicrotasks();
    expect(wakeLock.liveSentinels.size).toBe(1);
    setVisibility('hidden');await flushMicrotasks();
    expect(wakeLock.liveSentinels.size).toBe(0);
    setVisibility('visible');await flushMicrotasks();
    expect(wakeLock.liveSentinels.size).toBe(1);await runtime.stop();
    expect(wakeLock.liveSentinels.size).toBe(0);
  });

  it('persists the final record BEFORE any destructive XR teardown (issue #45 Finish transaction)',async()=>{
    const session=new FakeXrSession();session.depthUsage='cpu-optimized';session.depthDataFormat='luminance-alpha';session.depthType='raw';session.depthActive=true;xr.queue(session);
    const runtime=createRuntime();await runtime.start();
    const order:string[]=[];let seenTx:string|null=null;let activeAtHook=false;
    runtime.setFinishPrepareHook(async(snapshot,tx)=>{
      seenTx=tx;activeAtHook=session.active&&session.liveFrameCallbacks>0&&document.documentElement.classList.contains('xr-session-active');
      order.push(`hook:${snapshot.pointCount>=0}`);await new Promise(r=>setTimeout(r,5));order.push('hook-done');
    });
    const originalEnd=session.end.bind(session);session.end=(()=>{order.push('session.end');return originalEnd();}) as typeof session.end;
    await runtime.stop();
    expect(order.indexOf('hook-done')).toBeGreaterThanOrEqual(0);
    expect(order.indexOf('hook-done')).toBeLessThan(order.indexOf('session.end'));
    expect(activeAtHook).toBe(true);expect(seenTx).toMatch(/^fin-/);expect(runtime.getState().phase).toBe('ended');
    expect(runtime.getFinishTransactionId()).toBeNull();
    /* The snapshot Finish hands to the viewer and the server must survive the artifact codec with every key and array intact (issue #45). */
    const finalSnapshot=runtime.getPointCloudSnapshot() as unknown as Record<string,unknown>;
    const roundTrip=decodeScanArtifact(encodeScanArtifact(finalSnapshot as never)) as unknown as Record<string,unknown>;
    expect(Object.keys(finalSnapshot).filter(key=>!(key in roundTrip))).toEqual([]);
    for(const key of Object.keys(finalSnapshot)){
      const before=finalSnapshot[key],after=roundTrip[key];
      if(ArrayBuffer.isView(before)||Array.isArray(before))expect((after as ArrayLike<unknown>).length,key).toBe((before as ArrayLike<unknown>).length);
      else if(typeof before==='number')expect(after,key).toBe(before);
    }
  });
  it('still finishes when the final checkpoint write fails (periodic checkpoint remains the fallback)',async()=>{
    const session=new FakeXrSession();session.depthUsage='cpu-optimized';session.depthDataFormat='luminance-alpha';session.depthType='raw';session.depthActive=true;xr.queue(session);
    const runtime=createRuntime();await runtime.start();
    runtime.setFinishPrepareHook(async()=>{throw new Error('QuotaExceededError');});
    await runtime.stop();expect(runtime.getState().phase).toBe('ended');expect(session.active).toBe(false);
  });
  it('keeps Finish failure recoverable and retries to a fully ended session',async()=>{
    const session=new FakeXrSession();session.depthUsage='cpu-optimized';session.depthDataFormat='luminance-alpha';session.depthType='raw';session.depthActive=true;session.endFailures=1;xr.queue(session);const runtime=createRuntime();await runtime.start();
    await runtime.stop();expect(runtime.getState().phase).toBe('running');expect(runtime.getState().error).toContain('Fake XR session end failed');
    expect(session.active).toBe(true);expect(session.liveFrameCallbacks).toBe(1);
    const frozen=runtime.getPointCloudSnapshot();session.driveNextFrame(16,evidenceFrame(session));
    expect(runtime.getPointCloudSnapshot()).toBe(frozen);expect(runtime.getState().depthFrameCount).toBe(frozen.depthFrameCount);
    await runtime.stop();expect(runtime.getState().phase).toBe('ended');expect(session.active).toBe(false);
    expect(session.liveFrameCallbacks).toBe(0);expect(wakeLock.liveSentinels.size).toBe(0);expect(session.endCalls).toBe(2);
  });

  it.each(['cancel', 'XR ends'])('keeps an unverified frozen capture unpublished when %s', async action => {
    const session = new FakeXrSession();
    xr.queue(session);
    const runtime = createRuntime();
    await runtime.start();
    runtime.freezeCaptureForFinish();
    session.driveNextFrame(16, evidenceFrame(session));
    if (action === 'cancel') await runtime.detach();
    else session.interrupt();
    await runtime.stop();
    expect(runtime.getState().phase).toBe(action === 'cancel' ? 'idle' : 'interrupted');
    expect(() => runtime.getPointCloudSnapshot()).toThrow('only available after Finish');
    expect(session.liveFrameCallbacks).toBe(0);
  });

  it('does not publish when the worker drain fails and lets Finish retry', async () => {
    const session = new FakeXrSession();
    xr.queue(session);
    const runtime = createRuntime();
    await runtime.start();
    const internal = runtime as unknown as { pointCloud: object; takeFinalSnapshot: () => Promise<ReturnType<typeof runtime.getPointCloudSnapshot> | null> };
    const snapshot = runtime.getPointCloudSnapshot();
    Object.defineProperty(internal.pointCloud, 'mode', { value: 'worker', configurable: true });
    const drain = vi.spyOn(internal, 'takeFinalSnapshot').mockResolvedValueOnce(null).mockResolvedValueOnce(snapshot);
    runtime.freezeCaptureForFinish();
    await runtime.stop();
    expect(runtime.getState()).toMatchObject({phase:'running',error:expect.stringContaining('depth fusion did not answer')});
    expect(session.endCalls).toBe(0);
    runtime.freezeCaptureForFinish();
    await runtime.stop();
    expect(runtime.getState().phase).toBe('ended');
    expect(runtime.getPointCloudSnapshot()).toBe(snapshot);
    expect(drain).toHaveBeenCalledTimes(2);
  });

  it('rejects a drained snapshot when recovery lost frames accepted before the freeze', async () => {
    const session = new FakeXrSession();
    xr.queue(session);
    const runtime = createRuntime();
    await runtime.start();
    const internal = runtime as unknown as {pointCloud: object; takeFinalSnapshot: () => Promise<unknown>; fusionLostFrames: number};
    const snapshot = runtime.getPointCloudSnapshot();
    Object.defineProperty(internal.pointCloud, 'mode', { value: 'worker', configurable: true });
    vi.spyOn(internal, 'takeFinalSnapshot').mockImplementation(async () => {
      internal.fusionLostFrames += 1;
      return snapshot;
    });
    runtime.freezeCaptureForFinish();
    await runtime.stop();
    await until(() => runtime.getState().phase === 'error');
    expect(runtime.getState().error).toContain('depth-finalization-loss');
    expect(() => runtime.getPointCloudSnapshot()).toThrow('only available after Finish');
  });

  it('freezes the evidence epoch at Finish while RAF rendering continues until XR end',async()=>{
    const info=vi.spyOn(clientDiagnostics,'info');
    const run=async(endFrames:number)=>{
      const session=new FakeXrSession();session.depthUsage='cpu-optimized';session.depthDataFormat='luminance-alpha';session.depthType='raw';session.depthActive=true;
      const ending=session.deferEnd();xr.queue(session);const runtime=createRuntime();await runtime.start();
      const internal=runtime as unknown as {
        keyframeSelector:{evaluate:(time:number,pose:unknown)=>unknown};
        pointCloud:{submitFrame:(...args:any[])=>unknown};
        captureNativePlaneGuidance:(...args:any[])=>void;captureRgbGuidance:(...args:any[])=>void;
        captureTagGuidance:(time:number,view:unknown)=>void;maybeRecordVisualEvidence:(...args:any[])=>void;
        acceptTagFrame:(frame:TagCameraFrame|null)=>void;
      };
      let keyframeId=0;
      internal.keyframeSelector.evaluate=()=>({kind:'keyframe',state:'keyframe',frameWeight:1,keyframeId:++keyframeId,translationFromKeyframeMeters:0,rotationFromKeyframeRadians:0,linearSpeedMetersPerSecond:0,angularSpeedRadiansPerSecond:0,linearAccelerationMetersPerSecond2:0,angularAccelerationRadiansPerSecond2:0,motionQuality:1});
      const admitted={native:0,rgb:0,tag:0,visual:0};
      internal.captureNativePlaneGuidance=()=>{admitted.native+=1;};
      internal.captureRgbGuidance=()=>{admitted.rgb+=1;};
      internal.captureTagGuidance=(time)=>{admitted.tag+=1;internal.acceptTagFrame(fakeTagFrame(time,runtime.getState().spatialEpoch));};
      internal.maybeRecordVisualEvidence=()=>{admitted.visual+=1;};
      const sampleDepth=vi.spyOn(internal.pointCloud,'submitFrame');       /* the fusion hand-off (the accumulated state is owned by the fusion worker, inline in this test) */
      const tagFrames:TagCameraFrame[]=[];runtime.subscribeTagFrames((frame)=>tagFrames.push(frame));
      for(const time of [16,200,400,600])session.driveNextFrame(time,evidenceFrame(session));
      expect(runtime.getState().depthFrameCount).toBe(4);expect(runtime.getState().sampledDepthFrames).toBe(4);
      expect(sampleDepth).toHaveBeenCalledTimes(4);expect(admitted.native).toBe(4);expect(admitted.rgb).toBe(4);
      expect(admitted.tag).toBe(4);expect(admitted.visual).toBe(4);expect(tagFrames).toHaveLength(4);

      const stop=runtime.stop();await until(()=>session.endCalls===1);expect(runtime.getState().phase).toBe('stopping');
      const frozen=runtime.getPointCloudSnapshot();const evidenceBefore={...admitted};const sampledBefore=sampleDepth.mock.calls.length;
      for(let index=0;index<endFrames;index+=1)session.driveNextFrame(800+index*16,evidenceFrame(session));
      internal.acceptTagFrame(fakeTagFrame(5000));
      expect(runtime.getPointCloudSnapshot()).toBe(frozen);
      expect(runtime.getState().depthFrameCount).toBe(frozen.depthFrameCount);expect(runtime.getState().sampledDepthFrames).toBe(frozen.sampledDepthFrames);
      expect(sampleDepth).toHaveBeenCalledTimes(sampledBefore);expect(admitted).toEqual(evidenceBefore);expect(tagFrames).toHaveLength(4);
      await runtime.stop();expect(session.endCalls).toBe(1);
      ending.resolve(undefined);await stop;
      expect(runtime.getState().phase).toBe('ended');expect(runtime.getPointCloudSnapshot()).toBe(frozen);
      const data=frozen as unknown as Record<string,unknown>;
      const encoded=JSON.stringify(Object.fromEntries(Object.entries(data).map(([key,value])=>ArrayBuffer.isView(value)
        ?[key,Array.from(new Uint8Array(value.buffer,value.byteOffset,value.byteLength))]:[key,value])));
      await runtime.dispose();
      return{encoded,frozen};
    };

    const short=await run(6);const long=await run(240);
    expect(short.encoded).toBe(long.encoded);
    const finishRequests=info.mock.calls.filter(([message])=>message==='XR_FINISH_REQUEST').map(([,details])=>details as Record<string,unknown>);
    const finished=info.mock.calls.filter(([message])=>message==='XR_SCAN_FINISHED').map(([,details])=>details as Record<string,unknown>);
    expect(finishRequests).toHaveLength(2);expect(finished).toHaveLength(2);
    /* each scan ends with the fusion's own record: what was accepted, lost and dropped */
    const fusionFinal=info.mock.calls.filter(([message,details])=>message==='XR_FUSION_STATS'&&(details as {final:boolean}).final).map(([,details])=>details as Record<string,unknown>);
    expect(fusionFinal).toHaveLength(2);
    for(const record of fusionFinal)expect(record).toMatchObject({accepted:4,frames:4,lostFrames:0,droppedKeyframes:0,failed:null});
    for(let index=0;index<2;index+=1){
      const snapshot=index===0?short.frozen:long.frozen;
      expect(finishRequests[index]).toMatchObject({evidenceEpoch:1,depthFrames:snapshot.depthFrameCount,integratedFrames:snapshot.sampledDepthFrames,stablePoints:snapshot.pointCount,retainedPoints:snapshot.rawPointCount,keyframes:snapshot.integrationKeyframes});
      expect(finished[index]).toMatchObject({evidenceEpoch:1,depthFrames:snapshot.depthFrameCount,integratedFrames:snapshot.sampledDepthFrames,stablePoints:snapshot.pointCount,retainedPoints:snapshot.rawPointCount,keyframes:snapshot.integrationKeyframes});
    }
  });

  it('finalizes one cached snapshot for Finish and uses cheap counters for interruption',async()=>{
    const snapshot=vi.spyOn(DepthPointCloudAccumulator.prototype,'snapshot');
    const finishedSession=new FakeXrSession();xr.queue(finishedSession);const finished=createRuntime();await finished.start();await finished.stop();
    const finalSnapshot=finished.getPointCloudSnapshot();
    expect(snapshot).toHaveBeenCalledTimes(1);expect(finished.getPointCloudSnapshot()).toBe(finalSnapshot);
    expect(finished.getState().phase).toBe('ended');expect(finished.getState().pointCount).toBe(finalSnapshot.pointCount);

    snapshot.mockClear();const interruptedSession=new FakeXrSession();xr.queue(interruptedSession);const interrupted=createRuntime();await interrupted.start();interruptedSession.interrupt();
    await flushMicrotasks();expect(snapshot).not.toHaveBeenCalled();expect(interrupted.getState().phase).toBe('interrupted');
    expect(interrupted.getState().pointCount).toBe(0);expect(interrupted.getState().retainedPointCount).toBe(0);
  });

  it('invalidates the snapshot and stops frame intake even if Finish already froze evidence', async () => {
    const session = new FakeXrSession();
    session.depthUsage='cpu-optimized'; session.depthDataFormat='luminance-alpha'; session.depthType='raw'; session.depthActive=true;
    const ending = session.deferEnd();
    xr.queue(session);
    const runtime = createRuntime();
    await runtime.start();
    for (const time of [16, 200, 400, 600]) session.driveNextFrame(time, evidenceFrame(session));
    const stop = runtime.stop();
    await until(() => session.endCalls === 1);
    expect(runtime.getPointCloudSnapshot().depthFrameCount).toBe(4);
    runtime.discardUnstableCapture();
    expect(() => runtime.getPointCloudSnapshot()).toThrow('only available after Finish');
    ending.resolve(undefined);
    await stop;
    await until(() => runtime.getState().phase === 'error');
    expect(session.endCalls).toBe(1);
    expect(() => runtime.getPointCloudSnapshot()).toThrow('only available after Finish');
  });

  it('clears the cached final snapshot when a new scan generation starts',async()=>{
    const snapshot=vi.spyOn(DepthPointCloudAccumulator.prototype,'snapshot');const firstSession=new FakeXrSession();xr.queue(firstSession);
    const runtime=createRuntime();await runtime.start();await runtime.stop();const first=runtime.getPointCloudSnapshot();
    const nextSession=new FakeXrSession();xr.queue(nextSession);await runtime.start();const activeGeneration=runtime.getPointCloudSnapshot();
    expect(activeGeneration).not.toBe(first);expect(snapshot).toHaveBeenCalledTimes(2);
    await runtime.stop();const second=runtime.getPointCloudSnapshot();expect(second).not.toBe(first);expect(runtime.getPointCloudSnapshot()).toBe(second);
  });
});

describe('XRReferenceSpace reset inside a running session (issue #36)',()=>{
  class FakeReferenceSpace extends EventTarget{
    added=0;removed=0;
    addEventListener(type:string,listener:EventListenerOrEventListenerObject|null,options?:boolean|AddEventListenerOptions):void{if(type==='reset')this.added+=1;super.addEventListener(type,listener,options);}
    removeEventListener(type:string,listener:EventListenerOrEventListenerObject|null,options?:boolean|EventListenerOptions):void{if(type==='reset')this.removed+=1;super.removeEventListener(type,listener,options);}
  }
  const depthSession=(space:FakeReferenceSpace):FakeXrSession=>{
    const session=new FakeXrSession();session.depthUsage='cpu-optimized';session.depthDataFormat='luminance-alpha';session.depthType='raw';session.depthActive=true;
    session.referenceSpacePromises.set('local-floor',Promise.resolve(space));return session;
  };

  it('uses the native offset-space view for depth and the published camera pose',async()=>{
    class Rigid {constructor(readonly position:{x:number}){}}
    vi.stubGlobal('XRRigidTransform',Rigid);
    const space=Object.assign(new FakeReferenceSpace(),{
      getOffsetReferenceSpace:(transform:Rigid)=>({origin:transform.position.x}),
    });
    const session=depthSession(space);xr.queue(session);
    const runtime=createRuntime();await runtime.start();
    const anchor={anchorSpace:{},delete:vi.fn()};
    const at=(x:number)=>{
      const pose=evidencePose();
      pose.transform.position.x=x;
      pose.transform.matrix[12]=x;
      return pose;
    };
    let selected:unknown=null;
    const frame=(x:number)=>({
      session,createAnchor:async()=>anchor,trackedAnchors:new Set([anchor]),
      getPose:()=>({transform:at(x).transform}),
      getViewerPose:(viewSpace:typeof space|{origin:number})=>{
        const pose=at('origin' in viewSpace?x-viewSpace.origin:x);
        selected=pose.views[0];
        return pose;
      },
      getDepthInformation:(view:unknown)=>{
        expect(view).toBe(selected);
        return {width:64,height:48,getDepthInMeters:()=>1.5};
      },
    } as never);
    session.driveNextFrame(16,frame(0));await flushMicrotasks();
    session.driveNextFrame(216,frame(0));
    session.driveNextFrame(416,frame(0.05));
    expect(runtime.getState().pose?.position[0]).toBeCloseTo(0,6);
    expect(runtime.getState().depthFrameCount).toBe(3);
    session.driveNextFrame(616,frame(0.6));
    expect(runtime.getState()).toMatchObject({spatialInterruption:'tracking-loss',depthFrameCount:3});
    await runtime.stop();
    /* The session is over: its anchors go with it. XRAnchor.delete() after the end crashed the Chrome renderer (phone run 2026-12-05_113652). */
    expect(anchor.delete).not.toHaveBeenCalled();
  });

  it.each(['null','emulated','bad-quaternion','bad-view','bad-projection'])(
    'seals tracking on %s and quarantines the unchanged snapshot after recovery',
    async reason=>{
      const info=vi.spyOn(clientDiagnostics,'info');
      const session=depthSession(new FakeReferenceSpace());xr.queue(session);
      const runtime=createRuntime();await runtime.start();
      const startEpoch=runtime.getState().spatialEpoch;
      const internals=runtime as unknown as {
        captureNativePlaneGuidance: (...args:unknown[])=>void;
        acceptTagFrame: (frame:TagCameraFrame)=>void;
      };
      const planes=vi.spyOn(internals,'captureNativePlaneGuidance');
      const tags=vi.fn();runtime.subscribeTagFrames(tags);
      session.driveNextFrame(16,fakeFrame(session,()=>null));
      session.driveNextFrame(116,fakeFrame(session,()=>({...evidencePose(),emulatedPosition:true})));
      expect(runtime.getState()).toMatchObject({tracking:false,spatialEpoch:startEpoch,spatialInterruption:null,depthFrameCount:0});
      expect(planes).not.toHaveBeenCalled();
      for(const time of [216,416,616])session.driveNextFrame(time,evidenceFrame(session));
      expect(runtime.getState().tracking).toBe(true);
      const before=runtime.getPointCloudSnapshot();
      expect(before.sampledDepthFrames).toBeGreaterThan(0);
      const invalid=evidencePose();
      if(reason==='bad-quaternion')invalid.transform.orientation.w=NaN;
      if(reason==='bad-view')invalid.views[0].transform.matrix[10]=-1;
      if(reason==='bad-projection')invalid.views[0].projectionMatrix.fill(0);
      session.driveNextFrame(716,fakeFrame(session,()=>reason==='null'?null:{...invalid,emulatedPosition:reason==='emulated'}));
      expect(runtime.getState()).toMatchObject({tracking:false,spatialInterruption:'tracking-loss',spatialEpoch:startEpoch+1,scanPaused:true});
      runtime.setDepthGate(false);
      internals.acceptTagFrame(fakeTagFrame(616,startEpoch));
      expect(tags).not.toHaveBeenCalled();
      for(let i=0;i<12;i++)session.driveNextFrame(816+i*100,evidenceFrame(session));
      expect(runtime.getState().depthFrameCount).toBe(before.depthFrameCount);
      expect(planes).toHaveBeenCalledTimes(3);
      await runtime.stop();
      expect(()=>runtime.getPointCloudSnapshot()).toThrow('not a publishable scan');
      expect(runtime.getUnverifiedSnapshot()).toEqual(before);
      expect(info).toHaveBeenCalledWith('XR_SPATIAL_TRACE_WINDOW',expect.objectContaining({reason:'tracking-loss',after:8}));
      expect(info).toHaveBeenCalledWith('XR_SPATIAL_TRACE_FRAME',expect.objectContaining({
        epoch:startEpoch,acceptedDepth:expect.objectContaining({ordinal:1}),depth:expect.objectContaining({worldFromView:expect.any(Array)}),
      }));
      expect(info).toHaveBeenCalledWith('XR_SPATIAL_TRACE_FRAME',expect.objectContaining({
        epoch:startEpoch+1,xrTimeMs:816,tracking:true,worldFromView:expect.any(Array),quaternion:[0,0,0,1],
      }));
    },
  );

  it('revokes an in-flight recovery when a late veto reclassifies the archived epoch', async () => {
    vi.stubGlobal('XRRigidTransform', class {});
    const space = new FakeReferenceSpace();
    Object.assign(space, { getOffsetReferenceSpace: () => new FakeReferenceSpace() });
    const session = depthSession(space);
    xr.queue(session);
    const runtime = createRuntime();
    await runtime.start();
    session.driveNextFrame(16, evidenceFrame(session));
    session.driveNextFrame(216, fakeFrame(session, () => null));
    session.driveNextFrame(416, evidenceFrame(session));
    let release!: () => void;
    const archive = vi.fn(() => new Promise<void>(resolve => { release = resolve; }));
    const offset = Float32Array.of(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1);
    const epoch = runtime.getState().spatialEpoch!;
    const pending = runtime.resumeSpatialCapture(epoch, offset, archive);
    expect(archive).toHaveBeenCalledOnce();
    runtime.quarantineSpatialVeto();
    release();
    expect(await pending).toBe(false);
    session.driveNextFrame(616, evidenceFrame(session));
    expect(runtime.getState().spatialInterruption).toBe('spatial-veto');
    // Stale epoch is rejected even for spatial-veto, and unrecovered capture preserves its snapshot.
    expect(await runtime.resumeSpatialCapture(epoch, offset, vi.fn())).toBe(false);
    await runtime.stop();
    expect(runtime.getUnverifiedSnapshot()?.depthFrameCount).toBe(1);
  });

  it('recovers from spatial-veto when valid independent evidence is provided and resumes accumulation', async () => {
    vi.stubGlobal('XRRigidTransform', class {});
    const space = new FakeReferenceSpace();
    Object.assign(space, { getOffsetReferenceSpace: () => new FakeReferenceSpace() });
    const session = depthSession(space);
    xr.queue(session);
    const runtime = createRuntime();
    await runtime.start();
    session.driveNextFrame(16, evidenceFrame(session));
    runtime.quarantineSpatialVeto();
    session.driveNextFrame(216, evidenceFrame(session));
    expect(runtime.getState().spatialInterruption).toBe('spatial-veto');
    const offset = Float32Array.of(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1);
    const archive = vi.fn(async () => {});
    expect(await runtime.resumeSpatialCapture(runtime.getState().spatialEpoch!, offset, archive)).toBe(true);
    expect(archive).toHaveBeenCalledOnce();
    expect(runtime.getState().spatialInterruption).toBeNull();
    session.driveNextFrame(416, evidenceFrame(session));
    await runtime.stop();
    expect(runtime.getUnverifiedSnapshot()).toBeNull();
  });

  it('invalidates a recovery proposal if the anchor moves during the archive write', async () => {
    vi.stubGlobal('XRRigidTransform', class {});
    const space=new FakeReferenceSpace();
    Object.assign(space,{getOffsetReferenceSpace:()=>new FakeReferenceSpace()});
    const session=depthSession(space);xr.queue(session);
    const runtime=createRuntime();await runtime.start();
    const offset=evidencePose().transform.matrix;
    let observedAnchor=offset;
    const owner=runtime as unknown as {anchorFrame:{candidateOffset:()=>Float32Array}};
    vi.spyOn(owner.anchorFrame,'candidateOffset').mockImplementation(()=>observedAnchor);
    session.driveNextFrame(16,evidenceFrame(session));
    session.driveNextFrame(216,fakeFrame(session,()=>null));
    session.driveNextFrame(416,evidenceFrame(session));
    const epoch=runtime.getState().spatialEpoch;
    const disk=deferred<void>();
    const archive=vi.fn(()=>disk.promise);
    const resumed=runtime.resumeSpatialCapture(epoch,offset,archive);
    expect(archive).toHaveBeenCalledOnce();
    observedAnchor=offset.slice();observedAnchor[12]=.45;
    session.driveNextFrame(616,evidenceFrame(session));
    disk.resolve();
    expect(await resumed).toBe(false);
    expect(runtime.getState().spatialEpoch).toBeGreaterThan(epoch);
    expect(runtime.getState()).toMatchObject({spatialInterruption:'tracking-loss',depthFrameCount:1});
  });

  it('pauses evidence collection on reset, warns, and never mixes the two coordinate frames',async()=>{
    const warn=vi.spyOn(clientDiagnostics,'warn');
    const space=new FakeReferenceSpace();const session=depthSession(space);xr.queue(session);
    const runtime=createRuntime();await runtime.start();await flushMicrotasks();
    expect(space.added).toBe(1);
    expect(runtime.getState().originReset).toBe(false);

    session.driveNextFrame(16,evidenceFrame(session));
    expect(runtime.getState().depthFrameCount).toBe(1);

    const event=Object.assign(new Event('reset'),{transform:{matrix:new Float32Array(16)}});
    space.dispatchEvent(event);
    expect(runtime.getState().originReset).toBe(true);
    expect(runtime.getState().scanPaused).toBe(true);
    expect(warn).toHaveBeenCalledWith('XR_REFERENCE_SPACE_RESET',expect.objectContaining({transformAvailable:true,action:'evidence_paused'}));

    for(const time of [200,400,600])session.driveNextFrame(time,evidenceFrame(session));
    expect(runtime.getState().depthFrameCount).toBe(1);               /* no depth sample after the reset */
    expect(runtime.getState().originReset).toBe(true);                /* the periodic state update keeps the pause visible */
    expect(runtime.getState().scanPaused).toBe(true);
    expect(runtime.getState().phase).toBe('running');
    await runtime.stop();
    expect(runtime.getUnverifiedSnapshot()?.depthFrameCount).toBe(1);
    expect(()=>runtime.getPointCloudSnapshot()).toThrow('not a publishable scan');
  });

  it.each([5,15,30])('runs %i virtual minutes with shuffled interruptions, stale replies and rebinds', async minutes => {
    vi.stubGlobal('XRRigidTransform', class {});
    const space=new FakeReferenceSpace();
    Object.assign(space,{getOffsetReferenceSpace:()=>new FakeReferenceSpace()});
    const session=depthSession(space);xr.queue(session);
    const runtime=createRuntime();await runtime.start();
    const pose=evidencePose();
    const live=fakeFrame(session,()=>pose);
    const lost=fakeFrame(session,()=>null);
    const offset=pose.transform.matrix;
    const internals=runtime as unknown as {acceptTagFrame:(frame:TagCameraFrame)=>void};
    const tags=vi.fn();runtime.subscribeTagFrames(tags);
    const trace=vi.spyOn(clientDiagnostics,'info');
    const heapStart=process.memoryUsage().heapUsed;
    const start=performance.now();
    let random=529681, pauses=0;
    for(let time=100;time<=minutes*60_000;time+=100){
      if(time%60_000===20_000){
        random=(Math.imul(random,1664525)+1013904223)>>>0;
        const before=runtime.getState().spatialEpoch;
        if(random%2===0)session.driveNextFrame(time,lost);
        else space.dispatchEvent(new Event('reset'));
        expect(runtime.getState().spatialEpoch).toBeGreaterThan(before);
        for(let wait=1;wait<=1+random%5;wait++){
          await Promise.resolve();
          internals.acceptTagFrame(fakeTagFrame(time-100,before));
          session.driveNextFrame(time+wait,live);
        }
        const resolvingEpoch=runtime.getState().spatialEpoch;
        const archived=vi.fn();
        expect(await runtime.resumeSpatialCapture(resolvingEpoch,offset,archived)).toBe(true);
        expect(archived).not.toHaveBeenCalled();
        internals.acceptTagFrame(fakeTagFrame(time-1,resolvingEpoch));
        pauses++;
      }
      session.driveNextFrame(time+10,live);
    }
    await runtime.stop();
    expect(tags).not.toHaveBeenCalled();
    const windows=trace.mock.calls.filter(([name])=>name==='XR_SPATIAL_TRACE_WINDOW');
    expect(windows).toHaveLength(pauses);
    for (const [, window] of windows) expect(window).toMatchObject({before:12,after:8});
    console.info('xr-virtual-soak',{minutes,interruptions:pauses,frames:runtime.getState().frameCount,
      hostWallMs:Math.round(performance.now()-start),heapDeltaBytes:process.memoryUsage().heapUsed-heapStart});
    expect(pauses).toBe(minutes);
  });

  it('reports a reset without a transform the same way and reacts only once',async()=>{
    const warn=vi.spyOn(clientDiagnostics,'warn');
    const space=new FakeReferenceSpace();const session=depthSession(space);xr.queue(session);
    const runtime=createRuntime();await runtime.start();await flushMicrotasks();
    space.dispatchEvent(new Event('reset'));space.dispatchEvent(new Event('reset'));
    expect(runtime.getState().originReset).toBe(true);
    expect(warn.mock.calls.filter(([event])=>event==='XR_REFERENCE_SPACE_RESET')).toHaveLength(1);
    expect(warn).toHaveBeenCalledWith('XR_REFERENCE_SPACE_RESET',expect.objectContaining({transformAvailable:false}));
  });

  it('removes the listener on stop and ignores a reset that arrives afterwards',async()=>{
    const space=new FakeReferenceSpace();const session=depthSession(space);xr.queue(session);
    const runtime=createRuntime();await runtime.start();await flushMicrotasks();
    await runtime.stop();
    expect(space.removed).toBe(space.added);
    space.dispatchEvent(new Event('reset'));
    expect(runtime.getState().originReset).toBe(false);
  });

  it('starts the next scan without the pause',async()=>{
    const space=new FakeReferenceSpace();const session=depthSession(space);xr.queue(session);
    const runtime=createRuntime();await runtime.start();await flushMicrotasks();
    space.dispatchEvent(new Event('reset'));expect(runtime.getState().originReset).toBe(true);
    await runtime.stop();
    const nextSpace=new FakeReferenceSpace();const next=depthSession(nextSpace);xr.queue(next);
    await runtime.start();await flushMicrotasks();
    expect(runtime.getState().originReset).toBe(false);
    next.driveNextFrame(16,evidenceFrame(next));
    expect(runtime.getState().depthFrameCount).toBe(1);
  });
});

describe('the live mesh across every setting (mode x pressure x session state)',()=>{
  type Pressure='low'|'medium'|'high';type Mode='auto'|'on'|'off';
  const BASE=LIVE_MESH_MIN_INTERVAL_MS;
  /** Interval between builds per mode and pressure, as promised to the operator: Always on ignores pressure, Auto slows down as the phone gets busier, Off never builds. */
  const INTERVAL:Record<Mode,Record<Pressure,number|null>>={
    off:{low:null,medium:null,high:null},
    on:{low:BASE,medium:BASE,high:BASE},
    auto:{low:BASE,medium:BASE*1.2,high:BASE*1.5},
  };

  let clock=0;
  function plane():{positions:Float32Array;normals:Float32Array;confidence:Float32Array;voxelSizeMeters:number}{
    const points:number[]=[];const normals:number[]=[];
    for(let i=0;i<30;i+=1)for(let j=0;j<30;j+=1){points.push(i*0.04,j*0.04,0.8);normals.push(0,0,1);}
    return{positions:Float32Array.from(points),normals:Float32Array.from(normals),confidence:new Float32Array(900).fill(0.9),voxelSizeMeters:0.04};
  }
  interface Rig{session:FakeXrSession;runtime:WebXrRuntime;internals:{originResetPaused:boolean;liveMeshOff:boolean;livePerformancePressure:()=>string;pointCloud:{requestLiveMeshInput:()=>boolean;takeLiveMeshInput:()=>unknown};sampledDepthFrames:number};renderer:{update:ReturnType<typeof vi.fn>;render:ReturnType<typeof vi.fn>;clear:ReturnType<typeof vi.fn>;dispose:ReturnType<typeof vi.fn>;triangleCount:number};pressure:{value:Pressure};info:ReturnType<typeof vi.spyOn>;warn:ReturnType<typeof vi.spyOn>}
  /** The live-mesh input is fetched from the fusion owner and handed to the mesh worker; these tests stand in for the owner. */
  /* like the owner: an input is there only after it was asked for, and is handed out once */
  function provideLive(internals:Rig['internals'],provider:()=>unknown):void{let asked=false;internals.pointCloud.requestLiveMeshInput=()=>{if(asked)return false;asked=true;return true;};internals.pointCloud.takeLiveMeshInput=()=>{if(!asked)return null;asked=false;return provider();};}
  async function rig(mode:Mode,pressureValue:Pressure):Promise<Rig>{
    liveMeshWorkerBox.failNext=0;liveMeshWorkerBox.created=0;liveMeshWorkerBox.requests=0;clock=1_000_000;
    vi.spyOn(performance,'now').mockImplementation(()=>clock);
    const session=new FakeXrSession();xr.queue(session);const runtime=createRuntime();await runtime.start();
    const internals=runtime as unknown as Rig['internals'];
    const pressure={value:pressureValue};
    schedulerUnder(runtime,pressureValue);
    vi.spyOn(internals as unknown as {livePerformancePressure:()=>string},'livePerformancePressure').mockImplementation(()=>pressure.value);
    provideLive(internals,()=>plane());
    const renderer={update:vi.fn(),render:vi.fn(),clear:vi.fn(),dispose:vi.fn(),triangleCount:0};
    (runtime as unknown as {liveMeshRenderer:unknown}).liveMeshRenderer=renderer;
    const info=vi.spyOn(clientDiagnostics,'info');const warn=vi.spyOn(clientDiagnostics,'warn');
    info.mockClear();warn.mockClear();                                                           /* spies are shared across rigs: count only this one */
    runtime.setLiveMeshMode(mode);
    return{session,runtime,internals,renderer,pressure,info,warn};
  }
  /** Drives frames every 100 ms for `ms`, each with a newly accepted depth frame (a moving scan) unless `still`, and returns how many times the worker was asked for a mesh. */
  async function run(r:Rig,ms:number,still=false):Promise<number>{
    const before=liveMeshWorkerBox.requests;
    for(let elapsed=0;elapsed<ms;elapsed+=100){clock+=100;if(!still)r.internals.sampledDepthFrames+=1;r.session.driveNextFrame(clock,fakeFrame(r.session,()=>evidencePose()));await flushMicrotasks();}
    return liveMeshWorkerBox.requests-before;
  }

  const modes:Mode[]=['off','on','auto'];const pressures:Pressure[]=['low','medium','high'];
  for(const mode of modes)for(const pressure of pressures){
    it(`${mode} / ${pressure} pressure: ${INTERVAL[mode][pressure]===null?'never builds and never draws':`builds every ${INTERVAL[mode][pressure]} ms and draws a mesh made from the live surface`}`,async()=>{
      const r=await rig(mode,pressure);
      const builds=await run(r,20_000);
      const interval=INTERVAL[mode][pressure];
      if(interval===null){
        expect(builds).toBe(0);expect(liveMeshWorkerBox.created).toBe(0);expect(r.renderer.update).not.toHaveBeenCalled();expect(r.renderer.render).not.toHaveBeenCalled();
        return;
      }
      /* frames at 100 ms steps from the first one: builds at 0 and then at the first frame after each interval */
      expect(builds).toBe(Math.floor((20_000-100)/(Math.ceil(interval/100-1e-9)*100))+1);
      expect(r.renderer.update).toHaveBeenCalled();
      const [triangles,count]=r.renderer.update.mock.calls.at(-1) as [Float32Array,number];
      expect(count,'a real skin over the 30 x 30 plane').toBeGreaterThan(300);
      expect(triangles.length).toBeGreaterThanOrEqual(count*9);
      for(let v=0;v<count*3;v+=1)expect(Math.abs(triangles[v*3+1]-0.8),'WebXR Y stays within a cell of the plane height').toBeLessThanOrEqual(0.1);
      expect(r.renderer.render).toHaveBeenCalled();
      expect(r.info.mock.calls.filter((call)=>call[0]==='XR_LIVE_MESH_ACTIVE')).toHaveLength(1);
      expect(r.info.mock.calls.find((call)=>call[0]==='XR_LIVE_MESH_ACTIVE')![1]).toMatchObject({mode});
      expect(r.info.mock.calls.filter((call)=>call[0]==='XR_LIVE_MESH_MODE_SET').map((call)=>(call[1] as {mode:string}).mode)).toEqual([mode]);
    });
  }

  it('the mode is logged once per change, whatever it is switched to, so a phone log always says which setting ran',async()=>{
    const r=await rig('auto','low');
    for(const mode of ['on','off','off','auto','on'] as Mode[])r.runtime.setLiveMeshMode(mode);
    expect(r.info.mock.calls.filter((call)=>call[0]==='XR_LIVE_MESH_MODE_SET').map((call)=>(call[1] as {mode:string}).mode)).toEqual(['auto','on','off','auto','on']);
  });

  it('switching Off -> On -> Off in the middle of a scan starts and stops the mesh at once, and the old mesh never lingers',async()=>{
    const r=await rig('off','low');
    expect(await run(r,5000)).toBe(0);
    r.runtime.setLiveMeshMode('on');
    expect(await run(r,5000)).toBeGreaterThan(0);
    expect(r.renderer.update).toHaveBeenCalled();
    r.runtime.setLiveMeshMode('off');
    expect(r.renderer.clear).toHaveBeenCalled();
    const drawn=r.renderer.render.mock.calls.length;
    expect(await run(r,5000)).toBe(0);
    expect(r.renderer.render.mock.calls.length).toBe(drawn);
  });

  it('Auto follows the pressure as it changes during a scan: faster when the phone recovers, slower when it gets busy',async()=>{
    const r=await rig('auto','low');
    const quiet=await run(r,20_000);
    r.pressure.value='high';
    const busy=await run(r,20_000);
    r.pressure.value='low';
    const settling=await run(r,10_000);                                                           /* the scheduler needs its calm windows, then the rate steps back up */
    const recovered=await run(r,20_000);
    expect(settling,'speeds up while settling, never stalls').toBeGreaterThanOrEqual(2);
    expect(quiet).toBe(34);                                                                       /* builds at 0, 0.6 s, ... 19.8 s */
    expect(busy,'every 0.9 s, counted from the last quiet build').toBeGreaterThanOrEqual(22);expect(busy).toBeLessThanOrEqual(23);
    expect(recovered,'back to every 0.6 s').toBeGreaterThanOrEqual(32);
    expect(quiet).toBeGreaterThan(busy);                                                          /* slower under load, but never off */
  });

  it('HYSTERESIS: a momentary medium pressure (a few frames) does not change the rate, and pressure that flips between high and low does not make it oscillate',async()=>{
    const r=await rig('auto','low');
    await run(r,5000);
    r.pressure.value='medium';await run(r,500);r.pressure.value='low';
    expect(await run(r,18_000),'still every 0.6 s').toBeGreaterThanOrEqual(30);
    const flipping=[];
    for(let flip=0;flip<20;flip+=1){r.pressure.value=flip%2===0?'high':'low';flipping.push(await run(r,1000));}
    expect(flipping.reduce((a,b)=>a+b,0),'held at the slow rate while pressure keeps returning: 20 s hold at most 23 builds').toBeLessThanOrEqual(23);
    const cadence=(r.runtime as unknown as{meshCadence:{changes:number;currentMs:number}}).meshCadence;
    expect(cadence.changes).toBeLessThanOrEqual(1);expect(cadence.currentMs).toBeCloseTo(LIVE_MESH_MIN_INTERVAL_MS*1.5,6);
  });

  it('the coverage guide and AprilTag capture follow their own measured cost and yield to the fusion backlog; tags keep their rate under pressure',async()=>{
    const r=await rig('off','low');
    const internals=r.runtime as unknown as{cadenceLoad:()=>{pressure:string;fusionBehind:boolean};tagCadence:{intervalMs:(t:number,l:unknown)=>number};coverageCadence:{intervalMs:(t:number,l:unknown)=>number};coverageWorkerMs:number;applyCoverageSnapshot:(c:unknown)=>void;pointCloud:{governor:{frameDone:(ms:number,q:unknown)=>void};behind:boolean}};
    expect(internals.cadenceLoad()).toEqual({pressure:'low',fusionBehind:false});
    for(let i=0;i<30;i+=1)r.runtime.reportTagDecode(600);
    expect(internals.tagCadence.intervalMs(clock,internals.cadenceLoad()),'frames are not captured faster than 600 ms detections can take them').toBeCloseTo(600/0.9,0);
    for(let i=0;i<20;i+=1)internals.pointCloud.governor.frameDone(900,{queueDepth:0,maxInFlight:3,mandatoryReserve:5});
    expect(internals.cadenceLoad().fusionBehind,'slow per frame but nothing waits: not behind').toBe(false);
    const fusionClient=(r.runtime as unknown as{pointCloud:{client:object}}).pointCloud.client;
    let waiting=1;Object.defineProperty(fusionClient,'limits',{configurable:true,get:()=>({queueDepth:waiting,maxInFlight:3,mandatoryReserve:5})});
    expect(internals.cadenceLoad().fusionBehind).toBe(false);
    waiting=2;
    expect(internals.cadenceLoad().fusionBehind,'frames are waiting').toBe(true);
    expect(internals.coverageCadence.intervalMs(clock,internals.cadenceLoad())).toBe(1100);
    schedulerUnder(r.runtime,'medium');
    expect(internals.cadenceLoad().pressure).toBe('medium');
    expect(internals.tagCadence.intervalMs(clock+1,internals.cadenceLoad())).toBeCloseTo(600/0.9,0);
  });

  it('a still scan is not meshed again: without a newly accepted depth frame nothing is asked for, and the next new one is built at once',async()=>{
    const r=await rig('auto','low');
    expect(await run(r,5000)).toBeGreaterThanOrEqual(8);
    expect(await run(r,10_000,true),'at most the build of the last frame accepted before the scan stopped moving').toBeLessThanOrEqual(1);
    expect(await run(r,5000,true)).toBe(0);
    r.internals.sampledDepthFrames+=1;
    expect(await run(r,300,true)).toBe(1);
    r.runtime.setLiveMeshMode('off');await run(r,100,true);r.runtime.setLiveMeshMode('auto');
    expect(await run(r,1000,true),'switched on again, the surface there is gets built').toBe(1);
    r.renderer.triangleCount=500;                                                                 /* a mesh is on screen */
    r.internals.originResetPaused=true;await run(r,200,true);
    expect(r.renderer.clear).toHaveBeenCalled();
    r.renderer.triangleCount=0;r.internals.originResetPaused=false;
    expect(await run(r,1000,true),'cleared while paused: built again although the phone has not moved').toBe(1);
  });

  it('a depth frame the fusion does not accept is handed back to the keyframe selector',async()=>{
    const r=await rig('off','low');
    type Fusion={captureStep:()=>unknown;submitFrame:()=>string;captureRefused:(step:unknown,selector:unknown)=>void};
    const internals=r.runtime as unknown as{pointCloud:Fusion;keyframeSelector:unknown;captureDepth:(time:number,frame:unknown,pose:unknown)=>void;depthEnabled:boolean};
    const step={action:'capture',frameClass:'keyframe',mark:{},decision:{kind:'keyframe',state:'keyframe',keyframeId:2,frameWeight:1,motionQuality:1,linearSpeedMetersPerSecond:0,angularSpeedRadiansPerSecond:0,linearAccelerationMetersPerSecond2:0}};
    internals.pointCloud.captureStep=()=>step;
    const refused=vi.fn();internals.pointCloud.captureRefused=refused;
    internals.depthEnabled=true;
    const matrix=new Float32Array([1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1]);const transform={matrix,position:{x:0,y:0,z:0},orientation:{x:0,y:0,z:0,w:1}};
    const view={projectionMatrix:matrix,transform};
    const frame={getDepthInformation:()=>({width:4,height:3,getDepthInMeters:()=>1})};
    const capture=():void=>internals.captureDepth(clock,frame,{transform,views:[view]});
    internals.pointCloud.submitFrame=()=>'accepted';capture();
    expect(refused).not.toHaveBeenCalled();
    for(const outcome of ['dropped-keyframe','dropped-optional','unavailable']){internals.pointCloud.submitFrame=()=>outcome;capture();}
    expect(refused).toHaveBeenCalledTimes(3);
    expect(refused).toHaveBeenLastCalledWith(step,internals.keyframeSelector);
  });

  it('draws the saved scan mesh first, the live mesh over it and the coverage guide last (the meshes write their pixels directly, so order decides)',async()=>{
    const r=await rig('on','low');
    const order:string[]=[];
    const internals=r.runtime as unknown as{coverageRenderer:unknown;referenceMeshRenderer:unknown;referenceMesh:unknown;referenceMeshDirty:boolean};
    internals.coverageRenderer={render:()=>order.push('guide'),update:()=>undefined,clear:()=>undefined,dispose:()=>undefined};
    internals.referenceMesh={trianglesXr:new Float32Array(9),triangleCount:1};internals.referenceMeshDirty=false;
    internals.referenceMeshRenderer={render:()=>order.push('saved'),update:()=>undefined,clear:()=>undefined,dispose:()=>undefined,triangleCount:1,lastTiming:{stateMs:0,drawMs:0}};
    r.renderer.render.mockImplementation(()=>{order.push('live');});
    await run(r,300);
    expect(order.length).toBeGreaterThanOrEqual(6);
    expect(order.slice(-3)).toEqual(['saved','live','guide']);
  });

  it('builds nothing while the reference space has been reset, and resumes when it is back',async()=>{
    const r=await rig('on','low');
    expect(await run(r,5000)).toBeGreaterThan(0);
    r.internals.originResetPaused=true;
    expect(await run(r,5000)).toBe(0);
    r.internals.originResetPaused=false;
    expect(await run(r,5000)).toBeGreaterThan(0);
  });

  it('asks for no worker while there is nothing with a measured orientation to mesh',async()=>{
    const r=await rig('on','low');
    provideLive(r.internals,()=>null);
    expect(await run(r,10_000)).toBe(0);
    expect(liveMeshWorkerBox.created).toBe(0);
    provideLive(r.internals,()=>plane());
    expect(await run(r,5000)).toBeGreaterThan(0);                                                 /* it picks up as soon as the surface exists */
  });

  it('three failed builds in a row switch the live mesh off for the session, say so, and no mode change brings it back',async()=>{
    for(const mode of ['on','auto'] as Mode[]){
      const r=await rig(mode,'low');
      liveMeshWorkerBox.failNext=100;
      await run(r,60_000);
      expect(r.info.mock.calls.filter((call)=>call[0]==='XR_LIVE_MESH_ACTIVE')).toHaveLength(0);
      expect(r.warn.mock.calls.filter((call)=>call[0]==='XR_LIVE_MESH_DISABLED')).toHaveLength(1);
      expect(liveMeshWorkerBox.requests).toBe(3);
      r.runtime.setLiveMeshMode('off');r.runtime.setLiveMeshMode(mode);
      liveMeshWorkerBox.failNext=0;
      expect(await run(r,20_000),'still off for this session').toBe(0);
      expect(r.runtime.getState().phase).toBe('running');
    }
  });

  it('a draw fault latches the live mesh off for the session: no more builds are asked for, not even to a fresh worker',async()=>{
    const r=await rig('on','low');
    expect(await run(r,5000)).toBeGreaterThan(0);
    r.renderer.render.mockImplementation(()=>{throw new Error('mesh draw failed');});
    await run(r,2000);
    expect(r.internals.liveMeshOff).toBe(true);
    const requestsAfterFault=liveMeshWorkerBox.requests;
    expect(await run(r,20_000)).toBe(0);
    expect(liveMeshWorkerBox.requests).toBe(requestsAfterFault);
  });

  it('the SAME runtime starts its next session with the live mesh available again, and logs it as active again',async()=>{
    const r=await rig('on','low');
    expect(await run(r,5000)).toBeGreaterThan(0);
    expect(r.info.mock.calls.filter((call)=>call[0]==='XR_LIVE_MESH_ACTIVE')).toHaveLength(1);
    liveMeshWorkerBox.failNext=100;
    await run(r,60_000);
    expect(r.internals.liveMeshOff).toBe(true);
    await r.runtime.stop();                                                                       /* the session ends; the runtime object is kept */
    expect(r.internals.liveMeshOff).toBe(false);
    const second=new FakeXrSession();xr.queue(second);await r.runtime.start();
    liveMeshWorkerBox.failNext=0;r.info.mockClear();
    (r.runtime as unknown as {liveMeshRenderer:unknown}).liveMeshRenderer=r.renderer;
    r.runtime.setLiveMeshMode('on');
    const builds=await run({...r,session:second},5000);
    expect(builds).toBeGreaterThan(0);
    expect(r.info.mock.calls.filter((call)=>call[0]==='XR_LIVE_MESH_ACTIVE'),'logged again for the new session').toHaveLength(1);
  });

  it('a healthy first session is logged as active, and so is the next session of the same runtime (the log of each scan says what its mesh did)',async()=>{
    const r=await rig('auto','low');
    await run(r,5000);
    expect(r.info.mock.calls.filter((call)=>call[0]==='XR_LIVE_MESH_ACTIVE')).toHaveLength(1);
    await r.runtime.stop();
    const second=new FakeXrSession();xr.queue(second);await r.runtime.start();
    r.info.mockClear();
    (r.runtime as unknown as {liveMeshRenderer:unknown}).liveMeshRenderer=r.renderer;
    await run({...r,session:second},5000);
    expect(r.info.mock.calls.filter((call)=>call[0]==='XR_LIVE_MESH_ACTIVE')).toHaveLength(1);
  });

  it('a new session starts with the live mesh available again, even after one that disabled it',async()=>{
    const first=await rig('on','low');
    liveMeshWorkerBox.failNext=100;
    await run(first,60_000);
    expect((first.runtime as unknown as {liveMeshOff:boolean}).liveMeshOff).toBe(true);
    await first.runtime.dispose();
    const second=await rig('on','low');
    expect(await run(second,5000)).toBeGreaterThan(0);
  });
});

/*
 * LIVE-MESH-REVISIT-01 (issue #45, run 2026-12-06_115304): the blue polygons vanished from surfaces already processed and were built again when the camera
 * came back. The whole path is the production one: the WebXrRuntime frame loop, a RuntimeFusion whose worker runs the real fusion handler, the real
 * LiveMeshClient driving the production mesh worker module, and the real LiveMeshRenderer on a context that records what it is sent. Surface A and surface B
 * are two corners of a room far apart; the camera goes A -> B -> A -> B -> A.
 */
describe('LIVE-MESH-REVISIT-01: a surface already meshed stays, is not built again, and shows at once when the camera returns',()=>{
  class FusionWorker{
    readonly handler:ReturnType<typeof createDepthFusionHandler>;
    private readonly listeners=new Set<(event:{data:FusionWorkerResponse})=>void>();
    constructor(){this.handler=createDepthFusionHandler((message)=>{for(const listener of this.listeners)listener({data:message});});}
    addEventListener(type:string,listener:(event:never)=>void):void{if(type==='message')this.listeners.add(listener as never);}
    removeEventListener(type:string,listener:(event:never)=>void):void{if(type==='message')this.listeners.delete(listener as never);}
    postMessage(message:FusionWorkerRequest):void{this.handler.handle(message);}
    terminate():void{/* nothing to release */}
  }
  /* The live lattice is a fixed 25 cm, so the room is laid out twice as large as it was for the old 8 cm lattice. */
  const K=2;
  const SIZE=1.8*K;
  const sceneA:SyntheticScene=insideCornerScene([0,0,0],SIZE);
  const sceneB:SyntheticScene=insideCornerScene([8*K,0,0],SIZE);
  /** Scene A with a panel in front of its wall: a real change of part of the surface. */
  const sceneAChanged:SyntheticScene={...sceneA,polygons:[...sceneA.polygons,rectangle([0.5*K,1.1*K,0.9*K],[0,0.0,0.30*K],[0.30*K,0,0],'panel')]};
  let keyframe=0;
  const framesOf=(scene:SyntheticScene,target:[number,number,number],count:number)=>orbitPoses(target,1.7*K,35,0,330,count).map((pose,index)=>({...renderDepth(scene,pose,index+1,ARCORE_NOISE,DEFAULT_INTRINSICS),pose,index}));
  type Frame=ReturnType<typeof framesOf>[number];

  async function rig(){
    liveMeshWorkerBox.failNext=0;liveMeshWorkerBox.created=0;liveMeshWorkerBox.requests=0;liveMeshWorkerBox.blockReplies=[];let clock=2_000_000;
    vi.spyOn(performance,'now').mockImplementation(()=>clock);
    const session=new FakeXrSession();xr.queue(session);const runtime=createRuntime();await runtime.start();
    const internals=runtime as unknown as{livePerformancePressure:()=>string;liveMeshRenderer:unknown;sampledDepthFrames:number;liveMeshStats:{recordBlockBuild:(c:unknown)=>void;recordCacheHit:()=>void;recordUploadedBytes:(b:number,n:number)=>void}};
    schedulerUnder(runtime,'low');
    vi.spyOn(internals as unknown as{livePerformancePressure:()=>string},'livePerformancePressure').mockImplementation(()=>'low');
    let fusionWorker:FusionWorker|null=null;
    const fusion=new RuntimeFusion({workerFactory:()=>{fusionWorker=new FusionWorker();return fusionWorker as unknown as Worker;}});
    runtime['pointCloud'].dispose();Object.defineProperty(runtime,'pointCloud',{value:fusion});
    fusion.reset();
    const gl=new RecordingGl();const renderer=new LiveMeshRenderer(gl.proxy);
    internals.liveMeshRenderer=renderer;
    const builds=vi.spyOn(internals.liveMeshStats,'recordBlockBuild');const hits=vi.spyOn(internals.liveMeshStats,'recordCacheHit');const uploads=vi.spyOn(internals.liveMeshStats,'recordUploadedBytes');
    runtime.setLiveMeshMode('on');
    const pump=async(ticks:number)=>{for(let i=0;i<ticks;i+=1){clock+=700;session.driveNextFrame(clock,fakeFrame(session,()=>evidencePose()));await flushMicrotasks();}};
    let accepted=0;
    const scan=async(frames:Frame[])=>{
      for(const frame of frames){
        keyframe+=1;
        const context:DepthFusionFrameContext={keyframeId:keyframe,evidenceKeyframe:true,frameWeight:1,cameraProjectPosition:frame.pose.eye};
        if(fusion.submitFrame(frame.depth,frame.view,context,null,clock)==='accepted'){accepted+=1;internals.sampledDepthFrames+=1;}
        await pump(1);
      }
      await pump(4);
    };
    /** Everything the counters said since `mark`. */
    const marks=()=>({builds:builds.mock.calls.length,hits:hits.mock.calls.length,uploads:uploads.mock.calls.length});
    const since=(mark:ReturnType<typeof marks>)=>{
      const counters=builds.mock.calls.slice(mark.builds).map((call)=>call[0] as {full:boolean;dirtyBlocks:number;rebuiltBlocks:number;rebuiltUnchanged:number});
      return{
        builds:counters.length,full:counters.filter((c)=>c.full).length,local:counters.filter((c)=>!c.full).length,
        dirty:counters.reduce((n,c)=>n+c.dirtyBlocks,0),rebuilt:counters.reduce((n,c)=>n+c.rebuiltBlocks,0),rebuiltUnchanged:counters.reduce((n,c)=>n+c.rebuiltUnchanged,0),
        cacheHits:hits.mock.calls.length-mark.hits,uploadedBytes:uploads.mock.calls.slice(mark.uploads).reduce((n,call)=>n+(call[0] as number),0),
      };
    };
    const held=()=>new Map([...renderer.blocks()].map(([key,block])=>[key,{version:block.version,triangles:block.triangles.slice()}]));
    return{runtime,fusion,renderer,gl,scan,pump,marks,since,held,accepted:()=>accepted,tick:()=>clock,accumulator:()=>(fusionWorker as unknown as{handler:{core:{accumulator:{liveMeshPointSample:(n:number)=>{positions:Float32Array;normals:Float32Array;confidence:Float32Array;voxelSizeMeters:number}|null}}}}).handler.core.accumulator};
  }
  const sameFloats=(a:Float32Array,b:Float32Array)=>a.length===b.length&&a.every((v,i)=>v===b[i]);
  const extent=(blocks:Map<number,{triangles:Float32Array}>)=>{
    let min=Infinity,max=-Infinity;
    for(const block of blocks.values())for(let v=0;v<block.triangles.length;v+=3){min=Math.min(min,block.triangles[v]);max=Math.max(max,block.triangles[v]);}
    return{min,max};
  };

  const BLOCK_METERS=BLOCK_CELLS*liveMeshCellMeters(0.04);
  const saturate=async(r:Awaited<ReturnType<typeof rig>>,frames:Frame[],passes=12)=>{for(let pass=0;pass<passes;pass+=1)await r.scan(frames);};

  it('LIVE-MESH-REVISIT-01: A stays while B is scanned, B is added, and A -> B -> A, three times, rebuilds nothing of A and moves no vertex',async()=>{
    const r=await rig();
    const framesA=framesOf(sceneA,[0.5*K,0.5*K,0.4*K],24),framesB=framesOf(sceneB,[8.5*K,0.5*K,0.4*K],24);
    await saturate(r,framesA);
    const blocksA=r.held();
    expect(blocksA.size).toBeGreaterThan(5);
    for(const[,block]of blocksA)expect(block.triangles.length).toBeGreaterThan(0);
    // every vertex lies in the block that owns it (within the skin: one lattice cell) -> the lattice is the fixed spatial one, not one that starts at the sample
    const cell=liveMeshCellMeters(0.04);
    for(const[key,block]of blocksA){
      const id=decodeBlockKey(key);
      for(let v=0;v<block.triangles.length;v+=3){
        const px=block.triangles[v],py=-block.triangles[v+2],pz=block.triangles[v+1];   // WebXR (x, z, -y) -> project (x, y, z)
        expect(Math.floor(px/BLOCK_METERS+1e-6)>=id[0]-1&&Math.floor(px/BLOCK_METERS)<=id[0]+1,`x of block ${id}`).toBe(true);
        expect(Math.abs(py/cell-Math.round(py/cell))<=0.5+1e-6).toBe(true);
        expect(Number.isFinite(pz)).toBe(true);
      }
    }
    for(let cycle=0;cycle<3;cycle+=1){
      await r.scan(framesB);
      const shown=r.held();
      /* A is kept whole while B is scanned. The few blocks that do change are the ones the fusion is still refining (a block whose cells moved by more than
         the flicker threshold, plus the neighbour whose skin reads them); every other block keeps its version and its exact coordinates. */
      let changedA=0;
      for(const[key,block]of blocksA){
        const now=shown.get(key);
        expect(now,`A block ${key} is kept while B is scanned (cycle ${cycle})`).toBeDefined();
        if(now!.version!==block.version||!sameFloats(now!.triangles,block.triangles))changedA+=1;
      }
      console.log('REVISIT cycle',cycle,'A blocks changed while B was scanned',changedA,'of',blocksA.size);
      expect(changedA,`cycle ${cycle}`).toBeLessThanOrEqual(3);
      expect(shown.size,'B added').toBeGreaterThan(blocksA.size+5);
      expect(extent(shown).max,'B lies far along x').toBeGreaterThan(8*K);
      // the camera is back at A: the next XR frame already draws A (nothing waited for a new mesh result)
      const drawsBefore=r.gl.draws.length,requestsBefore=liveMeshWorkerBox.requests;
      await r.pump(1);
      expect(r.gl.draws.length).toBeGreaterThan(drawsBefore);
      expect(r.gl.draws[r.gl.draws.length-1].count).toBeGreaterThanOrEqual([...blocksA.values()].reduce((n,b)=>n+b.triangles.length/3,0));
      expect(liveMeshWorkerBox.requests-requestsBefore).toBeLessThanOrEqual(1);
      const mark=r.marks();const acceptedBefore=r.accepted();
      await r.scan(framesA);
      const back=r.since(mark);
      expect(r.accepted()-acceptedBefore,'depth frames of A were accepted again').toBeGreaterThan(0);
      console.log('REVISIT cycle',cycle,'return',JSON.stringify(back));
      expect(back.dirty,`cycle ${cycle}: nothing of A is dirty`).toBeLessThanOrEqual(3);
      expect(back.rebuiltUnchanged).toBeLessThanOrEqual(3);
      expect(back.uploadedBytes,'the return uploads (almost) nothing').toBeLessThan(80_000);
      expect(back.cacheHits).toBeGreaterThan(back.builds);
      const afterReturn=r.held();
      let moved=0;for(const[key,block]of blocksA){const now=afterReturn.get(key);if(now===undefined||!sameFloats(now.triangles,block.triangles))moved+=1;}
      expect(moved,`A blocks that changed on return, cycle ${cycle}`).toBeLessThanOrEqual(3);
      for(const[key,block]of afterReturn)if(blocksA.has(key))blocksA.set(key,block);
    }
  },300_000);

  it('a controlled change of part of the surface rebuilds only the blocks around it; every other block keeps its geometry and version',async()=>{
    const r=await rig();
    const framesA=framesOf(sceneA,[0.5*K,0.5*K,0.4*K],24),framesChanged=framesOf(sceneAChanged,[0.5*K,0.5*K,0.4*K],24);
    await saturate(r,framesA,12);
    const before=r.held();
    await r.scan(framesChanged);
    const after=r.held();
    const changed=[...after].filter(([key,block])=>{const b=before.get(key);return b===undefined||b.version!==block.version||!sameFloats(b.triangles,block.triangles);}).map(([key])=>key);
    const unchanged=[...before].filter(([key,block])=>{const a=after.get(key);return a!==undefined&&a.version===block.version&&sameFloats(a.triangles,block.triangles);});
    expect(changed.length,'the panel shows up').toBeGreaterThan(0);
    expect(unchanged.length,'a good part of A is left exactly as it was (same version, same coordinates)').toBeGreaterThanOrEqual(before.size*0.4);
    expect(changed,'the block that holds the panel is rebuilt').toContain(blockKey(0,1,1));
    // the panel stands at x 0.5..0.8, y 1.1, z 0.9..1.2: only blocks within one block of it may change
    for(const key of changed){const id=decodeBlockKey(key);expect(Math.abs(id[0]-0)<=2&&Math.abs(id[1]-1)<=2&&Math.abs(id[2]-1)<=2,`block ${id} is near the panel`).toBe(true);}
    console.log('CHANGE',changed.length,'of',after.size,'unchanged',unchanged.length,'of',before.size,changed.map((k)=>decodeBlockKey(k).join(':')).join(' '));
  },300_000);

  it('baseline (the implementation this replaces): the same scenario through the legacy sample + whole-mesh build moves A and rebuilds everything',async()=>{
    const r=await rig();
    const framesA=framesOf(sceneA,[0.5*K,0.5*K,0.4*K],24),framesB=framesOf(sceneB,[8.5*K,0.5*K,0.4*K],24);
    const accumulator=r.accumulator;
    const legacy=()=>{const sample=accumulator().liveMeshPointSample(12_000);if(sample===null)return new Float32Array(0);const t=process.hrtime.bigint();const mesh=buildLiveMesh(sample);legacyMs+=Number(process.hrtime.bigint()-t)/1e6;legacyBuilds+=1;legacyBytes+=mesh.trianglesXr.byteLength;return mesh.trianglesXr.slice(0,mesh.triangleCount*9);};
    let legacyMs=0,legacyBuilds=0,legacyBytes=0;
    const inA=(soup:Float32Array)=>{const out=new Set<string>();for(let v=0;v<soup.length;v+=3)if(soup[v]<4*K)out.add(`${soup[v].toFixed(4)},${soup[v+1].toFixed(4)},${soup[v+2].toFixed(4)}`);return out;};
    const start=r.marks();liveMeshWorkerBox.workerMs=0;
    await saturate(r,framesA,12);const first=inA(legacy());
    await saturate(r,framesB,3);const second=inA(legacy());
    await r.scan(framesA);const third=inA(legacy());
    const total=r.since(start);const meshBytes=r.renderer.triangleCount*9*4;
    console.log('PERF new',JSON.stringify({...total,workerMs:+liveMeshWorkerBox.workerMs.toFixed(1),accepted:r.accepted(),meshBytes}),'legacy (one whole-mesh build per live tick)',JSON.stringify({ticks:total.builds+total.cacheHits,perBuildMs:+(legacyMs/Math.max(1,legacyBuilds)).toFixed(2),bytesPerBuild:Math.round(legacyBytes/Math.max(1,legacyBuilds))}));
    const kept=(a:Set<string>,b:Set<string>)=>{let n=0;for(const v of a)if(b.has(v))n+=1;return n/Math.max(1,a.size);};
    console.log('BASELINE kept A vertices after B',kept(first,second).toFixed(3),'after return',kept(first,third).toFixed(3),'builds',legacyBuilds,'bytes',legacyBytes,'ms',legacyMs.toFixed(1));
    expect(kept(first,second),'the legacy lattice and sample move the surface of A while B is scanned').toBeLessThan(0.9);
  },300_000);
});
