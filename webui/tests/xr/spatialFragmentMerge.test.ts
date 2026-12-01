import { readFileSync } from 'node:fs';
import { expect, it, vi } from 'vitest';
import { mergeSpatialFragments } from '../../src/xr/spatialFragmentMerge';
import { registerAndMergeScanContinuation } from '../../src/xr/scanContinuation';
import { decodeScanArtifact } from '../../src/xr/scanArtifact';
import type { UnverifiedSpatialFragment } from '../../src/xr/continuationDraft';
import type { ContinuationClient } from '../../src/xr/continuationClient';

it('merges only compatible local fragments and preserves both original encoded artifacts',async()=>{
  const bytes=Uint8Array.from(readFileSync(new URL('./fixtures/phone-lab-230028-base.bin',import.meta.url)));
  const tags=([[0,0,0],[400,0,20],[0,400,40]] as const).map((positionMm,tagId)=>({
    tagId,positionMm,uncertaintyMm:3,inlierCount:6,independentViewCount:3,
  }));
  const a:UnverifiedSpatialFragment={id:'a',reason:'independent',capturedAtMs:1,epoch:7,bytes:bytes.slice(),tags};
  const b:UnverifiedSpatialFragment={...a,id:'b',capturedAtMs:2,epoch:9,bytes:bytes.slice()};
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
});
