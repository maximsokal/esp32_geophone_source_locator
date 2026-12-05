import { readFileSync } from 'node:fs';
import { resolve } from 'node:path';
import { describe, expect, it } from 'vitest';
import { decodeScanArtifact } from '../../src/xr/scanArtifact';
import { registerAndMergeScanContinuation } from '../../src/xr/scanContinuation';
import { checkSeedPoseConsistency } from '../../src/xr/continuationPlaneCheck';
import { mergeQuality } from './support/mergeQuality';

/* The three physical control sets (runs 2026-11-29_223233, 2026-11-30_145149, 2026-12-01_121000: real Continues that were merged on the phone) as copied
   fixtures: A, the continuation B, the seed the tags gave, and the merged scan that was saved then. They run in the standard environment, never skipped
   for a missing log directory (logs/ is not in the repository). What was physically accepted stays accepted, a misplaced pose is refused, and the merge
   keeps what A and B uniquely saw. */
const CONTROLS = resolve(__dirname, '../fixtures/phone-lab-controls');
const load = (run: string) => {
  const read = (name: string) => new Uint8Array(readFileSync(resolve(CONTROLS, run, name)));
  return { a: decodeScanArtifact(read('a.bin')), b: decodeScanArtifact(read('b.bin')), merged: decodeScanArtifact(read('merged.bin')),
    seed: (JSON.parse(new TextDecoder().decode(read('seed.json'))) as { seed: { yaw: number; tx: number; ty: number; tz: number } }).seed };
};

describe.each(['2026-11-29_223233', '2026-11-30_145149', '2026-12-01_121000'])('physical merged control %s', (run) => {
  const { a, b, merged, seed } = load(run);

  it('the fixtures are the logged ones: A smaller than the merge that was saved, B non-empty', () => {
    expect(a.pointCount).toBeGreaterThan(500);
    expect(b.pointCount).toBeGreaterThan(500);
    expect(merged.pointCount).toBeGreaterThan(a.pointCount);
  });

  it('accepts its tag pose by consistency and refuses it misplaced by 10 cm / 8 cm height', () => {
    const check = (pose: typeof seed) => checkSeedPoseConsistency(a, b, pose);
    expect(check(seed).consistent).toBe(true);
    expect(check({ ...seed, tx: seed.tx + 0.1 }).consistent).toBe(false);
    expect(check({ ...seed, ty: seed.ty - 0.1 }).consistent).toBe(false);
    expect(check({ ...seed, tz: seed.tz + 0.08 }).consistent).toBe(false);
  });

  it('merges with the production registration at the tags\' pose, keeping what A and B uniquely saw', () => {
    const result = registerAndMergeScanContinuation(a, b, undefined, seed, []);
    expect(result.ok, result.ok ? '' : result.reason).toBe(true);
    if (!result.ok) return;
    const quality = mergeQuality(a, b, result.extensionToBase, result.snapshot);
    expect(quality.uniqueARetained, 'A\'s own region').toBeGreaterThanOrEqual(0.9);
    expect(quality.uniqueBRetained, 'B\'s own region').toBeGreaterThanOrEqual(0.9);
    expect(quality.holeFree).toBeGreaterThanOrEqual(0.9);
    expect(quality.normalsPreserved).toBeGreaterThanOrEqual(0.85);
    expect(quality.sharedMedianMeters, 'shared surfaces of A and B agree').toBeLessThan(0.05);
    // A's occupied cells are all kept, and no cell of A's free space is silently dropped: it stays free or has become occupied by what B saw there.
    // (B's own free cells are deliberately not carried over for a transform that does not preserve the grids - the shared preservesGrids contract.)
    expect(result.snapshot.occupiedSurfaceVoxelCount).toBeGreaterThanOrEqual(a.occupiedSurfaceVoxelCount);
    const voxel = a.occupancyFineVoxelSizeMeters ?? a.occupancyVoxelSizeMeters;
    const cells = (positions: Float32Array) => new Set(Array.from({ length: positions.length / 3 }, (_, i) => [0, 1, 2].map((k) => Math.floor(positions[i * 3 + k] / voxel)).join(':')));
    const freeAfter = cells(result.snapshot.freeAirPositions), occupiedAfter = cells(result.snapshot.occupiedSurfacePositions);
    const lost = [...cells(a.freeAirPositions)].filter((cell) => !freeAfter.has(cell) && !occupiedAfter.has(cell));
    expect(lost.length, 'free cells of A that vanished').toBe(0);
    expect(result.snapshot.freeAirPositions.length / 3).toBe(result.snapshot.knownFreeVoxelCount);
    expect(result.snapshot.pointCount / merged.pointCount).toBeGreaterThan(0.6);
    expect(result.snapshot.pointCount / merged.pointCount).toBeLessThan(1.5);
  });
});
