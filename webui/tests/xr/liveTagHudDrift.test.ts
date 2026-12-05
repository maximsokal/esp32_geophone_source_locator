import { describe, expect, it } from 'vitest';
import { LiveTagTracker, liveTagOverlayQuads, type LiveTagInput, type Quad2, type Vec3 } from '../../src/xr/fiducial/liveTagTracker';

/* HUD-DRIFT (issue #45, run 2026-12-05_212551): the AprilTag frame must not fly away while the world position is unstable.
   The recorded G2 poses (XR_TAG_POSE at 7474 / 9603 / 11734 / 14495 ms) go through the production tracker unchanged. */
type V = [number, number, number];
const IDENTITY = [1, 0, 0, 0, 1, 0, 0, 0, 1] as unknown as Extract<LiveTagInput['pose'], { ok: true }>['rotationScan'];
const G2_LOG: ReadonlyArray<readonly [number, V]> = [
  [7474, [-0.143, 0.871, -0.338]], [9603, [0.043, 1.053, -0.163]], [11734, [0.2, 0.921, -0.411]], [14495, [0.712, 0.84, -1.035]],
];
const quad2 = (cx: number): Quad2 => [[cx - 0.03, 0.53], [cx + 0.03, 0.53], [cx + 0.03, 0.47], [cx - 0.03, 0.47]];
const ingest = (tracker: LiveTagTracker, position: V, atMs: number, corners: Quad2) => tracker.ingest({
  tagId: 2, corners, sizeM: 0.1, capturedAtMs: atMs,
  pose: { ok: true, positionScan: position, rotationScan: IDENTITY, reprojectionErrorNorm: 0.0002, distanceM: 0.43, capturedAtMs: atMs },
});
/** The camera of the phone has drifted: whatever is anchored in the world is drawn far away from where the tag really is. */
const driftedCamera = (point: Vec3) => ({ u: 0.9 + point[0] * 0.2, v: 0.1 });
const meanU = (points: number[][]) => points.reduce((s, p) => s + p[0], 0) / points.length;

describe('HUD-DRIFT-01: poses that contradict the anchor AND each other never re-anchor', () => {
  it('the recorded G2 sequence leaves the HUD at the recognised tag, not at a world square that moved', () => {
    const tracker = new LiveTagTracker();
    G2_LOG.forEach(([t, position], i) => ingest(tracker, position, t, quad2(0.3 + i * 0.05)));
    const state = tracker.states()[0];
    // the anchor still holds the first, plausible pose: three disagreeing outliers are not a new position
    expect(state.cornersWorld![0][0]).toBeCloseTo(-0.143 - 0.05, 3);
    expect(tracker.outliersRejected).toBe(3);
    expect(state.worldTrusted).toBe(false);
    // the quad is the recognition of the latest frame (capture-time corners), regardless of where the drifted world would put the anchor
    const [quad] = liveTagOverlayQuads(tracker.states(), driftedCamera);
    expect(quad.style).toBe('provisional');
    expect(meanU(quad.points)).toBeCloseTo(0.45, 6);
  });

  it('three outliers that agree with each other (the tag really was re-measured elsewhere) do re-anchor, and trust returns', () => {
    const tracker = new LiveTagTracker();
    ingest(tracker, [0, 1, -1], 1000, quad2(0.4));
    for (let i = 0; i < 3; i++) ingest(tracker, [0.5 + 0.005 * i, 1, -1], 1330 + i * 330, quad2(0.4));
    const state = tracker.states()[0];
    expect(state.worldTrusted).toBe(true);
    expect(state.cornersWorld![0][0]).toBeCloseTo(0.5 + 0.01 - 0.05, 3);
    expect(liveTagOverlayQuads(tracker.states(), (p) => ({ u: p[0], v: 0.5 }))[0].style).toBe('anchored');
  });

  it('an interleaved good pose resets the disagreement: two outliers, one agreeing pose, one more outlier is still no re-anchor', () => {
    const tracker = new LiveTagTracker();
    ingest(tracker, [0, 1, -1], 1000, quad2(0.4));
    ingest(tracker, [0.6, 1, -1], 1330, quad2(0.4));
    ingest(tracker, [-0.7, 1, -1], 1660, quad2(0.4));       // disagrees with the previous outlier too
    ingest(tracker, [0.6, 1.0, -1], 1990, quad2(0.4));
    expect(tracker.states()[0].cornersWorld![0][0]).toBeCloseTo(-0.05, 3);
    expect(tracker.states()[0].worldTrusted).toBe(false);
  });
});

