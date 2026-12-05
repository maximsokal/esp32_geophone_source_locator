import { createHash } from 'node:crypto';
import { existsSync, readdirSync, readFileSync } from 'node:fs';
import { resolve } from 'node:path';
import { describe, expect, it } from 'vitest';
import { decodeScanArtifact, encodeScanArtifact } from '../../src/xr/scanArtifact';
import { decodeTagPositions } from '../../src/xr/fiducial/tagPositionsArtifact';
import { registerAndMergeScanContinuation } from '../../src/xr/scanContinuation';
import { checkSeedPoseConsistency } from '../../src/xr/continuationPlaneCheck';
import { createScanIdentity } from '../../src/xr/scanIdentity';

/* Issue #45, physical run 2026-12-05_212551: a Continue whose five tags all locked (relock RMS 7.8 mm) was refused with "184 matches, 20% overlap, 7.3 cm RMS".
   The artifacts are the REAL bytes of that run: scan A, the rejected extension B, the registration evidence and A's saved tag layout. */
const DIR = resolve(__dirname, '../fixtures/phone-lab-2026-12-05-212551');
const read = (name: string) => new Uint8Array(readFileSync(resolve(DIR, name)));
const sha = (bytes: Uint8Array) => createHash('sha256').update(bytes).digest('hex');
const evidence = JSON.parse(new TextDecoder().decode(read('seed-first.json'))) as {
  seed: { yaw: number; tx: number; ty: number; tz: number };
  tagCorrespondences: { tagId: number; a: [number, number, number]; b: [number, number, number]; sigmaMm: number }[];
  diagnostics: { rmsMeters: number; inliers: number; overlapRatio: number };
};
const base = decodeScanArtifact(read('scan-a.bin'));
const extension = decodeScanArtifact(read('b-first.bin'));
const merge = (b = extension, seed = evidence.seed) => registerAndMergeScanContinuation(base, b, undefined, seed, evidence.tagCorrespondences);

describe('MERGE-212551-01: the five-tag Continue of run 212551', () => {
  it('uses exactly the logged artifacts: the second "identical" B differs by hash (header bytes) but not in geometry', () => {
    expect([base.pointCount, extension.pointCount, extension.tentativePositions.length / 3]).toEqual([1469, 2003, 1152]);
    expect(sha(read('b-first.bin'))).toBe('53393a2c934004db826b1d7ac3e87ff60ed9043535e90b1d7b48dfcaa912a96f');
    expect(sha(read('b-second.bin'))).toBe('d59e999e7b2fc04f4a31f4de55993bb9a7e283a6143559bedf942677425cad5f');
    const second = decodeScanArtifact(read('b-second.bin'));
    expect(Array.from(second.positions)).toEqual(Array.from(extension.positions));
    expect(Array.from(second.normals)).toEqual(Array.from(extension.normals));
  });

  it('keeps the tag evidence as logged: five tags, every one within the relock gate at the seed', () => {
    const { yaw, tx, ty, tz } = evidence.seed, c = Math.cos(yaw), s = Math.sin(yaw);
    const errors = evidence.tagCorrespondences.map(({ a, b }) => Math.hypot(c * b[0] - s * b[1] + tx * 1000 - a[0], s * b[0] + c * b[1] + ty * 1000 - a[1], b[2] + tz * 1000 - a[2]));
    expect(evidence.tagCorrespondences.map(t => t.tagId)).toEqual([0, 1, 2, 3, 4]);
    expect(Math.sqrt(errors.reduce((sum, e) => sum + e * e, 0) / errors.length)).toBeLessThan(20);
    const saved = decodeTagPositions(new TextDecoder().decode(read('tags-a.json')))!;
    expect(saved.nodes.map(n => n.tag_id)).toEqual([0, 1, 2, 3, 4]);
    for (const { tagId, a } of evidence.tagCorrespondences) {
      const node = saved.nodes.find(n => n.tag_id === tagId)!;
      expect(Math.hypot(a[0] - (saved.main_scan_position_mm[0] + node.x_mm), a[1] - (saved.main_scan_position_mm[1] + node.y_mm), a[2] - (saved.main_scan_position_mm[2] + node.z_mm))).toBeLessThan(3);
    }
  });

  it('merges A and B: the RMS limit is unchanged, the geometry confirms the tags\' pose, and nothing of A or B is lost', () => {
    const result = merge();
    expect(result.ok, result.ok ? '' : `${result.reason} ${JSON.stringify(result.diagnostics?.poseConsistency)}`).toBe(true);
    if (!result.ok) return;
    // the sampled RMS is exactly the logged one, still over the unchanged 7 cm limit: the gate was not loosened, another independent proof decided
    expect(result.diagnostics.rmsMeters).toBeCloseTo(0.07264360083571407, 12);
    expect(result.diagnostics.rmsGate).toBe('passed_by_seed_consistency');
    expect(result.diagnostics.poseConsistency!.ringGain!).toBeLessThanOrEqual(0.04);
    // the AprilTag transform is used as it was found, not moved by the geometry
    expect(Math.hypot(result.extensionToBase.tx - evidence.seed.tx, result.extensionToBase.ty - evidence.seed.ty, result.extensionToBase.tz - evidence.seed.tz)).toBeLessThan(1e-9);
    expect(Math.abs(result.extensionToBase.yaw - evidence.seed.yaw)).toBeLessThan(1e-9);
    // A is kept entirely, B adds geometry, shared geometry is merged rather than doubled
    expect(result.snapshot.pointCount).toBeGreaterThan(base.pointCount);
    expect(result.snapshot.pointCount).toBeLessThan(base.pointCount + extension.pointCount);
    // readable back, with a stable identity
    const bytes = encodeScanArtifact(result.snapshot);
    const readBack = decodeScanArtifact(bytes);
    expect(readBack.pointCount).toBe(result.snapshot.pointCount);
    expect(readBack.normals.length).toBe(readBack.pointCount * 3);
    expect(createScanIdentity(bytes).frameId).toBe(createScanIdentity(encodeScanArtifact(result.snapshot)).frameId);
  });
});

