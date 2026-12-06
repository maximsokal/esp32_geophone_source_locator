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

it('registerAndMergeScanContinuation preserves base FREE/TSDF and withholds off-grid extension FREE but carries its certified TSDF through encode/decode', () => {
  const bytes = Uint8Array.from(readFileSync(new URL('./fixtures/phone-lab-230028-base.bin', import.meta.url)));
  const base = decodeScanArtifact(bytes);
  const offGridSeed = { yaw: Math.PI / 12, tx: 0.06, ty: 0, tz: 0 };
  const baseFromExt = new Matrix4().makeRotationZ(offGridSeed.yaw).setPosition(offGridSeed.tx, offGridSeed.ty, offGridSeed.tz);
  const extFromBase = baseFromExt.clone().invert();
  const extFromBaseRot = extFromBase.clone().setPosition(0, 0, 0);
  const extPositions = new Float32Array(base.positions.length);
  const extNormals = new Float32Array(base.normals.length);
  for (let i = 0; i < base.positions.length; i += 3) {
    extPositions.set(new Vector3().fromArray(base.positions, i).applyMatrix4(extFromBase).toArray(), i);
    extNormals.set(new Vector3().fromArray(base.normals, i).applyMatrix4(extFromBaseRot).toArray(), i);
  }
  // Place an extension-only FREE/TSDF sample far outside base bounds; Three.js Matrix4 gives exact mapped X ~ 7.1310678 m.
  const extOnly = new Vector3(10.0, 10.0, 0.2);
  const mappedExtOnly = extOnly.clone().applyMatrix4(baseFromExt);
  expect(mappedExtOnly.x).toBeCloseTo(7.1310678, 5);
  const extFree = new Float32Array(extOnly.toArray());
  const extTsdfPos = new Float32Array(extOnly.toArray());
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
  expect(preservesGrids(base, merged.extensionToBase, extension)).toBe(false);
  const roundTripped = decodeScanArtifact(encodeScanArtifact(merged.snapshot));
  expect(roundTripped.knownFreeVoxelCount).toBeGreaterThan(0);
  expect(roundTripped.knownFreeVoxelCount).toBeLessThanOrEqual(base.knownFreeVoxelCount);
  expect(roundTripped.tsdfPointCount).toBeGreaterThan(0);
  expect(roundTripped.tsdfPointCount).toBeLessThanOrEqual(base.tsdfPointCount + 1);

  const keyOf = (arr: Float32Array, i: number) => `${arr[i].toFixed(3)},${arr[i + 1].toFixed(3)},${arr[i + 2].toFixed(3)}`;
  const cellOf = (x: number, y: number, z: number, voxel: number) =>
    `${Math.floor(x / voxel)}:${Math.floor(y / voxel)}:${Math.floor(z / voxel)}`;
  const occVoxel = base.occupancyFineVoxelSizeMeters ?? base.occupancyVoxelSizeMeters;
  const refined = merged.extensionToBase;
  const refinedMat = new Matrix4().makeRotationZ(refined.yaw).setPosition(refined.tx, refined.ty, refined.tz);
  const extOccCells = new Set<string>();
  for (let i = 0; i < extension.occupiedSurfacePositions.length; i += 3) {
    const p = new Vector3().fromArray(extension.occupiedSurfacePositions, i).applyMatrix4(refinedMat);
    extOccCells.add(cellOf(p.x, p.y, p.z, occVoxel));
  }
  const expectedFreeKeys = new Set<string>();
  for (let i = 0; i < base.freeAirPositions.length; i += 3) {
    const c = cellOf(base.freeAirPositions[i], base.freeAirPositions[i + 1], base.freeAirPositions[i + 2], occVoxel);
    if (!extOccCells.has(c)) expectedFreeKeys.add(keyOf(base.freeAirPositions, i));
  }
  const actualFreeKeys = new Set(Array.from({ length: roundTripped.freeAirPositions.length / 3 }, (_, k) => keyOf(roundTripped.freeAirPositions, k * 3)));
  expect(actualFreeKeys).toEqual(expectedFreeKeys);

  // TSDF: continuous certified surface evidence is rigid-invariant, so the off-grid transform does not withhold it (issue #45, run 234829): the base set is
  // preserved exactly and the one certified extension sample appears once, at its independently mapped position, with its own metadata. FREE stays strict (above).
  const baseTsdfCells = new Set<string>();
  const baseTsdfByPos = new Map<string, { conf: number; res: number; nConf: number; cConf: number; ready: number }>();
  for (let k = 0; k < base.tsdfPointCount; k += 1) {
    const i = k * 3;
    baseTsdfCells.add(cellOf(base.tsdfPositions[i], base.tsdfPositions[i + 1], base.tsdfPositions[i + 2], base.voxelSizeMeters));
    baseTsdfByPos.set(keyOf(base.tsdfPositions, i), {
      conf: base.tsdfConfidence[k], res: base.tsdfResidualMeters[k],
      nConf: base.tsdfNormalConfidence[k], cConf: base.tsdfCoverageConfidence[k],
      ready: base.tsdfCoverageReady[k],
    });
  }
  const mappedCell = cellOf(mappedExtOnly.x, mappedExtOnly.y, mappedExtOnly.z, base.voxelSizeMeters);
  expect(baseTsdfCells.has(mappedCell)).toBe(false);
  expect(roundTripped.tsdfPointCount).toBe(baseTsdfCells.size + 1);
  const actualTsdfCells = new Set<string>();
  let extensionSamples = 0;
  for (let k = 0; k < roundTripped.tsdfPointCount; k += 1) {
    const i = k * 3;
    const cell = cellOf(roundTripped.tsdfPositions[i], roundTripped.tsdfPositions[i + 1], roundTripped.tsdfPositions[i + 2], base.voxelSizeMeters);
    actualTsdfCells.add(cell);
    if (new Vector3().fromArray(roundTripped.tsdfPositions, i).distanceTo(mappedExtOnly) < 1e-3) {
      extensionSamples += 1;
      expect(roundTripped.tsdfConfidence[k]).toBeCloseTo(0.99, 5);
      expect(roundTripped.tsdfResidualMeters[k]).toBeCloseTo(0.001, 5);
      expect(roundTripped.tsdfNormalConfidence[k]).toBeCloseTo(0.99, 5);
      expect(roundTripped.tsdfCoverageConfidence[k]).toBeCloseTo(0.99, 5);
      expect(roundTripped.tsdfCoverageReady[k]).toBe(1);
      expect(roundTripped.tsdfNormals[i + 2]).toBeCloseTo(1, 5);   // a vertical normal stays vertical under a yaw
      continue;
    }
    const expected = baseTsdfByPos.get(keyOf(roundTripped.tsdfPositions, i));
    expect(expected).toBeDefined();
    expect(roundTripped.tsdfConfidence[k]).toBeCloseTo(expected!.conf, 5);
    expect(roundTripped.tsdfResidualMeters[k]).toBeCloseTo(expected!.res, 5);
    expect(roundTripped.tsdfNormalConfidence[k]).toBeCloseTo(expected!.nConf, 5);
    expect(roundTripped.tsdfCoverageConfidence[k]).toBeCloseTo(expected!.cConf, 5);
    expect(roundTripped.tsdfCoverageReady[k]).toBe(expected!.ready);
  }
  expect(extensionSamples).toBe(1);
  expect(actualTsdfCells).toEqual(new Set([...baseTsdfCells, mappedCell]));
});
