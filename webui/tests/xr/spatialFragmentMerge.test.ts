import { readFileSync } from 'node:fs';
import { Matrix4, Vector3 } from 'three';
import { expect, it, vi } from 'vitest';
import { findSpatialFragmentPair, mergeSpatialFragments } from '../../src/xr/spatialFragmentMerge';
import { preservesGrids, registerAndMergeScanContinuation } from '../../src/xr/scanContinuation';
import { decodeScanArtifact, encodeScanArtifact } from '../../src/xr/scanArtifact';
import type { Matrix3 } from '../../src/xr/fiducial/rigidRegistration';
import type { UnverifiedSpatialFragment } from '../../src/xr/continuationDraft';
import { spatialFragmentBlob } from '../../src/xr/continuationDraft';
import type { ContinuationClient } from '../../src/xr/continuationClient';

it('merges only compatible local fragments and preserves both original encoded artifacts',async()=>{
  const bytes=Uint8Array.from(readFileSync(new URL('./fixtures/phone-lab-230028-base.bin',import.meta.url)));
  const tags=([[0,0,0],[400,0,20],[0,400,40]] as const).map((positionMm,tagId)=>({
    tagId,positionMm,uncertaintyMm:3,inlierCount:6,independentViewCount:3,
  }));
  const a:UnverifiedSpatialFragment={id:'a',reason:'independent',capturedAtMs:1,epoch:7,bytes:bytes.slice(),tags};
  const b:UnverifiedSpatialFragment={...a,id:'b',capturedAtMs:2,epoch:9,bytes:bytes.slice()};
  const c:UnverifiedSpatialFragment={...a,id:'c',capturedAtMs:3,epoch:10,bytes:bytes.slice()};
  const worker:Pick<ContinuationClient,'continue'>={continue:vi.fn(async(base,extension,options)=>
    registerAndMergeScanContinuation(base,extension,undefined,options?.seed,options?.tagCorrespondences))};
  const merged=await mergeSpatialFragments(a,b,worker);
  expect(merged).toMatchObject({reason:'compatible-merge',alignment:{against:'a',support:[0,1,2]}});
  expect(decodeScanArtifact(merged!.bytes).pointCount).toBeGreaterThan(0);
  expect(a.bytes).toEqual(bytes);expect(b.bytes).toEqual(bytes);
  expect(await mergeSpatialFragments(a,{...b,tags:[]},worker)).toBeNull();
  expect(await mergeSpatialFragments(a,{...b,reason:'spatial-veto'},worker)).toBeNull();
  expect(await mergeSpatialFragments(a,{...b,reason:'recovery-checkpoint'},worker)).toBeNull();
  expect(await mergeSpatialFragments({...a,segmentId:'same'},{...b,segmentId:'same'},worker)).toBeNull();
  expect(worker.continue).toHaveBeenCalledOnce();
  expect(await mergeSpatialFragments(a,a,worker)).toBeNull();
  expect(await mergeSpatialFragments(a,{...c,bytes:c.bytes.slice(0,20)},worker)).toBeNull();
  expect(await mergeSpatialFragments(a,{...c,tags:[...tags,{...tags[0],uncertaintyMm:NaN}]},worker)).toBeNull();
  const bc=await mergeSpatialFragments(b,c,worker);
  expect(await mergeSpatialFragments(a,c,worker)).not.toBeNull();
  const abc=await mergeSpatialFragments(merged!,{...c,bytes:spatialFragmentBlob(c.bytes)},worker);
  expect(abc?.members?.map(member=>member.sourceId)).toEqual(['a','b','c']);
  expect(await mergeSpatialFragments(merged!,bc!,worker)).toBeNull();
  expect(await mergeSpatialFragments(abc!,a,worker)).toBeNull();
  expect(findSpatialFragmentPair([merged!,a,b])).toBeNull();
  expect(findSpatialFragmentPair([merged!,a,b,c])?.map(fragment=>fragment.id)).toEqual(['c',merged!.id]);
});

