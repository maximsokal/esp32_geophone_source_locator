import { clientDiagnostics } from '../data/clientDiagnostics';

export type SpatialInterruption = 'tracking-loss' | 'reference-reset' | 'spatial-veto';

export interface XrPoseTraceFrame {
  xrTimeMs: number;
  generation: number;
  epoch: number;
  frame: number;
  tracking: boolean;
  emulatedPosition: boolean | null;
  xyz: readonly number[] | null;
  quaternion: readonly number[] | null;
  worldFromView: readonly number[] | null;
  projection: readonly number[] | null;
  depth?: {
    width: number;
    height: number;
    worldFromView: readonly number[];
    projection: readonly number[];
    normDepthFromNormView: readonly number[] | null;
  };
  acceptedDepth?: { ordinal: number; keyframeId: number };
}

const BEFORE = 12;
const AFTER = 8;
type EventWindow = { reason: SpatialInterruption; frame: number; before: XrPoseTraceFrame[]; after: XrPoseTraceFrame[] };

/** Copies only numbers in the RAF. Serializes a bounded window on an interruption. */
export class XrPoseTrace {
  private readonly ring: XrPoseTraceFrame[] = [];
  private cursor = 0;
  private pending: EventWindow[] = [];
  private readonly reported = new Set<SpatialInterruption>();

  begin(reason: SpatialInterruption, frame: number): void {
    if (this.reported.has(reason)) return;
    this.reported.add(reason);
    this.pending.push({ reason, frame, before: [...this.ring.slice(this.cursor), ...this.ring.slice(0,this.cursor)], after: [] });
  }

  record(frame: XrPoseTraceFrame): void {
    this.ring[this.cursor] = frame;
    this.cursor = (this.cursor + 1) % BEFORE;
    for (const window of this.pending) window.after.push(frame);
    if (this.pending.some(window => window.after.length >= AFTER)) this.flush(false);
  }

  flush(all = true): void {
    this.pending = this.pending.filter(window => {
      if (!all && window.after.length < AFTER) return true;
      const event = { reason:window.reason, boundaryFrame:window.frame };
      clientDiagnostics.info('XR_SPATIAL_TRACE_WINDOW', {...event,before:window.before.length,after:window.after.length});
      for (const frame of [...window.before,...window.after]) clientDiagnostics.info('XR_SPATIAL_TRACE_FRAME', {...event,...frame});
      return false;
    });
  }
}
