import { afterEach, expect, it, vi } from 'vitest';
import { ANCHOR_UNOBSERVED_GRACE_MS, XrAnchorFrame } from '../../src/xr/xrAnchorFrame';

const matrix = (tx=0) => Float32Array.of(1,0,0,0,0,1,0,0,0,0,1,0,tx,0,0,1);
class Reference {
  constructor(readonly x=0){}
  getOffsetReferenceSpace(transform: object) {return new Reference((transform as Transform).position.x);}
}
class Transform {
  constructor(readonly position:{x:number}){}
}

afterEach(()=>vi.unstubAllGlobals());

it('uses one native offset, holds a brief anchor gap, never authorizes a discontinuity or a long anchor loss',async()=>{
  vi.stubGlobal('XRRigidTransform',Transform);
  const owner=new XrAnchorFrame<Reference>(),base=new Reference();
  const anchor={anchorSpace:{},delete:vi.fn()};
  let x=2,emulatedPosition=false;
  const frame={createAnchor:vi.fn(async()=>anchor),trackedAnchors:new Set([anchor]),
    getPose:vi.fn(()=>({transform:{matrix:matrix(x)},emulatedPosition}))};
  expect(owner.sample(frame,base,{},['anchors'])).toBe(base);
  await Promise.resolve();
  expect(owner.sample(frame,base,{},['anchors'])?.x).toBeCloseTo(0);
  x=2.05;
  expect(owner.sample(frame,base,{},['anchors'])?.x).toBeCloseTo(0.05);
  let now=1000;
  vi.spyOn(performance,'now').mockImplementation(()=>now);
  // Issue #45 (run 133740): a brief gap with an untracked/emulated anchor must not close admission; the last offset is held.
  emulatedPosition=true;
  expect(owner.sample(frame,base,{},['anchors'])?.x).toBeCloseTo(0.05);
  expect(owner.candidateOffset(frame,base)).toBeNull();
  now+=1000;
  expect(owner.sample(frame,base,{},['anchors'])?.x).toBeCloseTo(0.05);
  now+=ANCHOR_UNOBSERVED_GRACE_MS;
  expect(owner.sample(frame,base,{},['anchors'])).toBeNull();            // too long: admission must close
  emulatedPosition=false;x=2.8;
  expect(owner.sample(frame,base,{},['anchors'])).toBeNull();            // a 0.8 m discontinuity is never authorised
  expect(owner.candidateOffset(frame,base)?.[12]).toBeCloseTo(0.8);
  frame.trackedAnchors.clear();
  now+=10;
  expect(owner.sample(frame,base,{},['anchors'])).toBeNull();
  owner.dispose();
  expect(frame.createAnchor).toHaveBeenCalledOnce();
  expect(anchor.delete).toHaveBeenCalledOnce();
});

it('uses the original frame when anchors are unavailable and deletes a result received after teardown',async()=>{
  vi.stubGlobal('XRRigidTransform',Transform);
  const owner=new XrAnchorFrame<Reference>(),base=new Reference();
  const anchor={anchorSpace:{},delete:vi.fn()};
  const frame={createAnchor:vi.fn(async()=>anchor)};
  expect(owner.sample(frame,base,{},[])).toBe(base);
  expect(frame.createAnchor).not.toHaveBeenCalled();
  owner.dispose();
  owner.sample(frame,base,{},['anchors']);
  owner.dispose();
  await Promise.resolve();
  expect(anchor.delete).toHaveBeenCalledOnce();
});

it('rebinds the native anchor to the approved frame without applying the recovery offset twice', async () => {
  vi.stubGlobal('XRRigidTransform', Transform);
  const owner = new XrAnchorFrame<Reference>(), base = new Reference();
  const first = { anchorSpace: {}, delete: vi.fn() }, second = { anchorSpace: {}, delete: vi.fn() };
  let anchorX = 2;
  const frame = {
    createAnchor: vi.fn().mockResolvedValueOnce(first).mockResolvedValueOnce(second),
    getPose: () => ({ transform: { matrix: matrix(anchorX) } }),
  };
  owner.sample(frame, base, {}, ['anchors']);
  await Promise.resolve();
  owner.sample(frame, base, {}, ['anchors']);
  owner.restartAt(matrix(.45), new Reference(.45));
  expect(first.delete).toHaveBeenCalledOnce();
  expect(owner.sample(frame, base, {}, ['anchors'])?.x).toBeCloseTo(.45);
  await Promise.resolve();
  expect(owner.sample(frame, base, {}, ['anchors'])?.x).toBeCloseTo(.45);
  anchorX = 2.04;
  expect(owner.sample(frame, base, {}, ['anchors'])?.x).toBeCloseTo(.49);
  anchorX = 2.08;
  expect(owner.sample(frame, base, {}, ['anchors'])?.x).toBeCloseTo(.53);
  anchorX = 2.12;
  expect(owner.sample(frame, base, {}, ['anchors'])).toBeNull();
  owner.dispose();
  expect(second.delete).toHaveBeenCalledOnce();
});

it('never calls XRAnchor.delete() once the session has ended (renderer crash after XR_END_EVENT, issue #45)',async()=>{
  vi.stubGlobal('XRRigidTransform',Transform);
  const owner=new XrAnchorFrame<Reference>(),base=new Reference();
  const held={anchorSpace:{},delete:vi.fn(()=>{throw new Error('native crash stand-in');})};
  const frame={createAnchor:vi.fn(async()=>held)};
  owner.sample(frame,base,{},['anchors']);
  await Promise.resolve();
  owner.dispose({sessionEnded:true});
  expect(held.delete).not.toHaveBeenCalled();
  // an anchor that was still being created when the session ended is forgotten too
  const late={anchorSpace:{},delete:vi.fn()};
  let resolveLate!:(value:typeof late)=>void;
  const pending={createAnchor:vi.fn(()=>new Promise<typeof late>(resolve=>{resolveLate=resolve;}))};
  const second=new XrAnchorFrame<Reference>();
  second.sample(pending,base,{},['anchors']);
  second.dispose({sessionEnded:true});
  resolveLate(late);
  await Promise.resolve();
  expect(late.delete).not.toHaveBeenCalled();
});

it('still deletes the anchor on a live restart',async()=>{
  vi.stubGlobal('XRRigidTransform',Transform);
  const owner=new XrAnchorFrame<Reference>(),base=new Reference();
  const anchor={anchorSpace:{},delete:vi.fn()};
  owner.sample({createAnchor:vi.fn(async()=>anchor)},base,{},['anchors']);
  await Promise.resolve();
  owner.restartAt(new Float32Array(16),base);
  expect(anchor.delete).toHaveBeenCalledOnce();
});
