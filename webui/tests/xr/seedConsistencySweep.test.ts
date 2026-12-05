import { describe, expect, it } from 'vitest';
import { checkSeedPoseConsistency } from '../../src/xr/continuationPlaneCheck';
import { erroneousSeed, roomPair, type PairOptions } from './support/syntheticRoomPair';

/* MERGE-212551-03 (issue #45): the seed-pose consistency criterion, qualified on a synthetic room whose true transform is known, over the factors that can
   change its verdict. Scored two ways: the TRUE seed must never be vetoed (a false veto refuses a good merge), and a seed with a real error must never be
   vouched for (a false accept merges a wrong pose). Where the scene cannot decide (one wall direction, repeating ribs, a thin overlap) the criterion must say
   so by not vouching, which leaves the decision to the unchanged RMS gate. The real pairs are in phoneLab212551Merge.test.ts. */
type Error = Parameters<typeof erroneousSeed>[1];
const REAL_ERRORS: Array<[string, Error]> = [
  ['10 cm along x', { dx: 0.1 }], ['10 cm along y', { dy: 0.1 }], ['8 cm too high', { dz: 0.08 }], ['diagonal 10 cm', { dx: 0.07, dy: 0.07 }],
  ['4 degrees of heading', { dyaw: 0.07 }], ['combined 7 cm and 2 degrees', { dx: 0.05, dy: 0.05, dyaw: 0.035 }],
];
const CONDITIONS: Array<[string, Partial<PairOptions>]> = [
  ...[0.05, 0.1, 0.2, 0.4, 0.6].map((overlap): [string, Partial<PairOptions>] => [`overlap ${overlap * 100}%`, { overlap, noise: 0.01 }]),
  ...[0.005, 0.01, 0.02].map((noise): [string, Partial<PairOptions>] => [`depth noise ${noise * 1000} mm`, { overlap: 0.4, noise }]),
  ['4 cm voxels + 10 mm noise', { overlap: 0.4, voxel: 0.04, noise: 0.01 }],
  ...[0.02, 0.1].map((outliers): [string, Partial<PairOptions>] => [`${outliers * 100}% outliers`, { overlap: 0.4, outliers, noise: 0.01 }]),
  ['sparse sampling (8 cm)', { overlap: 0.4, spacing: 0.08, noise: 0.01 }],
  ['30% density of B in the overlap', { overlap: 0.4, overlapDensityB: 0.3, noise: 0.01 }],
];
const NOMINAL = { overlap: 0.4, noise: 0.01 };
let worstSeconds = 0, worstHeapMb = 0;
function check(options: Partial<PairOptions>, error: Error) {
  const pair = roomPair({ overlap: 0.4, ...options });
  const before = process.memoryUsage().heapUsed, started = performance.now();
  const result = checkSeedPoseConsistency(pair.base, pair.extension, erroneousSeed(pair.truth, error));
  worstSeconds = Math.max(worstSeconds, (performance.now() - started) / 1000);
  worstHeapMb = Math.max(worstHeapMb, (process.memoryUsage().heapUsed - before) / 1048576);
  return result;
}

describe('MERGE-212551-03: the true seed is never vetoed, in any condition', () => {
  it.each(CONDITIONS)('%s', (_name, options) => {
    const truth = check(options, {});
    expect(truth.reason, JSON.stringify(truth)).not.toBe('neighbour_pose_fits_better');
    expect(truth.reason).not.toBe('residual_too_large');
  });

  it('the true seed is vouched for whenever every direction is observable and nothing repeats', () => {
    for (const [name, options] of CONDITIONS.filter(([n]) => !/sparse|density/.test(n))) expect(check(options, {}).consistent, name).toBe(true);
  });
});

describe('MERGE-212551-03: a seed with a real error is never vouched for', () => {
  it.each(CONDITIONS)('%s: no error of 8-10 cm, 4 degrees or a combination is consistent', (_name, options) => {
    for (const [errorName, error] of REAL_ERRORS) expect(check(options, error).consistent, errorName).toBe(false);
  });

  it('nominal conditions: every one of them is positively vetoed by a neighbouring pose (not merely unproven), whichever parameter is wrong', () => {
    for (const [errorName, error] of REAL_ERRORS) expect(check(NOMINAL, error).reason, errorName).toMatch(/neighbour_pose_fits_better|residual_too_large/);
  });

  it('the smallest error that is reliably seen: 5 cm and more along every axis, 2 cm is below the 4 cm voxel and is not claimed', () => {
    for (const metres of [0.05, 0.06, 0.08, 0.12]) for (const axis of ['dx', 'dy', 'dz'] as const) {
      expect(check(NOMINAL, { [axis]: axis === 'dz' ? metres * 0.8 : metres }).consistent, `${axis} ${metres}`).toBe(false);
    }
    expect(check(NOMINAL, { dx: 0.02 }).reason, 'a 2 cm error is not a veto: nothing to see below the voxel').not.toBe('neighbour_pose_fits_better');
  });
});

describe('MERGE-212551-03: scenes that cannot decide say so by not vouching', () => {
  it('only parallel walls: every direction but one is unobserved, nothing is claimed either way', () => {
    const parallel = { overlap: 0.4, noise: 0.01, walls: { xLow: false, xHigh: false, furniture: false } };
    for (const error of [{}, { dx: 0.1 }, { dy: 0.1 }]) expect(check(parallel, error)).toMatchObject({ consistent: false, reason: 'direction_unobserved' });
  });

  it('repeating ribs: the true seed is one of several equally good poses and is not vouched for', () => {
    const ribs = { overlap: 0.4, noise: 0.01, ribPeriod: 0.12 };
    expect(check(ribs, {})).toMatchObject({ consistent: false, reason: 'ambiguous_repetition' });
    expect(check(ribs, { dy: 0.1 }).consistent).toBe(false);
  });

  it('a thin overlap in one direction: the direction that could not be compared is reported, not guessed', () => {
    const result = check({ overlap: 0.4, overlapDensityB: 0.3, noise: 0.01 }, {});
    expect(result.consistent).toBe(false);
    expect(result.unobserved?.length ?? 0).toBeGreaterThan(0);
  });

  it('too small a share of the surface: no verdict from fewer pairs than the minimum', () => {
    expect(check({ overlap: 0.4, spacing: 0.4, noise: 0.01 }, {}).reason).toMatch(/too_few_pairs|direction_unobserved/);
  });
});

describe('MERGE-212551-03: cost', () => {
  it('stays bounded on a 30 000 point continuation (the stratified sampling caps the work)', () => {
    check(NOMINAL, {});
    // measured: ~0.2-0.5 s and < 60 MB of heap on a desktop; the limits leave room for a slower machine
    console.log(`SEED-CONSISTENCY worst time ${worstSeconds.toFixed(2)} s, worst heap growth ${worstHeapMb.toFixed(1)} MB`);
    expect(worstSeconds).toBeLessThan(5);
  });
});
