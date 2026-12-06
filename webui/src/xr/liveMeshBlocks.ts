/*
 * The live mesh as spatial blocks (issue #45, run 2026-12-06_115304: "the blue polygons vanish from surfaces already processed and are built again when the
 * camera comes back"). This is the minimal incremental form of the existing naive surface nets (liveSurfaceNets.ts); the study of 2026-11-28 recorded in
 * liveMeshCore.ts said it would pay once two things hold, and both now do:
 *   - the sample is stable per place: the measured representatives are binned into a lattice anchored at the project origin (never at the lowest point of
 *     a sample), so what a place contributes does not depend on what else was measured;
 *   - the lattice, and with it the blocks of BLOCK_CELLS^3 cells, is fixed in space for the whole spatial epoch (the cell size changes only by the budget
 *     coarsening below, which starts the cache again).
 *
 * Two halves, both pure:
 *   LiveMeshLedger     (fusion side)  what each block holds, as a signature of the lattice cells that decide the skin (whether a cell has 0, 1 or 2+ points).
 *                                     A block is "dirty" only when that signature really changed, which gives it a new version; moving a camera, accepting a
 *                                     depth frame or jitter inside a cell changes nothing.
 *   LiveMeshBlockStore (mesh worker)  the cells of every block and the triangles built for it. A dirty block and its neighbours (the skin of a block reads two
 *                                     cells beyond it) are rebuilt together in one pass; a block whose rebuilt triangles are identical is not sent again.
 *
 * Nothing here draws. The renderer keeps one slot per block (liveMeshRenderer.ts) and draws all of them every XR frame.
 */
import { LIVE_MESH_CELL_VOXELS, LIVE_MESH_MAX_CELL_METERS, LIVE_MESH_MAX_TRIANGLES, LIVE_MESH_MIN_CELL_METERS, LIVE_MESH_MIN_POINTS } from './liveMeshCore';

/** Lattice cells along one side of a block. The skin of a block reads at most two cells beyond it, so one ring of neighbouring blocks is always enough. */
export const BLOCK_CELLS = 8;
/** How many lattice cells beyond an edge decide its triangles: the four cubes around it, their corners, and the support of each corner (one cell each). */
const SKIN_REACH = 2;
/** Budget coarsening: the cell grows by this factor, at most this many times, each time starting the cache again (the lattice must stay fixed otherwise). */
export const LIVE_MESH_COARSEN_STEP = 1.3;
export const LIVE_MESH_MAX_COARSEN_STEPS = 4;
/** Updates an admitted cell may stay unmeasured before it leaves the mesh. */
export const LIVE_MESH_MISS_LIMIT = 3;
/** Cells missing from a block that gained nothing this update (the fusion evicted or re-weighed them while the camera looked elsewhere) are not evidence that the
 *  surface is gone: they stay this many updates. A block that does gain cells (the surface is being re-measured, so its absences mean something) uses the miss limit. */
export const LIVE_MESH_STALE_LIMIT = 80;
/** A held block is rebuilt once it differs from what the worker holds by at least this many cells and this share of them. */
export const LIVE_MESH_MIN_CHANGED_CELLS = 8;
export const LIVE_MESH_CHANGED_SHARE = 0.15;

const DIM = 4096;
const OFFSET = 2048;
const INDEX_LIMIT = OFFSET - 4;
export const latticeKey = (x: number, y: number, z: number): number => ((x + OFFSET) * DIM + (y + OFFSET)) * DIM + (z + OFFSET);
export const decodeBlockKey = (key: number): [number, number, number] => decodeLattice(key);
const decodeLattice = (key: number): [number, number, number] => {
  const z = key % DIM; const rest = (key - z) / DIM; const y = rest % DIM; const x = (rest - y) / DIM;
  return [x - OFFSET, y - OFFSET, z - OFFSET];
};
/** Block coordinates use the same packing (a block index is far inside its range). */
export const blockKey = (bx: number, by: number, bz: number): number => latticeKey(bx, by, bz);
const blockOfCell = (i: number): number => Math.floor(i / BLOCK_CELLS);

/** The lattice spacing of the live mesh for a scan voxel size, `scale` times coarser after budget coarsening. */
export function liveMeshCellMeters(voxelSizeMeters: number, scale = 1): number {
  const base = Math.min(LIVE_MESH_MAX_CELL_METERS, Math.max(LIVE_MESH_MIN_CELL_METERS, Math.abs(voxelSizeMeters) * LIVE_MESH_CELL_VOXELS || LIVE_MESH_MIN_CELL_METERS));
  return base * scale;
}

