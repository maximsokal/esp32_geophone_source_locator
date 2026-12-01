import { multiplyMat4 } from '../projectionMath';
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
