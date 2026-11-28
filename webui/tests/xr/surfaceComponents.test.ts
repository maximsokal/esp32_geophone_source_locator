import { describe, expect, it } from 'vitest';

import { MESH_MIN_POINTS, analyzeSurfaceComponents } from '../../src/xr/surfaceComponents';

interface Cloud {
  positions: number[];
  normals: number[];
  confidence: number[];
}

function cloud(): Cloud { return { positions: [], normals: [], confidence: [] }; }

function addPoint(
  target: Cloud,
  point: readonly [number, number, number],
  normal: readonly [number, number, number] = [0, 0, 1],
): void {
  target.positions.push(...point);
  target.normals.push(...normal);
  target.confidence.push(0.92);
}

function addGrid(
  target: Cloud,
  origin: readonly [number, number, number],
  width: number,
  height: number,
  spacing: number,
  normal: readonly [number, number, number] = [0, 0, 1],
): void {
  for (let y = 0; y < height; y += 1) {
    for (let x = 0; x < width; x += 1) {
      target.positions.push(origin[0] + x * spacing, origin[1] + y * spacing, origin[2]);
      target.normals.push(...normal);
      target.confidence.push(0.92);
    }
  }
}

function addCluster(
  target: Cloud,
  x: number,
  normal: readonly [number, number, number] = [0, 0, 1],
): void {
  for (const [dy, dz] of [[0, 0], [0.008, 0], [0, 0.008], [0.008, 0.008]] as const) {
    target.positions.push(x, 0.010 + dy, 0.010 + dz);
    target.normals.push(...normal);
    target.confidence.push(0.92);
  }
}

function addFamily(
  target: Cloud,
  count: number,
  normal: readonly [number, number, number],
  offset: number,
): void {
  for (let index = 0; index < count; index += 1) {
    target.positions.push(
      0.004 + ((index + offset) % 3) * 0.006,
      0.004 + (Math.floor((index + offset) / 3) % 3) * 0.006,
      0.004 + (Math.floor((index + offset) / 9) % 2) * 0.006,
    );
    target.normals.push(...normal);
    target.confidence.push(0.92);
  }
}

function analyze(source: Cloud) {
  return analyzeSurfaceComponents({
    positions: Float32Array.from(source.positions),
    normals: Float32Array.from(source.normals),
    confidence: Float32Array.from(source.confidence),
    voxelSizeMeters: 0.04,
  });
}