/**
 * What the fusion side hands over: only the blocks whose content changed since the last delta, packed so that every array can be transferred.
 * `blockMeta` has six ints per block [bx, by, bz, version, cellOffset, cellCount]; `cells` has four ints per cell [ix, iy, iz, n] with n capped at 2
 * (the skin only tells 0, 1 and 2 or more points apart); `removed` has three ints per block that became empty.
 */
export interface LiveMeshDelta {
  kind: 'blocks';
  /** True when the receiver must drop everything it holds first (a new scan, a cleared mesh, a changed cell size, a lost delta). */
  resync: boolean;
  cellMeters: number;
  /** The cell may still be made coarser; when it may not, a mesh over the triangle budget gives up its oldest blocks instead. */
  canCoarsen: boolean;
  blockMeta: Int32Array;
  cells: Int32Array;
  removed: Int32Array;
  /** Blocks the ledger holds after this delta. */
  blocksTotal: number;
}

const mix = (a: number, b: number): number => {
  let h = Math.imul(a ^ 0x9e3779b9, 0x85ebca6b) ^ Math.imul(b + 0x7f4a7c15, 0xc2b2ae35);
  h ^= h >>> 15; h = Math.imul(h, 0x2c1b3c6d); h ^= h >>> 12;
  return h >>> 0;
};

interface LedgerBlock { bx: number; by: number; bz: number; version: number; keys: Set<number> }

/** How much of the measurement flicker the ledger absorbs. `STRICT_LEDGER` absorbs none (every changed inside cell is a change): the exactness oracle. */
export interface LedgerPolicy { minChangedCells: number; changedShare: number; missLimit: number; staleLimit: number; admitSingles: boolean }
export const LIVE_LEDGER_POLICY: LedgerPolicy = { minChangedCells: LIVE_MESH_MIN_CHANGED_CELLS, changedShare: LIVE_MESH_CHANGED_SHARE, missLimit: LIVE_MESH_MISS_LIMIT, staleLimit: LIVE_MESH_STALE_LIMIT, admitSingles: false };
export const STRICT_LEDGER: LedgerPolicy = { minChangedCells: 1, changedShare: 0, missLimit: 1, staleLimit: 1, admitSingles: true };

export class LiveMeshLedger {
  constructor(private readonly policy: LedgerPolicy = LIVE_LEDGER_POLICY) {}
  private blocks = new Map<number, LedgerBlock>();
  private nextVersion = 1;
  private cellMeters = 0;
  private admitted = new Map<number, number>();

  get size(): number { return this.blocks.size; }

  /** Nothing was measured since the last update: the answer without walking the points. Null when the ledger would have to start over. */
  unchanged(cellMeters: number, resync: boolean, canCoarsen = true): LiveMeshDelta | null {
    if (resync || cellMeters !== this.cellMeters || this.cellMeters === 0) return null;
    return { kind: 'blocks', resync: false, cellMeters, canCoarsen, blockMeta: new Int32Array(0), cells: new Int32Array(0), removed: new Int32Array(0), blocksTotal: this.blocks.size };
  }
  clear(): void { this.blocks.clear(); this.admitted.clear(); }

