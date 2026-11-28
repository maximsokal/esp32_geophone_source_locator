import type { FusionCounters } from './depthFusionClient';
import type { FusionRequestKind } from './depthFusionProtocol';
import { Ring } from './liveMeshStats';

/**
 * XR_FUSION_STATS: how the depth-fusion worker keeps up, one record per interval. Fusion runs in a worker, so the frame timings of XR_PERF_STATE only see
 * the hand-off; this record is the only place its own cost shows. Times and the deepest queue describe the interval, counters the whole scan.
 * Pure: the clock is injected; the caller reads the record and logs it.
 */
export const FUSION_STATS_INTERVAL_MS = 5_000;

export interface FusionStatsSnapshot {
  mode: 'worker' | 'inline';
  queueDepth: number;
  counters: FusionCounters;
  /** frames kept for crash recovery, and their bytes: memory the page itself holds */
  journalFrames: number;
  journalBytes: number;
  captureIntervalMs: number;
  /** the worker cannot take even a new viewpoint: the operator is asked to hold still */
  catchingUp: boolean;
  points: number;
  confirmedPoints: number;
  failed: string | null;
}

const round = (value: number): number => Math.round(value * 10) / 10;

export class FusionStatsReport {
  private readonly workMs = new Ring();
  private readonly coverageMs = new Ring();
  private readonly liveMeshInputMs = new Ring();
  private frames = 0;
  private requests = 0;
  private deepestQueue = 0;
  private since: number;

  constructor(private readonly clock: () => number, private readonly intervalMs = FUSION_STATS_INTERVAL_MS) { this.since = clock(); }

  recordFrame(workMs: number, queueDepth: number): void {
    this.frames += 1; this.workMs.push(workMs); this.deepestQueue = Math.max(this.deepestQueue, queueDepth);
  }

  recordRequest(kind: FusionRequestKind, workMs: number): void {
    if (kind === 'coverage') this.coverageMs.push(workMs);
    else if (kind === 'liveMesh') this.liveMeshInputMs.push(workMs);
    else return;
    this.requests += 1;
  }

  reset(): void { this.clear(); this.since = this.clock(); }

  private clear(): void {
    this.workMs.clear(); this.coverageMs.clear(); this.liveMeshInputMs.clear();
    this.frames = 0; this.requests = 0; this.deepestQueue = 0;
  }

  /**
   * The record of the interval once it has passed, else null. A worker that answers nothing while frames wait is reported too (frames 0, queue > 0).
   * `final`: the scan ends, report whatever there is.
   */
  take(snapshot: FusionStatsSnapshot, final = false): Record<string, number | string | boolean | null> | null {
    const now = this.clock();
    const elapsed = now - this.since;
    if (!final && elapsed < this.intervalMs) return null;
    if (!final && this.frames === 0 && this.requests === 0 && snapshot.queueDepth === 0 && snapshot.failed === null) { this.since = now; return null; }
    const work = this.workMs.stats();
    /* the client keeps the round trips of its last frames: those of this interval are at the end */
    const trips = this.frames === 0 ? [] : snapshot.counters.frameRoundTripMs.slice(-this.frames).sort((a, b) => a - b);
    const record = {
      mode: snapshot.mode, final, intervalMs: Math.round(elapsed), frames: this.frames,
      workMsP50: work.p50, workMsP95: work.p95, workMsMax: work.max,
      roundTripMsP95: trips.length === 0 ? null : round(trips[Math.ceil(0.95 * trips.length) - 1]),
      queue: snapshot.queueDepth, queueMax: Math.max(this.deepestQueue, snapshot.queueDepth),
      captureIntervalMs: Math.round(snapshot.captureIntervalMs), catchingUp: snapshot.catchingUp,
      coverageMsP95: this.coverageMs.size === 0 ? null : this.coverageMs.stats().p95,
      liveMeshInputMsP95: this.liveMeshInputMs.size === 0 ? null : this.liveMeshInputMs.stats().p95,
      accepted: snapshot.counters.accepted, droppedKeyframes: snapshot.counters.droppedKeyframes, droppedOptional: snapshot.counters.droppedOptional,
      lostFrames: snapshot.counters.lostFrames, lostKeyframes: snapshot.counters.lostKeyframes,
      recoveries: snapshot.counters.recoveries, replayedFrames: snapshot.counters.replayedFrames,
      checkpoints: snapshot.counters.checkpointsStored, checkpointsOverdue: snapshot.counters.checkpointsOverdue,
      checkpointMsMax: round(snapshot.counters.checkpointMsMax), keeperReplacements: snapshot.counters.keeperReplacements,
      journalFrames: snapshot.journalFrames, journalKb: Math.round(snapshot.journalBytes / 1024),
      points: snapshot.points, confirmedPoints: snapshot.confirmedPoints, failed: snapshot.failed === null ? null : snapshot.failed.slice(0, 120),
    };
    this.clear();
    this.since = now;
    return record;
  }
}
