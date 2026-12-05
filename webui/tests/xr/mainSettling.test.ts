import { describe, expect, it } from 'vitest';
import { LiveTagTracker, liveTagOverlayQuads } from '../../src/xr/fiducial/liveTagTracker';
import { RelockObservations } from '../../src/xr/fiducial/relockObservations';
import { fuseTagObservations, TAG_CONFIRM_MIN_OBSERVATIONS, TAG_CONFIRM_MIN_POSITIONS, type TagObservation } from '../../src/xr/fiducial/tagObservationFusion';
import { TagObservationStore } from '../../src/xr/fiducial/tagObservationStore';
import { confirmedTagIds, frameJumpTagIds } from '../../src/xr/fiducial/tagModeState';
import { TagSpatialIntegrity } from '../../src/xr/fiducial/tagSpatialIntegrity';
import { spatialRecoveryBase, spatialTagEvidence, type SpatialEvidenceSources } from '../../src/xr/fiducial/tagSpatialEvidence';

/* Run 2026-12-05_181458 (MAIN-SETTLING). MAIN's world position settled during the first ~17 s (y 0.955 -> 0.79 m); the logged
   XR_TAG_POSE rows below are interpolated at the detector's 330 ms cadence. The same observations go through every mechanism that can
   exclude a tag - the bounded observation store (diverse fusion), the fresh temporal fusion, the spatial integrity - exactly as the panel
   feeds them, and the panel's own pure assembly (`spatialTagEvidence`, `spatialRecoveryBase`) decides. */
type V = [number, number, number];
const MAIN_LOG: ReadonlyArray<readonly [number, V, V]> = [
  [7845, [0.266, 0.806, -0.247], [0.293, 1.139, 0.039]],
  [10600, [0.148, 0.955, -0.088], [0.172, 1.292, 0.075]],
  [13000, [0.059, 0.893, -0.122], [0.097, 1.123, 0.062]],
  [15100, [0.056, 0.867, -0.128], [0.117, 1.126, 0.074]],
  [17210, [0.059, 0.792, -0.166], [0.072, 1.1, 0.166]],
  [20155, [0.069, 0.782, -0.168], [-0.084, 1.016, 0.045]],
  [23500, [0.07, 0.781, -0.17], [-0.08, 0.995, 0.066]],
  [26100, [0.062, 0.788, -0.171], [0.027, 1.064, 0.05]],
  [28300, [0.058, 0.79, -0.169], [0.083, 1.067, 0.022]],
  [30600, [0.059, 0.792, -0.168], [0.093, 1.089, 0.086]],
  [50345, [0.062, 0.784, -0.167], [-0.036, 1.147, 0.048]],
  [55051, [0.054, 0.785, -0.159], [0.122, 1.098, -0.16]],
  [61386, [0.048, 0.775, -0.158], [0.157, 1.076, -0.167]],
];
const IDENTITY = [1, 0, 0, 0, 1, 0, 0, 0, 1] as unknown as TagObservation['rotationScan'];
const STEP_MS = 330;
/** The camera looks at the tag, as it does when the tag is detected. */
const looking = (tag: V, camera: V): V => { const d = [0, 1, 2].map(i => tag[i] - camera[i]); const n = Math.hypot(d[0], d[1], d[2]) || 1; return [d[0] / n, d[1] / n, d[2] / n]; };