  /**
   * Compares what `forEachPoint` measures now with what was handed over. Returns null when there is nothing to say (no surface yet and nothing held); an
   * "empty" delta (no blocks) when everything is as before: a cache hit, nothing to build.
   */
  update(forEachPoint: (emit: (x: number, y: number, z: number) => void) => void, cellMeters: number, resync: boolean, canCoarsen = true): LiveMeshDelta | null {
    const resyncAll = resync || cellMeters !== this.cellMeters;
    if (resyncAll) this.blocks.clear();
    this.cellMeters = cellMeters;
    const counts = new Map<number, number>();
    let eligible = 0;
    forEachPoint((x, y, z) => {
      if (!Number.isFinite(x) || !Number.isFinite(y) || !Number.isFinite(z)) return;
      const ix = Math.round(x / cellMeters); const iy = Math.round(y / cellMeters); const iz = Math.round(z / cellMeters);
      if (Math.abs(ix) >= INDEX_LIMIT || Math.abs(iy) >= INDEX_LIMIT || Math.abs(iz) >= INDEX_LIMIT) return;
      eligible += 1;
      const key = latticeKey(ix, iy, iz);
      const n = counts.get(key);
      if (n === undefined) counts.set(key, 1); else if (n < 2) counts.set(key, 2);
    });
    if (eligible < LIVE_MESH_MIN_POINTS && this.blocks.size === 0 && !resyncAll) return null;
    /* The mesh depends only on WHICH cells are inside (>= 2 points, or one point with any neighbour), never on how many points a cell holds beyond that,
       so blocks are signed by that inside set alone. Two debounces keep measurement flicker out of it: a cell that is inside on one point only must be
       seen so twice in a row before it is admitted, and an admitted cell leaves only after LIVE_MESH_MISS_LIMIT updates without it. A genuinely
       refined or vanished surface still changes, one update later. */
    const inside = new Set<number>();
    for (const [key, n] of counts) {
      if (n >= 2) { inside.add(key); continue; }
      const [x, y, z] = decodeLattice(key);
      let supported = false;
      for (let dx = -1; dx <= 1 && !supported; dx += 1) for (let dy = -1; dy <= 1 && !supported; dy += 1) for (let dz = -1; dz <= 1 && !supported; dz += 1) {
        if ((dx !== 0 || dy !== 0 || dz !== 0) && counts.has(latticeKey(x + dx, y + dy, z + dz))) supported = true;
      }
      if (supported) inside.add(key);
    }
    if (resyncAll) this.admitted.clear();
    const gained = new Set<number>();
    for (const key of inside) {
      if (this.admitted.has(key)) { this.admitted.set(key, 0); continue; }
      if (this.policy.admitSingles || counts.get(key)! >= 2) {
        this.admitted.set(key, 0);
        const [x, y, z] = decodeLattice(key);
        gained.add(blockKey(blockOfCell(x), blockOfCell(y), blockOfCell(z)));
      }
    }
    for (const [key, misses] of this.admitted) {
      if (inside.has(key)) continue;
      const [x, y, z] = decodeLattice(key);
      const limit = gained.has(blockKey(blockOfCell(x), blockOfCell(y), blockOfCell(z))) ? this.policy.missLimit : this.policy.staleLimit;
      if (misses + 1 >= limit) this.admitted.delete(key); else this.admitted.set(key, misses + 1);
    }
    counts.clear();
    for (const key of this.admitted.keys()) counts.set(key, 2);
    if (counts.size === 0 && this.blocks.size === 0 && !resyncAll) return null;

    interface Group { bx: number; by: number; bz: number; cells: number[] }
    const groups = new Map<number, Group>();
    for (const [key, n] of counts) {
      const [ix, iy, iz] = decodeLattice(key);
      const bx = blockOfCell(ix); const by = blockOfCell(iy); const bz = blockOfCell(iz);
      const bk = blockKey(bx, by, bz);
      let group = groups.get(bk);
      if (group === undefined) { group = { bx, by, bz, cells: [] }; groups.set(bk, group); }
      group.cells.push(ix, iy, iz, n);
    }
    const dirty: Group[] = [];
    const versions: number[] = [];
    for (const [bk, group] of groups) {
      const held = this.blocks.get(bk);
      const keys = new Set<number>();
      for (let i = 0; i < group.cells.length; i += 4) keys.add(latticeKey(group.cells[i], group.cells[i + 1], group.cells[i + 2]));
      if (held === undefined) {
        if (keys.size < this.policy.minChangedCells) continue;
      } else {
        /* What the mesh worker holds stays until the block differs from it by more than measurement flicker: a handful of edge cells of a block never
           change its surface in a way anyone sees, and a real change (a moved panel, new ground) differs by far more and persists, so it still lands. */
        let differing = 0;
        for (const key of keys) if (!held.keys.has(key)) differing += 1;
        for (const key of held.keys) if (!keys.has(key)) differing += 1;
        if (differing < Math.max(this.policy.minChangedCells, Math.ceil(held.keys.size * this.policy.changedShare))) continue;
      }
      const version = this.nextVersion++;
      this.blocks.set(bk, { bx: group.bx, by: group.by, bz: group.bz, version, keys });
      dirty.push(group); versions.push(version);
    }
    const removedKeys: LedgerBlock[] = [];
    for (const [bk, held] of this.blocks) if (!groups.has(bk)) { removedKeys.push(held); this.blocks.delete(bk); }

    let cellTotal = 0;
    for (const group of dirty) cellTotal += group.cells.length;
    const blockMeta = new Int32Array(dirty.length * 6);
    const cells = new Int32Array(cellTotal);
    let offset = 0;
    dirty.forEach((group, i) => {
      blockMeta.set([group.bx, group.by, group.bz, versions[i], offset / 4, group.cells.length / 4], i * 6);
      cells.set(group.cells, offset); offset += group.cells.length;
    });
    const removed = new Int32Array(removedKeys.length * 3);
    removedKeys.forEach((block, i) => removed.set([block.bx, block.by, block.bz], i * 3));
    return { kind: 'blocks', resync: resyncAll, cellMeters, canCoarsen, blockMeta, cells, removed, blocksTotal: this.blocks.size };
  }
}

