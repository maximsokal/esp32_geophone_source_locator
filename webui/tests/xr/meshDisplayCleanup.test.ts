import { describe, expect, it } from 'vitest';

import { measureSelfIntersections } from '../../src/xr/directionalTsdf';
import { buildDisplayMesh, cleanMeshForDisplay, type DisplayEvidence } from '../../src/xr/meshDisplayCleanup';
import { analyzeMeshTopology } from '../../src/xr/meshRefine';

const VOXEL = 0.05;
const CELL = 0.02;
type Point = [number, number, number];

/** A flat grid of nx x ny cells at height z, counter-clockwise seen from above; `skip` leaves cells out. */
function sheet(nx: number, ny: number, skip: (i: number, j: number) => boolean = () => false, origin: Point = [0, 0, 0]): number[] {
  const out: number[] = [];
  const p = (i: number, j: number): Point => [origin[0] + i * CELL, origin[1] + j * CELL, origin[2]];
  for (let i = 0; i < nx; i += 1) {
    for (let j = 0; j < ny; j += 1) {
      if (!skip(i, j)) out.push(...p(i, j), ...p(i + 1, j), ...p(i + 1, j + 1), ...p(i, j), ...p(i + 1, j + 1), ...p(i, j + 1));
    }
  }
  return out;
}
const block = (i0: number, j0: number, size: number) => (i: number, j: number): boolean => i >= i0 && i < i0 + size && j >= j0 && j < j0 + size;
const NOTHING: DisplayEvidence = { measured: new Float32Array(0), freeAir: new Float32Array(0), freeAirVoxelMeters: 0.18 };
const measuredOn = (points: Point[]): DisplayEvidence => ({ ...NOTHING, measured: Float32Array.from(points.flat()) });
const clean = (soup: number[], evidence: DisplayEvidence = NOTHING) => cleanMeshForDisplay(Float32Array.from(soup), VOXEL, evidence);
const topology = (soup: Float32Array) => analyzeMeshTopology(soup, 1e-6);
const expectSound = (soup: Float32Array): void => {
  expect(topology(soup).nonManifoldEdges).toBe(0);
  expect(topology(soup).orientationConflicts).toBe(0);
  expect(measureSelfIntersections(soup, VOXEL).intersectingPairCount).toBe(0);
};

describe('loose pieces of the drawn mesh', () => {
  const wall = sheet(30, 30);                                                        /* 0.36 m², the largest piece */
  const scrap = sheet(3, 3, () => false, [1, 0, 0]);                                 /* 0.0036 m² */
  const onScrap = (count: number): Point[] => Array.from({ length: count }, (_, k) => [1.005 + 0.008 * k, 0.03, 0.01]);

  it('a small piece the measured points do not carry goes; one with six points within 3 cm stays', () => {
    const dropped = clean([...wall, ...scrap], measuredOn(onScrap(5)));
    expect(dropped.removedIslands).toBe(1);
    expect(dropped.removedIslandTriangles).toBe(18);
    expect(topology(dropped.trianglePositions).components).toBe(1);
    const kept = clean([...wall, ...scrap], measuredOn(onScrap(6)));
    expect(kept.removedIslands).toBe(0);
    expect(topology(kept.trianglePositions).components).toBe(2);
    expect(clean([...wall, ...scrap], measuredOn(onScrap(6).map(([x, y]) => [x, y, 0.05]))).removedIslands, 'points 5 cm off it do not carry it').toBe(1);
  });

  it('a piece of 0.1 m² or more stays without any point, and so does the largest piece however small', () => {
    expect(clean([...wall, ...sheet(16, 16, () => false, [1, 0, 0])]).removedIslands).toBe(0);
    expect(clean(scrap).removedIslands).toBe(0);
  });
});

