import { quaternionAngularDistance } from './webxrFusionQuality';

const RIGID_EPSILON = 1e-3;

function finiteMatrix(values: ArrayLike<number>): boolean {
  if (values.length !== 16) return false;
  for (let i = 0; i < 16; i++) if (!Number.isFinite(values[i])) return false;
  return true;
}

export function validProjection(m: ArrayLike<number>): boolean {
  if (!finiteMatrix(m)) return false;
  const a = m[0]*m[5]-m[1]*m[4], b = m[0]*m[6]-m[2]*m[4], c = m[0]*m[7]-m[3]*m[4];
  const d = m[1]*m[6]-m[2]*m[5], e = m[1]*m[7]-m[3]*m[5], f = m[2]*m[7]-m[3]*m[6];
  const determinant = a*(m[10]*m[15]-m[11]*m[14]) - b*(m[9]*m[15]-m[11]*m[13]) +
    c*(m[9]*m[14]-m[10]*m[13]) + d*(m[8]*m[15]-m[11]*m[12]) -
    e*(m[8]*m[14]-m[10]*m[12]) + f*(m[8]*m[13]-m[9]*m[12]);
  return Number.isFinite(determinant) && determinant !== 0;
}

export function validRigidMatrix(m: ArrayLike<number>): boolean {
  if (!finiteMatrix(m) || Math.abs(m[3]) > RIGID_EPSILON || Math.abs(m[7]) > RIGID_EPSILON ||
      Math.abs(m[11]) > RIGID_EPSILON || Math.abs(m[15] - 1) > RIGID_EPSILON) return false;
  for (let a = 0; a < 12; a += 4) {
    for (let b = a; b < 12; b += 4) {
      const dot = m[a]*m[b] + m[a+1]*m[b+1] + m[a+2]*m[b+2];
      if (Math.abs(dot - Number(a === b)) > RIGID_EPSILON) return false;
    }
  }
  const determinant = m[0]*(m[5]*m[10]-m[6]*m[9]) - m[4]*(m[1]*m[10]-m[2]*m[9]) + m[8]*(m[1]*m[6]-m[2]*m[5]);
  return Math.abs(determinant - 1) <= RIGID_EPSILON;
}

export function unitQuaternion(m: ArrayLike<number>): {qx:number;qy:number;qz:number;qw:number} {
  // Choose the largest component first. A trace-only conversion is singular at 180°.
  const trace = m[0]+m[5]+m[10];
  let x: number, y: number, z: number, w: number;
  if (trace > 0) {
    const scale = 2*Math.sqrt(1+trace);
    x=(m[6]-m[9])/scale; y=(m[8]-m[2])/scale; z=(m[1]-m[4])/scale; w=scale/4;
  } else if (m[0]>=m[5]&&m[0]>=m[10]) {
    const scale = 2*Math.sqrt(1+m[0]-m[5]-m[10]);
    x=scale/4; y=(m[4]+m[1])/scale; z=(m[8]+m[2])/scale; w=(m[6]-m[9])/scale;
  } else if (m[5]>=m[10]) {
    const scale = 2*Math.sqrt(1+m[5]-m[0]-m[10]);
    x=(m[4]+m[1])/scale; y=scale/4; z=(m[9]+m[6])/scale; w=(m[8]-m[2])/scale;
  } else {
    const scale = 2*Math.sqrt(1+m[10]-m[0]-m[5]);
    x=(m[8]+m[2])/scale; y=(m[9]+m[6])/scale; z=scale/4; w=(m[1]-m[4])/scale;
  }
  const norm = Math.hypot(x,y,z,w);
  return {qx:x/norm,qy:y/norm,qz:z/norm,qw:w/norm};
}

/** Returns NaN for invalid input, so callers can fail closed. */
export function matrixAngularDistance(a: ArrayLike<number>, b: ArrayLike<number>): number {
  if (!validRigidMatrix(a) || !validRigidMatrix(b)) return NaN;
  return quaternionAngularDistance(unitQuaternion(a),unitQuaternion(b));
}

export function validTrackedTransform(transform: {
  matrix: ArrayLike<number>;
  position: {x:number;y:number;z:number};
  orientation: {x:number;y:number;z:number;w:number};
}): boolean {
  const {matrix:m,position:p,orientation:q}=transform;
  const norm=Math.hypot(q.x,q.y,q.z,q.w);
  return validRigidMatrix(m) && Math.hypot(m[12]-p.x,m[13]-p.y,m[14]-p.z)<=RIGID_EPSILON &&
    Math.abs(norm-1)<=RIGID_EPSILON &&
    quaternionAngularDistance(unitQuaternion(m),{qx:q.x/norm,qy:q.y/norm,qz:q.z/norm,qw:q.w/norm})<=1e-2;
}
