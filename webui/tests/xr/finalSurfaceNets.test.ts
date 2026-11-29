import { describe, expect, it } from 'vitest';

import { buildDirectionalTsdfMesh, measureSelfIntersections } from '../../src/xr/directionalTsdf';
import { buildFinalSurfaceNetsMesh, deepInFreeAir, extractSignedSurfaceNets, surfelsOnAcceptedSurface } from '../../src/xr/finalSurfaceNets';
import { analyzeMeshTopology } from '../../src/xr/meshRefine';
import { DEFAULT_RECONSTRUCTION_METHOD, readReconstructionMethod, writeReconstructionMethod } from '../../src/xr/reconstructionMethodSetting';
import type { SparseTsdfInput } from '../../src/xr/sparseTsdf';

interface Surfel { p: [number, number, number]; n: [number, number, number] }

function input(surfels: readonly Surfel[], freeAir: number[] = []): SparseTsdfInput {
  return {
    positions: Float32Array.from(surfels.flatMap((s) => s.p)),
    normals: Float32Array.from(surfels.flatMap((s) => s.n)),
    confidence: new Float32Array(surfels.length).fill(0.92),
    voxelSizeMeters: 0.048,
    freeSpacePositions: Float32Array.from(freeAir),
    freeSpaceVoxelSizeMeters: 0.18,
    maxTriangles: 60000,
  };
}

/** A grid of surfels 4 cm apart on the plane z = height over [0, width] x [0, depth], facing up unless told otherwise. */
function floor(width: number, depth: number, height = 0, facing = 1, skip: (x: number, y: number) => boolean = () => false, originX = 0): Surfel[] {
  const out: Surfel[] = [];
  for (let i = 0; i * 0.04 <= width + 1e-9; i += 1) {
    for (let j = 0; j * 0.04 <= depth + 1e-9; j += 1) {
      const x = originX + i * 0.04, y = j * 0.04;
      if (!skip(x, y)) out.push({ p: [x, y, height], n: [0, 0, facing] });
    }
  }
  return out;
}

interface Face { corners: number[][]; centre: number[]; normal: number[]; area: number }

function faces(soup: Float32Array): Face[] {
  const out: Face[] = [];
  for (let o = 0; o + 8 < soup.length; o += 9) {
    const corners = [0, 1, 2].map((c) => [soup[o + c * 3], soup[o + c * 3 + 1], soup[o + c * 3 + 2]]);
    const [a, b, c] = corners;
    const u = b.map((value, k) => value - a[k]), v = c.map((value, k) => value - a[k]);
    const n = [u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]];
    const length = Math.hypot(n[0], n[1], n[2]);
    out.push({ corners, centre: [0, 1, 2].map((k) => (a[k] + b[k] + c[k]) / 3), normal: n.map((value) => value / (length || 1)), area: length / 2 });
  }
  return out;
}

const area = (list: readonly Face[]): number => list.reduce((sum, face) => sum + face.area, 0);

function expectSound(soup: Float32Array): void {
  const topology = analyzeMeshTopology(soup, 1e-6);
  expect(topology.nonManifoldEdges, 'non-manifold edges').toBe(0);
  expect(topology.orientationConflicts, 'orientation conflicts').toBe(0);
  expect(measureSelfIntersections(soup, 0.1).intersectingPairCount, 'crossing faces').toBe(0);
}

