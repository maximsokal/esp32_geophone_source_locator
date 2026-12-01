import { existsSync, readdirSync, readFileSync } from 'node:fs';
import { resolve } from 'node:path';
import { describe, expect, it } from 'vitest';

import {
  evaluateRelock,
  recentTagObservations,
  relockBaseTags,
  relockStillHolds,
  RELOCK_MAX_RMS_MM,
  type RelockBaseTag,
  type RelockTransform,
} from '../../src/xr/fiducial/continuationRelocalization';
import { baseToExtensionLocalFloor } from '../../src/xr/fiducial/referenceOverlay';
import { fuseTagObservations, type TagObservation } from '../../src/xr/fiducial/tagObservationFusion';
import { decodeTagPositions } from '../../src/xr/fiducial/tagPositionsArtifact';
import { decodeScanArtifact } from '../../src/xr/scanArtifact';
import { previewContinuationRegistration, registerAndMergeScanContinuation } from '../../src/xr/scanContinuation';
import { continuationGate } from '../../src/xr/continuationOutcome';
import { createScanIdentity } from '../../src/xr/scanIdentity';

/*
 * Replay of the real phone-lab run 2026-11-22 12:41 (OBJ_0001): the first scan A, saved with its tag layout, and the Continue B that the phone could not
 * merge (SCAN_CONTINUATION_REJECTED "alignment is ambiguous"; XR_RELOCK_UNAVAILABLE baseTags=1 because only G4 of the four usable tags was "confirmed").
 *
 * The fixtures are what the phone logged and saved: the XR_TAG_POSE samples of both sessions (WebXR local-floor metres, with the camera position) and
 * the 872-byte tag-positions-v1.json written for scan-crc32:26cb7bca. Nothing here is synthetic except the way the samples are fed to the fusion.
 */
const DIR = resolve(__dirname, '../fixtures/phone-lab-2026-11-22');
interface Pose { tagId: number; x: number; y: number; z: number; cam: [number, number, number]; t: number }
const poses = JSON.parse(readFileSync(resolve(DIR, 'tag-poses.json'), 'utf-8')) as { sessionA: Pose[]; sessionB: Pose[] };
const savedLayoutText = readFileSync(resolve(DIR, 'tag-positions-v1.json'), 'utf-8');
const SCAN_ID = 'scan-crc32:26cb7bca';

const observations = (samples: readonly Pose[]): TagObservation[] =>
  samples.map((pose) => ({ tagId: pose.tagId, positionScan: [pose.x, pose.y, pose.z] as const, cameraPosition: pose.cam, capturedAtMs: pose.t }));

describe('the real saved layout of scan A', () => {
  const layout = decodeTagPositions(savedLayoutText)!;

  it('is the layout the phone saved: five nodes, only G4 confirmed, the others seen 2-4 times from 1-3 views', () => {
    expect(layout.scan_frame_id).toBe(SCAN_ID);
    expect(layout.nodes.map((node) => [node.tag_id, node.confirmed, node.observations, node.views])).toEqual([
      [0, false, 4, 3], [1, false, 3, 2], [2, false, 4, 2], [3, false, 2, 1], [4, true, 6, 4],
    ]);
  });

  it('gives FOUR anchors, not one (the failure of this run: baseTags=1 left the Continue without any tie to A)', () => {
    const base = relockBaseTags(layout, SCAN_ID);
    expect(base.map((tag) => tag.tagId)).toEqual([0, 1, 2, 4]);          /* G3 (2 sightings, 1 view) stays out */
    const confirmedOnly = layout.nodes.filter((node) => node.confirmed);
    expect(confirmedOnly).toHaveLength(1);
  });
});