describe('bounded spatial surface components', () => {
  it('rejects a dense but physically tiny patch from mesh eligibility', () => {
    const source = cloud();
    addGrid(source, [0, 0, 0], 7, 7, 0.01);
    const result = analyze(source);
    expect(result.acceptedPointCount).toBe(49);
    expect(result.componentCount).toBe(1);
    expect(result.bestMeshComponent).not.toBeNull();
    expect(result.bestMeshComponent!.majorExtentMeters).toBeLessThan(0.10);
    expect(result.bestMeshComponent!.meshReadiness).toBeLessThan(1);
    expect(result.eligiblePointCount).toBe(0);
  });

  it('uses the same sixty-point boundary as the certified TSDF handoff', () => {
    expect(MESH_MIN_POINTS).toBe(60);
    const below = cloud();
    addGrid(below, [0, 0, 0], 10, 6, 0.04);
    below.positions.splice(-3, 3);
    below.normals.splice(-3, 3);
    below.confidence.splice(-1, 1);
    const belowResult = analyze(below);
    expect(belowResult.bestMeshComponent?.pointCount).toBe(59);
    expect(belowResult.eligibleComponentCount).toBe(0);
    expect(belowResult.bestMeshComponent?.meshReadiness).toBeLessThan(1);

    const atGate = cloud();
    addGrid(atGate, [0, 0, 0], 10, 6, 0.04);
    const atGateResult = analyze(atGate);
    expect(atGateResult.bestMeshComponent?.pointCount).toBe(60);
    expect(atGateResult.eligibleComponentCount).toBe(1);
    expect(atGateResult.bestMeshComponent?.meshReadiness).toBe(1);
  });

  it('accepts a sufficiently large, dense two-dimensional measured surface', () => {
    const source = cloud();
    addGrid(source, [0, 0, 0], 9, 9, 0.04);
    const result = analyze(source);
    expect(result.componentCount).toBe(1);
    expect(result.eligibleComponentCount).toBe(1);
    expect(result.eligiblePointCount).toBe(81);
    expect(result.bestMeshComponent!.majorExtentMeters).toBeGreaterThan(0.20);
    expect(result.bestMeshComponent!.minorExtentMeters).toBeGreaterThan(0.20);
    expect(result.bestMeshComponent!.meshReadiness).toBe(1);
  });

  it('does not combine disconnected tiny islands merely to satisfy a global point count', () => {
    const source = cloud();
    addGrid(source, [-0.5, 0, 0], 6, 6, 0.012);
    addGrid(source, [0.5, 0, 0], 6, 6, 0.012);
    const result = analyze(source);
    expect(result.acceptedPointCount).toBe(72);
    expect(result.componentCount).toBe(2);
    expect(result.eligibleComponentCount).toBe(0);
    expect(result.eligiblePointCount).toBe(0);
  });

  it('does not bridge same-normal supports merely because their hash cells are adjacent', () => {
    const source = cloud();
    // With voxel=4 cm the connection cell is 6 cm. x=1 mm and x=119 mm land
    // in cells 0 and 1, so the old cell-only BFS incorrectly joined them even
    // though almost 12 cm of unmeasured space separates their actual supports.
    addCluster(source, 0.001);
    addCluster(source, 0.119);
    const result = analyze(source);
    expect(result.connectionCellSizeMeters).toBeCloseTo(0.06);
    expect(result.acceptedPointCount).toBe(8);
    expect(result.componentCount).toBe(2);
    expect(result.components.map((component) => component.pointCount).sort((a, b) => a - b)).toEqual([4, 4]);
  });

  it('rejects an AABB-and-centroid false bridge when no actual surfel pair is within the metric link radius', () => {
    const source = cloud();
    // Both same-normal families occupy adjacent 6-cm hash cells. Their AABBs have
    // only a 2-mm x gap and overlap on y/z, and their centroids are only ~8.4 cm
    // apart, so the former broad-phase-only link accepted them. Yet the nearest
    // measured pair is ~8.2 cm apart, above the 7-cm physical support gate.
    for (const point of [
      [0.059, 0.001, 0.001],
      [0.001, 0.059, 0.001],
      [0.001, 0.001, 0.059],
      [0.061, 0.059, 0.059],
      [0.119, 0.001, 0.059],
      [0.119, 0.059, 0.001],
    ] as const) addPoint(source, point);

    const result = analyze(source);
    expect(result.connectionCellSizeMeters).toBeCloseTo(0.06);
    expect(result.acceptedPointCount).toBe(6);
    expect(result.componentCount).toBe(2);
    expect(result.components.map((component) => component.pointCount).sort((a, b) => a - b)).toEqual([3, 3]);
  });

  it('still connects dense measured support across a hash boundary when nodes exceed the bounded exact-sample cap', () => {
    const source = cloud();
    // Twelve points per node exercise the <=8 representative support check. The
    // two measured strips are genuinely only 1 cm apart across x=6 cm and should
    // remain one physical component despite bounded exact checking.
    for (let index = 0; index < 12; index += 1) {
      const y = 0.003 + (index % 6) * 0.009;
      const z = 0.003 + Math.floor(index / 6) * 0.018;
      addPoint(source, [0.055, y, z]);
      addPoint(source, [0.065, y, z]);
    }
    const result = analyze(source);
    expect(result.acceptedPointCount).toBe(24);
    expect(result.componentCount).toBe(1);
    expect(result.components[0].pointCount).toBe(24);
  });

  it('still connects physically close support across a hash-cell boundary', () => {
    const source = cloud();
    addCluster(source, 0.055);
    addCluster(source, 0.065);
    const result = analyze(source);
    expect(result.acceptedPointCount).toBe(8);
    expect(result.componentCount).toBe(1);
    expect(result.components[0].pointCount).toBe(8);
  });

  it('keeps orthogonal surface families disconnected even when they share spatial cells', () => {
    const source = cloud();
    addGrid(source, [0, 0, 0], 8, 8, 0.04, [0, 0, 1]);
    for (let z = 0; z < 8; z += 1) {
      for (let x = 0; x < 8; x += 1) {
        source.positions.push(x * 0.04, 0, z * 0.04);
        source.normals.push(0, 1, 0);
        source.confidence.push(0.92);
      }
    }
    const result = analyze(source);
    expect(result.componentCount).toBeGreaterThanOrEqual(2);
    expect(result.eligibleComponentCount).toBeGreaterThanOrEqual(2);
  });

  it('keeps the three strongest normal families in a crowded voxel independent of arrival order', () => {
    const first = cloud();
    addFamily(first, 10, [1, 0, 0], 0);
    addFamily(first, 8, [0, 1, 0], 20);
    addFamily(first, 6, [0, 0, 1], 40);
    addFamily(first, 4, [0.577350269, 0.577350269, 0.577350269], 60);

    const reversed = cloud();
    addFamily(reversed, 4, [0.577350269, 0.577350269, 0.577350269], 60);
    addFamily(reversed, 6, [0, 0, 1], 40);
    addFamily(reversed, 8, [0, 1, 0], 20);
    addFamily(reversed, 10, [1, 0, 0], 0);

    const a = analyze(first);
    const b = analyze(reversed);
    expect(a.acceptedPointCount).toBe(24);
    expect(b.acceptedPointCount).toBe(24);
    expect(a.components.map((component) => component.pointCount).sort((x, y) => y - x)).toEqual([10, 8, 6]);
    expect(b.components.map((component) => component.pointCount).sort((x, y) => y - x)).toEqual([10, 8, 6]);
  });

  it('respects a coverage-ready mask before component growth', () => {
    const source = cloud();
    addGrid(source, [0, 0, 0], 9, 9, 0.04);
    const ready = new Uint8Array(source.confidence.length);
    ready.fill(1, 0, 12);
    const result = analyzeSurfaceComponents({
      positions: Float32Array.from(source.positions),
      normals: Float32Array.from(source.normals),
      confidence: Float32Array.from(source.confidence),
      readyMask: ready,
      voxelSizeMeters: 0.04,
    });
    expect(result.acceptedPointCount).toBe(12);
    expect(result.eligibleComponentCount).toBe(0);
  });

  it('does not let a sparse connected tail inflate a tiny patch into a mesh-sized component', () => {
    const source = cloud();
    addGrid(source, [0, 0, 0], 7, 7, 0.01);
    // The first tail surfel can share/attach to a supported boundary node, but
    // subsequent one-point nodes are leaves and cannot relay component growth.
    for (const x of [0.10, 0.15, 0.20, 0.25]) {
      source.positions.push(x, 0.03, 0);
      source.normals.push(0, 0, 1);
      source.confidence.push(0.92);
    }
    const result = analyze(source);
    expect(result.componentCount).toBeGreaterThan(1);
    expect(result.largestComponent!.pointCount).toBeLessThan(53);
    expect(result.bestMeshComponent!.majorExtentMeters).toBeLessThan(0.12);
    expect(result.bestMeshComponent!.meshEligible).toBe(false);
    expect(result.eligiblePointCount).toBe(0);
  });
});
/*
 * Phone density (2026-11-28 scan: nearest neighbour p50 46 mm, p90 65 mm at a 40 mm voxel): a 60 mm lattice jittered by up to 18 mm gives p50 47 mm,
 * p90 60 mm; plus 8 mm of position noise and about 10 degrees of normal noise. Surfaces have KNOWN extents, so a false connection is a component holding samples of both.
 */