describe('low-poly final reconstruction (signed Surface Nets)', () => {
  it('turns a measured plane into one open sheet on the plane, facing the side it was seen from', async () => {
    const mesh = await buildFinalSurfaceNetsMesh(input(floor(1.2, 1.2)));
    const list = faces(mesh.trianglePositions);
    expect(mesh.reconstructionMethod).toBe('surface-nets');
    expect(mesh.triangleCount).toBeGreaterThan(1);
    for (const face of list) {
      expect(face.normal[2]).toBeGreaterThan(0.99);                              /* no back side under a one-sided plane */
      for (const corner of face.corners) expect(Math.abs(corner[2])).toBeLessThan(0.005);
    }
    expect(area(list)).toBeGreaterThan(1.2);                                     /* 1.44 m2 measured */
    expect(area(list)).toBeLessThan(1.44 * 1.15);                                /* ...and no second layer or apron */
    expect(analyzeMeshTopology(mesh.trianglePositions, 1e-6).boundaryEdges).toBeGreaterThan(0);
    expect(mesh.meshTopologyComponentCount).toBe(1);
    expectSound(mesh.trianglePositions);
  });

  it('merges a flat area into far fewer triangles than the lattice and than the TSDF', async () => {
    const source = input(floor(1.6, 1.6));
    const mesh = await buildFinalSurfaceNetsMesh(source);
    expect(mesh.simplifierUnavailable).toBeUndefined();
    expect(mesh.triangleCount).toBeLessThan(mesh.rawTriangleCount / 2);
    expect(mesh.triangleCount * 5).toBeLessThan(buildDirectionalTsdfMesh(input(floor(1.6, 1.6))).triangleCount);
  });

  it('keeps the edge of a surface flat when free air was seen past and below it (the TSDF turns those normals and curls)', async () => {
    /* free cells seen past the edge x = 1.0, level with and below the floor; free cells above the floor start 0.27 up */
    const freeAir: number[] = [];
    for (let y = 0.09; y < 1.0; y += 0.18) {
      for (const x of [1.17, 1.35]) for (const z of [-0.09, -0.27]) freeAir.push(x, y, z);
      for (let x = 0.09; x < 1.0; x += 0.18) freeAir.push(x, y, 0.27);
    }
    const bent = (soup: Float32Array): number => area(faces(soup).filter((face) => Math.abs(face.normal[2]) < 0.9 ||
      face.corners.some((corner) => Math.abs(corner[2]) > 0.025)));
    const before = buildDirectionalTsdfMesh(input(floor(1.0, 1.0), freeAir));
    expect(bent(before.trianglePositions), 'the TSDF bends this edge').toBeGreaterThan(0.01);
    const after = await buildFinalSurfaceNetsMesh(input(floor(1.0, 1.0), freeAir));
    expect(after.triangleCount).toBeGreaterThan(1);
    expect(bent(after.trianglePositions)).toBe(0);
    expect(Math.max(...faces(after.trianglePositions).flatMap((face) => face.corners.map((corner) => corner[0])))).toBeLessThan(1.11);
    expectSound(after.trianglePositions);
  });

  it('leaves a hole open and does not bridge two separate surfaces', async () => {
    const holed = await buildFinalSurfaceNetsMesh(input(floor(1.6, 1.6, 0, 1, (x, y) => x > 0.55 && x < 1.05 && y > 0.55 && y < 1.05)));
    const inHole = faces(holed.trianglePositions).filter((face) => face.centre[0] > 0.63 && face.centre[0] < 0.97 && face.centre[1] > 0.63 && face.centre[1] < 0.97);
    expect(inHole).toHaveLength(0);
    expectSound(holed.trianglePositions);

    const apart = await buildFinalSurfaceNetsMesh(input([...floor(0.8, 0.8), ...floor(0.8, 0.8, 0, 1, () => false, 1.2)]));
    expect(faces(apart.trianglePositions).filter((face) => face.centre[0] > 0.91 && face.centre[0] < 1.09)).toHaveLength(0);
    expect(apart.meshTopologyComponentCount).toBe(2);
  });

  /* 0.01/-0.01: the sides lie in neighbouring lattice cells; 0.05/0.03: both cross the same cubes, which then hold a vertex for each */
  it.each([[0.01, -0.01], [0.05, 0.03]])('keeps both sides of a thin board measured from both sides (z = %s and %s)', async (up, down) => {
    const surfels = [...floor(1.2, 1.2, up, 1), ...floor(1.2, 1.2, down, -1)];
    expect(extractSignedSurfaceNets(input(surfels), surfels.map((_, i) => i)).droppedCrossing, 'the sides are built apart, not repaired apart').toBe(0);
    const mesh = await buildFinalSurfaceNetsMesh(input(surfels));
    const list = faces(mesh.trianglePositions);
    const top = list.filter((face) => face.normal[2] > 0.99), bottom = list.filter((face) => face.normal[2] < -0.99);
    expect(top.length + bottom.length).toBe(list.length);
    expect(area(top)).toBeGreaterThan(1.1);
    expect(area(bottom)).toBeGreaterThan(1.1);
    for (const face of top) expect(face.centre[2]).toBeCloseTo(up, 3);
    for (const face of bottom) expect(face.centre[2]).toBeCloseTo(down, 3);
    expectSound(mesh.trianglePositions);
  });

  it('makes one sheet, not two, of a single surface whose normals have mixed signs', async () => {
    const mixed = floor(1.2, 1.2).map((surfel, index): Surfel => (index % 3 === 0 ? { p: surfel.p, n: [0, 0, -1] } : surfel));
    const all = mixed.map((_, i) => i);
    const merged = extractSignedSurfaceNets(input(mixed), all);
    expect(merged.droppedCrossing, 'no second sheet had to be cut away').toBe(0);
    /* all but a few faces at the rim, where the reversed surfels happen to outweigh the rest at a node */
    expect(merged.triangles.length).toBeGreaterThan(extractSignedSurfaceNets(input(floor(1.2, 1.2)), all).triangles.length * 0.97);
    const mesh = await buildFinalSurfaceNetsMesh(input(mixed));
    const list = faces(mesh.trianglePositions);
    expect(area(list)).toBeGreaterThan(1.2);
    expect(area(list)).toBeLessThan(1.44 * 1.15);
    expectSound(mesh.trianglePositions);
  });

  it('does not let free air turn a surface: a floor with free cells only under it still faces the side it was seen from', async () => {
    const freeAir: number[] = [];
    for (let x = 0.09; x < 1.3; x += 0.18) for (let y = 0.09; y < 1.3; y += 0.18) freeAir.push(x, y, -0.09);
    const mesh = await buildFinalSurfaceNetsMesh(input(floor(1.2, 1.2), freeAir));
    const list = faces(mesh.trianglePositions);
    expect(area(list)).toBeGreaterThan(1.2);
    for (const face of list) expect(face.normal[2]).toBeGreaterThan(0.99);
  });

  it('draws no face deep in measured free air', () => {
    const freeAir: number[] = [];
    for (let x = 0.09; x < 1.3; x += 0.18) for (let y = 0.09; y < 1.3; y += 0.18) for (const z of [-0.27, -0.09, 0.09, 0.27]) freeAir.push(x, y, z);
    const source = input(floor(1.2, 1.2), freeAir);
    const all = source.confidence.map((_, index) => index);
    const seen = extractSignedSurfaceNets(input(floor(1.2, 1.2)), Array.from(all, (_, i) => i));
    const vetoed = extractSignedSurfaceNets(source, Array.from(all, (_, i) => i));
    const deep = deepInFreeAir(source.freeSpacePositions, 0.18);
    expect(faces(seen.triangles).filter((face) => deep(face.centre)).length, 'the fixture puts faces into deep free air').toBeGreaterThan(20);
    expect(faces(vetoed.triangles).filter((face) => deep(face.centre))).toHaveLength(0);
    expect(vetoed.droppedFreeAir).toBeGreaterThan(0);
    expect(vetoed.triangles.length).toBeLessThan(seen.triangles.length);
  });

  it('lies on a lattice anchored in the world: surface added elsewhere moves nothing', () => {
    const first = floor(0.8, 0.8);
    const extended = [...first, ...floor(0.8, 0.8, 0.5, 1, () => false, -2.03)];
    const triangles = (soup: Float32Array) => new Set(faces(soup).map((face) => face.corners.map((c) => c.map((v) => v.toFixed(5)).join(',')).sort().join('|')));
    const before = triangles(extractSignedSurfaceNets(input(first), first.map((_, i) => i)).triangles);
    const after = triangles(extractSignedSurfaceNets(input(extended), extended.map((_, i) => i)).triangles);
    expect(before.size).toBeGreaterThan(50);
    for (const triangle of before) expect(after.has(triangle)).toBe(true);
  });

  it('stays manifold and free of crossings on noisy curved and touching geometry', () => {
    let state = 7;
    const random = (): number => { state = (Math.imul(state, 1664525) + 1013904223) >>> 0; return state / 4294967296 - 0.5; };
    for (let round = 0; round < 6; round += 1) {
      const surfels: Surfel[] = [];
      for (let i = 0; i < 700; i += 1) {                                           /* a rough sphere */
        const z = 2 * random(), angle = 2 * Math.PI * random(), ring = Math.sqrt(1 - z * z);
        const n: [number, number, number] = [ring * Math.cos(angle), ring * Math.sin(angle), z];
        surfels.push({ p: [n[0] * 0.35 + 0.02 * random(), n[1] * 0.35 + 0.02 * random(), n[2] * 0.35 + 0.02 * random()], n });
      }
      surfels.push(...floor(0.7, 0.7, -0.36 + 0.015 * round, 1, () => false, -0.35));   /* a floor passing through or just under it */
      const result = extractSignedSurfaceNets(input(surfels), surfels.map((_, i) => i), 0.08 + 0.02 * (round % 3));
      expect(result.triangles.length).toBeGreaterThan(900);
      expectSound(result.triangles);
    }
  });

  it('lets a set-aside surfel shape the surface only when it lies on an accepted one', () => {
    const surfels: Surfel[] = [
      { p: [0, 0, 0], n: [0, 0, 1] },                                              /* 0 accepted */
      { p: [0.2, 0, 0.015], n: [0, 0, 1] },                                        /* 1 on its plane */
      { p: [0.2, 0, 0.03], n: [0, 0, 1] },                                         /* 2 off the plane */
      { p: [0.2, 0, 0], n: [1, 0, 0] },                                            /* 3 turned away */
      { p: [0.2, 0, 0], n: [0, 0, -1] },                                           /* 4 facing the other way */
      { p: [0.27, 0, 0], n: [0, 0, 1] },                                           /* 5 out of reach, although next to surfel 1 */
    ];
    expect(surfelsOnAcceptedSurface(input(surfels), [0], [1, 2, 3, 4, 5])).toEqual([1]);
  });

  it('builds nothing from nothing or from a dense tiny island', async () => {
    expect((await buildFinalSurfaceNetsMesh(input([]))).triangleCount).toBe(0);
    const island = floor(1.2, 1.2).slice(0, 100).map((surfel, i): Surfel => ({ p: [(i % 10) * 0.006, Math.floor(i / 10) * 0.006, 0], n: surfel.n }));
    expect((await buildFinalSurfaceNetsMesh(input(island))).triangleCount).toBe(0);
  });

  it('keeps the stored choice, and shows the default until a valid one is stored', () => {
    const stored = new Map<string, string>();
    const storage = { getItem: (key: string) => stored.get(key) ?? null, setItem: (key: string, value: string) => { stored.set(key, value); } };
    expect(DEFAULT_RECONSTRUCTION_METHOD).toBe('surface-nets');
    expect(readReconstructionMethod(storage)).toBe(DEFAULT_RECONSTRUCTION_METHOD);
    for (const method of ['surface-nets', 'tsdf'] as const) {
      writeReconstructionMethod(method, storage);
      expect(readReconstructionMethod(storage)).toBe(method);
    }
    stored.set('geolocator.finalMesh', 'something else');
    expect(readReconstructionMethod(storage)).toBe(DEFAULT_RECONSTRUCTION_METHOD);
    expect(readReconstructionMethod({ getItem: () => { throw new Error('blocked'); } })).toBe(DEFAULT_RECONSTRUCTION_METHOD);
  });
});