export const isLiveMeshDelta = (input: unknown): input is LiveMeshDelta => typeof input === 'object' && input !== null && (input as { kind?: unknown }).kind === 'blocks';
export const isLiveMeshBlockResult = (result: unknown): result is LiveMeshBlockResult => typeof result === 'object' && result !== null && (result as { kind?: unknown }).kind === 'blocks';

/** A delta that changes nothing and does not ask for a reset: the surface is as it was. */
export function isUnchangedDelta(delta: LiveMeshDelta): boolean {
  return !delta.resync && delta.blockMeta.length === 0 && delta.removed.length === 0;
}

/** What the mesh worker answers: the triangles of the blocks that changed (WebXR frame, packed) and the blocks that are gone. */
export interface LiveMeshBlockResult {
  kind: 'blocks';
  /** The receiver drops every block it holds before applying the rest. */
  reset: boolean;
  /** Six ints per updated block [bx, by, bz, version, floatOffset, floatCount] into `triangles`. */
  updatedMeta: Int32Array;
  triangles: Float32Array;
  removed: Int32Array;
  totalTriangles: number;
  triangleCount: number;
  acceptedCells: number;
  counters: LiveMeshBlockCounters;
}
export interface LiveMeshBlockCounters {
  /** A build of the whole mesh (first, resync, coarsening) as opposed to a local one. */
  full: boolean;
  /** Blocks whose cells changed. */
  dirtyBlocks: number;
  /** Blocks whose triangles were computed (the dirty ones and their neighbours). */
  rebuiltBlocks: number;
  /** Rebuilt blocks that came out exactly as they were: computed, not sent. */
  rebuiltUnchanged: number;
  /** Blocks that were not touched at all. */
  retainedBlocks: number;
  /** Blocks dropped because the triangle budget was exceeded at the coarsest cell. */
  evictedBlocks: number;
}

interface StoredBlock { bx: number; by: number; bz: number; version: number; cells: Int32Array; touched: number }
interface BuiltBlock { version: number; trianglesXr: Float32Array }

const AXES: ReadonlyArray<readonly [number, number, number]> = [[1, 0, 0], [0, 1, 0], [0, 0, 1]];
const OTHER: ReadonlyArray<readonly [number, number]> = [[1, 2], [2, 0], [0, 1]];

function sameTriangles(a: Float32Array, b: Float32Array): boolean {
  if (a.length !== b.length) return false;
  for (let i = 0; i < a.length; i += 1) if (a[i] !== b[i]) return false;
  return true;
}

export class LiveMeshBlockStore {
  private readonly stored = new Map<number, StoredBlock>();
  private readonly built = new Map<number, BuiltBlock>();
  private cellMeters = 0;
  private sequence = 0;

  get blockCount(): number { return this.built.size; }
  /** Triangles currently held, per block (for tests and diagnostics). */
  triangles(bx: number, by: number, bz: number): BuiltBlock | undefined { return this.built.get(blockKey(bx, by, bz)); }
  get totalTriangles(): number { let n = 0; for (const block of this.built.values()) n += block.trianglesXr.length / 9; return n; }