describe('the real tags of session B against the saved layout of A', () => {
  const base = relockBaseTags(decodeTagPositions(savedLayoutText)!, SCAN_ID);
  const fusionB = fuseTagObservations(observations(poses.sessionB), { minObservations: 3, minIndependentViews: 2 });

  it('locks B to A from the tags the phone actually saw, within the agreed gates', () => {
    const state = evaluateRelock(base, fusionB);
    expect(state.reason, JSON.stringify({ found: state.found, rms: state.rmsMm })).toBeNull();
    expect(state.phase).toBe('locked');
    expect(state.foundTagIds).toEqual([0, 1, 2, 4]);
    expect(state.usedTagIds.length).toBeGreaterThanOrEqual(3);
    expect(state.rmsMm!).toBeLessThanOrEqual(RELOCK_MAX_RMS_MM);
    expect(state.rmsMm!).toBeGreaterThan(0);
    /* What the real tags give (pinned so that a change of the gates or of the fit is noticed): yaw 44.8 degrees, MAIN-frame offset about (0.13, -0.86, 0) m. */
    expect(state.transform!.yaw).toBeCloseTo(0.781, 2);
    expect(state.transform!.tx).toBeCloseTo(0.130, 2);
    expect(state.transform!.ty).toBeCloseTo(-0.856, 2);
    expect(Math.abs(state.transform!.tz)).toBeLessThan(0.02);
    expect(state.usedTagIds).toEqual([0, 1, 2, 4]);
  });

  it('agrees with the independent geometric estimate the overlap search made in the same run, which it rejected as ambiguous', () => {
    /* SCAN_CONTINUATION_REJECTED diagnostics of this run: the best candidate of the point-cloud search (274 inliers, 30% overlap, RMS 8.3 cm). */
    const searchYaw = 0.81973859373965;
    const searchTranslation = [0.18463630080482807, -0.7937474261455264, -0.001764565938870477];
    const state = evaluateRelock(base, fusionB);
    const shift = Math.hypot(state.transform!.tx - searchTranslation[0], state.transform!.ty - searchTranslation[1], state.transform!.tz - searchTranslation[2]);
    expect(shift, 'metres between the tag lock and the overlap search').toBeLessThan(0.12);
    expect(Math.abs(state.transform!.yaw - searchYaw), 'radians between them').toBeLessThan(0.05);
  });

  it('the lock maps each saved tag of A onto where session B saw it (the overlay of A would sit on the real tags)', () => {
    const state = evaluateRelock(base, fusionB);
    expect(state.phase).toBe('locked');
    for (const tagId of state.usedTagIds) {
      const savedA = base.find((tag) => tag.tagId === tagId) as RelockBaseTag;
      const drawn = baseToExtensionLocalFloor([savedA.positionMm[0] / 1000, savedA.positionMm[1] / 1000, savedA.positionMm[2] / 1000], state.transform!);
      const seen = fusionB.byTagId[tagId as 0 | 1 | 2 | 3 | 4]!.positionScan;
      expect(Math.hypot(drawn[0] - seen[0], drawn[1] - seen[1], drawn[2] - seen[2]) * 1000, `tag ${tagId}`).toBeLessThan(40);
    }
  });

  it('is the same lock in any order the samples were logged', () => {
    const shuffled = [...poses.sessionB].reverse();
    const state = evaluateRelock(base, fuseTagObservations(observations(shuffled), { minObservations: 3, minIndependentViews: 2 }));
    const reference = evaluateRelock(base, fusionB);
    expect(state.phase).toBe('locked');
    expect(state.transform!.yaw).toBeCloseTo(reference.transform!.yaw, 9);
    expect(state.transform!.tx).toBeCloseTo(reference.transform!.tx, 9);
  });

  it('refuses to lock when two of the real tags are swapped (the guard against a mixed-up tag works on real numbers)', () => {
    const swapped = poses.sessionB.map((pose) => (pose.tagId === 1 ? { ...pose, tagId: 2 } : pose.tagId === 2 ? { ...pose, tagId: 1 } : pose));
    const state = evaluateRelock(base, fuseTagObservations(observations(swapped), { minObservations: 3, minIndependentViews: 2 }));
    expect(state.phase).toBe('relocalizing');
  });

  it('waits when B has seen fewer than three of the tags', () => {
    const two = poses.sessionB.filter((pose) => pose.tagId === 0 || pose.tagId === 1);
    const state = evaluateRelock(base, fuseTagObservations(observations(two), { minObservations: 3, minIndependentViews: 2 }));
    expect(state).toMatchObject({ phase: 'relocalizing', reason: 'need_more_tags' });
  });
});

