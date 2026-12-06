/**
 * Aggregated live-mesh statistics (TASK 11): one XR_LIVE_MESH_BUILD_STATS and one XR_LIVE_MESH_RENDER_STATS record per reporting interval instead of a record
 * per build or per frame. Samples are kept in bounded rings, quantiles are taken at flush time, and nothing is emitted when nothing happened in the interval.
 * Pure: the clock and the sink are injected.
 */
export const LIVE_MESH_STATS_INTERVAL_MS = 10_000;
const MAX_SAMPLES = 512;

export interface LiveMeshStatsEvent { event: 'XR_LIVE_MESH_BUILD_STATS' | 'XR_LIVE_MESH_RENDER_STATS'; fields: Record<string, number | string> }

function quantile(sorted: number[], q: number): number { return sorted.length === 0 ? 0 : sorted[Math.min(sorted.length - 1, Math.max(0, Math.ceil(q * sorted.length) - 1))]; }
const r1 = (value: number): number => Number(value.toFixed(1));

export class Ring {
  private values: number[] = [];
  push(value: number): void { this.values.push(value); if (this.values.length > MAX_SAMPLES) this.values.shift(); }
  get size(): number { return this.values.length; }
  stats(): { p50: number; p95: number; max: number } {
    const sorted = this.values.slice().sort((a, b) => a - b);
    return { p50: r1(quantile(sorted, 0.5)), p95: r1(quantile(sorted, 0.95)), max: r1(sorted.at(-1) ?? 0) };
  }
  clear(): void { this.values = []; }
}

/** CPU time of one draw pass: saving/setting/restoring GL state, and handing over the draw calls. */
export interface LiveMeshRenderSplit { stateMs: number; drawMs: number }

export class LiveMeshStats {
  private readonly buildMs = new Ring();
  private readonly renderMs = new Ring();
  private readonly uploadMs = new Ring();
  private readonly stateMs = new Ring();
  private readonly drawMs = new Ring();
  private readonly referenceStateMs = new Ring();
  private readonly referenceDrawMs = new Ring();
  private referenceFrames = 0;
  private builds = 0;
  private frames = 0;
  private lastTriangles = 0;
  private lastPoints = 0;
  private maxTriangles = 0;
  /** Block mode (liveMeshBlocks.ts), per interval: how the incremental cache behaved. */
  private blockBuilds = 0; private fullBuilds = 0; private dirtyBlocks = 0; private rebuiltBlocks = 0; private rebuiltUnchanged = 0; private evictedBlocks = 0;
  private retainedBlocks = 0; private heldBlocks = 0; private cacheHits = 0; private uploadedBytes = 0;
  private lastFlushMs: number | null = null;

  constructor(private readonly emit: (event: LiveMeshStatsEvent) => void, private readonly intervalMs = LIVE_MESH_STATS_INTERVAL_MS) {}

  recordBuild(elapsedMs: number, triangles: number, points: number): void {
    this.builds += 1; this.buildMs.push(elapsedMs); this.lastTriangles = triangles; this.lastPoints = points; this.maxTriangles = Math.max(this.maxTriangles, triangles);
  }
  recordUpload(elapsedMs: number): void { this.uploadMs.push(elapsedMs); }
  /** One local or full build of the block cache: the blocks that changed, the ones computed again, and the ones left alone. */
  recordBlockBuild(counters: { full: boolean; dirtyBlocks: number; rebuiltBlocks: number; rebuiltUnchanged: number; retainedBlocks: number; evictedBlocks: number }): void {
    this.blockBuilds += 1; if (counters.full) this.fullBuilds += 1;
    this.dirtyBlocks += counters.dirtyBlocks; this.rebuiltBlocks += counters.rebuiltBlocks; this.rebuiltUnchanged += counters.rebuiltUnchanged;
    this.evictedBlocks += counters.evictedBlocks; this.retainedBlocks = counters.retainedBlocks;
  }
  /** The fusion side answered that no block changed: the mesh is what it was, nothing was built. */
  recordCacheHit(): void { this.cacheHits += 1; }
  recordUploadedBytes(bytes: number, heldBlocks: number): void { this.uploadedBytes += bytes; this.heldBlocks = heldBlocks; }
  recordFrame(renderElapsedMs: number, split?: LiveMeshRenderSplit): void {
    this.frames += 1; this.renderMs.push(renderElapsedMs);
    if (split !== undefined) { this.stateMs.push(split.stateMs); this.drawMs.push(split.drawMs); }
  }
  /** One draw pass of the saved scan's mesh (Continue): the same renderer, reported in its own columns. */
  recordReferenceFrame(split: LiveMeshRenderSplit): void { this.referenceFrames += 1; this.referenceStateMs.push(split.stateMs); this.referenceDrawMs.push(split.drawMs); }