  apply(delta: LiveMeshDelta, triangleBudget = LIVE_MESH_MAX_TRIANGLES): LiveMeshBlockResult {
    const reset = delta.resync || delta.cellMeters !== this.cellMeters;
    if (reset) { this.stored.clear(); this.built.clear(); }
    this.cellMeters = delta.cellMeters;
    this.sequence += 1;
    const dirty = new Set<number>();
    /** Lattice cells whose count changed: a block is rebuilt only when one of them lies within SKIN_REACH cells of it (what its skin reads). */
    const changedCells: number[] = [];
    const noteChanges = (before: Int32Array | undefined, after: Int32Array | undefined): void => {
      const old = new Map<number, number>();
      if (before !== undefined) for (let i = 0; i < before.length; i += 4) old.set(latticeKey(before[i], before[i + 1], before[i + 2]), before[i + 3]);
      if (after !== undefined) for (let i = 0; i < after.length; i += 4) {
        const key = latticeKey(after[i], after[i + 1], after[i + 2]);
        if (old.get(key) !== after[i + 3]) changedCells.push(after[i], after[i + 1], after[i + 2]);
        old.delete(key);
      }
      for (const key of old.keys()) { const [x, y, z] = decodeLattice(key); changedCells.push(x, y, z); }
    };
    const gone: Array<[number, number, number]> = [];
    for (let i = 0; i < delta.removed.length; i += 3) {
      const key = blockKey(delta.removed[i], delta.removed[i + 1], delta.removed[i + 2]);
      noteChanges(this.stored.get(key)?.cells, undefined);
      this.stored.delete(key); dirty.add(key);
      if (this.built.delete(key)) gone.push([delta.removed[i], delta.removed[i + 1], delta.removed[i + 2]]);
    }
    for (let i = 0; i < delta.blockMeta.length; i += 6) {
      const bx = delta.blockMeta[i]; const by = delta.blockMeta[i + 1]; const bz = delta.blockMeta[i + 2];
      const offset = delta.blockMeta[i + 4]; const count = delta.blockMeta[i + 5];
      const key = blockKey(bx, by, bz);
      const cells = delta.cells.slice(offset * 4, (offset + count) * 4);
      noteChanges(this.stored.get(key)?.cells, cells);
      this.stored.set(key, { bx, by, bz, version: delta.blockMeta[i + 3], cells, touched: this.sequence });
      dirty.add(key);
    }
    const dirtyBlocks = dirty.size;

    /* the blocks to rebuild: the dirty ones and every neighbour, when it holds anything */
    const rebuild = new Map<number, StoredBlock>();
    const forgetBuilt = (key: number): void => { const was = this.built.get(key); if (was !== undefined) { this.built.delete(key); const [bx, by, bz] = decodeLattice(key); gone.push([bx, by, bz]); } };
    for (const key of dirty) { const held = this.stored.get(key); if (held !== undefined) rebuild.set(key, held); }
    for (let i = 0; i < changedCells.length; i += 3) {
      const x = changedCells[i]; const y = changedCells[i + 1]; const z = changedCells[i + 2];
      for (let bx = blockOfCell(x - SKIN_REACH); bx <= blockOfCell(x + SKIN_REACH); bx += 1) for (let by = blockOfCell(y - SKIN_REACH); by <= blockOfCell(y + SKIN_REACH); by += 1) {
        for (let bz = blockOfCell(z - SKIN_REACH); bz <= blockOfCell(z + SKIN_REACH); bz += 1) {
          const key = blockKey(bx, by, bz);
          const held = this.stored.get(key);
          if (held !== undefined) rebuild.set(key, held);
        }
      }
    }
    const results = this.buildBlocks(rebuild);
    const updated: Array<{ key: number; bx: number; by: number; bz: number; version: number; trianglesXr: Float32Array }> = [];
    let rebuiltUnchanged = 0;
    for (const [key, block] of rebuild) {
      const trianglesXr = results.get(key) ?? new Float32Array(0);
      const previous = this.built.get(key);
      if (previous !== undefined && sameTriangles(previous.trianglesXr, trianglesXr)) { rebuiltUnchanged += 1; if (previous.version !== block.version) previous.version = block.version; continue; }
      if (trianglesXr.length === 0) { if (previous !== undefined) forgetBuilt(key); continue; }
      this.built.set(key, { version: block.version, trianglesXr });
      updated.push({ key, bx: block.bx, by: block.by, bz: block.bz, version: block.version, trianglesXr });
    }

    /* the budget: coarsening is the first answer (the caller starts again with a coarser cell); at the coarsest cell the oldest blocks give way */
    let evictedBlocks = 0;
    let total = this.totalTriangles;
    if (total > triangleBudget && !delta.canCoarsen && this.stored.size > 0) {
      const order = [...this.built.keys()].sort((a, b) => (this.stored.get(a)?.touched ?? 0) - (this.stored.get(b)?.touched ?? 0));
      for (const key of order) {
        if (total <= triangleBudget) break;
        const block = this.built.get(key)!;
        total -= block.trianglesXr.length / 9;
        forgetBuilt(key); this.stored.delete(key); evictedBlocks += 1;
        const at = updated.findIndex((entry) => entry.key === key);
        if (at >= 0) updated.splice(at, 1);
      }
    }

    let floats = 0;
    for (const entry of updated) floats += entry.trianglesXr.length;
    const updatedMeta = new Int32Array(updated.length * 6);
    const triangles = new Float32Array(floats);
    let offset = 0;
    updated.forEach((entry, i) => {
      updatedMeta.set([entry.bx, entry.by, entry.bz, entry.version, offset, entry.trianglesXr.length], i * 6);
      triangles.set(entry.trianglesXr, offset); offset += entry.trianglesXr.length;
    });
    const removed = new Int32Array(gone.length * 3);
    gone.forEach((block, i) => removed.set(block, i * 3));
    let acceptedCells = 0;
    for (const block of this.stored.values()) acceptedCells += block.cells.length / 4;
    const totalTriangles = this.totalTriangles;
    return {
      kind: 'blocks', reset, updatedMeta, triangles, removed, totalTriangles, triangleCount: totalTriangles, acceptedCells,
      counters: {
        full: reset, dirtyBlocks, rebuiltBlocks: rebuild.size, rebuiltUnchanged, retainedBlocks: Math.max(0, this.built.size - updated.length),
        evictedBlocks,
      },
    };
  }

