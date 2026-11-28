/*
 * Reuse of the live structural analysis between two runs (phone run 2026-11-28 20:10: 1.6-3 s per analysis, 50-70% of it redoing the whole cloud).
 *
 * A cached result is reused only when every input it was computed from is bit for bit the same: the points of the spatial blocks it reads (its own and
 * the neighbouring ones), in their order, with every field it uses, plus the free-air evidence it reads. The camera pose is no criterion: a surfel the
 * camera did not observe again is unchanged because its fields are unchanged, and one that did change is caught wherever the camera looks now. Connected
 * components, seed selection and the multi-view trackers are NOT cached: they are recomputed over the whole cloud every time, so components that merge or
 * split are seen at once.
 */

const bits = new Float64Array(1);
const words = new Uint32Array(bits.buffer);

interface BlockHash { a: number; b: number; count: number }

/** Two independent 32-bit mixes over the exact bits of the numbers, order sensitive. */
function mix(hash: BlockHash, value: number): void {
  bits[0] = value;
  hash.a = Math.imul(hash.a ^ words[0], 0x01000193) >>> 0;
  hash.a = Math.imul(hash.a ^ words[1], 0x01000193) >>> 0;
  hash.b = Math.imul((hash.b ^ words[1]) + 0x9e3779b9, 0x85ebca6b) >>> 0;
  hash.b = Math.imul((hash.b ^ words[0]) + (hash.b >>> 13), 0xc2b2ae35) >>> 0;
}

/** The content signatures of a point set, per cubic block. */
export class BlockSignatureGrid {
  private readonly blocks = new Map<string, BlockHash>();
  private readonly text = new Map<string, string>();

  constructor(readonly cellMeters: number) {}

  /** Adds one point to the block that holds (x, y, z); `fields` are all the values a reader of this grid uses. */
  add(x: number, y: number, z: number, fields: readonly number[]): void {
    const key = `${Math.floor(x / this.cellMeters)}:${Math.floor(y / this.cellMeters)}:${Math.floor(z / this.cellMeters)}`;
    let hash = this.blocks.get(key);
    if (hash === undefined) { hash = { a: 0x811c9dc5, b: 0x27d4eb2f, count: 0 }; this.blocks.set(key, hash); }
    for (let index = 0; index < fields.length; index += 1) mix(hash, fields[index]);
    hash.count += 1;
  }

  private signatureOf(key: string): string {
    let value = this.text.get(key);
    if (value === undefined) {
      const hash = this.blocks.get(key);
      value = hash === undefined ? '' : `${hash.count}.${hash.a.toString(36)}.${hash.b.toString(36)}`;
      this.text.set(key, value);
    }
    return value;
  }

  /** The content of the block (ix, iy, iz) and of its neighbours within `reach` blocks. */
  neighbourhood(ix: number, iy: number, iz: number, reach = 1): string {
    let out = '';
    for (let dx = -reach; dx <= reach; dx += 1) {
      for (let dy = -reach; dy <= reach; dy += 1) {
        for (let dz = -reach; dz <= reach; dz += 1) out += `${this.signatureOf(`${ix + dx}:${iy + dy}:${iz + dz}`)}|`;
      }
    }
    return out;
  }

  /** The content of every block that a sphere of `radiusMeters` around `centre` touches. */
  around(centre: readonly [number, number, number], radiusMeters: number): string {
    const low = centre.map((value) => Math.floor((value - radiusMeters) / this.cellMeters));
    const high = centre.map((value) => Math.floor((value + radiusMeters) / this.cellMeters));
    let out = '';
    for (let x = low[0]; x <= high[0]; x += 1) {
      for (let y = low[1]; y <= high[1]; y += 1) {
        for (let z = low[2]; z <= high[2]; z += 1) out += `${this.signatureOf(`${x}:${y}:${z}`)}|`;
      }
    }
    return out;
  }
}

/** Blocks of the corner solvers' signature grids. */
export const SOLVER_BLOCK_METERS = 0.15;

