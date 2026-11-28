import { describe, expect, it } from 'vitest';

import { checkContinuationPlanes } from '../../src/xr/continuationPlaneCheck';

type Part = 'floor' | 'wallX' | 'wallY';
interface Cloud { positions: Float32Array; normals: Float32Array }

/* a corner of a room, sampled irregularly with about `spacing` between points and 2 mm of noise; a different `session` samples other points of it */
function corner(parts: readonly Part[], session: number, spacing = 0.05): Cloud {
  let state = (session * 2654435761 + 11) >>> 0;
  const next = (): number => { state = (Math.imul(state, 1664525) + 1013904223) >>> 0; return state / 4294967296; };
  const positions: number[] = [], normals: number[] = [];
  for (const part of parts) {
    for (let u = 0; u < 1.6; u += spacing) for (let v = 0; v < 1.2; v += spacing) {
      const a = u + next() * spacing, b = v + next() * spacing, n = (next() - 0.5) * 0.004;
      if (part === 'floor') { positions.push(a, b, n); normals.push(0, 0, 1); }
      if (part === 'wallX') { positions.push(n, a, b); normals.push(1, 0, 0); }
      if (part === 'wallY') { positions.push(a, n, b); normals.push(0, 1, 0); }
    }
  }
  return { positions: Float32Array.from(positions), normals: Float32Array.from(normals) };
}

const ALL: readonly Part[] = ['floor', 'wallX', 'wallY'];
const pose = (dx = 0, dy = 0, dz = 0, yaw = 0) => ({ yaw, tx: dx, ty: dy, tz: dz });

describe('plane confirmation of a continuation pose', () => {
  it.each([
    ['the right pose', pose(), true],
    ['3 mm off every way, as a good tag alignment is', pose(0.003, -0.003, 0.003), true],
    ['3 cm off along x', pose(0.03), false],
    ['3 cm off along y', pose(0, 0.03), false],
    ['3 cm off in height', pose(0, 0, 0.03), false],
    ['turned by 5 degrees', pose(0, 0, 0, 0.087), false],
  ] as const)('a corner with two walls: %s', (_, transform, confirmed) => {
    expect(checkContinuationPlanes(corner(ALL, 1), corner(ALL, 2), transform).confirmed).toBe(confirmed);
  });

  it.each([
    ['a floor alone says nothing about a slide along it', ['floor'] as Part[]],
    ['a floor and one wall say nothing about a slide along the wall', ['floor', 'wallX'] as Part[]],
    ['two walls say nothing about the height', ['wallX', 'wallY'] as Part[]],
  ])('%s, however well the points fit', (_, parts) => {
    const result = checkContinuationPlanes(corner(parts, 1), corner(parts, 2), pose());
    expect(result.confirmed).toBe(false);
    expect(Object.values({ a: result.horizontal, b: result.wallA, c: result.wallB }).some((direction) => direction.p75Meters === null)).toBe(true);
  });

  it('judges each direction apart: a wrong slide along one wall is not outvoted by thousands of floor points', () => {
    const saved = corner(ALL, 1, 0.025), seen = corner(ALL, 2, 0.025);
    const result = checkContinuationPlanes(saved, seen, pose(0.04));
    expect(result.horizontal.p75Meters).toBeLessThan(0.005);
    expect(Math.max(result.wallA.p75Meters!, result.wallB.p75Meters!)).toBeGreaterThan(0.03);
    expect(result.confirmed).toBe(false);
  });

  it('does not depend on the sign of the normals, nor on how the walls are turned in the saved frame', () => {
    const yaw = 0.61;
    const turn = (cloud: Cloud, sign: number): Cloud => {
      const rotate = (values: Float32Array, factor: number): Float32Array => {
        const out = new Float32Array(values.length);
        for (let i = 0; i < values.length; i += 3) {
          out[i] = factor * (Math.cos(yaw) * values[i] - Math.sin(yaw) * values[i + 1]);
          out[i + 1] = factor * (Math.sin(yaw) * values[i] + Math.cos(yaw) * values[i + 1]);
          out[i + 2] = factor * values[i + 2];
        }
        return out;
      };
      return { positions: rotate(cloud.positions, 1), normals: rotate(cloud.normals, sign) };
    };
    const result = checkContinuationPlanes(turn(corner(ALL, 1), 1), turn(corner(ALL, 2), -1), pose());
    expect(result.confirmed).toBe(true);
    expect(result.wallA.pairs).toBeGreaterThan(300);
    expect(result.wallB.pairs).toBeGreaterThan(300);
  });
});