interface Rectangle { x: [number, number]; y: [number, number]; z: number }
function phoneCloud(surfaces: readonly Rectangle[], seed: number, spacing = 0.06): Cloud & { owner: number[] } {
  let state = seed;
  const random = (): number => { state = (Math.imul(state, 1664525) + 1013904223) >>> 0; return state / 4294967296; };
  const gauss = (): number => Math.sqrt(-2 * Math.log(Math.max(1e-9, random()))) * Math.cos(2 * Math.PI * random());
  const out = { ...cloud(), owner: [] as number[] };
  surfaces.forEach((surface, id) => {
    for (let x = surface.x[0]; x <= surface.x[1] + 1e-9; x += spacing) for (let y = surface.y[0]; y <= surface.y[1] + 1e-9; y += spacing) {
      out.positions.push(x + (random() - 0.5) * spacing * 0.6, y + (random() - 0.5) * spacing * 0.6, surface.z + gauss() * 0.008);
      const normal = [gauss() * 0.17, gauss() * 0.17, 1]; const length = Math.hypot(...normal);
      out.normals.push(normal[0] / length, normal[1] / length, normal[2] / length);
      out.confidence.push(0.65 + random() * 0.3); out.owner.push(id);
    }
  });
  return out;
}
const analyse = (target: Cloud, adaptiveLinks?: { freeSpacePositions?: number[]; freeSpaceVoxelSizeMeters?: number }) =>
  analyzeSurfaceComponents({ positions: target.positions, normals: target.normals, confidence: target.confidence, voxelSizeMeters: 0.04, adaptiveLinks });