  /**
   * The skin of the blocks in `targets`, one pass over them and the ring of blocks around them. A triangle belongs to the block that holds the lower
   * lattice point of its edge, so every triangle is built exactly once.
   */
  private buildBlocks(targets: Map<number, StoredBlock>): Map<number, Float32Array> {
    const out = new Map<number, Float32Array>();
    if (targets.size === 0) return out;
    const cell = this.cellMeters;
    const counts = new Map<number, number>();
    const visited = new Set<number>();
    for (const target of targets.values()) {
      for (let dx = -1; dx <= 1; dx += 1) for (let dy = -1; dy <= 1; dy += 1) for (let dz = -1; dz <= 1; dz += 1) {
        const key = blockKey(target.bx + dx, target.by + dy, target.bz + dz);
        if (visited.has(key)) continue;
        visited.add(key);
        const block = this.stored.get(key);
        if (block === undefined) continue;
        for (let i = 0; i < block.cells.length; i += 4) counts.set(latticeKey(block.cells[i], block.cells[i + 1], block.cells[i + 2]), block.cells[i + 3]);
      }
    }
    const occupied = new Set<number>();
    for (const [key, n] of counts) {
      if (n >= 2) { occupied.add(key); continue; }
      const [x, y, z] = decodeLattice(key);
      let supported = false;
      for (let dx = -1; dx <= 1 && !supported; dx += 1) for (let dy = -1; dy <= 1 && !supported; dy += 1) for (let dz = -1; dz <= 1 && !supported; dz += 1) {
        if ((dx !== 0 || dy !== 0 || dz !== 0) && counts.has(latticeKey(x + dx, y + dy, z + dz))) supported = true;
      }
      if (supported) occupied.add(key);
    }
    const sums = new Map<number, [number, number, number, number]>();
    const owned: Array<{ owner: number; order: number; lx: number; ly: number; lz: number; axis: number; sign: number }> = [];
    for (const key of occupied) {
      const [x, y, z] = decodeLattice(key);
      for (let axis = 0; axis < 3; axis += 1) for (const sign of [-1, 1]) {
        const a = AXES[axis];
        const nx = x + sign * a[0]; const ny = y + sign * a[1]; const nz = z + sign * a[2];
        if (occupied.has(latticeKey(nx, ny, nz))) continue;
        const lx = sign < 0 ? nx : x; const ly = sign < 0 ? ny : y; const lz = sign < 0 ? nz : z;
        const owner = blockKey(blockOfCell(lx), blockOfCell(ly), blockOfCell(lz));
        if (targets.has(owner)) owned.push({ owner, order: latticeKey(lx, ly, lz) * 6 + axis * 2 + (sign > 0 ? 1 : 0), lx, ly, lz, axis, sign });
        const mx = lx + a[0] / 2; const my = ly + a[1] / 2; const mz = lz + a[2] / 2;
        const [b, c] = OTHER[axis];
        for (let u = 0; u < 2; u += 1) for (let v = 0; v < 2; v += 1) {
          const q: [number, number, number] = [lx, ly, lz];
          q[b] -= u; q[c] -= v;
          const cubeKey = latticeKey(q[0], q[1], q[2]);
          const sum = sums.get(cubeKey);
          if (sum === undefined) sums.set(cubeKey, [mx, my, mz, 1]); else { sum[0] += mx; sum[1] += my; sum[2] += mz; sum[3] += 1; }
        }
      }
    }
    owned.sort((p, q) => p.order - q.order);
    const grouped = new Map<number, number[]>();
    for (const edge of owned) {
      const [b, c] = OTHER[edge.axis];
      const corner = (u: number, v: number): [number, number, number] | null => {
        const q: [number, number, number] = [edge.lx, edge.ly, edge.lz];
        q[b] -= u; q[c] -= v;
        const sum = sums.get(latticeKey(q[0], q[1], q[2]));
        return sum === undefined ? null : [sum[0] / sum[3] * cell, sum[1] / sum[3] * cell, sum[2] / sum[3] * cell];
      };
      const corners = edge.sign > 0 ? [corner(0, 0), corner(1, 0), corner(1, 1), corner(0, 1)] : [corner(0, 0), corner(0, 1), corner(1, 1), corner(1, 0)];
      if (corners.some((point) => point === null)) continue;
      let list = grouped.get(edge.owner);
      if (list === undefined) { list = []; grouped.set(edge.owner, list); }
      for (const tri of [[0, 1, 2], [0, 2, 3]]) for (const k of tri) {
        const p = corners[k]!;
        /* project (x, y, z) -> WebXR local floor (x, z, -y) */
        list.push(p[0], p[2], -p[1]);
      }
    }
    for (const [key, list] of grouped) out.set(key, Float32Array.from(list));
    return out;
  }
}

