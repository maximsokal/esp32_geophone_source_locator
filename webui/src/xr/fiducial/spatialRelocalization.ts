import { multiplyMat4, rigidInverse } from '../projectionMath';
import { spatialOffsetsAgree } from '../xrAnchorFrame';
import { matrixAngularDistance, validRigidMatrix } from '../xrSpatialPose';
import {
  fitYawTranslation, pairAgreement, relockPairs, relockTriples, RELOCK_MAX_RMS_MM,
  RELOCK_MIN_TRIANGLE_HEIGHT_MM, supportHeight, type RelockBaseTag, type RelockPair,
} from './continuationRelocalization';
import { xrToProject } from './liveTagTracker';
import { fitProperRigid, type Matrix3, type Vector3 } from './rigidRegistration';
import { ORIENTATION_AGREEMENT_RAD, rotationMatrix } from './tagOrientation';
import type { TagObservationFusion } from './tagObservationFusion';

export interface SpatialBaseTag extends RelockBaseTag {
  rotationScan?: Matrix3;
  inlierCount?: number;
  independentViewCount?: number;
}
export interface SpatialFit {
  scanFromObserved: Float32Array;
  mode: 'gravity-yaw' | 'se3';
  rmsMm: number;
  yawRmsMm: number;
  rigidRmsMm: number;
  support: number[];
}

export function spatialBaseFromFusion(fusion: TagObservationFusion): SpatialBaseTag[] {
  return Object.values(fusion.byTagId).flatMap(tag=>tag?.confirmed? [{
    tagId:tag.tagId,positionMm:xrToProject(tag.positionScan).map(p=>p*1000) as unknown as Vector3,
    uncertaintyMm:tag.spreadM*1000,rotationScan:tag.rotationScan,inlierCount:tag.inlierCount,independentViewCount:tag.independentViewCount,
  }]:[]);
}

const projectToXr=([x,y,z]:Vector3):Vector3=>[x,z,-y];

export function spatialFusionFromBase(tags:readonly SpatialBaseTag[]):TagObservationFusion{
  const byTagId:TagObservationFusion['byTagId']={};
  for(const tag of tags){
    if(!Number.isInteger(tag.tagId)||tag.tagId<0||tag.tagId>4)continue;
    const position=projectToXr(tag.positionMm);
    byTagId[tag.tagId as keyof typeof byTagId]={tagId:tag.tagId,positionScan:[position[0]/1000,position[1]/1000,position[2]/1000],
      rotationScan:tag.rotationScan,spreadM:tag.uncertaintyMm/1000,observationCount:tag.inlierCount??0,
      inlierCount:tag.inlierCount??0,independentViewCount:tag.independentViewCount??0,
      confirmed:true,frameJump:false,jumpSeparationM:null};
  }
  return {byTagId,rejectedCount:0};
}
function residual(pair:RelockPair,m:ArrayLike<number>):number{
  const [x,y,z]=projectToXr(pair.b), [a,b,c]=projectToXr(pair.a);
  return Math.hypot(m[0]*x+m[4]*y+m[8]*z+m[12]*1000-a,
    m[1]*x+m[5]*y+m[9]*z+m[13]*1000-b,m[2]*x+m[6]*y+m[10]*z+m[14]*1000-c);
}

function orientationSupport(support:readonly RelockPair[], base:readonly SpatialBaseTag[], fusion:TagObservationFusion,
  m:Float32Array):'contradiction'|'insufficient'|'corroborated' {
  const witnessed:Matrix3[]=[];
  for(const {tagId} of support){
    const fixed=base.find(tag=>tag.tagId===tagId)?.rotationScan;
    const observed=fusion.byTagId[tagId as keyof TagObservationFusion['byTagId']]?.rotationScan;
    if(fixed===undefined||observed===undefined)continue;
    const predicted=multiplyMat4(m,rotationMatrix(observed));
    if(predicted===null||!(matrixAngularDistance(predicted,rotationMatrix(fixed))<=ORIENTATION_AGREEMENT_RAD))return 'contradiction';
    witnessed.push(fixed);
  }
  // Independent, nonparallel tag normals reduce correlated planar-branch ambiguity.
  return witnessed.some(a=>witnessed.some(b=>Math.abs(a[2]*b[2]+a[5]*b[5]+a[8]*b[8])<Math.cos(15*Math.PI/180)))
    ? 'corroborated' : 'insufficient';
}

