import { Euler, Matrix4, Vector3 } from 'three';
import { expect, it } from 'vitest';
import { evaluateSpatialRelocalization, spatialBaseFromFusion } from '../../src/xr/fiducial/spatialRelocalization';
import { fuseTagObservations, type TagObservation } from '../../src/xr/fiducial/tagObservationFusion';
import type { Matrix3 } from '../../src/xr/fiducial/rigidRegistration';
import fixture from './fixtures/phone-lab-160448-spatial-shift.json';

const localRotation=(m:Matrix4):Matrix3=>[0,4,8,1,5,9,2,6,10].map(i=>m.elements[i]) as unknown as Matrix3;
const points=[[0,0,-1],[0.8,0,-1],[0,0.7,-1.2],[-0.4,0.2,-1.3],[0.3,0.1,-2]];
function observations(centres:number[][],transform:Matrix4,oriented=true):TagObservation[]{
  return centres.flatMap(([x,y,z],tagId)=>{
    const rotation=new Matrix4().makeRotationY(Math.PI*tagId/4);
    const positionScan=new Vector3(x,y,z).applyMatrix4(transform).toArray();
    const rotationScan=oriented?localRotation(transform.clone().multiply(rotation)):undefined;
    return [0,1,2].map(i=>({tagId,positionScan,rotationScan,
      cameraPosition:new Vector3(x+(i-1)*0.4,y,z+0.65).applyMatrix4(transform).toArray()}));
  });
}
const fuse=(o:TagObservation[])=>fuseTagObservations(o,{minObservations:3,minIndependentViews:1});

it.each([[3,1],[4,4],[5,10]])('checks all triples with %s tags and preserves legacy yaw', (n,checked)=>{
  const shifted=new Matrix4().makeRotationY(1.2).setPosition(0.3,0.4,-0.25);
  const base=spatialBaseFromFusion(fuse(observations(points.slice(0,n),new Matrix4(),false)));
  const result=evaluateSpatialRelocalization(base,fuse(observations(points.slice(0,n),shifted,false)));
  expect(result.checked).toBe(checked);
  expect(result.fit?.mode).toBe('gravity-yaw');
  expect(result.fit?.rmsMm).toBeLessThan(0.001);
});

it('requires corroborated nonparallel tag orientations to authorize a tilt',()=>{
  const shifted=new Matrix4().makeRotationFromEuler(new Euler(0.34,0.42,-0.17)).setPosition(0.3,0.4,-0.25);
  const base=spatialBaseFromFusion(fuse(observations(points,new Matrix4())));
  const current=observations(points,shifted);
  const result=evaluateSpatialRelocalization(base,fuse(current));
  expect(result.fit?.mode).toBe('se3');
  expect(result.fit?.rigidRmsMm).toBeLessThan(0.001);
  expect(Array.from(result.fit!.scanFromObserved)).toEqual(shifted.clone().invert().elements.map(p=>expect.closeTo(p,6)));
  expect(evaluateSpatialRelocalization(base,fuse(observations(points,shifted,false))).fit).toBeNull();
  const flipped=localRotation(new Matrix4().makeRotationX(Math.PI));
  const ambiguous=current.map((sample,i)=>i%3===0 ? {...sample,rotationScan:flipped}:sample);
  expect(evaluateSpatialRelocalization(base,fuse(ambiguous)).fit).toBeNull();
});

it('rejects the physical 160448 tilt with no independent orientations',()=>{
  const centres=(key:'baseline'|'centre')=>fuse(fixture.evidence.witnesses.flatMap(w=>[0,1,2].map(()=>({
    tagId:w.tagId,positionScan:w[key].position as [number,number,number],
  }))));
  const result=evaluateSpatialRelocalization(spatialBaseFromFusion(centres('baseline')),centres('centre'));
  expect(result.checked).toBe(1);
  expect(result.fit).toBeNull();
});

it('holds a narrow, tilted triangle for more evidence even when the simplified yaw fit has low RMS', () => {
  const centres = [[0,0,-1],[1,0,-1],[0.5,0.04,-1]];
  const slightTilt = new Matrix4().makeRotationX(.08);
  const base = spatialBaseFromFusion(fuse(observations(centres, new Matrix4(), false)));
  const result = evaluateSpatialRelocalization(base, fuse(observations(centres, slightTilt, false)));
  expect(result.checked).toBe(1);
  expect(result.fit).toBeNull();
});

it('does not recover from trusted centres when corroborated orientations contradict the proposed yaw', () => {
  const base = spatialBaseFromFusion(fuse(observations(points, new Matrix4())));
  const current = observations(points, new Matrix4()).map(sample => ({
    ...sample,
    rotationScan: localRotation(new Matrix4().makeRotationY(.6 + Math.PI * sample.tagId / 4)),
  }));
  expect(evaluateSpatialRelocalization(base, fuse(current)).fit).toBeNull();
});