/** Joins two results that were not applied between them (the second wins where both name a block), so a slow frame never drops an update. */
export function mergeBlockResults(first: LiveMeshBlockResult, second: LiveMeshBlockResult): LiveMeshBlockResult {
  if (second.reset) return second;
  const updates = new Map<number, { meta: number[]; triangles: Float32Array }>();
  const removed = new Map<number, [number, number, number]>();
  const take = (result: LiveMeshBlockResult): void => {
    for (let i = 0; i < result.removed.length; i += 3) {
      const key = blockKey(result.removed[i], result.removed[i + 1], result.removed[i + 2]);
      updates.delete(key); removed.set(key, [result.removed[i], result.removed[i + 1], result.removed[i + 2]]);
    }
    for (let i = 0; i < result.updatedMeta.length; i += 6) {
      const key = blockKey(result.updatedMeta[i], result.updatedMeta[i + 1], result.updatedMeta[i + 2]);
      removed.delete(key);
      updates.set(key, { meta: Array.from(result.updatedMeta.subarray(i, i + 4)), triangles: result.triangles.slice(result.updatedMeta[i + 4], result.updatedMeta[i + 4] + result.updatedMeta[i + 5]) });
    }
  };
  take(first); take(second);
  let floats = 0;
  for (const entry of updates.values()) floats += entry.triangles.length;
  const updatedMeta = new Int32Array(updates.size * 6); const triangles = new Float32Array(floats);
  let offset = 0; let i = 0;
  for (const entry of updates.values()) { updatedMeta.set([...entry.meta, offset, entry.triangles.length], i * 6); triangles.set(entry.triangles, offset); offset += entry.triangles.length; i += 1; }
  const removedArray = new Int32Array(removed.size * 3); i = 0;
  for (const block of removed.values()) { removedArray.set(block, i * 3); i += 1; }
  const add = (a: number, b: number): number => a + b;
  return {
    ...second, reset: first.reset, updatedMeta, triangles, removed: removedArray,
    counters: {
      full: first.counters.full || second.counters.full, dirtyBlocks: add(first.counters.dirtyBlocks, second.counters.dirtyBlocks),
      rebuiltBlocks: add(first.counters.rebuiltBlocks, second.counters.rebuiltBlocks), rebuiltUnchanged: add(first.counters.rebuiltUnchanged, second.counters.rebuiltUnchanged),
      retainedBlocks: second.counters.retainedBlocks, evictedBlocks: add(first.counters.evictedBlocks, second.counters.evictedBlocks),
    },
  };
}
