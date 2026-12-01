import { afterEach, expect, it, vi } from 'vitest';
import { XrAnchorFrame } from '../../src/xr/xrAnchorFrame';

const matrix = (tx=0) => Float32Array.of(1,0,0,0,0,1,0,0,0,0,1,0,tx,0,0,1);
class Reference {
  constructor(readonly x=0){}
  getOffsetReferenceSpace(transform: object) {return new Reference((transform as Transform).position.x);}
}
class Transform {
  constructor(readonly position:{x:number}){}
}

afterEach(()=>vi.unstubAllGlobals());

it('uses one native offset, never authorizes a discontinuity or an emulated/missing anchor pose',async()=>{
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
  emulatedPosition=true;
  expect(owner.sample(frame,base,{},['anchors'])).toBeNull();
  expect(owner.candidateOffset(frame,base)).toBeNull();
  emulatedPosition=false;x=2.8;
  expect(owner.sample(frame,base,{},['anchors'])).toBeNull();
  expect(owner.candidateOffset(frame,base)?.[12]).toBeCloseTo(0.8);
  frame.trackedAnchors.clear();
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