/** components that hold at least five samples of each of two surfaces */
function mixed(analysis: ReturnType<typeof analyzeSurfaceComponents>, owner: readonly number[]): number {
  const counts = new Map<number, Map<number, number>>();
  owner.forEach((surface, point) => {
    const component = analysis.componentIdByPoint![point];
    if (component < 0) return;
    const bySurface = counts.get(component) ?? new Map<number, number>();
    counts.set(component, bySurface.set(surface, (bySurface.get(surface) ?? 0) + 1));
  });
  return [...counts.values()].filter((bySurface) => [...bySurface.values()].filter((n) => n >= 5).length > 1).length;
}

describe('adaptive links at phone density (the reconstruction path)', () => {
  const wall: Rectangle = { x: [-0.6, 0.6], y: [-0.4, 0.4], z: 0 };

  it('one wall sampled like the phone scan is one surface; the fixed rule alone cuts it into pieces', () => {
    for (const seed of [11, 12, 13]) {
      const sampled = phoneCloud([wall], seed);
      const fixed = analyse(sampled);
      const adaptive = analyse(sampled, {});
      expect(fixed.componentCount, 'the fragmentation this addresses').toBeGreaterThan(20);
      expect(adaptive.largestComponent!.pointCount).toBeGreaterThan(0.95 * sampled.owner.length);
      expect(adaptive.eligiblePointCount).toBeGreaterThan(0.95 * sampled.owner.length);
    }
  });

  it('a sparser stretch of wall, where samples have only a few neighbours each, still carries the surface on', () => {
    for (const seed of [12, 13]) {
      const sampled = phoneCloud([wall], seed, 0.075);
      expect(analyse(sampled, {}).eligiblePointCount, `seed ${seed}`).toBeGreaterThan(0.9 * sampled.owner.length);
    }
  });

  it('a slanted line of single samples, which touches more cells than one along an axis, does not join two patches either', () => {
    for (const [step, offset] of [[0.04, 0], [0.04, 0.017], [0.045, 0], [0.045, 0.033]]) {
      const target = { ...cloud(), owner: [] as number[] };
      for (const [side, x, y] of [[0, 0, 0], [1, 0.7, 0.49]]) for (let column = 0; column < 8; column += 1) for (let row = 0; row < 8; row += 1) {
        addPoint(target, [offset + x + column * 0.04, offset + y + row * 0.04, 0.01]); target.owner.push(side);
      }
      for (let x = 0.28 + step * 0.8; x < 0.7 - step * 0.2; x += step / Math.hypot(1, 0.7)) { addPoint(target, [offset + x, offset + 0.14 + (x - 0.14) * 0.7, 0.01]); target.owner.push(2); }
      const adaptive = analyse(target, {});
      const components = (side: number): number[] => target.owner.flatMap((surface, point) => (surface === side && adaptive.componentIdByPoint![point] >= 0 ? [adaptive.componentIdByPoint![point]] : []));
      const second = new Set(components(1));
      expect(components(0).filter((component) => second.has(component)), `step ${step} offset ${offset}`).toEqual([]);
    }
  });

  it('only ADDS links: samples the fixed rule puts together stay together', () => {
    for (const seed of [21, 22]) {
      const sampled = phoneCloud([wall, { x: [-0.2, 0.5], y: [-0.2, 0.3], z: 0.2 }], seed);
      /* two DENSE patches 6 cm apart: here the local density alone would give a radius under the fixed 7 cm */
      for (const edge of [1.5, 1.56]) for (let column = 0; column < 12; column += 1) for (let row = 0; row < 12; row += 1) {
        addPoint(sampled, [edge + (edge === 1.5 ? -0.02 : 0.02) * column, row * 0.02, 0.001]); sampled.owner.push(2);
      }
      const fixed = analyse(sampled); const adaptive = analyse(sampled, {});
      const home = new Map<number, number>();
      sampled.owner.forEach((_, point) => {
        const before = fixed.componentIdByPoint![point];
        if (before < 0) return;
        const after = adaptive.componentIdByPoint![point];
        if (!home.has(before)) home.set(before, after);
        expect(after, `sample ${point} of old component ${before}`).toBe(home.get(before));
      });
    }
  });

  it.each([
    ['a 10 cm step between two floors', [{ x: [-0.6, -0.01], y: [-0.4, 0.4], z: 0 }, { x: [0.01, 0.6], y: [-0.4, 0.4], z: 0.10 }]],
    ['a 15 cm step', [{ x: [-0.6, -0.01], y: [-0.4, 0.4], z: 0 }, { x: [0.01, 0.6], y: [-0.4, 0.4], z: 0.15 }]],
    ['two ledges at one height with 22 cm between them', [{ x: [-0.6, -0.11], y: [-0.4, 0.4], z: 0 }, { x: [0.11, 0.6], y: [-0.4, 0.4], z: 0 }]],
  ] as Array<[string, Rectangle[]]>)('does not join %s', (_, surfaces) => {
    for (const seed of [31, 32, 33]) {
      const sampled = phoneCloud(surfaces, seed);
      expect(mixed(analyse(sampled, {}), sampled.owner), `seed ${seed}`).toBe(0);
    }
  });

  it('a chain of single samples still does not carry one patch into another', () => {
    const sampled = phoneCloud([{ x: [-0.6, -0.25], y: [-0.2, 0.2], z: 0 }, { x: [0.25, 0.6], y: [-0.2, 0.2], z: 0 }], 41);
    for (let x = -0.2; x <= 0.2 + 1e-9; x += 0.05) { sampled.positions.push(x, 0, 0); sampled.normals.push(0, 0, 1); sampled.confidence.push(0.9); sampled.owner.push(2); }
    const adaptive = analyse(sampled, {});
    const left = adaptive.componentIdByPoint![sampled.owner.indexOf(0)];
    expect(sampled.owner.some((surface, point) => surface === 1 && adaptive.componentIdByPoint![point] === left)).toBe(false);
  });

  it('does not add a link through verified free air', () => {
    /* two patches sampled every 5 cm with 9 cm between their edges: farther than the fixed 7 cm, within the 10 cm that 5 cm spacing gives */
    const patches = { ...cloud(), owner: [] as number[] };
    for (const [side, edge] of [[0, -0.045], [1, 0.045]] as const) for (let column = 0; column < 10; column += 1) for (let row = -4; row <= 4; row += 1) {
      addPoint(patches, [edge + (side === 0 ? -0.05 : 0.05) * column, row * 0.05, 0.001]); patches.owner.push(side);
    }
    expect(mixed(analyse(patches), patches.owner), 'apart under the fixed rule').toBe(0);
    expect(mixed(analyse(patches, {}), patches.owner), 'joined where nothing says the gap is empty').toBe(1);
    const free: number[] = [];
    for (let x = -0.03; x <= 0.031; x += 0.02) for (let y = -0.3; y <= 0.3; y += 0.02) for (let z = -0.05; z <= 0.05; z += 0.02) free.push(x, y, z);
    expect(mixed(analyse(patches, { freeSpacePositions: free, freeSpaceVoxelSizeMeters: 0.02 }), patches.owner)).toBe(0);
  });
});
