import type { UnverifiedSpatialFragment } from './continuationDraft';
import type { ContinuationClient } from './continuationClient';
import { contradictsRelock, relockPairs, withinRelockBounds } from './fiducial/continuationRelocalization';
import { evaluateSpatialRelocalization, spatialFusionFromBase } from './fiducial/spatialRelocalization';
import { rotationMatrix } from './fiducial/tagOrientation';
import { decodeScanArtifact, encodeScanArtifact } from './scanArtifact';

/** Derive a local third artifact. Only the existing yaw-compatible production worker may publish it. */
export async function mergeSpatialFragments(
  base:UnverifiedSpatialFragment,extension:UnverifiedSpatialFragment,client:Pick<ContinuationClient,'continue'>,
):Promise<UnverifiedSpatialFragment|null>{
  if(base.tags===undefined||extension.tags===undefined||
      base.reason==='spatial-veto'||extension.reason==='spatial-veto'||
      base.reason==='recovery-checkpoint'||extension.reason==='recovery-checkpoint'||
      (base.segmentId!==undefined&&base.segmentId===extension.segmentId))return null;
  const observations=spatialFusionFromBase(extension.tags);
  const {fit}=evaluateSpatialRelocalization(base.tags,observations);
  if(fit===null||fit.mode!=='gravity-yaw')return null;
  const m=fit.scanFromObserved;
  const seed={yaw:Math.atan2(m[8],m[0]),tx:m[12],ty:-m[14],tz:m[13]};
  const pairs=relockPairs(base.tags,observations).filter(pair=>fit.support.includes(pair.tagId));
  const merged=await client.continue(decodeScanArtifact(base.bytes),decodeScanArtifact(extension.bytes),{seed,tagCorrespondences:pairs});
  if(!merged.ok||!withinRelockBounds(seed,merged.extensionToBase)||contradictsRelock(merged.extensionToBase,pairs))return null;
  const {yaw,tx,ty,tz}=merged.extensionToBase,c=Math.cos(yaw),s=Math.sin(yaw);
  return {id:crypto.randomUUID(),epoch:base.epoch,bytes:encodeScanArtifact(merged.snapshot),reason:'compatible-merge',capturedAtMs:Date.now(),
    tags:base.tags,alignment:{matrix:Array.from(rotationMatrix([c,0,s,0,1,0,-s,0,c],[tx,tz,-ty])),
      rmsMm:fit.rmsMm,support:fit.support,mode:fit.mode,against:base.id,from:extension.id}};
}