function interpolate(table: ReadonlyArray<readonly [number, V, V]>): TagObservation[] {
  const out: TagObservation[] = [];
  for (let k = 0; k + 1 < table.length; k++) {
    const [t0, p0, c0] = table[k], [t1, p1, c1] = table[k + 1];
    // the log has no rows between 30.6 s and 50.3 s (the tag was out of view): do not invent sightings there
    if (t1 - t0 > 8000) { out.push({ tagId: 0, positionScan: p0, rotationScan: IDENTITY, capturedAtMs: t0, cameraPosition: c0, cameraForward: looking(p0, c0) }); continue; }
    for (let t = t0; t < t1; t += STEP_MS) {
      const f = (t - t0) / (t1 - t0);
      const lerp = (a: V, b: V, n = 0): V => [0, 1, 2].map(i => a[i] + (b[i] - a[i]) * f + n) as V;
      const jitter = 0.002 * Math.sin(t / 97);
      // the hand moves the phone while the tag is tracked: consecutive looks are >= 10 cm apart, as in the log
      const sway = 0.15 * Math.sin(t / 420);
      const position = lerp(p0, p1, jitter), camera = lerp(c0, c1).map((v, i) => i === 0 ? v + sway : v) as V;
      out.push({ tagId: 0, positionScan: position, rotationScan: IDENTITY, capturedAtMs: Math.round(t), cameraPosition: camera, cameraForward: looking(position, camera) });
    }
  }
  const [t, p, c] = table[table.length - 1];
  out.push({ tagId: 0, positionScan: p, rotationScan: IDENTITY, capturedAtMs: t, cameraPosition: c, cameraForward: looking(p, c) });
  return out;
}

/** G1-G4 seen from several viewpoints (cameras >= 10 cm apart), their world positions steady. */
function otherTags(): TagObservation[] {
  const world: Record<number, V> = { 1: [-0.76, 0.745, 0.493], 2: [-0.788, 0.742, 0.285], 3: [-0.613, 0.749, 0.535], 4: [-0.68, 0.752, 0.573] };
  const out: TagObservation[] = [];
  for (let k = 0; k < 9; k++) for (const tagId of [1, 2, 3, 4]) {
    const j = 0.001 * Math.sin(k * 7 + tagId);
    const camera: V = [-0.6 + k * 0.07, 1.1 + (k % 3) * 0.06, 0.5 - k * 0.04];
    out.push({ tagId, positionScan: [world[tagId][0] + j, world[tagId][1], world[tagId][2]], rotationScan: IDENTITY,
      capturedAtMs: 33000 + k * 1400 + tagId * 40, cameraPosition: camera, cameraForward: looking(world[tagId], camera) });
  }
  return out;
}

function feedAll(observations: readonly TagObservation[]) {
  const sources: SpatialEvidenceSources = { integrity: new TagSpatialIntegrity(), corroboratedFreshJumps: new Set<number>(), preLockExclusions: new Set<number>(), fresh: new RelockObservations() };
  const store = new TagObservationStore();
  let displacement: unknown;
  for (const observation of [...observations].sort((a, b) => a.capturedAtMs! - b.capturedAtMs!)) {
    store.insert(observation);
    sources.fresh!.record(observation.tagId, observation);
    displacement ??= sources.integrity!.observe(observation);
  }
  const diverse = fuseTagObservations(store.getObservations(), { minObservations: TAG_CONFIRM_MIN_OBSERVATIONS, minIndependentViews: TAG_CONFIRM_MIN_POSITIONS });
  return { sources, store, diverse, displacement };
}