describe('HUD-DRIFT-02: approaching a tag and drift of the position keep the frame on the tag', () => {
  it('a steady approach (consistent poses) stays trusted and is drawn from the world through the current camera', () => {
    const tracker = new LiveTagTracker();
    for (let i = 0; i < 12; i++) ingest(tracker, [0.1 + 0.002 * i, 1, -0.9], 1000 + i * 330, quad2(0.4));
    expect(tracker.states()[0].worldTrusted).toBe(true);
    expect(tracker.outliersRejected).toBe(0);
    const [quad] = liveTagOverlayQuads(tracker.states(), (p) => ({ u: 0.5 + p[0], v: 0.5 }));
    expect(quad.style).toBe('anchored');
    expect(meanU(quad.points)).toBeCloseTo(0.5 + 0.1 + 0.022, 2);
  });

  it('a slow position drift (each step below the jump limit) is followed, not rejected', () => {
    const tracker = new LiveTagTracker();
    for (let i = 0; i < 20; i++) ingest(tracker, [0.04 * i, 1, -0.9], 1000 + i * 330, quad2(0.4));
    expect(tracker.outliersRejected).toBe(0);
    expect(tracker.states()[0].worldTrusted).toBe(true);
  });
});

describe('HUD-DRIFT-03: loss of the viewer tracking withdraws the world square (anchor_pose_null, gap 1526 ms)', () => {
  it('the square is not drawn from the world after tracking is lost; a fresh recognition still is, then nothing', () => {
    const tracker = new LiveTagTracker();
    ingest(tracker, [0.1, 1, -0.9], 1000, quad2(0.4));
    expect(liveTagOverlayQuads(tracker.states(), driftedCamera)[0].style).toBe('anchored');
    tracker.setViewerTracking(false);
    expect(tracker.states()[0].worldTrusted).toBe(false);
    // still in view: the recognition of its own moment (capture-time corners)
    const [fresh] = liveTagOverlayQuads(tracker.states(), driftedCamera);
    expect(fresh.style).toBe('provisional');
    expect(meanU(fresh.points)).toBeCloseTo(0.4, 6);
    // 500 ms without a sighting: the frozen 2D recognition is withdrawn too (never a stale 3D square)
    tracker.tick(1000 + 600);
    expect(liveTagOverlayQuads(tracker.states(), driftedCamera)).toEqual([]);
    tracker.tick(1000 + 1526);
    expect(liveTagOverlayQuads(tracker.states(), driftedCamera)).toEqual([]);
  });

  it('after tracking returns, trust comes back with the first pose that agrees with the anchor', () => {
    const tracker = new LiveTagTracker();
    ingest(tracker, [0.1, 1, -0.9], 1000, quad2(0.4));
    tracker.setViewerTracking(false);
    tracker.setViewerTracking(true);
    expect(tracker.states()[0].worldTrusted).toBe(false);
    ingest(tracker, [0.105, 1, -0.9], 3000, quad2(0.4));
    expect(tracker.states()[0].worldTrusted).toBe(true);
  });

  it('a viewer pose that jumps between two frames (the world is re-based) withdraws the squares at once; hand motion does not', () => {
    const tracker = new LiveTagTracker();
    ingest(tracker, [0.1, 1, -0.9], 1000, quad2(0.4));
    for (let i = 0; i < 30; i++) tracker.setViewerPosition([0.05 * i * 0.2, 1.2, 0.3]);       // 1 cm per frame: a hand
    expect(tracker.states()[0].worldTrusted).toBe(true);
    expect(tracker.viewerJumps).toBe(0);
    tracker.setViewerPosition([0.29, 1.7, 0.3]);                                                // 0.5 m in one frame: the tracking re-based the world
    expect(tracker.states()[0].worldTrusted).toBe(false);
    expect(tracker.viewerJumps).toBe(1);
    expect(liveTagOverlayQuads(tracker.states(), driftedCamera)[0].points.map((p) => p[0])).toEqual(quad2(0.4).map((p) => p[0]));
  });

  it('keeps the continuous roll untouched: the tracker has no notion of rotation (HUD rotation is drawn by the overlay)', () => {
    expect(Object.keys(new LiveTagTracker())).not.toContain('roll');
  });
});
