import { describe, expect, it } from 'vitest';
import { readFileSync } from 'node:fs';

import {
  assessRelockBase,
  consistentRelockTagIds,
  evaluateRelock,
  INITIAL_RELOCK_STATE,
  RELOCK_MAX_RMS_MM,
  relockBaseTags,
  relockLostByJump,
  relockStillHolds,
  suggestRelockTag,
  type RelockBaseTag,
  type RelockTransform,
} from '../../src/xr/fiducial/continuationRelocalization';
import type { FusedTagObservation, TagObservationFusion } from '../../src/xr/fiducial/tagObservationFusion';
import type { TagPositionsArtifact } from '../../src/xr/fiducial/tagPositionsArtifact';
import { decodeTagPositions } from '../../src/xr/fiducial/tagPositionsArtifact';
import { continuationGate } from '../../src/xr/continuationOutcome';
import { decodeScanArtifactWithIdentity } from '../../src/xr/scanArtifact';
import { registerAndMergeScanContinuation } from '../../src/xr/scanContinuation';
import physicalTags from './fixtures/phone-lab-230028-tags.json?raw';
import physicalOutcome from './fixtures/phone-lab-230028-outcome.json?raw';
import lastPhysicalTags from './fixtures/phone-lab-165351-tags.json?raw';
import { evaluateSpatialRelocalization } from '../../src/xr/fiducial/spatialRelocalization';

/* Ground truth: tags in the saved scan A (project frame, Z up, mm) and the same tags as session B sees them in WebXR local-floor (Y up, m). */
const A: readonly RelockBaseTag[] = [
  { tagId: 0, positionMm: [0, 0, 0], uncertaintyMm: 2 },
  { tagId: 1, positionMm: [1500, 200, 30], uncertaintyMm: 3 },
  { tagId: 2, positionMm: [400, 1800, -20], uncertaintyMm: 3 },
  { tagId: 3, positionMm: [-900, 700, 50], uncertaintyMm: 4 },
  { tagId: 4, positionMm: [800, -1200, 10], uncertaintyMm: 4 },
];

/** B -> A is `truth`; the inverse maps an A position into B, then project -> WebXR (x, z, -y). */
function toB(positionMm: readonly [number, number, number], truth: RelockTransform): [number, number, number] {
  const x = positionMm[0] / 1000 - truth.tx; const y = positionMm[1] / 1000 - truth.ty; const z = positionMm[2] / 1000 - truth.tz;
  const c = Math.cos(-truth.yaw); const s = Math.sin(-truth.yaw);
  const px = c * x - s * y; const py = s * x + c * y;
  return [px, z, -py];                                   /* project (px, py, z) -> WebXR local-floor */
}

function fused(tagId: number, positionScan: readonly [number, number, number], overrides: Partial<FusedTagObservation> = {}): FusedTagObservation {
  return {
    tagId, positionScan: [...positionScan], spreadM: 0.002, observationCount: 8, inlierCount: 8, independentViewCount: 4,
    confirmed: true, frameJump: false, jumpSeparationM: null, ...overrides,
  };
}
const fusionOf = (...tags: FusedTagObservation[]): TagObservationFusion => ({
  byTagId: Object.fromEntries(tags.map((tag) => [tag.tagId, tag])) as TagObservationFusion['byTagId'], rejectedCount: 0,
});
const TRUTH: RelockTransform = { yaw: 0.7, tx: 2.5, ty: -1.2, tz: 0.04 };
const seen = (ids: number[], truth = TRUTH, tweak: (id: number, p: [number, number, number]) => [number, number, number] = (_, p) => p) =>
  fusionOf(...ids.map((id) => fused(id, tweak(id, toB(A.find((tag) => tag.tagId === id)!.positionMm, truth)))));

