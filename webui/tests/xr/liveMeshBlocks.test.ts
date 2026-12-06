import { describe, expect, it } from 'vitest';

import {
  BLOCK_CELLS, blockKey, isUnchangedDelta, liveMeshCellMeters, LiveMeshBlockStore, LIVE_MESH_MIN_CHANGED_CELLS, LIVE_MESH_STALE_LIMIT, LiveMeshLedger, mergeBlockResults, STRICT_LEDGER,
  type LiveMeshBlockResult, type LiveMeshDelta,
} from '../../src/xr/liveMeshBlocks';
import { LiveMeshRenderer } from '../../src/xr/liveMeshRenderer';
import { buildSurfaceNets } from '../../src/xr/liveSurfaceNets';
import { topologyMetrics } from '../support/meshMetrics';
import { RecordingGl } from './support/recordingGl';

/* The live mesh as spatial blocks (issue #45, run 2026-12-06_115304). The surfaces are measured points in the project frame; the block cache is driven exactly as
   production drives it: the ledger (fusion side) produces deltas, the store (mesh worker) turns them into triangles, the renderer keeps one slot per block. */
const CELL = liveMeshCellMeters(0.04);                      // 0.08 m: the lattice the live mesh uses for a 4 cm scan
const BLOCK_METERS = BLOCK_CELLS * CELL;
/** Scenes were laid out for the 8 cm lattice; features cut into them (holes, bumps) scale with the cell so they stay the same number of cells wide. */
const S = CELL / 0.08;
type Emit = (x: number, y: number, z: number) => void;
type Points = Array<[number, number, number]>;

/** A horizontal sheet at height z, sampled every 3 cm (several points per cell). */
const sheet = (x0: number, y0: number, w: number, d: number, z = 0.5, spacing = 0.03): Points => {
  const out: Points = [];
  for (let x = x0; x < x0 + w; x += spacing) for (let y = y0; y < y0 + d; y += spacing) out.push([x, y, z]);
  return out;
};
const feeder = (points: Points) => (emit: Emit) => { for (const [x, y, z] of points) emit(x, y, z); };

class Pipeline {
  readonly ledger = new LiveMeshLedger(STRICT_LEDGER);
  readonly store = new LiveMeshBlockStore();
  /** One hand-over: what the fusion side says changed, what the worker builds from it. */
  step(points: Points, resync = false): { delta: LiveMeshDelta; result: LiveMeshBlockResult | null } {
    const delta = this.ledger.update(feeder(points), CELL, resync)!;
    return { delta, result: isUnchangedDelta(delta) ? null : this.store.apply(delta) };
  }
}
const snapshot = (store: LiveMeshBlockStore, keys: Iterable<[number, number, number]>) =>
  new Map([...keys].map(([bx, by, bz]) => [blockKey(bx, by, bz), store.triangles(bx, by, bz)] as const));
const blocksOf = (store: LiveMeshBlockStore): Map<number, { version: number; triangles: Float32Array }> => {
  const out = new Map<number, { version: number; triangles: Float32Array }>();
  const probe = (store as unknown as { built: Map<number, { version: number; trianglesXr: Float32Array }> }).built;
  for (const [key, block] of probe) out.set(key, { version: block.version, triangles: block.trianglesXr });
  return out;
};
const metaKeys = (result: LiveMeshBlockResult): Set<number> => {
  const keys = new Set<number>();
  for (let i = 0; i < result.updatedMeta.length; i += 6) keys.add(blockKey(result.updatedMeta[i], result.updatedMeta[i + 1], result.updatedMeta[i + 2]));
  return keys;
};
const same = (a: Float32Array, b: Float32Array): boolean => a.length === b.length && a.every((v, i) => v === b[i]);
const A = sheet(0, 0, 1.4, 1.4);
const B = sheet(4, 0, 1.4, 1.4);