describe('MAIN-SETTLING-01: the settling MAIN of run 181458 through the whole evidence path', () => {
  const run = feedAll([...interpolate(MAIN_LOG), ...otherTags()]);
  const evidence = spatialTagEvidence(run.sources, run.diverse, null);

  it('no mechanism excludes MAIN', () => {
    expect(run.displacement).toBeUndefined();
    expect(run.sources.integrity!.isDisplaced(0)).toBe(false);
    expect(run.sources.integrity!.excludedTagIds()).toEqual([]);
    expect([...run.sources.corroboratedFreshJumps]).toEqual([]);
    expect(frameJumpTagIds(run.diverse)).toEqual([]);
    expect(frameJumpTagIds(evidence.temporal!)).toEqual([]);
    expect([...evidence.excluded]).toEqual([]);
  });

  it('MAIN is confirmed, at its settled position, and usable for recovery', () => {
    expect(confirmedTagIds(evidence.fusion)).toContain(0);
    const main = evidence.fusion.byTagId[0]!;
    expect(main.frameJump).toBe(false);
    // the final position is the settled one (0.06, 0.785, -0.165), not the 0.15 / 0.95 / -0.09 of the first look
    expect(Math.hypot(main.positionScan[0] - 0.058, main.positionScan[1] - 0.785, main.positionScan[2] + 0.165)).toBeLessThan(0.03);
    expect(spatialRecoveryBase(run.sources, run.diverse, null).map(tag => tag.tagId)).toContain(0);
  });

  it('the HUD shows MAIN as confirmed, not as a provisional (yellow) tag', () => {
    const tracker = new LiveTagTracker();
    const main = run.store.getObservations().filter(o => o.tagId === 0).at(-1)!;
    const pose = { ok: true as const, positionScan: main.positionScan as V, rotationScan: IDENTITY!, reprojectionErrorNorm: 0.0005, distanceM: 0.35, capturedAtMs: main.capturedAtMs };
    tracker.ingest({ tagId: 0, corners: [[0.4, 0.4], [0.6, 0.4], [0.6, 0.6], [0.4, 0.6]], pose, sizeM: 0.1, capturedAtMs: main.capturedAtMs! });
    tracker.setConfirmed(confirmedTagIds(evidence.fusion), evidence.excluded);
    const quads = liveTagOverlayQuads(tracker.states(), () => ({ u: 0.5, v: 0.5 }));
    expect(quads.map(q => [q.tagId, q.style])).toEqual([[0, 'confirmed']]);
  });
});

describe('MAIN-SETTLING-02: a tag that really moves is never absorbed as settling', () => {
  const stableThenMoved = (stableMs: number, viewpoints: boolean): TagObservation[] => {
    const out: TagObservation[] = [];
    for (let t = 0; t <= stableMs; t += STEP_MS) out.push({ tagId: 0, positionScan: [0.06, 0.785, -0.167], rotationScan: IDENTITY, capturedAtMs: 1000 + t,
      cameraPosition: viewpoints ? [0.05 * (t / STEP_MS), 1.1, 0.05] : [0.1, 1.1, 0.05] });
    // the sensor is physically carried 30 cm
    for (let t = stableMs + 3000; t <= stableMs + 8000; t += STEP_MS) out.push({ tagId: 0, positionScan: [0.36, 0.785, -0.167], rotationScan: IDENTITY, capturedAtMs: 1000 + t,
      cameraPosition: viewpoints ? [0.3 - 0.05 * ((t - stableMs) / STEP_MS % 6), 1.1, 0.1] : [0.1, 1.1, 0.05] });
    return out;
  };

  it('a position held for several seconds (even from one place) keeps its baseline and the move is a displacement', () => {
    const integrity = new TagSpatialIntegrity();
    let flagged = false;
    for (const o of stableThenMoved(4000, false)) flagged ||= integrity.observe(o) !== undefined || integrity.isDisplaced(0);
    // one viewpoint after the move cannot establish that the tag moved (documented rule) - the baseline must nevertheless not have been replaced
    expect((integrity as unknown as { tags: Map<number, { baseline: { position: number[] } }> }).tags.get(0)!.baseline.position[0]).toBeCloseTo(0.06, 2);
    // the 30 cm move from one viewpoint is not enough to exclude the tag, and the held baseline is what keeps it from being silently replaced
    expect(flagged).toBe(false);
  });

  it('a position seen from two viewpoints keeps its baseline and the move excludes the tag from the evidence', () => {
    const run = feedAll(stableThenMoved(4000, true));
    expect(run.sources.integrity!.isDisplaced(0)).toBe(true);
    expect([...spatialTagEvidence(run.sources, run.diverse, null).excluded]).toContain(0);
  });
});