describe('small holes of the drawn mesh', () => {
  it('a small flat hole is closed with faces turned like the surface; the rim of the sheet stays open', () => {
    const soup = sheet(30, 30, block(10, 10, 3));
    const result = clean(soup);
    expect(result.filledHoles).toBe(1);
    expect(topology(result.trianglePositions).boundaryEdges).toBe(120);
    expectSound(result.trianglePositions);
  });

  it('two holes that touch at one corner are both closed', () => {
    const result = clean(sheet(30, 30, (i, j) => (i === 10 && j === 10) || (i === 11 && j === 11)));
    expect(result.filledHoles).toBe(2);
    expect(topology(result.trianglePositions).boundaryEdges).toBe(120);
    expectSound(result.trianglePositions);
  });

  it('a hole too large for the limits stays open (a real gap is not covered)', () => {
    const result = clean(sheet(40, 40, block(10, 10, 10)));
    expect(result.filledHoles).toBe(0);
    expect(result.refusedHoles.size).toBeGreaterThanOrEqual(1);
    expect(topology(result.trianglePositions).boundaryEdges).toBe(160 + 40);
  });

  it('a hole that free air was measured through stays open; free air well off its plane does not matter', () => {
    const soup = sheet(30, 30, block(10, 10, 3));
    const centre: Point = [11.5 * CELL, 11.5 * CELL, 0];
    const through = clean(soup, { ...NOTHING, freeAir: Float32Array.from([centre[0], centre[1], 0.04]) });
    expect(through.filledHoles).toBe(0);
    expect(through.refusedHoles.freeAir).toBe(1);
    expect(clean(soup, { ...NOTHING, freeAir: Float32Array.from([centre[0], centre[1], 0.2]) }).filledHoles).toBe(1);
  });

  it('a cap that would cross another surface is refused', () => {
    const soup = sheet(30, 30, block(10, 10, 3));
    const x = 11.4 * CELL, y = 11.6 * CELL;
    const blade = [x, y - 0.012, -0.02, x, y + 0.012, -0.02, x + 0.001, y, 0.02];    /* a face standing through the hole */
    const points: Point[] = Array.from({ length: 6 }, (_, k) => [x, y, -0.015 + 0.006 * k]);
    const result = clean([...soup, ...blade], measuredOn(points));
    expect(result.removedIslands, 'the measured points carry it').toBe(0);
    expect(result.filledHoles).toBe(0);
    expect(result.refusedHoles.defect).toBe(1);
  });

  it('the rim of a small patch is not a hole: it is not covered by a second layer', () => {
    /* a hexagon with six rim edges of 7 cm, split inside into 66 triangles: few edges, short, flat, well filled -- only the way the walk turns tells it from a hole */
    const rim: Point[] = Array.from({ length: 6 }, (_, k) => [0.07 * Math.cos((k * Math.PI) / 3), 0.07 * Math.sin((k * Math.PI) / 3), 0]);
    const triangles: Point[][] = rim.map((corner, k) => [[0, 0, 0], corner, rim[(k + 1) % 6]]);
    for (let split = 0; split < 30; split += 1) {
      const [a, b, c] = triangles.shift()!;
      const middle: Point = [(a[0] + b[0] + c[0]) / 3, (a[1] + b[1] + c[1]) / 3, 0];
      triangles.push([a, b, middle], [b, c, middle], [c, a, middle]);
    }
    const result = clean([...sheet(30, 30, () => false, [1, 0, 0]), ...triangles.flat(2)], measuredOn(Array.from({ length: 6 }, (_, k): Point => [0.005 * k, 0, 0])));
    expect(result.filledHoles).toBe(0);
    expect(result.refusedHoles.rim).toBe(1);
  });

  it('leaves the reconstruction it was given untouched, and returns it as it is when there is nothing to do', () => {
    const input = Float32Array.from([...sheet(30, 30, block(10, 10, 3)), ...sheet(3, 3, () => false, [1, 0, 0])]);
    const before = input.slice();
    expect(cleanMeshForDisplay(input, VOXEL, NOTHING).filledHoles).toBe(1);
    expect(input).toEqual(before);
    const whole = Float32Array.from(sheet(30, 30));
    expect(cleanMeshForDisplay(whole, VOXEL, NOTHING).trianglePositions).toBe(whole);
  });

  it('the drawn copy is cleaned and then thinned, with no new defect', async () => {
    const input = Float32Array.from([...sheet(30, 30, block(10, 10, 3)), ...sheet(3, 3, () => false, [1, 0, 0])]);
    const drawn = await buildDisplayMesh(input, VOXEL, NOTHING);
    expect(drawn.simplified).toBe(true);
    expect(drawn.removedIslands).toBe(1);
    expect(drawn.filledHoles).toBe(1);
    expect(drawn.trianglePositions.length).toBeLessThan(input.length / 2);
    expectSound(drawn.trianglePositions);
  });
});