describe('MERGE-212551-02: a wrong pose is not accepted just because the tags matched', () => {
  const seed = evidence.seed;
  const misplaced: [string, typeof seed][] = [
    ['10 cm along x', { ...seed, tx: seed.tx + 0.1 }], ['10 cm along y', { ...seed, ty: seed.ty - 0.1 }], ['20 cm along x', { ...seed, tx: seed.tx + 0.2 }],
    ['8 cm too high', { ...seed, tz: seed.tz + 0.08 }], ['8 degrees of heading', { ...seed, yaw: seed.yaw - 0.14 }],
  ];
  /* The case that matters: the tags agree with the wrong pose (their correspondences were produced for it), so only the geometry can object. */
  const tagsFor = (pose: typeof seed) => evidence.tagCorrespondences.map(({ tagId, a, sigmaMm }) => {
    const c = Math.cos(pose.yaw), s = Math.sin(pose.yaw), x = a[0] / 1000 - pose.tx, y = a[1] / 1000 - pose.ty;
    return { tagId, a, sigmaMm, b: [(c * x + s * y) * 1000, (-s * x + c * y) * 1000, a[2] - pose.tz * 1000] as [number, number, number] };
  });
  it.each(misplaced)('refuses the right clouds at a pose misplaced by %s even when the tags agree with it', (_name, pose) => {
    const result = registerAndMergeScanContinuation(base, extension, undefined, pose, tagsFor(pose));
    expect(result.ok, result.ok ? JSON.stringify(result.diagnostics.poseConsistency) : '').toBe(false);
  });

  it('refuses incompatible normals (the same points, normals turned by 90 degrees)', () => {
    const turned = { ...extension, normals: Float32Array.from(extension.normals, (v, i) => i % 3 === 0 ? -extension.normals[i + 1] : i % 3 === 1 ? extension.normals[i - 1] : v) };
    expect(merge(turned).ok).toBe(false);
  });

  it('refuses without enough overlap (a small part of B, far from A)', () => {
    const keep: number[] = [];
    for (let i = 0; i < extension.pointCount; i += 1) if (extension.positions[i * 3] > 0.9) keep.push(i);
    expect(keep.length).toBeGreaterThan(0);
    const part = {
      ...extension, pointCount: keep.length,
      positions: Float32Array.from(keep.flatMap(i => [extension.positions[i * 3], extension.positions[i * 3 + 1], extension.positions[i * 3 + 2]])),
      normals: Float32Array.from(keep.flatMap(i => [extension.normals[i * 3], extension.normals[i * 3 + 1], extension.normals[i * 3 + 2]])),
      confidence: Float32Array.from(keep.map(i => extension.confidence[i])),
    };
    expect(registerAndMergeScanContinuation(base, part as typeof extension, undefined, seed, evidence.tagCorrespondences).ok).toBe(false);
  });

  it('measures the seed pose against its neighbours, not against an absolute residual', () => {
    const at = (pose: typeof seed) => checkSeedPoseConsistency(base, extension, pose);
    expect(at(seed)).toMatchObject({ consistent: true, reason: 'consistent' });
    expect(at({ ...seed, tx: seed.tx + 0.1 })).toMatchObject({ consistent: false, reason: 'neighbour_pose_fits_better' });
  });
});

/* The same rule against three REAL merged runs of earlier days (physical controls): the accepted tag pose stays accepted, a misplaced one is refused. */
const LAB = resolve(__dirname, '../../../logs/phone-lab');
describe.each(['2026-11-29_223233', '2026-11-30_145149', '2026-12-01_121000'])('physical merged control %s', run => {
  const saves = resolve(LAB, run, 'saves');
  it.skipIf(!existsSync(saves))('accepts its tag pose by consistency and refuses it misplaced by 10 cm / 8 cm height', () => {
    const files = readdirSync(saves).sort();
    const get = (key: string) => new Uint8Array(readFileSync(resolve(saves, files.find(f => f.includes(key) && !f.includes('_4096'))!)));
    const a = decodeScanArtifact(get('_scan_')), b = decodeScanArtifact(get('_continuation_b_'));
    const { seed } = JSON.parse(new TextDecoder().decode(get('continuation_seed_json')));
    const check = (pose: typeof seed) => checkSeedPoseConsistency(a, b, pose);
    expect(check(seed).consistent).toBe(true);
    expect(check({ ...seed, tx: seed.tx + 0.1 }).consistent).toBe(false);
    expect(check({ ...seed, ty: seed.ty - 0.1 }).consistent).toBe(false);
    expect(check({ ...seed, tz: seed.tz + 0.08 }).consistent).toBe(false);
  });
});
