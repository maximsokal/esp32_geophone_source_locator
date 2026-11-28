import { describe, expect, it } from 'vitest';

import { detectCertifiedStructuralCorners } from '../../src/xr/certifiedStructuralGeometry';
import { detectEdgeEndpointObservations } from '../../src/xr/structuralEdgeEndpoints';
import { StructuralAnalysisCache } from '../../src/xr/structuralBlockCache';
import { clusterStructuralSurfaceFamilies } from '../../src/xr/structuralSurfaceClustering';
import { StructuralGuidePipeline, type AnalyzeMessage } from '../../src/xr/structuralGuidePipeline';
import { prepareStructuralGuideReadiness } from '../../src/xr/structuralGuideReadiness';

/*
 * The cached analysis must be the full analysis, bit for bit, whatever changed between two runs: positions, normals, confidence, free air, points that
 * appear or disappear, surfaces that join or fall apart. The reference is the same code with the cache switched off.
 */
type Surfel = { p: [number, number, number]; n: [number, number, number]; c: number };

function random(seed: number): () => number {
  let state = seed >>> 0;
  return () => { state = (Math.imul(state, 1664525) + 1013904223) >>> 0; return state / 4294967296; };
}

/** Three faces of a box meeting at a corner (floor, two walls), sampled with a little noise: edges and a corner to find. */
function corner(origin: [number, number, number], size: number, spacing: number, noise: () => number): Surfel[] {
  const out: Surfel[] = [];
  const jitter = (): number => (noise() - 0.5) * 0.004;
  for (let u = spacing / 2; u < size; u += spacing) {
    for (let v = spacing / 2; v < size; v += spacing) {
      out.push({ p: [origin[0] + u + jitter(), origin[1] + v + jitter(), origin[2] + jitter() / 2], n: [0, 0, 1], c: 0.9 + noise() * 0.08 });
      out.push({ p: [origin[0] + jitter() / 2, origin[1] + u + jitter(), origin[2] + v + jitter()], n: [1, 0, 0], c: 0.9 + noise() * 0.08 });
      out.push({ p: [origin[0] + u + jitter(), origin[1] + jitter() / 2, origin[2] + v + jitter()], n: [0, 1, 0], c: 0.9 + noise() * 0.08 });
    }
  }
  return out;
}

function message(surfels: Surfel[], free: number[], keyframe: number, include = false): AnalyzeMessage {
  return {
    type: 'analyze', requestId: keyframe, epoch: 0, keyframeCount: keyframe, voxelSizeMeters: 0.04,
    positions: Float32Array.from(surfels.flatMap((s) => s.p)), normals: Float32Array.from(surfels.flatMap((s) => s.n)), confidence: Float32Array.from(surfels.map((s) => s.c)),
    freeSpacePositions: Float32Array.from(free), freeSpaceVoxelSizeMeters: 0.18,
    viewpoint: { position: [1.5 - keyframe * 0.06, 1.4, 1.2 + keyframe * 0.02], keyframeId: keyframe },
    includeMeshReadiness: include,
  };
}

const strip = (result: ReturnType<StructuralGuidePipeline['analyze']>) => {
  const { computeMs: _ms, ...rest } = result.result as Record<string, unknown> & { computeMs: number };
  const { readinessPreparationMs: _prep, cacheReusedComputed: _cache, ...diagnostics } = result.diagnostics as Record<string, unknown>;
  return { rest, diagnostics };
};