describe('tag-locked re-localisation of a Continue scan (issue #45, gate 1)', () => {
  it('asks for G2 on the physical 165351 collinear lock', () => {
    const artifact = decodeTagPositions(lastPhysicalTags);
    const base = relockBaseTags(artifact, artifact.scan_frame_id);
    const seen = [0,3,4];
    const observations = fusionOf(...base.filter(p=>seen.includes(p.tagId))
      .map(p=>fused(p.tagId,toB(p.positionMm,TRUTH))));
    expect(evaluateRelock(base,observations)).toMatchObject({reason:'collinear',foundTagIds:seen});
    expect(suggestRelockTag(base,seen)).toBe(2);
    expect(suggestRelockTag(base.filter(p=>p.tagId!==2),seen)).toBe(1);
  });
  it.each([[3,1], [4,4], [5,10]])('checks every triangle of %d tags', (count, checked) => {
    const base = A.slice(0,count);
    expect(evaluateRelock(base,seen(base.map(p=>p.tagId)))).toMatchObject({
      candidates:{checked,geometryPassed:checked,passed:checked},usedTagIds:base.map(p=>p.tagId),
    });
  });

  it('finds the physical-fixture alternative hidden by greedy removal', () => {
    const artifact = decodeTagPositions(lastPhysicalTags);
    const base = relockBaseTags(artifact,artifact.scan_frame_id);
    const positions = [[212,-474,839],[-327,416,802],[-126,421,809],[-411,340,898],[-380,275,890]] as const;
    const measured = base.map((p,i)=>fused(p.tagId,toB(positions[i],{yaw:0,tx:0,ty:0,tz:0})));
    const result = evaluateRelock(base,fusionOf(...measured));
    expect(result).toMatchObject({phase:'locked',usedTagIds:[0,1,2],candidates:{checked:10}});
    expect(result.rmsMm).toBeCloseTo(0);
    expect(evaluateSpatialRelocalization(base,fusionOf(...measured))).toMatchObject({checked:10,fit:{support:[0,1,2],mode:'gravity-yaw'}});
    expect(evaluateRelock([...base].reverse(),fusionOf(...measured.reverse()))).toEqual(result);

    // Reference search: solve all 16 subsets with an independent pair-vector
    // yaw calculation, then score their centred residuals.
    const passing: number[][] = [];
    let subsets = 0;
    for (let mask = 0; mask < 32; mask++) {
      const ids = base.map(p => p.tagId).filter(id => (mask & (1 << id)) !== 0);
      if (ids.length < 3) continue;
      subsets++;
      let cross = 0, dot = 0;
      for (const i of ids) for (const j of ids.filter(id => id > i)) {
        const ax = base[i].positionMm[0] - base[j].positionMm[0], ay = base[i].positionMm[1] - base[j].positionMm[1];
        const bx = positions[i][0] - positions[j][0], by = positions[i][1] - positions[j][1];
        cross += bx * ay - by * ax;
        dot += bx * ax + by * ay;
      }
      const yaw = Math.atan2(cross,dot), c = Math.cos(yaw), s = Math.sin(yaw);
      const offsets = ids.map(i => {
        const [x,y,z] = positions[i], [ax,ay,az] = base[i].positionMm;
        return [ax - c * x + s * y, ay - s * x - c * y, az - z];
      });
      const mean = [0,1,2].map(axis => offsets.reduce((sum,p) => sum + p[axis],0) / ids.length);
      const rms = Math.sqrt(offsets.reduce((sum,p) => sum + p.reduce((squared,v,axis) => squared + (v - mean[axis]) ** 2,0),0) / ids.length);
      if (rms <= RELOCK_MAX_RMS_MM) passing.push(ids);
    }
    expect(subsets).toBe(16);
    expect(passing).toEqual([[0,1,2]]);
  });

  it('waits for more evidence when two distinct three-tag alignments have equal support', () => {
    const pivot = {yaw:0.35,tx:0,ty:0,tz:0};
    const a = seen([0,1,2],{yaw:0,tx:0,ty:0,tz:0});
    const b = seen([0,3,4],pivot);
    expect(evaluateRelock(A,a).phase).toBe('locked');
    expect(evaluateRelock(A,b).phase).toBe('locked');
    expect(evaluateRelock(A,{byTagId:{...a.byTagId,...b.byTagId},rejectedCount:0})).toMatchObject({
      reason:'ambiguous',transform:null,usedTagIds:[],candidates:{checked:10},
    });
    expect(continuationGate(TRUTH,{baseTags:5,found:5,needed:3,reason:'ambiguous'})).toEqual({ok:false,code:'ambiguous'});
  });

  it('does not give a perfect but collinear first triple a vote', () => {
    const base = A.map((p,i)=>i<3?{...p,positionMm:[i*400,0,0] as const}:p);
    const state = evaluateRelock(base,fusionOf(...base.map(p=>fused(p.tagId,toB(p.positionMm,TRUTH)))));
    expect(state).toMatchObject({phase:'locked',candidates:{checked:10,geometryPassed:9},usedTagIds:[0,1,2,3,4]});
    expect(state.seedTagIds).not.toEqual([0,1,2]);
  });
  it('replays both real failures and predicts the best additional physical marker', () => {
    expect(new TextEncoder().encode(physicalTags)).toHaveLength(862);
    const artifact = decodeTagPositions(physicalTags);
    const assessment = assessRelockBase(artifact, 'scan-crc32:de7873d5');
    expect(assessment.tags.map(({tagId}) => tagId)).toEqual([1,3,4]);
    expect(assessment.heightMm).toBeCloseTo(4.385692224573105, 8);
    expect(assessment).toMatchObject({ status: 'collinear', suggestedTagIds: [2,0] });
    const perfect = fusionOf(...assessment.tags.map((tag) => fused(tag.tagId, toB(tag.positionMm, TRUTH))));
    expect(evaluateRelock(assessment.tags, perfect)).toMatchObject({reason:'collinear',transform:null});
    for (const extra of [0,2]) {
      const promoted = {...artifact,nodes:artifact.nodes.map((node) => node.tag_id === extra ? {...node,observations:3} : node)};
      expect(assessRelockBase(promoted,artifact.scan_frame_id).status).toBe('ready');
    }
    expect(assessRelockBase(artifact,'scan-crc32:bad').status).toBe('insufficient_tags');
  });

  it.each([[29, 'collinear'], [30, 'ready']] as const)('uses the existing %s mm geometry boundary at preflight', (y, status) => {
    const artifact = decodeTagPositions(physicalTags);
    const coordinates = new Map([[1,[200,0]], [3,[300,0]], [4,[250,y]]]);
    const nodes = artifact.nodes.map((node) => {
      const point = coordinates.get(node.tag_id);
      return point === undefined ? node : {...node, x_mm:point[0],y_mm:point[1],z_mm:0};
    });
    expect(assessRelockBase({...artifact,nodes},artifact.scan_frame_id)).toMatchObject({status,heightMm:y});
  });

  it.each([
    ['extension-1', 'scan-crc32:249abdb2', 1103, 'ambiguous_overlap'],
    ['extension-2', 'scan-crc32:d69d69bc', 16, null],
  ] as const)('replays captured %s and refuses unseeded registration of its real bytes', (file, frame, points, rejection) => {
    const read = (name: string) => decodeScanArtifactWithIdentity(new Uint8Array(readFileSync(new URL(`./fixtures/phone-lab-230028-${name}.bin`, import.meta.url))));
    const base = read('base');
    const extension = read(file);
    expect(base.identity.frameId).toBe('scan-crc32:de7873d5');
    expect(extension.identity.frameId).toBe(frame);
    expect(extension.snapshot.pointCount).toBe(points);
    const { seed, relock } = JSON.parse(physicalOutcome); // identical outcome bytes in both captures
    expect(continuationGate(seed,relock)).toEqual({ok:false,code:'collinear'});
    const unseeded = registerAndMergeScanContinuation(base.snapshot, extension.snapshot);
    expect(unseeded.ok).toBe(false);
    if (rejection === null) expect(unseeded).toMatchObject({reason:expect.stringContaining('120 stable points'),diagnostics:null});
    else expect(unseeded.diagnostics?.rejectionReason).toBe(rejection);
  });
  it('starts waiting: nothing seen is 0/3', () => {
    const state = evaluateRelock(A, fusionOf());
    expect(state).toMatchObject({ phase: 'relocalizing', found: 0, needed: 3, reason: 'need_more_tags', transform: null });
    expect(INITIAL_RELOCK_STATE).toMatchObject({ phase: 'relocalizing', found: 0, needed: 3 });
  });

  it('counts DISTINCT known tags: one tag seen eight times is one, two tags are not enough', () => {
    const one = evaluateRelock(A, fusionOf(fused(0, toB(A[0].positionMm, TRUTH), { observationCount: 80, inlierCount: 80, independentViewCount: 20 })));
    expect(one).toMatchObject({ phase: 'relocalizing', found: 1, reason: 'need_more_tags' });
    expect(evaluateRelock(A, seen([0, 1]))).toMatchObject({ phase: 'relocalizing', found: 2, foundTagIds: [0, 1], reason: 'need_more_tags' });
  });

  it('validates each spare individually against the adopted fit and its pair distances', () => {
    const fusion = seen([0, 1, 2], { yaw: 0, tx: 0, ty: 0, tz: 0 });
    const fit = evaluateRelock(A, fusion);
    const held = { transform: fit.transform!, usedTagIds: fit.usedTagIds, fusion };
    const onlySpares = seen([3, 4], held.transform, (id, [x, y, z]) => [x, y + (id === 4 ? 0.030 : 0.003), z]);
    // A 30 mm error can be hidden in a four-point RMS. It cannot pass the individual 20 mm check.
    expect(consistentRelockTagIds(A, onlySpares, held)).toEqual([0, 1, 2, 3]);
    const overPairLimit = seen([3], held.transform, (_, [x, y, z]) => [x - 0.019, y, z]);
    expect(consistentRelockTagIds(A, overPairLimit, held)).toEqual([0, 1, 2]);
  });

  it('does not count tags A does not know, A did not confirm, or B has not seen reliably', () => {
    const unknown = fusionOf(fused(7, [1, 1, -1]), fused(8, [2, 1, -1]), fused(9, [1, 1, -2]));
    expect(evaluateRelock(A, unknown).found).toBe(0);
    const onlyTwoKnown = [A[0], A[1]];
    expect(evaluateRelock(onlyTwoKnown, seen([0, 1, 2])).found).toBe(2);       /* tag 2 is not a confirmed tag of A */
    const provisional = fusionOf(
      fused(0, toB(A[0].positionMm, TRUTH)),
      fused(1, toB(A[1].positionMm, TRUTH), { inlierCount: 2, observationCount: 2, independentViewCount: 1, confirmed: false }),
      fused(2, toB(A[2].positionMm, TRUTH), { independentViewCount: 1 }),
      fused(3, toB(A[3].positionMm, TRUTH), { frameJump: true, jumpSeparationM: 4.2 }),
    );
    /* tag 1: two sightings are too few; tag 2: one view is enough; tag 3: its frame jumped */
    expect(evaluateRelock(A, provisional)).toMatchObject({ phase: 'relocalizing', found: 2, foundTagIds: [0, 2] });
    const nonFinite = fusionOf(fused(0, [Number.NaN, 0, 0]), fused(1, toB(A[1].positionMm, TRUTH)), fused(2, toB(A[2].positionMm, TRUTH)));
    expect(evaluateRelock(A, nonFinite).found).toBe(2);
  });

  it('needs several sightings, but not several views: the operator glances at each tag from one place (2026-11-22)', () => {
    const fewSightings = fusionOf(
      fused(0, toB(A[0].positionMm, TRUTH)), fused(1, toB(A[1].positionMm, TRUTH)),
      fused(2, toB(A[2].positionMm, TRUTH), { inlierCount: 2, observationCount: 2, independentViewCount: 6 }),   /* many views, too few sightings */
    );
    expect(evaluateRelock(A, fewSightings)).toMatchObject({ phase: 'relocalizing', found: 2, foundTagIds: [0, 1] });
    const oneView = fusionOf(
      fused(0, toB(A[0].positionMm, TRUTH)), fused(1, toB(A[1].positionMm, TRUTH)),
      fused(2, toB(A[2].positionMm, TRUTH), { inlierCount: 30, observationCount: 30, independentViewCount: 1 }),   /* many sightings, one view */
    );
    expect(evaluateRelock(A, oneView)).toMatchObject({ phase: 'locked', found: 3 });
  });

  it.each([
    { yaw: 0, tx: 0, ty: 0, tz: 0 },
    { yaw: 0.7, tx: 2.5, ty: -1.2, tz: 0.04 },
    { yaw: -2.9, tx: -8, ty: 5, tz: -0.3 },
    { yaw: Math.PI - 1e-3, tx: 1, ty: 1, tz: 0 },         /* near the +-pi wrap */
    { yaw: -Math.PI + 1e-3, tx: 0.2, ty: -0.4, tz: 0.1 },
  ])('locks on three trusted, non-collinear tags and recovers the exact transform (%j)', (truth) => {
    const state = evaluateRelock(A, seen([0, 2, 3], truth));
    expect(state.phase).toBe('locked');
    expect(state.reason).toBeNull();
    expect(state.rmsMm!).toBeLessThan(1e-6);
    const t = state.transform!;
    expect(Math.atan2(Math.sin(t.yaw - truth.yaw), Math.cos(t.yaw - truth.yaw))).toBeCloseTo(0, 9);
    expect(t.tx).toBeCloseTo(truth.tx, 9);
    expect(t.ty).toBeCloseTo(truth.ty, 9);
    expect(t.tz).toBeCloseTo(truth.tz, 9);
    expect(state.usedTagIds).toEqual([0, 2, 3]);
  });

  it('gives the same transform in any order the tags arrive in', () => {
    const forward = evaluateRelock(A, seen([0, 1, 2, 3]));
    const shuffled = evaluateRelock(A, seen([3, 1, 0, 2]));
    expect(shuffled).toEqual(forward);
  });

  it('still locks with realistic noise, with an error well below the gate', () => {
    let seed = 7;
    const noise = (): number => { seed = (seed * 1664525 + 1013904223) >>> 0; return ((seed / 0xffffffff) - 0.5) * 0.006; };   /* +-3 mm */
    const state = evaluateRelock(A, seen([0, 1, 2, 3, 4], TRUTH, (_, p) => [p[0] + noise(), p[1] + noise(), p[2] + noise()]));
    expect(state.phase).toBe('locked');
    expect(state.rmsMm!).toBeLessThan(RELOCK_MAX_RMS_MM / 2);
    expect(Math.hypot(state.transform!.tx - TRUTH.tx, state.transform!.ty - TRUTH.ty, state.transform!.tz - TRUTH.tz) * 1000).toBeLessThan(6);
    expect(Math.abs(state.transform!.yaw - TRUTH.yaw)).toBeLessThan(0.005);
  });

  it('refuses tags on a line: three correspondences do not fix a rotation', () => {
    const line: RelockBaseTag[] = [0, 1, 2].map((i) => ({ tagId: i, positionMm: [i * 1000, 0, 0] as const, uncertaintyMm: 2 }));
    const fusion = fusionOf(...line.map((tag) => fused(tag.tagId, toB(tag.positionMm, TRUTH))));
    expect(evaluateRelock(line, fusion)).toMatchObject({ phase: 'relocalizing', reason: 'collinear', found: 3, transform: null });
  });

  it('applies the triangle-height gate exactly at its bound (30 mm)', () => {
    const triangle = (offset: number): RelockBaseTag[] => [
      { tagId: 0, positionMm: [0, 0, 0], uncertaintyMm: 2 }, { tagId: 1, positionMm: [2000, 0, 0], uncertaintyMm: 2 }, { tagId: 2, positionMm: [1000, offset, 0], uncertaintyMm: 2 },
    ];
    const run = (offset: number) => {
      const base = triangle(offset);
      return evaluateRelock(base, fusionOf(...base.map((tag) => fused(tag.tagId, toB(tag.positionMm, TRUTH)))));
    };
    expect(run(29).reason).toBe('collinear');
    expect(run(31).phase).toBe('locked');
  });

  it('refuses a B whose tag distances differ from A (wrong scale, or tags that were moved)', () => {
    const scaled = seen([0, 1, 2], TRUTH, (_, p) => [p[0] * 1.05, p[1] * 1.05, p[2] * 1.05]);
    expect(evaluateRelock(A, scaled)).toMatchObject({ phase: 'relocalizing', reason: 'distance_mismatch', transform: null });
    const moved = seen([0, 1, 2], TRUTH, (id, p) => (id === 1 ? [p[0] + 0.2, p[1], p[2]] : p));
    expect(evaluateRelock(A, moved)).toMatchObject({ phase: 'relocalizing', reason: 'distance_mismatch' });
  });

  it('refuses two tags swapped between A and B: the distances to the third tag give it away', () => {
    const swapped = fusionOf(
      fused(0, toB(A[0].positionMm, TRUTH)),
      fused(1, toB(A[2].positionMm, TRUTH)),                /* tag 1 is where A has tag 2 ... */
      fused(2, toB(A[1].positionMm, TRUTH)),                /* ... and the other way round */
    );
    expect(evaluateRelock(A, swapped).phase).toBe('relocalizing');
  });

  it('refuses a mirrored B (same distances, opposite handedness) and a tilted B: yaw and translation only', () => {
    const mirrored = seen([0, 1, 2], TRUTH, (_, p) => [-p[0], p[1], p[2]]);
    expect(evaluateRelock(A, mirrored)).toMatchObject({ phase: 'relocalizing', reason: 'residual_too_high' });
    const tilt = (degrees: number) => (_: number, p: [number, number, number]): [number, number, number] => {
      const c = Math.cos((degrees * Math.PI) / 180); const s = Math.sin((degrees * Math.PI) / 180);
      return [p[0], c * p[1] - s * p[2], s * p[1] + c * p[2]];
    };
    expect(evaluateRelock(A, seen([0, 1, 2], TRUTH, tilt(5))).phase).toBe('relocalizing');
  });

  it('uses a fourth tag as a witness: one wrong tag is dropped, not allowed to bend or block the lock', () => {
    const withWrongFourth = seen([0, 1, 2, 3], TRUTH, (id, p) => (id === 3 ? [p[0] + 0.3, p[1], p[2] - 0.2] : p));
    const state = evaluateRelock(A, withWrongFourth);
    expect(state.phase).toBe('locked');
    expect(state.usedTagIds).toEqual([0, 1, 2]);
    expect(state.found).toBe(4);
    expect(state.transform!.tx).toBeCloseTo(TRUTH.tx, 9);
    expect(state.transform!.yaw).toBeCloseTo(TRUTH.yaw, 9);
  });

  it('a tag that was seen to jump never counts toward a lock', () => {
    const jumped = fusionOf(
      fused(0, toB(A[0].positionMm, TRUTH)), fused(1, toB(A[1].positionMm, TRUTH)),
      fused(2, toB(A[2].positionMm, TRUTH), { frameJump: true, jumpSeparationM: 4.2 }),
    );
    expect(evaluateRelock(A, jumped)).toMatchObject({ phase: 'relocalizing', found: 2 });
    expect(relockLostByJump([0, 1, 2], jumped)).toBe(true);
    expect(relockLostByJump([0, 1], jumped)).toBe(false);
  });
});