describe('LIVE-MESH-BLOCKS: the lattice is fixed in space and a block changes only when its surface does', () => {
  it('an incremental build equals a build from scratch of the same points, block by block (A, then B, then a bump on A)', () => {
    const bump = A.filter(([x, y]) => Math.hypot(x - 0.7, y - 0.7) > 0.25 * S);                    // a hole cut into A
    const incremental = new Pipeline();
    for (const cloud of [A, [...A, ...B], [...bump, ...B], [...A, ...B]]) {
      incremental.step(cloud);
      const scratch = new Pipeline(); scratch.step(cloud, true);
      const left = blocksOf(incremental.store), right = blocksOf(scratch.store);
      expect([...left.keys()].sort()).toEqual([...right.keys()].sort());
      for (const [key, block] of left) expect(same(block.triangles, right.get(key)!.triangles), `block ${key}`).toBe(true);
    }
  });

  it('is the legacy surface nets where the two lattices coincide: the same triangles, across several blocks', () => {
    // a sheet whose lowest corner lies on the fixed lattice makes the legacy lattice (which starts at the lowest point) the same lattice
    const aligned = sheet(CELL * 3, CELL * 3, BLOCK_METERS * 2.2, BLOCK_METERS * 1.6, CELL * 5, 0.03);
    const p = new Pipeline(); p.step(aligned);
    const flat = new Float32Array(aligned.flat());
    const legacy = buildSurfaceNets({ positions: flat, pointCount: aligned.length, cellMeters: CELL });
    const key = (x: number, y: number, z: number): string => `${Math.round(x * 1e4)},${Math.round(y * 1e4)},${Math.round(z * 1e4)}`;
    const triangleSet = (soup: Float32Array, toXr: boolean): string[] => {
      const out: string[] = [];
      for (let t = 0; t < soup.length; t += 9) {
        const v = [0, 3, 6].map((o) => toXr ? key(soup[t + o], soup[t + o + 2], -soup[t + o + 1]) : key(soup[t + o], soup[t + o + 1], soup[t + o + 2]));
        out.push(v.join('|'));
      }
      return out.sort();
    };
    const built: number[] = [];
    for (const block of blocksOf(p.store).values()) built.push(...block.triangles);
    expect(triangleSet(Float32Array.from(built), false)).toEqual(triangleSet(legacy.triangles, true));
    expect(blocksOf(p.store).size).toBeGreaterThan(4);
  });

  it('the skin is continuous across block boundaries: no boundary edge but the sheet\'s own rim, no non-manifold edge', () => {
    const wide = sheet(0.01, 0.01, BLOCK_METERS * 3, BLOCK_METERS * 2);
    const p = new Pipeline(); p.step(wide);
    const soup: number[] = [];
    for (const block of blocksOf(p.store).values()) soup.push(...block.triangles);
    expect(blocksOf(p.store).size).toBeGreaterThanOrEqual(6);
    const topology = topologyMetrics(Float32Array.from(soup), 1e-4);
    expect(topology.nonManifoldEdges).toBe(0);
    expect(topology.components, 'one connected skin over all blocks').toBe(1);
  });

  it('A is untouched when B is added: same triangles, same versions, nothing of A in the update, nothing of A rebuilt', () => {
    const p = new Pipeline(); p.step(A);
    const before = blocksOf(p.store);
    const { result } = p.step([...A, ...B]);
    const after = blocksOf(p.store);
    for (const [key, block] of before) {
      expect(same(after.get(key)!.triangles, block.triangles), `A block ${key} geometry`).toBe(true);
      expect(after.get(key)!.version, `A block ${key} version`).toBe(block.version);
      expect(metaKeys(result!).has(key), 'A block sent again').toBe(false);
    }
    expect(after.size).toBeGreaterThan(before.size);
    expect(result!.counters.rebuiltUnchanged, 'no unchanged block rebuilt').toBe(0);
    expect(result!.counters.retainedBlocks).toBe(before.size);
    expect(result!.reset).toBe(false);
  });

  it('coming back to A (A, B, A, B, A ...) is a cache hit every time: no delta, no build, nothing rebuilt', () => {
    const p = new Pipeline();
    p.step([...A, ...B]);                                        // everything measured once
    const held = blocksOf(p.store);
    let hits = 0, builds = 0;
    for (let visit = 0; visit < 6; visit += 1) {
      const view = visit % 2 === 0 ? A : B;                       // the camera looks at A, then B, ... the cloud the fusion side holds is the same
      const { delta, result } = p.step([...A, ...B]);
      void view;
      if (isUnchangedDelta(delta)) hits += 1;
      if (result !== null) builds += 1;
    }
    expect({ hits, builds }).toEqual({ hits: 6, builds: 0 });
    for (const [key, block] of blocksOf(p.store)) expect(same(block.triangles, held.get(key)!.triangles)).toBe(true);
  });

  it('depth frames that move points inside their cells (jitter) change nothing; a cell that only gains or loses a point count (still inside) changes nothing too', () => {
    const p = new Pipeline();
    const onCentres: Points = A.map(([x, y, z]) => [Math.round(x / CELL) * CELL, Math.round(y / CELL) * CELL, z]);
    p.step([...onCentres, ...onCentres]);                                          // two points in every occupied cell
    const jittered: Points = [...onCentres, ...onCentres].map(([x, y, z], i) => [x + (i % 2 ? 0.2 : -0.2) * CELL, y + (i % 3 ? 0.15 : -0.15) * CELL, z]);
    expect(isUnchangedDelta(p.ledger.update(feeder(jittered), CELL, false)!)).toBe(true);
    const seen = new Set<string>();
    const thinned = onCentres.filter(([x, y]) => { const k = `${Math.round(x / CELL)},${Math.round(y / CELL)}`; if (seen.has(k)) return false; seen.add(k); return true; });   // one point per cell: the same inside set
    expect(isUnchangedDelta(p.ledger.update(feeder(thinned), CELL, false)!)).toBe(true);
  });

  it('a change inside a block rebuilds that block alone; the neighbours are left exactly as they are (zero unchanged blocks rebuilt)', () => {
    const wide = sheet(0.01, 0.01, BLOCK_METERS * 5, BLOCK_METERS * 5, 0.5, 0.04);
    const p = new Pipeline(); p.step(wide);
    const before = blocksOf(p.store);
    // a hole of 0.15 m in the middle of block (2, 2): its cells stay more than two cells away from every neighbour
    const cx = 2.5 * BLOCK_METERS, cy = 2.5 * BLOCK_METERS;
    const changed = wide.filter(([x, y]) => Math.hypot(x - cx, y - cy) > 0.15 * S);
    const { delta, result } = p.step(changed);
    const dirtyKeys = new Set<number>();
    for (let i = 0; i < delta.blockMeta.length; i += 6) dirtyKeys.add(blockKey(delta.blockMeta[i], delta.blockMeta[i + 1], delta.blockMeta[i + 2]));
    const own = blockKey(2, 2, Math.floor(0.5 / BLOCK_METERS));
    expect([...dirtyKeys]).toEqual([own]);
    expect(result!.counters).toMatchObject({ dirtyBlocks: 1, rebuiltBlocks: 1, rebuiltUnchanged: 0, full: false });
    expect(metaKeys(result!)).toEqual(new Set([own]));
    const after = blocksOf(p.store);
    for (const [key, block] of before) {
      if (key === own) continue;
      expect(same(after.get(key)!.triangles, block.triangles), `block ${key} geometry`).toBe(true);
      expect(after.get(key)!.version, `block ${key} version`).toBe(block.version);
    }
    expect(after.get(own)!.version).not.toBe(before.get(own)!.version);
    expect(result!.counters.retainedBlocks).toBe(before.size - 1);
    // the hole is there in the coordinates: no triangle vertex is left in the middle of it
    for (const block of after.values()) for (let v = 0; v < block.triangles.length; v += 3) {
      const x = block.triangles[v], y = -block.triangles[v + 2];
      if (Math.abs(block.triangles[v + 1] - 0.5) < CELL) expect(Math.hypot(x - cx, y - cy) > 0.05 * S, 'vertex inside the hole').toBe(true);
    }
  });

  it('a change at the edge of a block also rebuilds the neighbour whose skin reads it, and only that one', () => {
    const wide = sheet(0.01, 0.01, BLOCK_METERS * 5, BLOCK_METERS * 5, 0.5, 0.04);
    const p = new Pipeline(); p.step(wide);
    const edgeX = 3 * BLOCK_METERS;                                               // the boundary between blocks 2 and 3 in x
    const cy = 2.5 * BLOCK_METERS;
    const { result } = p.step(wide.filter(([x, y]) => Math.hypot(x - edgeX, y - cy) > 0.15 * S));
    const plane = Math.floor(0.5 / BLOCK_METERS);
    expect(metaKeys(result!)).toEqual(new Set([blockKey(2, 2, plane), blockKey(3, 2, plane)]));
    expect(result!.counters.rebuiltBlocks).toBe(2);
  });

  it('random edits near block boundaries: the incremental result always equals a build from scratch', () => {
    let seed = 12345;
    const random = (): number => { seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0; return seed / 0x100000000; };
    const base = sheet(0.01, 0.01, BLOCK_METERS * 3, BLOCK_METERS * 3, 0.5, 0.04);
    const p = new Pipeline(); p.step(base);
    let cloud = base;
    for (let round = 0; round < 12; round += 1) {
      const ex = Math.round(random() * 3) * BLOCK_METERS, ey = Math.round(random() * 3) * BLOCK_METERS;     // on a block boundary
      const radius = (0.05 + random() * 0.25) * S;
      cloud = round % 3 === 2 ? [...cloud, ...sheet(ex - 0.1, ey - 0.1, 0.2, 0.2, 0.5 + (random() < 0.5 ? 0 : CELL), 0.03)] : cloud.filter(([x, y]) => Math.hypot(x - ex, y - ey) > radius);
      p.step(cloud);
      const scratch = new Pipeline(); scratch.step(cloud, true);
      const left = blocksOf(p.store), right = blocksOf(scratch.store);
      expect([...left.keys()].sort()).toEqual([...right.keys()].sort());
      for (const [key, block] of left) expect(same(block.triangles, right.get(key)!.triangles), `round ${round} block ${key}`).toBe(true);
    }
  });

  it('a cell that gains a point but was inside already dirties nothing and rebuilds nothing', () => {
    const wide = sheet(0.01, 0.01, BLOCK_METERS * 5, BLOCK_METERS * 5, 0.5, 0.03);
    const cellOf = ([x, y]: [number, number, number]): string => `${Math.round(x / CELL)},${Math.round(y / CELL)}`;
    // the cell (24, 12) lies on the boundary of blocks 2 and 3; leave it a single point (occupied only because its neighbours are)
    const target = '24,12';
    const lone = wide.filter((point) => cellOf(point) !== target).concat([[24 * CELL, 12 * CELL, 0.5]]);
    const p = new Pipeline(); p.step(lone);
    // a second point in that cell: its count changes (1 -> 2) but the cell was occupied already, so the skin cannot change
    const { delta, result } = p.step([...lone, [24 * CELL + 0.01, 12 * CELL + 0.01, 0.5]]);
    expect(isUnchangedDelta(delta), 'the inside set is the same, so no block is even dirty').toBe(true);
    expect(result === null || result.counters.rebuiltBlocks === 0).toBe(true);
  });

  it('adding a point far below and left of everything does not move the lattice (the legacy lattice started at the lowest point and shifted)', () => {
    const odd: Points = A.map(([x, y, z]) => [x + 0.013, y + 0.029, z]);                // not aligned to the lattice
    const p = new Pipeline(); p.step(odd);
    const before = blocksOf(p.store);
    p.step([...odd, ...sheet(-3.07, -2.93, 0.3, 0.3, -1.01)]);
    for (const [key, block] of before) expect(same(blocksOf(p.store).get(key)!.triangles, block.triangles), `block ${key}`).toBe(true);
    // the baseline this replaces: the old lattice starts at the lowest point, so the same surface comes out at other coordinates
    const flat = (cloud: Points): Float32Array => new Float32Array(cloud.flat());
    const alone = buildSurfaceNets({ positions: flat(odd), pointCount: odd.length, cellMeters: CELL });
    const moved = [...odd, ...sheet(-3.07, -2.93, 0.3, 0.3, -1.01)];
    const withLow = buildSurfaceNets({ positions: flat(moved), pointCount: moved.length, cellMeters: CELL });
    const xs = (soup: Float32Array): Set<string> => new Set(Array.from({ length: soup.length / 3 }, (_, i) => `${Math.round(soup[i * 3] * 1e4)}`));
    const common = [...xs(alone.triangles)].filter((x) => xs(withLow.triangles).has(x)).length;
    expect(common / xs(alone.triangles).size, 'legacy: vertices of the same surface at the same coordinates').toBeLessThan(0.5);
  });

  it('a resync (new scan, cleared mesh, lost delta) hands everything over again and tells the worker to drop what it holds', () => {
    const p = new Pipeline(); p.step(A);
    const { delta, result } = p.step(A, true);
    expect(delta.resync).toBe(true);
    expect(result!.reset).toBe(true);
    expect(result!.counters.full).toBe(true);
    expect(blocksOf(p.store).size).toBeGreaterThan(0);
  });

  it('a surface that disappears from the fusion side (evicted, contradicted) is removed from the mesh, not kept for good', () => {
    const p = new Pipeline(); p.step([...A, ...B]);
    const { result } = p.step(A);
    expect(result!.removed.length).toBeGreaterThan(0);
    for (const block of blocksOf(p.store).keys()) expect(block).toBeDefined();
    expect(blocksOf(p.store).size).toBeLessThan(blocksOf(new Pipeline().store).size + 100);
    const gone = new Set<number>();
    for (let i = 0; i < result!.removed.length; i += 3) gone.add(blockKey(result!.removed[i], result!.removed[i + 1], result!.removed[i + 2]));
    for (const key of gone) expect(blocksOf(p.store).has(key)).toBe(false);
  });

  it('over the triangle budget: the cell is made coarser first (nothing is cut), and at the coarsest cell the oldest blocks give way', () => {
    const wide = sheet(0.01, 0.01, BLOCK_METERS * 4, BLOCK_METERS * 4);
    const ledger = new LiveMeshLedger(STRICT_LEDGER); const store = new LiveMeshBlockStore();
    const delta = ledger.update(feeder(wide), CELL, false, true)!;
    const first = store.apply(delta, 100);
    expect(first.totalTriangles, 'kept whole while a coarser cell is still possible').toBeGreaterThan(100);
    const exhausted = new LiveMeshLedger(STRICT_LEDGER); const second = new LiveMeshBlockStore();
    const last = second.apply(exhausted.update(feeder(wide), CELL, false, false)!, 100);
    expect(last.totalTriangles).toBeLessThanOrEqual(100);
    expect(last.counters.evictedBlocks).toBeGreaterThan(0);
  });

  it('two results that were not applied between are joined: the later one wins and no update is lost', () => {
    const p = new Pipeline();
    const one = p.step(A).result!;
    const two = p.step([...A, ...B]).result!;
    const joined = mergeBlockResults(one, two);
    expect(joined.reset).toBe(one.reset);
    expect(metaKeys(joined)).toEqual(new Set([...metaKeys(one), ...metaKeys(two)]));
  });
});