/** Every field a corner solver reads from a surfel snapshot, as one signature grid. */
export function solverPointSignatures(snapshot: {
  positions: Float32Array; normals: Float32Array; confidence: Float32Array;
  independentViews?: ArrayLike<number>; residualMeters?: ArrayLike<number>; normalConfidence?: ArrayLike<number>;
  maxViewAngleRadians?: ArrayLike<number>; fusionWeight?: ArrayLike<number>; coverageConfidence?: ArrayLike<number>; coverageReady?: ArrayLike<number>;
}, count: number): BlockSignatureGrid {
  const grid = new BlockSignatureGrid(SOLVER_BLOCK_METERS);
  const optional = [snapshot.independentViews, snapshot.residualMeters, snapshot.normalConfidence, snapshot.maxViewAngleRadians, snapshot.fusionWeight, snapshot.coverageConfidence, snapshot.coverageReady];
  const fields = new Array<number>(7 + optional.length);
  for (let index = 0; index < count; index += 1) {
    const offset = index * 3;
    for (let axis = 0; axis < 3; axis += 1) { fields[axis] = snapshot.positions[offset + axis]; fields[3 + axis] = snapshot.normals[offset + axis]; }
    fields[6] = snapshot.confidence[index];
    for (let channel = 0; channel < optional.length; channel += 1) {
      const values = optional[channel];
      fields[7 + channel] = values === undefined || index >= values.length ? -1 : values[index];     /* an absent channel reads as a default */
    }
    grid.add(fields[0], fields[1], fields[2], fields);
  }
  return grid;
}

/** The measured free-air evidence, as one signature grid. */
export function freeAirSignatures(positions: ArrayLike<number> | undefined): BlockSignatureGrid {
  const grid = new BlockSignatureGrid(SOLVER_BLOCK_METERS);
  const length = positions?.length ?? 0;
  for (let offset = 0; offset + 2 < length; offset += 3) grid.add(positions![offset], positions![offset + 1], positions![offset + 2], [positions![offset], positions![offset + 1], positions![offset + 2]]);
  return grid;
}

/** Results of one stage by key; an entry not asked for during an analysis is dropped at its end, so the cache never outgrows one cloud. */
export class StageCache<Value> {
  private readonly entries = new Map<string, { signature: string; value: Value }>();
  private readonly touched = new Set<string>();
  reused = 0;
  computed = 0;

  begin(): void { this.touched.clear(); this.reused = 0; this.computed = 0; }

  resolve(key: string, signature: string, compute: () => Value): Value {
    this.touched.add(key);
    const entry = this.entries.get(key);
    if (entry !== undefined && entry.signature === signature) { this.reused += 1; return entry.value; }
    const value = compute();
    this.entries.set(key, { signature, value });
    this.computed += 1;
    return value;
  }

  /** A stage that did not run in this analysis keeps its entries: `ran` is false then. */
  end(ran = this.touched.size > 0): void {
    if (!ran) return;
    for (const key of [...this.entries.keys()]) if (!this.touched.has(key)) this.entries.delete(key);
  }

  clear(): void { this.entries.clear(); this.touched.clear(); this.reused = 0; this.computed = 0; }
  get size(): number { return this.entries.size; }
}

/** The caches of one structural pipeline. Values are typed by the stage that owns them. */
export class StructuralAnalysisCache {
  readonly families = new StageCache<unknown>();
  readonly certificate = new StageCache<unknown>();
  readonly meshCertificate = new StageCache<unknown>();
  readonly patches = new StageCache<unknown>();
  readonly cornerSeeds = new StageCache<unknown>();
  readonly endpointSeeds = new StageCache<unknown>();

  private get stages(): Array<StageCache<unknown>> { return [this.families, this.certificate, this.meshCertificate, this.patches, this.cornerSeeds, this.endpointSeeds]; }
  begin(): void { for (const stage of this.stages) stage.begin(); }
  end(): void { for (const stage of this.stages) stage.end(); }
  clear(): void { for (const stage of this.stages) stage.clear(); }

  /** [reused, computed] per stage in the last analysis, for the log. */
  stats(): Record<string, [number, number]> {
    return {
      families: [this.families.reused, this.families.computed],
      certificate: [this.certificate.reused, this.certificate.computed],
      patches: [this.patches.reused, this.patches.computed],
      cornerSeeds: [this.cornerSeeds.reused, this.cornerSeeds.computed],
      endpointSeeds: [this.endpointSeeds.reused, this.endpointSeeds.computed],
    };
  }
}