/** Exhaustive recovery fits use the same reliable pairs and geometric gates as Continue. */
export function evaluateSpatialRelocalization(base:readonly SpatialBaseTag[], fusion:TagObservationFusion): {checked:number;fit:SpatialFit|null;ambiguous:boolean} {
  const pairs=relockPairs(base,fusion);
  const tried=new Set<string>(), valid:SpatialFit[]=[];
  let checked=0;
  for(const triple of relockTriples(pairs)){
    checked++;
    if(supportHeight(triple)<RELOCK_MIN_TRIANGLE_HEIGHT_MM||!pairAgreement(triple))continue;
    const spare=pairs.filter(pair=>!triple.includes(pair));
    for(const support of [triple,...spare.map(pair=>[...triple,pair]),...(spare.length===2?[[...triple,...spare]]:[])]){
      const ids=support.map(pair=>pair.tagId).sort((a,b)=>a-b);
      const key=ids.join(',');
      if(tried.has(key))continue;
      tried.add(key);
      if(!pairAgreement(support))continue;
      const rigid=fitProperRigid(support.map(pair=>({sensor:projectToXr(pair.b),scan:projectToXr(pair.a)})));
      const full=rotationMatrix(rigid.rotation,rigid.translation.map(p=>p/1000));
      if(!validRigidMatrix(full)||!(rigid.rms<=RELOCK_MAX_RMS_MM))continue;
      const yaw=fitYawTranslation(support);
      const {yaw:angle,tx,ty,tz}=yaw.transformMm, c=Math.cos(angle),s=Math.sin(angle);
      const gravity=rotationMatrix([c,0,s,0,1,0,-s,0,c],[tx/1000,tz/1000,-ty/1000]);
      const tilt=Math.acos(Math.max(-1,Math.min(1,full[5])));
      const mode=tilt>ORIENTATION_AGREEMENT_RAD?'se3':'gravity-yaw';
      if(mode==='se3'&&orientationSupport(support,base,fusion,full)!=='corroborated')continue;
      if(mode==='gravity-yaw'&&(!yaw.observableYaw||yaw.rmsMm>RELOCK_MAX_RMS_MM||
          orientationSupport(support,base,fusion,gravity)==='contradiction'))continue;
      const scanFromObserved=mode==='se3'?full:gravity;
      if(support.some(pair=>residual(pair,scanFromObserved)>RELOCK_MAX_RMS_MM))continue;
      valid.push({scanFromObserved,mode,support:ids,rmsMm:mode==='se3'?rigid.rms:yaw.rmsMm,yawRmsMm:yaw.rmsMm,rigidRmsMm:rigid.rms});
    }
  }
  valid.sort((a,b)=>b.support.length-a.support.length||a.rmsMm-b.rmsMm);
  const best=valid[0];
  const ambiguous=best!==undefined&&valid.some(candidate=>candidate.support.length===best.support.length&&!spatialOffsetsAgree(candidate.scanFromObserved,best.scanFromObserved));
  return {checked,fit:ambiguous?null:best??null,ambiguous};
}

/** Two tags fix yaw only when they are far enough apart horizontally: a 20 mm reading error is then below ~4 degrees. */
export const SPARSE_MIN_SEPARATION_MM=300;
/** A tag that supports a sparse recovery must have been seen from this many independent viewpoints. */
export const SPARSE_MIN_VIEWS=2;
export type SparseRecoveryMethod='native-anchor+one-tag'|'two-tags+orientation';
export type SparseRecoveryReason='ok'|'three_tag_path_owns_it'|'no_qualified_tag'|'anchor_contradicted_by_tag'|'orientation_contradicts'|
  'orientation_not_witnessed'|'tags_too_close'|'distances_disagree'|'yaw_unobservable'|'residual_too_large'|'one_tag_without_anchor';

function orientationAgreement(support:readonly RelockPair[], base:readonly SpatialBaseTag[], fusion:TagObservationFusion, m:Float32Array):{contradiction:boolean;witnessed:number}{
  let witnessed=0;
  for(const {tagId} of support){
    const fixed=base.find(tag=>tag.tagId===tagId)?.rotationScan;
    const observed=fusion.byTagId[tagId as keyof TagObservationFusion['byTagId']]?.rotationScan;
    if(fixed===undefined||observed===undefined)continue;
    const predicted=multiplyMat4(m,rotationMatrix(observed));
    if(predicted===null||!(matrixAngularDistance(predicted,rotationMatrix(fixed))<=ORIENTATION_AGREEMENT_RAD))return {contradiction:true,witnessed};
    witnessed++;
  }
  return {contradiction:false,witnessed};
}