describe('incremental structural analysis', () => {
  it('equals the full analysis through a long run of changes, and reuses most of what did not change', () => {
    const noise = random(7);
    let surfels = corner([0, 0, 0], 0.55, 0.027, noise);
    const second = corner([1.3, 0, 0], 0.4, 0.03, noise);
    let free: number[] = [0.3, 0.3, 0.3, 0.7, 0.7, 0.5];
    const incremental = new StructuralGuidePipeline();
    const full = new StructuralGuidePipeline({ incremental: false });
    const bridge: Surfel[] = Array.from({ length: 330 }, (_, i): Surfel => ({ p: [0.55 + (i % 30) * 0.026, 0.02 + Math.floor(i / 30) * 0.027, (noise() - 0.5) * 0.002], n: [0, 0, 1], c: 0.93 }));
    const changes: Array<[string, () => void]> = [
      ['the first corner', () => {}],
      ['nothing changes', () => {}],
      ['a second object appears (a new component)', () => { surfels = [...surfels, ...second]; }],
      ['a bridge joins the two', () => { surfels = [...surfels, ...bridge]; }],
      ['one surfel moves by a tenth of a millimetre', () => { surfels = surfels.map((s, i) => (i === 40 ? { ...s, p: [s.p[0] + 0.0001, s.p[1], s.p[2]] } : s)); }],
      ['one normal turns', () => { surfels = surfels.map((s, i) => (i === 41 ? { ...s, n: [0.5, 0, 0.866] } : s)); }],
      ['a patch loses confidence', () => { surfels = surfels.map((s) => (s.p[0] < 0.12 && s.p[1] < 0.12 ? { ...s, c: 0.5 } : s)); }],
      ['free air appears next to the corner', () => { free = [...free, 0.09, 0.09, 0.09, -0.09, 0.09, 0.09]; }],
      ['free air goes away', () => { free = free.slice(0, 6); }],
      ['the bridge is removed (the component splits)', () => { surfels = surfels.filter((s) => !bridge.includes(s)); }],
      ['surfels are eroded here and there', () => { surfels = surfels.filter((_, i) => i % 17 !== 3); }],
      ['settling: each corner solver sees the new cloud once (they take turns)', () => {}],
      ['settling', () => {}],
      ['nothing changes again', () => {}],
    ];
    let reused = 0, computed = 0;
    changes.forEach(([what, change], step) => {
      change();
      const a = incremental.analyze(message(surfels, free, 10 + step * 2));
      const b = full.analyze(message(surfels, free, 10 + step * 2));
      expect(strip(a), what).toEqual(strip(b));
      const stats = (a.diagnostics as { cacheReusedComputed: Record<string, [number, number]> }).cacheReusedComputed;
      if (what.startsWith('nothing changes')) for (const [stage, [hits, misses]] of Object.entries(stats)) expect(misses, `${what}: ${stage} recomputed although nothing changed (${hits} reused)`).toBe(0);
      if (step > 0) for (const [hits, misses] of Object.values(stats)) { reused += hits; computed += misses; }
    });
    expect(reused).toBeGreaterThan(computed);
    expect((full.analyze(message(surfels, free, 60)).diagnostics as { cacheReusedComputed: unknown }).cacheReusedComputed).toBeNull();
  });

  it('a change far from a solved corner seed reuses its solve; a change next to it solves it again, with the same candidates as without a cache', () => {
    const noise = random(11);
    const surfels = [...corner([0, 0, 0], 0.5, 0.025, noise), ...corner([2, 0, 0], 0.5, 0.025, noise)];
    const snapshot = (list: Surfel[], free: number[] = []) => ({
      positions: Float32Array.from(list.flatMap((s) => s.p)), normals: Float32Array.from(list.flatMap((s) => s.n)), confidence: Float32Array.from(list.map((s) => s.c)),
      pointCount: list.length, voxelSizeMeters: 0.04, freeSpacePositions: Float32Array.from(free), freeSpaceVoxelSizeMeters: 0.18,
    });
    const cache = new StructuralAnalysisCache();
    const run = (list: Surfel[], free: number[] = []) => {
      cache.begin();
      const corners = detectCertifiedStructuralCorners(snapshot(list, free), cache.cornerSeeds);
      const endpoints = detectEdgeEndpointObservations(snapshot(list, free), cache.endpointSeeds);
      cache.end();
      expect(corners).toEqual(detectCertifiedStructuralCorners(snapshot(list, free)));
      expect(endpoints).toEqual(detectEdgeEndpointObservations(snapshot(list, free)));
      return { corners, solved: cache.cornerSeeds.computed, reused: cache.cornerSeeds.reused };
    };
    const first = run(surfels);
    expect(first.corners.length, 'the fixture has corners to find, or the test proves nothing').toBeGreaterThan(0);
    expect(run(surfels).solved).toBe(0);
    const far = surfels.map((s) => (s.p[0] > 2.35 && s.p[2] > 0.35 ? { ...s, c: s.c - 0.01 } : s));
    const afterFar = run(far);
    expect(afterFar.solved).toBeGreaterThan(0);
    expect(afterFar.solved + afterFar.reused).toBe(first.solved);
    expect(afterFar.reused, 'the seeds of the first object are not solved again').toBeGreaterThanOrEqual(first.solved * 0.4);
    const [x, y, z] = first.corners[0].position;
    const near = far.map((s) => (Math.hypot(s.p[0] - x, s.p[1] - y, s.p[2] - z) < 0.06 ? { ...s, c: 0.4 } : s));
    expect(run(near).solved).toBeGreaterThan(0);
    expect(run(near, [x + 0.01, y + 0.01, z + 0.01]).solved, 'free air next to the corner is an input too').toBeGreaterThan(0);
  });

  it('a flat cell whose neighbour grows a wall is clustered again, although none of its own points changed', () => {
    /* base cells of 54 mm: cell A is [0, 54) mm in x, its neighbour B [54, 108) mm */
    const flat = (from: number): Surfel[] => Array.from({ length: 36 }, (_, i): Surfel => ({ p: [from + 0.005 + (i % 6) * 0.0085, 0.005 + Math.floor(i / 6) * 0.0085, 0.01], n: [0, 0, 1], c: 0.9 }));
    const wall: Surfel[] = Array.from({ length: 36 }, (_, i): Surfel => ({ p: [0.07, 0.005 + (i % 6) * 0.0085, 0.012 + Math.floor(i / 6) * 0.0075], n: [1, 0, 0], c: 0.9 }));
    const cloud = (list: Surfel[]) => ({ positions: Float32Array.from(list.flatMap((s) => s.p)), normals: Float32Array.from(list.flatMap((s) => s.n)), confidence: Float32Array.from(list.map((s) => s.c)), pointCount: list.length, keyframeCount: 1, voxelSizeMeters: 0.04 });
    const inA = (surface: ReturnType<typeof cloud>) => Array.from({ length: surface.pointCount }, (_, i) => surface.positions[i * 3]).filter((x) => x < 0.054).length;
    const cache = new StructuralAnalysisCache();
    const run = (list: Surfel[]) => {
      cache.begin();
      const cached = clusterStructuralSurfaceFamilies(cloud(list), cache.families);
      cache.end();
      expect(cached).toEqual(clusterStructuralSurfaceFamilies(cloud(list)));
      return cached;
    };
    const before = run([...flat(0), ...flat(0.054)]);
    const after = run([...flat(0), ...flat(0.054), ...wall]);
    expect(inA(after), 'the wall next door makes cell A detailed: more families there, or the test proves nothing').toBeGreaterThan(inA(before));
  });

  it('the mesh readiness branch runs only when asked for, and the structural branch is the same either way', () => {
    const noise = random(3);
    const surfels = corner([0, 0, 0], 0.6, 0.028, noise);
    const input = message(surfels, [], 12);
    const surface = { positions: input.positions, normals: input.normals, confidence: input.confidence, pointCount: surfels.length, keyframeCount: 12, voxelSizeMeters: 0.04 };
    const without = prepareStructuralGuideReadiness(surface, { includeMesh: false });
    const with_ = prepareStructuralGuideReadiness(surface);
    expect(without.meshSurface).toBeNull();
    expect(without.surfaceReadiness.bestMeshComponent).toBeNull();
    expect(with_.surfaceReadiness.bestMeshComponent).not.toBeNull();
    expect(without.surfaceReadiness.structuralComponent).toEqual(with_.surfaceReadiness.structuralComponent);
    expect(without.structuralReadiness).toEqual(with_.structuralReadiness);
    expect(without.structuralSurface).toEqual(with_.structuralSurface);
    const off = new StructuralGuidePipeline().analyze(message(surfels, [], 12, false));
    const on = new StructuralGuidePipeline().analyze(message(surfels, [], 12, true));
    expect(off.result.edges).toEqual(on.result.edges);
    expect(off.result.corners).toEqual(on.result.corners);
    expect((off.diagnostics as { certifiedMeshPoints: number | null }).certifiedMeshPoints).toBeNull();
    expect((on.diagnostics as { certifiedMeshPoints: number | null }).certifiedMeshPoints).toBeGreaterThan(0);
  });
});