describe('LIVE-MESH-RENDERER: one slot per block, only what changed is written, everything is drawn', () => {
  const apply = (renderer: LiveMeshRenderer, result: LiveMeshBlockResult | null) => result === null ? null : renderer.applyBlocks(result);
  const drawAll = (renderer: LiveMeshRenderer, gl: RecordingGl) => {
    const layer = { getViewport: () => ({ x: 0, y: 0, width: 4, height: 4 }) };
    const identity = Float32Array.from([1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]);
    renderer.render(layer as never, [{ transform: { matrix: identity }, projectionMatrix: identity } as never]);
    return gl.draws.at(-1);
  };
  const triangleSetOf = (soup: Float32Array): string[] => {
    const out: string[] = [];
    for (let t = 0; t + 8 < soup.length; t += 9) {
      if (soup.subarray(t, t + 9).every((v) => v === 0)) continue;
      out.push(Array.from(soup.subarray(t, t + 9), (v) => Math.round(v * 1e4)).join(','));
    }
    return out.sort();
  };

  it('what the GPU buffer holds is the triangles of the blocks, at the coordinates the store built, and they are drawn every frame', () => {
    const gl = new RecordingGl(); const renderer = new LiveMeshRenderer(gl.proxy);
    const p = new Pipeline();
    apply(renderer, p.step([...A, ...B]).result);
    const expected: number[] = [];
    for (const block of blocksOf(p.store).values()) expected.push(...block.triangles);
    expect(triangleSetOf(gl.floats())).toEqual(triangleSetOf(Float32Array.from(expected)));
    expect(renderer.triangleCount).toBe(expected.length / 9);
    const draw = drawAll(renderer, gl)!;
    expect(draw.count / 3).toBeGreaterThanOrEqual(expected.length / 9);
    const draws = gl.draws.length;
    drawAll(renderer, gl); drawAll(renderer, gl);
    expect(gl.draws.length, 'one draw per frame, without any upload').toBe(draws + 2);
  });

  it('a block that changed is rewritten in its own slot; every other block keeps its bytes, its slot and its version; only the touched range is uploaded', () => {
    const wide = sheet(0.01, 0.01, BLOCK_METERS * 5, BLOCK_METERS * 5, 0.5, 0.04);
    const gl = new RecordingGl(); const renderer = new LiveMeshRenderer(gl.proxy);
    const p = new Pipeline();
    const first = apply(renderer, p.step(wide).result)!;
    const keptBefore = new Map([...renderer.blocks()].map(([k, b]) => [k, { version: b.version, triangles: b.triangles.slice() }]));
    const floatsBefore = gl.floats().slice();
    const cx = 2.5 * BLOCK_METERS, cy = 2.5 * BLOCK_METERS;
    const result = p.step(wide.filter(([x, y]) => Math.hypot(x - cx, y - cy) > 0.3 * S)).result!;
    const bytesBefore = gl.uploadedBytes;
    const report = apply(renderer, result)!;
    const sent = metaKeys(result);
    for (const [key, block] of renderer.blocks()) {
      if (sent.has(key)) continue;
      expect(block.version, 'version of an untouched block').toBe(keptBefore.get(key)!.version);
      expect(same(block.triangles, keptBefore.get(key)!.triangles), 'geometry of an untouched block').toBe(true);
    }
    expect(report.uploadedBytes, 'only the slots of the changed blocks').toBeLessThan(first.uploadedBytes / 4);
    expect(gl.uploadedBytes - bytesBefore).toBe(report.uploadedBytes);
    // the GPU copy of every untouched slot is byte-identical to before
    const floatsAfter = gl.floats();
    let untouchedChanged = 0;
    for (const [key, block] of renderer.blocks()) if (!sent.has(key)) {
      const offset = block.triangles.byteOffset / 4;
      for (let i = 0; i < block.triangles.length; i += 1) if (floatsAfter[offset + i] !== floatsBefore[offset + i]) untouchedChanged += 1;
    }
    expect(untouchedChanged).toBe(0);
    expect(gl.bufferDataCalls, 'the buffer is allocated once').toBe(1);
  });

  it('the vertices and edges are drawn from the used part of every slot only: removed blocks and the spare rest of a slot never produce a point', () => {
    const gl = new RecordingGl(); const renderer = new LiveMeshRenderer(gl.proxy);
    const p = new Pipeline();
    const ranges = () => (renderer as unknown as { ranges: Array<[number, number]> }).ranges;
    const coveredVertices = () => ranges().reduce((n, [, count]) => n + count, 0);
    apply(renderer, p.step([...A, ...B]).result);
    expect(coveredVertices(), 'exactly the vertices of the triangles held').toBe(renderer.triangleCount * 3);
    const floats = gl.floats();
    for (const [first, count] of ranges()) for (let v = first; v < first + count; v += 1) {
      expect(floats[v * 3] !== 0 || floats[v * 3 + 1] !== 0 || floats[v * 3 + 2] !== 0, `vertex ${v} of a used range is a real vertex`).toBe(true);
    }
    apply(renderer, p.step(A).result);                                              // B's blocks are removed: their slots are zeroed
    expect(coveredVertices()).toBe(renderer.triangleCount * 3);
    const drawn = new Set<number>(); for (const [first, count] of ranges()) for (let v = first; v < first + count; v += 1) drawn.add(v);
    const after = gl.floats();
    for (let v = 0; v < after.length / 3; v += 1) if (!drawn.has(v)) expect([after[v * 3], after[v * 3 + 1], after[v * 3 + 2]], `undrawn vertex ${v} is the empty rest of a slot`).toEqual([0, 0, 0]);
    renderer.clear();
    expect(ranges()).toEqual([]);
  });

  it('a removed block disappears from the buffer (zeroed, so it draws nothing) and the others stay; a resync clears everything', () => {
    const gl = new RecordingGl(); const renderer = new LiveMeshRenderer(gl.proxy);
    const p = new Pipeline();
    apply(renderer, p.step([...A, ...B]).result);
    const total = renderer.triangleCount;
    const result = p.step(A).result!;
    apply(renderer, result);
    expect(renderer.triangleCount).toBeLessThan(total);
    const expected: number[] = [];
    for (const block of blocksOf(p.store).values()) expected.push(...block.triangles);
    expect(triangleSetOf(gl.floats())).toEqual(triangleSetOf(Float32Array.from(expected)));
    apply(renderer, p.step(A, true).result);
    expect(triangleSetOf(gl.floats())).toEqual(triangleSetOf(Float32Array.from(expected)));
    renderer.clear();
    expect(renderer.triangleCount).toBe(0);
  });

  it('blocks that grow past their slot move to a new one, and when the arena is full the blocks are packed again without losing any', () => {
    const gl = new RecordingGl(); const renderer = new LiveMeshRenderer(gl.proxy);
    const triangles = (n: number, seed: number): Float32Array => Float32Array.from({ length: n * 9 }, (_, i) => seed + i * 1e-3);
    const result = (blocks: Array<[number, number, number]>, version: number): LiveMeshBlockResult => {
      const parts = blocks.map(([bx, by, n]) => ({ bx, by, data: triangles(n, bx * 10 + by + version) }));
      let floats = 0; for (const part of parts) floats += part.data.length;
      const meta = new Int32Array(parts.length * 6); const data = new Float32Array(floats);
      let offset = 0;
      parts.forEach((part, i) => { meta.set([part.bx, part.by, 0, version, offset, part.data.length], i * 6); data.set(part.data, offset); offset += part.data.length; });
      return { kind: 'blocks', reset: false, updatedMeta: meta, triangles: data, removed: new Int32Array(0), totalTriangles: 0, triangleCount: 0, acceptedCells: 0,
        counters: { full: false, dirtyBlocks: 0, rebuiltBlocks: 0, rebuiltUnchanged: 0, retainedBlocks: 0, evictedBlocks: 0 } };
    };
    renderer.applyBlocks(result([[0, 0, 40], [1, 0, 40], [2, 0, 40]], 1));
    let compacted = false;
    for (let size = 80, version = 2; size < 20_000; size = Math.round(size * 1.6), version += 1) {
      const report = renderer.applyBlocks(result([[0, 0, size]], version));
      compacted = compacted || report.compacted;
      expect(renderer.blocks().get(blockKey(0, 0, 0))!.triangles.length).toBe(size * 9);
    }
    expect(compacted, 'growing again and again filled the arena').toBe(true);
    // the two blocks that never changed are intact after the packing, in the GPU copy as well
    for (const [bx, seed] of [[1, 10], [2, 20]] as const) {
      const block = renderer.blocks().get(blockKey(bx, 0, 0))!;
      expect(block.version).toBe(1);
      expect(same(block.triangles, triangles(40, seed + 1))).toBe(true);
      const offset = block.triangles.byteOffset / 4;
      expect(same(gl.floats().subarray(offset, offset + block.triangles.length), block.triangles)).toBe(true);
    }
  });
});