/**
 * Recovery with fewer than three tags. It never replaces the three-tag fit above and runs only when fewer than three reliable tags exist.
 * Method 1 (native anchor + one tag): the browser's anchor proposes the whole rigid transform; ONE well-seen tag may only verify it - its saved
 *   position must be reproduced within RELOCK_MAX_RMS_MM and its saved orientation within ORIENTATION_AGREEMENT_RAD. Observability limit: one point
 *   cannot see a rotation about the axis from the anchor to the tag; the tag's normal bounds all but the turn about the normal itself.
 *   Needs `anchorOffset` (null when the browser has no anchors or the anchor is not tracked: the method is then unavailable, never assumed).
 * Method 2 (two tags + orientation): yaw and translation from the two positions (gravity-aligned reference space), tilt bounded by BOTH tags'
 *   saved orientations. Needs a horizontal separation of SPARSE_MIN_SEPARATION_MM; distance between the tags must be preserved within the
 *   relock tolerance. Anything else - one tag without an anchor, missing or contradicting orientation, too close - returns no fit.
 */
export function evaluateSparseRecovery(base:readonly SpatialBaseTag[], fusion:TagObservationFusion, anchorOffset:ArrayLike<number>|null):
  {method:SparseRecoveryMethod|null;fit:SpatialFit|null;reason:SparseRecoveryReason}{
  const none=(reason:SparseRecoveryReason)=>({method:null,fit:null,reason});
  const all=relockPairs(base,fusion);
  if(all.length>=3)return none('three_tag_path_owns_it');
  const pairs=all.filter(pair=>(fusion.byTagId[pair.tagId as keyof TagObservationFusion['byTagId']]?.independentViewCount??0)>=SPARSE_MIN_VIEWS);
  if(pairs.length===0)return none('no_qualified_tag');
  const anchorMatrix=anchorOffset!==null&&validRigidMatrix(anchorOffset)?rigidInverse(anchorOffset):null;
  if(anchorMatrix!==null){
    const worst=Math.max(...pairs.map(pair=>residual(pair,anchorMatrix)));
    if(!(worst<=RELOCK_MAX_RMS_MM))return none('anchor_contradicted_by_tag');
    const orientation=orientationAgreement(pairs,base,fusion,anchorMatrix);
    if(orientation.contradiction)return none('orientation_contradicts');
    if(orientation.witnessed===0)return none('orientation_not_witnessed');
    return {method:'native-anchor+one-tag',reason:'ok',fit:{scanFromObserved:anchorMatrix,mode:'se3',rmsMm:worst,yawRmsMm:worst,rigidRmsMm:worst,
      support:pairs.map(pair=>pair.tagId).sort((a,b)=>a-b)}};
  }
  if(pairs.length===1)return none('one_tag_without_anchor');
  if(pairs.length!==2)return none('no_qualified_tag');
  const [p,q]=pairs;
  if(Math.hypot(p.a[0]-q.a[0],p.a[1]-q.a[1])<SPARSE_MIN_SEPARATION_MM||Math.hypot(p.b[0]-q.b[0],p.b[1]-q.b[1])<SPARSE_MIN_SEPARATION_MM)return none('tags_too_close');
  if(!pairAgreement(pairs))return none('distances_disagree');
  const yaw=fitYawTranslation(pairs);
  if(!yaw.observableYaw)return none('yaw_unobservable');
  const {yaw:angle,tx,ty,tz}=yaw.transformMm, c=Math.cos(angle),s=Math.sin(angle);
  const gravity=rotationMatrix([c,0,s,0,1,0,-s,0,c],[tx/1000,tz/1000,-ty/1000]);
  if(!validRigidMatrix(gravity)||pairs.some(pair=>residual(pair,gravity)>RELOCK_MAX_RMS_MM))return none('residual_too_large');
  const orientation=orientationAgreement(pairs,base,fusion,gravity);
  if(orientation.contradiction)return none('orientation_contradicts');
  if(orientation.witnessed<2)return none('orientation_not_witnessed');
  return {method:'two-tags+orientation',reason:'ok',fit:{scanFromObserved:gravity,mode:'gravity-yaw',rmsMm:yaw.rmsMm,yawRmsMm:yaw.rmsMm,rigidRmsMm:yaw.rmsMm,
    support:pairs.map(pair=>pair.tagId).sort((a,b)=>a-b)}};
}