describe('the real tags of session A against its own saved layout (the pipeline must give the identity)', () => {
  it('locks with a transform equal to the identity within a few millimetres', () => {
    const base = relockBaseTags(decodeTagPositions(savedLayoutText)!, SCAN_ID);
    const state = evaluateRelock(base, fuseTagObservations(observations(poses.sessionA), { minObservations: 3, minIndependentViews: 2 }));
    expect(state.phase).toBe('locked');
    expect(Math.abs(state.transform!.yaw)).toBeLessThan(0.02);
    expect(Math.hypot(state.transform!.tx, state.transform!.ty, state.transform!.tz) * 1000).toBeLessThan(20);
  });
});

/*
 * The real point cloud of scan A (3,249 stable points), which is too large for the repository: read from the phone-lab saves when they are present, skipped
 * otherwise, never faked. B is made from A itself: the half of A that a second pass would see again, taken into session B's frame by the INVERSE of the
 * lock the real tags gave and jittered by 8 mm, so the only unknown in the merge is the registration.
 */
const SAVES = resolve(__dirname, '../../../logs/phone-lab/2026-11-22_124115/saves');
describe.skipIf(!existsSync(SAVES))('the real cloud of scan A merged through the tag lock (the Continue the phone could not merge)', () => {
  const scanFile = (): Uint8Array => new Uint8Array(readFileSync(resolve(SAVES, readdirSync(SAVES).find((entry) => entry.includes('_scan_'))!)));
  const lock = (() => {
    const base = relockBaseTags(decodeTagPositions(savedLayoutText)!, SCAN_ID);
    return evaluateRelock(base, fuseTagObservations(observations(poses.sessionB), { minObservations: 3, minIndependentViews: 2 })).transform!;
  })();

  function extensionFrom(base: ReturnType<typeof decodeScanArtifact>) {
    const c = Math.cos(-lock.yaw); const s = Math.sin(-lock.yaw);
    const keep: number[] = [];
    const sorted = Array.from({ length: base.pointCount }, (_, i) => base.positions[i * 3]).sort((a, b) => a - b);
    const median = sorted[Math.floor(sorted.length / 2)];
    for (let i = 0; i < base.pointCount; i += 1) if (base.positions[i * 3] >= median - 0.3) keep.push(i);   /* a bit more than half: the overlap plus new ground */
    const positions = new Float32Array(keep.length * 3);
    const normals = new Float32Array(keep.length * 3);
    const confidence = new Float32Array(keep.length);
    const normalConfidence = new Float32Array(keep.length);
    let jitter = 12345;
    const noise = (): number => { jitter = (jitter * 1664525 + 1013904223) >>> 0; return ((jitter / 0xffffffff) - 0.5) * 0.016; };
    keep.forEach((index, row) => {
      const x = base.positions[index * 3] - lock.tx; const y = base.positions[index * 3 + 1] - lock.ty; const z = base.positions[index * 3 + 2] - lock.tz;
      positions[row * 3] = c * x - s * y + noise(); positions[row * 3 + 1] = s * x + c * y + noise(); positions[row * 3 + 2] = z + noise();
      const nx = base.normals[index * 3]; const ny = base.normals[index * 3 + 1];
      normals[row * 3] = c * nx - s * ny; normals[row * 3 + 1] = s * nx + c * ny; normals[row * 3 + 2] = base.normals[index * 3 + 2];
      confidence[row] = base.confidence[index]; normalConfidence[row] = base.normalConfidence[index];
    });
    return { ...base, positions, normals, confidence, normalConfidence, pointCount: keep.length };
  }

  it('merges: the seeded registration accepts the real A and a SYNTHETIC extension derived from it (the real B cloud of that run was never saved, so this proves the registration path, not the phone capture)', () => {
    const base = decodeScanArtifact(scanFile());
    const extension = extensionFrom(base);
    expect(base.pointCount).toBe(3249);
    const seeded = registerAndMergeScanContinuation(base, extension, undefined, lock);
    expect(seeded.ok, seeded.ok ? '' : `${seeded.reason} ${JSON.stringify(seeded.diagnostics)}`).toBe(true);
    if (!seeded.ok) return;
    expect(seeded.diagnostics.inliers).toBeGreaterThan(100);
    expect(seeded.diagnostics.rmsMeters).toBeLessThan(0.05);
    expect(seeded.diagnostics.runtimeOperations?.yawHypotheses).toBe(0);
    expect(Math.hypot(seeded.extensionToBase.tx - lock.tx, seeded.extensionToBase.ty - lock.ty, seeded.extensionToBase.tz - lock.tz)).toBeLessThan(0.1);
    expect(Math.abs(seeded.extensionToBase.yaw - lock.yaw)).toBeLessThan(0.05);
    expect(seeded.snapshot.pointCount).toBeGreaterThanOrEqual(base.pointCount);                       /* the merge never loses what A had */
  });
});