describe('saved tags as the anchors of a re-lock', () => {
  const artifact = (overrides: Partial<TagPositionsArtifact> = {}): TagPositionsArtifact => ({
    schema: 1, kind: 'tag-positions', frame: 'sensor_z_up', scan_frame_id: 'scan-crc32:aaaaaaaa', created_at_ms: 1, geometry_computed_at_ms: null,
    main_scan_position_mm: [1000, 2000, 300], weakest_main_triangle_height_mm: 400,
    nodes: [
      { node_id: 0, tag_id: 0, x_mm: 0, y_mm: 0, z_mm: 0, uncertainty_mm: 0, confirmed: true, observations: 9, views: 4 },
      { node_id: 1, tag_id: 1, x_mm: 1500, y_mm: -200, z_mm: 20, uncertainty_mm: 3, confirmed: true, observations: 9, views: 4 },
      { node_id: 2, tag_id: 2, x_mm: 300, y_mm: 900, z_mm: -10, uncertainty_mm: 5, confirmed: false, observations: 3, views: 1 },
    ],
    ...overrides,
  } as TagPositionsArtifact);

  it('takes the confirmed nodes and those seen 3 times, in the scan frame: MAIN position plus the layout offset', () => {
    const tags = relockBaseTags(artifact(), 'scan-crc32:aaaaaaaa');
    expect(tags.map((tag) => tag.tagId)).toEqual([0, 1, 2]);
    expect(tags[1].positionMm).toEqual([2500, 1800, 320]);
    expect(tags[1].uncertaintyMm).toBe(3);
  });

  it('also takes the tags that were seen often enough from enough views but never reached confirmation (the 2026-11-22 scan had one confirmed of four)', () => {
    const weakConfirmation = (overrides: Record<string, unknown>) => artifact({
      nodes: [
        { node_id: 0, tag_id: 0, x_mm: 0, y_mm: 0, z_mm: 0, uncertainty_mm: 0, confirmed: false, observations: 4, views: 3 },
        { node_id: 1, tag_id: 1, x_mm: 1500, y_mm: -200, z_mm: 20, uncertainty_mm: 7, confirmed: false, observations: 3, views: 2 },
        { node_id: 2, tag_id: 2, x_mm: 300, y_mm: 900, z_mm: -10, uncertainty_mm: 8, confirmed: false, observations: 4, views: 2 },
        { node_id: 3, tag_id: 3, x_mm: -500, y_mm: 600, z_mm: 0, uncertainty_mm: 6, confirmed: false, observations: 2, views: 1 },     /* too little */
        { node_id: 4, tag_id: 4, x_mm: 800, y_mm: -900, z_mm: 10, uncertainty_mm: 9, confirmed: true, observations: 6, views: 4 },
      ],
      ...overrides,
    } as Partial<TagPositionsArtifact>);
    expect(relockBaseTags(weakConfirmation({}), 'scan-crc32:aaaaaaaa').map((tag) => tag.tagId)).toEqual([0, 1, 2, 4]);
    /* too few sightings is never reliable, however many views; many sightings from one view is */
    const lopsided = artifact({
      nodes: [
        { node_id: 0, tag_id: 0, x_mm: 0, y_mm: 0, z_mm: 0, uncertainty_mm: 0, confirmed: false, observations: 40, views: 1 },
        { node_id: 1, tag_id: 1, x_mm: 1500, y_mm: -200, z_mm: 20, uncertainty_mm: 7, confirmed: false, observations: 2, views: 9 },
      ],
    } as Partial<TagPositionsArtifact>);
    expect(relockBaseTags(lopsided, 'scan-crc32:aaaaaaaa').map((tag) => tag.tagId)).toEqual([0]);
  });

  it('gives no anchors for a layout saved for another scan, with no scan id, or without a usable MAIN position', () => {
    expect(relockBaseTags(artifact(), 'scan-crc32:bbbbbbbb')).toEqual([]);
    expect(relockBaseTags(artifact({ scan_frame_id: null }), null)).toEqual([]);
    expect(relockBaseTags(null, 'scan-crc32:aaaaaaaa')).toEqual([]);
    expect(relockBaseTags(artifact({ main_scan_position_mm: [Number.NaN, 0, 0] }), 'scan-crc32:aaaaaaaa')).toEqual([]);
  });
});