  /** Cheap enough to call every frame: it only compares two numbers until the interval has passed. */
  maybeFlush(nowMs: number, context: { mode: string }): void {
    if (this.lastFlushMs === null) { this.lastFlushMs = nowMs; return; }
    if (nowMs - this.lastFlushMs < this.intervalMs) return;
    this.flush(nowMs, context);
  }

  flush(nowMs: number, context: { mode: string }): void {
    const intervalMs = this.lastFlushMs === null ? 0 : Math.round(nowMs - this.lastFlushMs);
    this.lastFlushMs = nowMs;
    if (this.builds > 0 || this.cacheHits > 0) {
      const b = this.buildMs.stats();
      const blocks: Record<string, number> = this.blockBuilds === 0 && this.cacheHits === 0 ? {} : {
        cacheHits: this.cacheHits, fullBuilds: this.fullBuilds, localBuilds: this.blockBuilds - this.fullBuilds, dirtyBlocks: this.dirtyBlocks, rebuiltBlocks: this.rebuiltBlocks,
        rebuiltUnchanged: this.rebuiltUnchanged, retainedBlocks: this.retainedBlocks, heldBlocks: this.heldBlocks, evictedBlocks: this.evictedBlocks, uploadedBytes: this.uploadedBytes,
      };
      this.emit({ event: 'XR_LIVE_MESH_BUILD_STATS', fields: { mode: context.mode, intervalMs, builds: this.builds, buildMsP50: b.p50, buildMsP95: b.p95, buildMsMax: b.max, triangles: this.lastTriangles, maxTriangles: this.maxTriangles, points: this.lastPoints, ...blocks } });
    }
    if (this.frames > 0 || this.referenceFrames > 0) {
      const r = this.renderMs.stats(); const u = this.uploadMs.stats();
      const state = this.stateMs.stats(); const draw = this.drawMs.stats();
      const reference: Record<string, number> = {};
      if (this.referenceFrames > 0) Object.assign(reference, {
        referenceFrames: this.referenceFrames, referenceStateMsP95: this.referenceStateMs.stats().p95, referenceDrawMsP95: this.referenceDrawMs.stats().p95,
      });
      this.emit({ event: 'XR_LIVE_MESH_RENDER_STATS', fields: { mode: context.mode, intervalMs, frames: this.frames, renderMsP50: r.p50, renderMsP95: r.p95, renderMsMax: r.max,
        stateMsP50: state.p50, stateMsP95: state.p95, drawMsP50: draw.p50, drawMsP95: draw.p95, uploads: this.uploadMs.size, uploadMsP95: u.p95, triangles: this.lastTriangles, ...reference } });
    }
    this.builds = 0; this.frames = 0; this.referenceFrames = 0; this.maxTriangles = 0;
    this.blockBuilds = 0; this.fullBuilds = 0; this.dirtyBlocks = 0; this.rebuiltBlocks = 0; this.rebuiltUnchanged = 0; this.evictedBlocks = 0; this.cacheHits = 0; this.uploadedBytes = 0;
    this.buildMs.clear(); this.renderMs.clear(); this.uploadMs.clear(); this.stateMs.clear(); this.drawMs.clear(); this.referenceStateMs.clear(); this.referenceDrawMs.clear();
  }
}
