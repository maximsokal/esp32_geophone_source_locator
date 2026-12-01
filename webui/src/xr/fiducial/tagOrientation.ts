import { matrixAngularDistance, validRigidMatrix } from '../xrSpatialPose';
import type { TagObservation } from './tagObservationFusion';
import type { Matrix3 } from './rigidRegistration';

export const ORIENTATION_AGREEMENT_RAD=0.05;
const MIN_PARALLAX_COS=Math.cos(15*Math.PI/180);

export function rotationMatrix(rotation: readonly number[], t: readonly number[]=[0,0,0]): Float32Array {
  return Float32Array.of(rotation[0],rotation[3],rotation[6],0,rotation[1],rotation[4],rotation[7],0,
    rotation[2],rotation[5],rotation[8],0,t[0],t[1],t[2],1);
}

/** Planar pose estimates can flip even with small reprojection error. Require agreement across distinct rays. */
export function corroboratedTagRotation(inliers: readonly TagObservation[]): Matrix3 | undefined {
  const samples=inliers.flatMap(obs=>{
    const {rotationScan,cameraPosition,positionScan}=obs;
    if(rotationScan===undefined||cameraPosition===undefined||!validRigidMatrix(rotationMatrix(rotationScan)))return [];
    const ray=positionScan.map((p,i)=>p-cameraPosition[i]);
    const n=Math.hypot(...ray);
    return n>0?[{rotationScan,matrix:rotationMatrix(rotationScan),ray:ray.map(p=>p/n),cameraPosition}]:[];
  });
  if(samples.length<3)return undefined;
  const first=samples[0];
  if(samples.some(sample=>matrixAngularDistance(sample.matrix,first.matrix)>ORIENTATION_AGREEMENT_RAD))return undefined;
  const diverse=samples.some(a=>samples.some(b=>Math.hypot(...a.cameraPosition.map((p,i)=>p-b.cameraPosition[i]))>=0.10 &&
    a.ray.reduce((sum,p,i)=>sum+p*b.ray[i],0)<=MIN_PARALLAX_COS));
  return diverse?first.rotationScan:undefined;
}