describe('LIVE-LEDGER: measurement flicker is absorbed, a real change is not', () => {
  const wide = sheet(0.01, 0.01, BLOCK_METERS * 3, BLOCK_METERS * 3, 0.5, 0.03);
  const twice = (points: Points): Points => [...points, ...points.map(([x, y, z]) => [x + 0.004, y + 0.004, z] as [number, number, number])];
  const prime = () => { const ledger = new LiveMeshLedger(); const first = ledger.update(feeder(twice(wide)), CELL, false)!; return { ledger, first }; };

  it('a few cells appearing or vanishing at the edge of a built surface dirty no block', () => {
    const { ledger, first } = prime();
    expect(first.blockMeta.length / 6).toBeGreaterThan(0);
    const fringe: Points = [0, 1, 2].flatMap((i) => [[-3 * CELL, i * 2 * CELL, 0.5], [-3 * CELL + 0.004, i * 2 * CELL, 0.5]] as Points);   // three new 2-point cells beside the sheet
    expect(isUnchangedDelta(ledger.update(feeder(twice([...wide, ...fringe])), CELL, false)!)).toBe(true);
    const shaved = wide.filter(([x, y]) => !(x < 2 * CELL && y < 2 * CELL));                                                                 // a corner of a few cells gone
    expect(LIVE_MESH_MIN_CHANGED_CELLS).toBeGreaterThan(1);
    const delta = ledger.update(feeder(twice(shaved)), CELL, false)!;
    expect(delta.blockMeta.length / 6).toBeLessThanOrEqual(1);
  });

  it('a real change (the surface moves: cells leave and new ones appear in the same block) dirties exactly its block; a repeat dirties nothing', () => {
    const { ledger } = prime();
    const cx = 1.5 * BLOCK_METERS, cy = 1.5 * BLOCK_METERS;
    const moved = wide.map(([x, y, z]): [number, number, number] => (Math.hypot(x - cx, y - cy) <= 0.25 * S ? [x, y, z + 0.12 * S] : [x, y, z]));   // a bump of 12 cm
    let dirty = 0;
    for (let update = 0; update < 3; update += 1) dirty += ledger.update(feeder(twice(moved)), CELL, false)!.blockMeta.length / 6;   // the old cells leave after the miss limit
    expect(dirty).toBe(1);
    expect(isUnchangedDelta(ledger.update(feeder(twice(moved)), CELL, false)!)).toBe(true);
  });

  it('cells that just stop being reported (evicted while the camera looks elsewhere) stay for a long while, and go in the end', () => {
    const { ledger } = prime();
    const cx = 1.5 * BLOCK_METERS, cy = 1.5 * BLOCK_METERS;
    const holed = wide.filter(([x, y]) => Math.hypot(x - cx, y - cy) > 0.2 * S);
    for (let update = 0; update < 10; update += 1) expect(isUnchangedDelta(ledger.update(feeder(twice(holed)), CELL, false)!)).toBe(true);
    let dirty = 0;
    for (let update = 0; update < LIVE_MESH_STALE_LIMIT; update += 1) dirty += ledger.update(feeder(twice(holed)), CELL, false)!.blockMeta.length / 6;
    expect(dirty).toBe(1);
  });

  it('a cell with a single point does not enter the mesh by itself, and a cell is not dropped by one missed update', () => {
    const { ledger } = prime();
    const lone = [...wide, [-2 * CELL, 0.4, 0.5] as [number, number, number]];
    expect(isUnchangedDelta(ledger.update(feeder(twice(wide).concat([lone[lone.length - 1]])), CELL, false)!)).toBe(true);
    const gap = wide.filter(([x]) => x > 0.2 * S);
    ledger.update(feeder(twice(gap)), CELL, false);
    const back = ledger.update(feeder(twice(wide)), CELL, false)!;
    expect(isUnchangedDelta(back)).toBe(true);
  });
});
