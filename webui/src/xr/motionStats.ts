/*
 * The motion gate flips several times a second while the phone is carried around: one record per flip filled a fifth of the log the board prints over its
 * UART (2026-11-28: 392 of 397 XR_STATE_CHANGE records were motion alone). XR_MOTION_STATS says the same once per interval.
 */
export interface MotionStatsRecord {
  switches: number;
  /** how often each state was entered, and how long the scan spent in each, in the interval */
  entered: Record<string, number>;
  ms: Record<string, number>;
  now: string;
}

export class MotionSwitchStats {
  private state: string | null = null;
  private sinceMs = 0;
  private switches = 0;
  private entered: Record<string, number> = {};
  private ms: Record<string, number> = {};

  observe(state: string, nowMs: number): void {
    if (state === this.state) return;
    if (this.state !== null) {
      this.account(nowMs);
      this.switches += 1;
      this.entered[state] = (this.entered[state] ?? 0) + 1;
    }
    this.state = state;
    this.sinceMs = nowMs;
  }

  /** The interval that ends now; null when the state never changed in it (the periodic viewport record already names it). */
  take(nowMs: number): MotionStatsRecord | null {
    if (this.state === null) return null;
    this.account(nowMs);
    const record = this.switches === 0 ? null : {
      switches: this.switches, entered: this.entered,
      ms: Object.fromEntries(Object.entries(this.ms).map(([state, value]) => [state, Math.round(value)])), now: this.state,
    };
    this.switches = 0; this.entered = {}; this.ms = {};
    return record;
  }

  reset(): void {
    this.state = null; this.switches = 0; this.entered = {}; this.ms = {};
  }

  private account(nowMs: number): void {
    const state = this.state as string;
    this.ms[state] = (this.ms[state] ?? 0) + Math.max(0, nowMs - this.sinceMs);
    this.sinceMs = nowMs;
  }
}