/*
 * A Continue the phone rejected leaves its REAL B cloud (and the tag-derived transform it had) in the run's saves, captured by the Phone Lab server
 * (`continuation_b_rejected`, `continuation_seed_json`; see src/xr/phoneLabCapture.ts). Replays the newest such capture against the scan A saved in the same
 * run. Skipped, never faked, while no run has captured one.
 */
const LAB_RUNS = resolve(__dirname, '../../../logs/phone-lab');
const PHYSICAL_224122 = resolve(LAB_RUNS, '2026-11-30_224122/saves');
const PHYSICAL_121000 = resolve(LAB_RUNS, '2026-12-01_121000/saves');
const PHYSICAL_165351 = resolve(LAB_RUNS, '2026-11-30_165351/saves');
it.skipIf(!existsSync(PHYSICAL_165351))('replays the 165351 collinear rejection at the real Continue entry', () => {
  const read = (name:string) => new Uint8Array(readFileSync(resolve(PHYSICAL_165351,name)));
  const scan=read('2026-11-30T14-55-27-549Z_scan_51239.bin');
  const base=decodeScanArtifact(scan);
  const rejected=decodeScanArtifact(read('2026-11-30T14-55-58-520Z_continuation_b_rejected_34672.bin'));
  const final=read('2026-11-30T14-56-48-708Z_scan_89027.bin');
  const initialTags=decodeTagPositions(new TextDecoder().decode(read('2026-11-30T14-55-27-860Z_tags_866.bin')));
  const finalTags=decodeTagPositions(new TextDecoder().decode(read('2026-11-30T14-56-49-038Z_tags_620.bin')));
  const first=JSON.parse(new TextDecoder().decode(read('2026-11-30T14-55-58-525Z_continuation_seed_json_374.bin')));
  const later=JSON.parse(new TextDecoder().decode(read('2026-11-30T14-56-48-326Z_continuation_seed_json_1883.bin')));
  expect(initialTags).toMatchObject({scan_frame_id:createScanIdentity(scan).frameId,nodes:Array(5).fill(expect.any(Object))});
  expect(finalTags).toMatchObject({scan_frame_id:createScanIdentity(final).frameId,nodes:Array(3).fill(expect.any(Object))});
  expect(base.pointCount).toBe(614);
  expect(rejected.pointCount).toBeGreaterThan(0);
  expect(decodeScanArtifact(final).pointCount).toBeGreaterThan(base.pointCount);
  expect(continuationGate(first.seed,first.relock)).toMatchObject({ok:false,code:'collinear'});
  expect(later).toMatchObject({state:'success',relock:{supportTagIds:[0,1,2]},diagnostics:{inliers:144}});
});
it.skipIf(!existsSync(PHYSICAL_121000))('replays the accepted 121000 physical clouds and recorded seed',()=>{
  const files=readdirSync(PHYSICAL_121000).sort();
  const read=(kind:string)=>new Uint8Array(readFileSync(resolve(PHYSICAL_121000,files.find(name=>name.includes(kind))!)));
  const base=decodeScanArtifact(read('_scan_'));
  const extension=decodeScanArtifact(read('_continuation_b_merged_'));
  const logged=JSON.parse(new TextDecoder().decode(read('_continuation_seed_json_')));
  expect(logged.diagnostics).toMatchObject({inliers:246,tagRefinement:'kept_seed'});
  expect([base.pointCount,extension.pointCount]).toEqual([1096,1707]);
  // The archive contains the seed and both clouds, without the original tag observation pairs.
  const replay=registerAndMergeScanContinuation(base,extension,undefined,logged.seed);
  expect(replay.ok).toBe(true);
});
describe.each([
  { run:'2026-12-01_121000', points:[1096,1707], inliers:119, rms:0.062554 },
  { run:'2026-11-30_224122', points:[2211,7735], inliers:73, rms:0.069755 },
])('physical HIGH preview $run', ({run,points,inliers,rms}) => {
  const dir = resolve(LAB_RUNS, run, 'saves');
  it.skipIf(!existsSync(dir))('estimates overlap at the recorded tag pose and detects a grossly displaced pose', () => {
    const files = readdirSync(dir).sort();
    const read = (kind: string) => new Uint8Array(readFileSync(resolve(dir, files.find(name => name.includes(kind))!)));
    const base = decodeScanArtifact(read('_scan_'));
    const extension = decodeScanArtifact(read('_continuation_b_'));
    const {seed} = JSON.parse(new TextDecoder().decode(read('_continuation_seed_json_')));
    const sample = (positions: Float32Array, count: number) => Float32Array.from({length:count*3}, (_,i) =>
      positions[3*Math.floor(Math.floor(i/3)*positions.length/3/count)+i%3]);
    expect([base.pointCount,extension.pointCount]).toEqual(points);
    const a = sample(base.positions,900);
    const b = sample(extension.positions,320);
    const preview = previewContinuationRegistration(a,b,seed);
    expect(preview).toMatchObject({result:{ready:true,inliers},descriptorMs:0});
    expect(preview.result!.rmsMeters).toBeCloseTo(rms,5);
    expect(previewContinuationRegistration(a,b,{...seed,tx:seed.tx+10}).result).toMatchObject({ready:false,inliers:0});
  });
});
describe.skipIf(!existsSync(PHYSICAL_224122))('physical Continue 224122', () => {
  it('accepts the real extension at the recorded tag pose without relaxing the RMS gate', () => {
    const bytes = (name: string) => new Uint8Array(readFileSync(resolve(PHYSICAL_224122, name)));
    const a = decodeScanArtifact(bytes('2026-11-30T20-43-27-793Z_scan_133199.bin'));
    const b = decodeScanArtifact(bytes('2026-11-30T20-46-09-619Z_continuation_b_rejected_573064.bin'));
    const { seed, diagnostics } = JSON.parse(new TextDecoder().decode(bytes('2026-11-30T20-46-09-459Z_continuation_seed_json_1459.bin')));
    const tags = decodeTagPositions(new TextDecoder().decode(bytes('2026-11-30T20-43-28-465Z_tags_870.bin')));
    expect(tags.nodes.filter(node => node.confirmed)).toHaveLength(5);
    expect([a.pointCount,b.pointCount,diagnostics.inliers]).toEqual([2211,7735,115]);
    expect(diagnostics.rmsMeters).toBeGreaterThan(0.07);
    const result = registerAndMergeScanContinuation(a,b,undefined,seed);
    expect(result.ok).toBe(true);
    if (!result.ok) return;
    expect(result.diagnostics).toMatchObject({ sampling:'voxel', inliers:193 });
    expect(result.diagnostics.rmsMeters).toBeCloseTo(0.054908,5);
    expect(result.extensionToBase).toEqual(seed);
    expect(result.snapshot.pointCount).toBeGreaterThan(a.pointCount);
  });
});
function newestCapture(): { dir: string; b: string; seed: string | null; scan: string } | null {
  if (!existsSync(LAB_RUNS)) return null;
  const runs = readdirSync(LAB_RUNS).sort().reverse();
  for (const run of runs) {
    const dir = resolve(LAB_RUNS, run, 'saves');
    if (!existsSync(dir)) continue;
    const files = readdirSync(dir).sort();
    const b = files.filter((name) => name.includes('_continuation_b_rejected_')).pop();
    const scan = files.filter((name) => name.includes('_scan_')).shift();       /* A is the first scan saved in the run */
    if (b === undefined || scan === undefined) continue;
    const seed = files.filter((name) => name.includes('_continuation_seed_json_')).pop() ?? null;
    return { dir, b, seed, scan };
  }
  return null;
}
const captured = newestCapture();
describe.skipIf(captured === null)('a real captured B cloud of a rejected Continue (needs a Phone Lab run that captured one)', () => {
  it('is decodable, and its merge with the saved A is decided with the transform the tags gave', () => {
    const { dir, b, seed, scan } = captured!;
    const base = decodeScanArtifact(new Uint8Array(readFileSync(resolve(dir, scan))));
    const extension = decodeScanArtifact(new Uint8Array(readFileSync(resolve(dir, b))));
    expect(extension.pointCount).toBeGreaterThan(0);
    const logged = seed === null ? null : JSON.parse(readFileSync(resolve(dir, seed), 'utf-8')) as { seed: { yaw: number; tx: number; ty: number; tz: number } | null };
    const result = registerAndMergeScanContinuation(base, extension, undefined, logged?.seed ?? null);
    if (logged?.seed != null) {
      /* The tags had locked B to A: the merge must now be accepted. A rejection here is the bug this replay exists to catch. */
      expect(result.ok, result.ok ? '' : `${result.reason} ${JSON.stringify(result.diagnostics)}`).toBe(true);
    } else {
      /* No lock was available: the old search decides, and it must give a reasoned verdict. */
      if (!result.ok) expect(result.reason.length).toBeGreaterThan(0);
    }
  });
});