it.each(['se3','gravity-yaw'] as const)('exports an off-grid %s merge without certifying remapped free-space voxels', async mode => {
  const bytes = Uint8Array.from(readFileSync(new URL('./fixtures/phone-lab-230028-base.bin', import.meta.url)));
  const snapshot = decodeScanArtifact(bytes);
  const rawFromBase = (mode==='se3'?new Matrix4().makeRotationX(.28):new Matrix4().makeRotationY(.28)).setPosition(.12,-.06,.08);
  const map = ([x,y,z]:readonly number[] | Float32Array, normal = false): readonly [number,number,number] => {
    const transform = normal ? rawFromBase.clone().setPosition(0,0,0) : rawFromBase;
    const p = new Vector3(x,z,-y).applyMatrix4(transform);
    return [p.x,-p.z,p.y];
  };
  const mapBuffer = (values: Float32Array, normal = false) => {
    const result = new Float32Array(values.length);
    for (let i = 0; i < values.length; i += 3) result.set(map(values.subarray(i,i+3), normal),i);
    return result;
  };
  const orientation = (m: Matrix4) => [0,4,8,1,5,9,2,6,10].map(i=>m.elements[i]) as unknown as Matrix3;
  const references = ([[0,0,0],[600,-100,30],[0,500,200]] as const).map((positionMm,tagId) => ({
    tagId,positionMm,uncertaintyMm:3,inlierCount:6,independentViewCount:3,
    rotationScan:orientation(new Matrix4().makeRotationY(tagId * .6)),
  }));
  const points = mapBuffer(snapshot.positions);
  const normals = mapBuffer(snapshot.normals,true);
  const shifted = encodeScanArtifact({ ...snapshot, positions:points,normals,tentativePositions:mapBuffer(snapshot.tentativePositions) });
  const a: UnverifiedSpatialFragment = { id:'a',reason:'independent',capturedAtMs:1,bytes,tags:references };
  const b: UnverifiedSpatialFragment = { ...a,id:'b',bytes:shifted,tags:references.map(tag=>({
    ...tag,positionMm:map(tag.positionMm.map(p=>p/1000)).map(p=>p*1000) as unknown as typeof tag.positionMm,
    rotationScan:orientation(rawFromBase.clone().multiply(new Matrix4().makeRotationY(tag.tagId*.6))),
  })) };
  const client: Pick<ContinuationClient,'continue'> = { continue:vi.fn(async(base,extension,options) =>
    registerAndMergeScanContinuation(base,extension,undefined,options?.seed,options?.tagCorrespondences)) };
  const merged=await mergeSpatialFragments(a,b,client);
  expect(merged).toMatchObject({surfaceOnly:true,alignment:{mode,support:[0,1,2]}});
  expect(merged!.alignment!.matrix).toEqual(rawFromBase.clone().invert().elements.map(v=>expect.closeTo(v,5)));
  const result=decodeScanArtifact(merged!.bytes);
  expect(result).toMatchObject({tsdfPointCount:0,knownFreeVoxelCount:0,occupiedSurfaceVoxelCount:0,unknownCandidateVoxelCount:0});
  expect(result.pointCount).toBeGreaterThan(120);
  const groundTruth = Array.from({length:snapshot.pointCount},(_,i)=>new Vector3().fromArray(snapshot.positions,i*3));
  let maximumDistance = 0;
  for (let i=0;i<result.pointCount;i++) {
    const actual=new Vector3().fromArray(result.positions,i*3);
    maximumDistance=Math.max(maximumDistance,Math.min(...groundTruth.map(expected=>actual.distanceTo(expected))));
  }
  expect(maximumDistance).toBeLessThan(1e-5);
});

it('preservesGrids accepts only quarter-turn yaw and integral voxel shifts across both TSDF and occupancy lattices', () => {
  const bytes = Uint8Array.from(readFileSync(new URL('./fixtures/phone-lab-230028-base.bin', import.meta.url)));
  const snapshot = { ...decodeScanArtifact(bytes), voxelSizeMeters: 0.04, occupancyFineVoxelSizeMeters: 0.12 };
  for (const deg of [0, 90, 180, 270, 360]) {
    expect(preservesGrids(snapshot, { yaw: deg * Math.PI / 180, tx: -0.24, ty: 0.12, tz: -0.36 })).toBe(true);
  }
  for (const deg of [1, 15, 30, 45]) {
    expect(preservesGrids(snapshot, { yaw: deg * Math.PI / 180, tx: 0, ty: 0, tz: 0 })).toBe(false);
  }
  // Half-voxel shift on occupancy (0.06 m) or TSDF (0.02 m) must not certify remapped cells.
  expect(preservesGrids(snapshot, { yaw: 0, tx: 0.06, ty: 0, tz: 0 })).toBe(false);
  expect(preservesGrids(snapshot, { yaw: 0, tx: 0, ty: -0.02, tz: 0 })).toBe(false);
});