describe('does a granted lock still hold', () => {
  const locked: RelockTransform = { yaw: 0.7, tx: 2.5, ty: -1.2, tz: 0.04 };
  const state = (transform: RelockTransform) => evaluateRelock(A, seen([0, 1, 2], transform));

  it('holds for the same transform, and when fewer tags are in view (nothing contradicts it)', () => {
    expect(relockStillHolds(locked, state(locked))).toBe(true);
    expect(relockStillHolds(locked, evaluateRelock(A, seen([0])))).toBe(true);
  });

  it('ends when three tags in view contradict A or each other, although no new transform exists (audit 2026-11-22)', () => {
    const mismatch = evaluateRelock(A, seen([0, 1, 2], TRUTH, (_, p) => [p[0] * 1.05, p[1] * 1.05, p[2] * 1.05]));
    expect(mismatch.reason).toBe('distance_mismatch');
    expect(relockStillHolds(locked, mismatch)).toBe(false);
    const moved = evaluateRelock(A, seen([0, 1, 2], TRUTH, (id, p) => (id === 1 ? [p[0] + 0.2, p[1], p[2]] : p)));
    expect(relockStillHolds(locked, moved)).toBe(false);
    /* two tags, or tags that are merely too few: still nothing contradicts the lock */
    expect(relockStillHolds(locked, evaluateRelock(A, seen([0, 1])))).toBe(true);
  });

  it('ends for a transform that moved far: a 150 mm shift or a 4 degree turn; a re-fit inside 100 mm / 2.8 degrees is the same lock, better informed', () => {
    expect(relockStillHolds(locked, state({ ...locked, tx: locked.tx + 0.15 }))).toBe(false);
    expect(relockStillHolds(locked, state({ ...locked, yaw: locked.yaw + 0.07 }))).toBe(false);
    expect(relockStillHolds(locked, state({ ...locked, tx: locked.tx + 0.01 }))).toBe(true);     /* 10 mm: noise */
    expect(relockStillHolds(locked, state({ ...locked, tx: locked.tx + 0.06, yaw: locked.yaw + 0.03 }))).toBe(true);     /* the drift that cost the lock in the 2026-11-22 run */
  });
});
