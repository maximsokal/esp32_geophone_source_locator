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
  // NaN / Infinity / invalid grid sizes / incompatible extension grid sizes must be rejected.
  expect(preservesGrids(snapshot, { yaw: Number.NaN, tx: 0, ty: 0, tz: 0 })).toBe(false);
  expect(preservesGrids(snapshot, { yaw: 0, tx: Number.POSITIVE_INFINITY, ty: 0, tz: 0 })).toBe(false);
  expect(preservesGrids({ ...snapshot, voxelSizeMeters: 0 }, { yaw: 0, tx: 0, ty: 0, tz: 0 })).toBe(false);
  expect(preservesGrids(snapshot, { yaw: 0, tx: 0, ty: 0, tz: 0 }, { ...snapshot, voxelSizeMeters: 0.08 })).toBe(false);
});

it('registerAndMergeScanContinuation preserves base FREE/TSDF and withholds uncertified off-grid extension FREE/TSDF through encode/decode', () => {
  const bytes = Uint8Array.from(readFileSync(new URL('./fixtures/phone-lab-230028-base.bin', import.meta.url)));
  const base = decodeScanArtifact(bytes);
  const offGridSeed = { yaw: Math.PI / 12, tx: 0.06, ty: 0, tz: 0 };
  const c = Math.cos(offGridSeed.yaw), s = Math.sin(offGridSeed.yaw);
  const mapPoint = (x: number, y: number, z: number): [number, number, number] => [
    c * x + s * y + offGridSeed.tx, -s * x + c * y + offGridSeed.ty, z + offGridSeed.tz,
  ];
  const invYaw = -offGridSeed.yaw, ic = Math.cos(invYaw), is = Math.sin(invYaw);
  const toExt = (x: number, y: number, z: number): [number, number, number] => {
    const dx = x - offGridSeed.tx, dy = y - offGridSeed.ty, dz = z - offGridSeed.tz;
    return [ic * dx - is * dy, is * dx + ic * dy, dz];
  };
  const extPositions = new Float32Array(base.positions.length);
  const extNormals = new Float32Array(base.normals.length);
  for (let i = 0; i < base.positions.length; i += 3) {
    extPositions.set(toExt(base.positions[i], base.positions[i + 1], base.positions[i + 2]), i);
    const nx = base.normals[i], ny = base.normals[i + 1], nz = base.normals[i + 2];
    extNormals.set([ic * nx - is * ny, is * nx + ic * ny, nz], i);
  }
  // Place an extension-only FREE voxel far outside base bounds so any remapping would be detectable.
  const extFree = new Float32Array([10.0, 10.0, 0.2]);
  const extTsdfPos = new Float32Array([10.0, 10.0, 0.2]);
  const extension = {
    ...base, positions: extPositions, normals: extNormals,
    freeAirPositions: extFree, knownFreeVoxelCount: 1,
    tsdfPositions: extTsdfPos, tsdfNormals: new Float32Array([0, 0, 1]),
    tsdfConfidence: new Float32Array([0.99]), tsdfResidualMeters: new Float32Array([0.001]),
    tsdfNormalConfidence: new Float32Array([0.99]), tsdfCoverageConfidence: new Float32Array([0.99]),
    tsdfCoverageReady: new Uint8Array([1]), tsdfPointCount: 1,
  };
  const merged = registerAndMergeScanContinuation(base, extension, undefined, offGridSeed);
  expect(merged.ok).toBe(true);
  if (!merged.ok) return;
  const roundTripped = decodeScanArtifact(encodeScanArtifact(merged.snapshot));
  expect(roundTripped.knownFreeVoxelCount).toBeGreaterThan(0);
  expect(roundTripped.knownFreeVoxelCount).toBeLessThanOrEqual(base.knownFreeVoxelCount);
  expect(roundTripped.tsdfPointCount).toBeGreaterThan(0);
  expect(roundTripped.tsdfPointCount).toBeLessThanOrEqual(base.tsdfPointCount);
  const [mappedX] = mapPoint(10.0, 10.0, 0.2);
  for (let i = 0; i < roundTripped.freeAirPositions.length; i += 3) {
    expect(Math.abs(roundTripped.freeAirPositions[i] - mappedX)).toBeGreaterThan(0.5);
  }
  for (let i = 0; i < roundTripped.tsdfPositions.length; i += 3) {
    expect(Math.abs(roundTripped.tsdfPositions[i] - mappedX)).toBeGreaterThan(0.5);
  }
});