/*
 * Run 2026-11-22 16:33. The Continue found G4, G3 and G1 (the three tags saved for scan A) once each for a few seconds, from one place each, and never
 * locked: the lock then asked for two independent views per tag, no points were gathered, and the scan was withheld. These are the XR_TAG_POSE samples it
 * logged and the 870-byte layout it had saved for A (scan-crc32:47789e9f). They show that a single glance already agrees with A to a few millimetres,
 * which is why one view is enough for the lock (the distance gate stays).
 */
describe('run 2026-11-22 16:33: the tags seen once each already agree with the saved layout', () => {
  const DIR_B = resolve(__dirname, '../fixtures/phone-lab-2026-11-22b');
  const layout = decodeTagPositions(readFileSync(resolve(DIR_B, 'tag-positions-v1.json'), 'utf-8'))!;
  const samples = JSON.parse(readFileSync(resolve(DIR_B, 'tag-poses-b.json'), 'utf-8')) as Array<{ tagId: number; x: number; y: number; z: number }>;
  const base = relockBaseTags(layout, layout.scan_frame_id);

  it('A saved tags 0, 1, 3 and 4 as anchors (it confirmed 1, 3, 4 and saw 0 three times)', () => {
    expect(base.map((tag) => tag.tagId)).toEqual([0, 1, 3, 4]);
  });

  it('every pairwise distance between the glanced tags matches the saved layout within the lock tolerance', () => {
    const inA = new Map(base.map((tag) => [tag.tagId, tag.positionMm]));
    for (let i = 0; i < samples.length; i += 1) for (let j = i + 1; j < samples.length; j += 1) {
      const a = samples[i]; const b = samples[j];
      const dB = Math.hypot(a.x - b.x, a.y - b.y, a.z - b.z) * 1000;               /* distances do not depend on the axis convention */
      const pa = inA.get(a.tagId)!; const pb = inA.get(b.tagId)!;
      const dA = Math.hypot(pa[0] - pb[0], pa[1] - pb[1], pa[2] - pb[2]);
      expect(Math.abs(dA - dB), `tags ${a.tagId}-${b.tagId}: A ${dA.toFixed(0)} mm, B ${dB.toFixed(0)} mm`).toBeLessThan(25);
    }
  });

  it('locks from three tags seen from ONE view each, as the operator actually looked', () => {
    const obs = (tagId: number, x: number, y: number, z: number, n = 4) => Array.from({ length: n }, (_, k) => ({
      tagId, positionScan: [x, y, z] as const, cameraPosition: [x, y + 0.4, z] as const, capturedAtMs: 1000 * tagId + k * 40,    /* still camera: no baseline */
    }));
    const all = samples.flatMap((sample) => obs(sample.tagId, sample.x, sample.y, sample.z));
    const state = evaluateRelock(base, fuseTagObservations(all, { minObservations: 3, minIndependentViews: 1 }));
    expect(state.phase, JSON.stringify({ reason: state.reason, found: state.found, rms: state.rmsMm })).toBe('locked');
    expect(state.usedTagIds).toEqual([1, 3, 4]);
    expect(state.rmsMm!).toBeLessThanOrEqual(RELOCK_MAX_RMS_MM);
  });
});

/*
 * Run 2026-11-22 17:52 (OBJ_0001): a Continue locked on tags 0, 2, 3 (RMS 8.1 mm) and lost the lock two seconds later (XR_RELOCK_LOST); it never found it again, so
 * the merge fell back to the overlap search (RMS 97 mm, 31% overlap) and the merged mesh came out as double layers. These are the XR_TAG_POSE samples that run
 * logged and the 871-byte layout saved for its first scan.
 */
describe('run 2026-11-22 17:52: the lock found on 0, 2, 3 must survive the next sightings', () => {
  const DIR_C = resolve(__dirname, '../fixtures/phone-lab-2026-11-22c');
  const layout = decodeTagPositions(readFileSync(resolve(DIR_C, 'tag-positions-v1.json'), 'utf-8'))!;
  const poses = JSON.parse(readFileSync(resolve(DIR_C, 'tag-poses-b.json'), 'utf-8')) as Array<{ tagId: number; x: number; y: number; z: number; cam: [number, number, number]; t: number }>;
  const base = relockBaseTags(layout, layout.scan_frame_id);
  /** Each logged sighting stands for a short burst (the tracker saw each tag 3 or more times per sample). */
  const observationsUpTo = (limit: number): TagObservation[] => poses.filter((pose) => pose.t <= limit).flatMap((pose) => [0, 1, 2].map((k) => ({
    tagId: pose.tagId, positionScan: [pose.x, pose.y, pose.z] as const, cameraPosition: pose.cam, capturedAtMs: pose.t + k,
  })));
  const STEPS = [432643, 434793, 437041, 439189, 443923, 446752, 449589];
  const fuse = (observations: TagObservation[]) => fuseTagObservations(observations, { minObservations: 3, minIndependentViews: 1 });

  it('A saved all five tags as anchors', () => {
    expect(base.map((tag) => tag.tagId)).toEqual([0, 1, 2, 3, 4]);
  });

  it('WITHOUT the recency window the lock found first is refused by the very next sightings: tag 3 seen 80 s earlier is 5 cm off (the failure of the run)', () => {
    const first = evaluateRelock(base, fuse(observationsUpTo(STEPS[0])));
    expect(first.phase).toBe('locked');
    expect(first.usedTagIds).toEqual([0, 2, 3]);
    expect(first.rmsMm!).toBeLessThan(RELOCK_MAX_RMS_MM);
    const next = evaluateRelock(base, fuse(observationsUpTo(STEPS[1])));
    expect(next.phase).toBe('relocalizing');
    expect(next.reason).toBe('residual_too_high');
    expect(relockStillHolds(first.transform!, next), 'this is the XR_RELOCK_LOST of the log').toBe(false);
  });

  it('WITH it, the lock is found on four tags, never drops over the whole walk, and moves by less than a millimetre between sightings', () => {
    let held: RelockTransform | null = null;
    for (const step of STEPS) {
      const state = evaluateRelock(base, fuse(recentTagObservations(observationsUpTo(step))));
      expect(state.phase, `at ${step}: ${state.reason}`).toBe('locked');
      expect(state.usedTagIds).toEqual([0, 2, 3, 4]);
      expect(state.rmsMm!).toBeLessThan(RELOCK_MAX_RMS_MM);
      if (held !== null) {
        expect(relockStillHolds(held, state)).toBe(true);
        expect(Math.hypot(state.transform!.tx - held.tx, state.transform!.ty - held.ty, state.transform!.tz - held.tz) * 1000).toBeLessThan(2);
        expect(Math.abs(state.transform!.yaw - held.yaw)).toBeLessThan(0.001);
      }
      held = state.transform;
    }
    expect(held!.yaw * 57.2958).toBeCloseTo(-66.03, 1);                                    /* the overlap search of the run said -65.9 degrees */
  });

  it('keeps only the latest sightings of each tag, and everything of a tag whose sightings are all recent', () => {
    const observation = (tagId: number, t: number): TagObservation => ({ tagId, positionScan: [0, 0, 0], capturedAtMs: t });
    const kept = recentTagObservations([observation(3, 1000), observation(3, 100_000), observation(3, 100_500), observation(0, 99_000), observation(0, 120_000)], 15_000);
    expect(kept.map((o) => [o.tagId, o.capturedAtMs])).toEqual([[3, 100_000], [3, 100_500], [0, 120_000]]);
    const untimed: TagObservation = { tagId: 1, positionScan: [0, 0, 0] };
    expect(recentTagObservations([untimed, observation(1, 5)], 15_000)).toEqual([untimed, observation(1, 5)]);
  });
});
