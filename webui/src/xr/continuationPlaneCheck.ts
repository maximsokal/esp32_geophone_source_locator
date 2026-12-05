/**
 * Does the saved geometry confirm a pose in every direction it could be wrong in? For each continued point the nearest saved point with a compatible normal
 * is taken (all points, not a sample) and the distance to that saved point's PLANE is measured, so the spacing between samples does not enter. The pairs
 * are judged apart: horizontal surfaces (the height) and vertical ones along two horizontal directions (the slide along each, and with it the heading).
 * One surface cannot vouch for a slide along itself: a floor, or walls that are all parallel, confirm nothing in the other directions.
 */
export interface PlaneDirectionCheck {
  pairs: number;
  /** three quarters of the pairs are closer to the saved plane than this; null without enough pairs */
  p75Meters: number | null;
}

export interface PlaneCheck {
  confirmed: boolean;
  horizontal: PlaneDirectionCheck;
  wallA: PlaneDirectionCheck;
  wallB: PlaneDirectionCheck;
}

interface Surface {
  positions: Float32Array;
  normals: Float32Array;
}

const NEIGHBOUR_METERS = 0.18;
const NORMAL_COSINE = 0.8;
const HORIZONTAL_NORMAL_Z = 0.7;
export const PLANE_CHECK_MIN_PAIRS = 60;
/*
 * Calibrated on parts of the 2026-11-26 room scan with 1 cm of added noise: right poses (error up to 17 mm) gave 7-10 mm over all pairs, poses off by
 * 35-50 mm gave 19-22 mm, worse ones 34 mm and more. No second real session of one room has been recorded yet: the limit is strict on purpose, since a
 * failed check only leaves the Continue refused, as it was before.
 */
export const PLANE_CHECK_MAX_P75_METERS = 0.015;

export function checkContinuationPlanes(
  base: Surface,
  extension: Surface,
  transform: { yaw: number; tx: number; ty: number; tz: number },
): PlaneCheck {
  const cellOf = (x: number, y: number, z: number): number => ((x + 65536) * 131072 + (y + 65536)) * 131072 + (z + 65536);
  const grid = new Map<number, number[]>();
  const savedCount = Math.min(base.positions.length, base.normals.length) / 3;
  for (let index = 0; index < savedCount; index += 1) {
    const key = cellOf(
      Math.floor(base.positions[index * 3] / NEIGHBOUR_METERS),
      Math.floor(base.positions[index * 3 + 1] / NEIGHBOUR_METERS),
      Math.floor(base.positions[index * 3 + 2] / NEIGHBOUR_METERS),
    );
    const bucket = grid.get(key);
    if (bucket === undefined) grid.set(key, [index]);
    else bucket.push(index);
  }

  const c = Math.cos(transform.yaw), s = Math.sin(transform.yaw);
  const horizontal: number[] = [];
  /* vertical pairs as (normal x, normal y, residual); their two directions are known only once all are in */
  const vertical: number[] = [];
  const count = Math.min(extension.positions.length, extension.normals.length) / 3;
  for (let index = 0; index < count; index += 1) {
    const x = extension.positions[index * 3], y = extension.positions[index * 3 + 1];
    const px = c * x - s * y + transform.tx, py = s * x + c * y + transform.ty, pz = extension.positions[index * 3 + 2] + transform.tz;
    const nx = c * extension.normals[index * 3] - s * extension.normals[index * 3 + 1];
    const ny = s * extension.normals[index * 3] + c * extension.normals[index * 3 + 1];
    const nz = extension.normals[index * 3 + 2];
    const gx = Math.floor(px / NEIGHBOUR_METERS), gy = Math.floor(py / NEIGHBOUR_METERS), gz = Math.floor(pz / NEIGHBOUR_METERS);
    let best = NEIGHBOUR_METERS * NEIGHBOUR_METERS;
    let found = -1;
    for (let dx = -1; dx <= 1; dx += 1) for (let dy = -1; dy <= 1; dy += 1) for (let dz = -1; dz <= 1; dz += 1) {
      const bucket = grid.get(cellOf(gx + dx, gy + dy, gz + dz));
      if (bucket === undefined) continue;
      for (const other of bucket) {
        const o = other * 3;
        /* the sign of a surfel normal is not reliable between sessions, its line is */
        if (!(Math.abs(nx * base.normals[o] + ny * base.normals[o + 1] + nz * base.normals[o + 2]) >= NORMAL_COSINE)) continue;
        const distance = (px - base.positions[o]) ** 2 + (py - base.positions[o + 1]) ** 2 + (pz - base.positions[o + 2]) ** 2;
        if (distance < best) { best = distance; found = other; }
      }
    }
    if (found < 0) continue;
    const o = found * 3;
    const bx = base.normals[o], by = base.normals[o + 1], bz = base.normals[o + 2];
    const length = Math.hypot(bx, by, bz);
    const residual = Math.abs((px - base.positions[o]) * bx + (py - base.positions[o + 1]) * by + (pz - base.positions[o + 2]) * bz) / length;
    if (Math.abs(bz) / length >= HORIZONTAL_NORMAL_Z) horizontal.push(residual);
    else vertical.push(bx, by, residual);
  }

  /* the main horizontal direction of the wall normals (a line has no sign, so the angle is found from the doubled angles) */
  let xx = 0, xy = 0, yy = 0;
  for (let i = 0; i < vertical.length; i += 3) {
    const length = Math.hypot(vertical[i], vertical[i + 1]);
    const ux = vertical[i] / length, uy = vertical[i + 1] / length;
    xx += ux * ux; xy += ux * uy; yy += uy * uy;
  }
  const main = 0.5 * Math.atan2(2 * xy, xx - yy);
  const wallA: number[] = [];
  const wallB: number[] = [];
  for (let i = 0; i < vertical.length; i += 3) {
    const along = Math.abs(vertical[i] * Math.cos(main) + vertical[i + 1] * Math.sin(main));
    const across = Math.abs(vertical[i + 1] * Math.cos(main) - vertical[i] * Math.sin(main));
    (along >= across ? wallA : wallB).push(vertical[i + 2]);
  }

  const judge = (residuals: number[]): PlaneDirectionCheck => {
    if (residuals.length < PLANE_CHECK_MIN_PAIRS) return { pairs: residuals.length, p75Meters: null };
    residuals.sort((a, b) => a - b);
    return { pairs: residuals.length, p75Meters: residuals[Math.floor((residuals.length - 1) * 0.75)] };
  };
  const result = { horizontal: judge(horizontal), wallA: judge(wallA), wallB: judge(wallB) };
  const confirmed = Object.values(result).every((direction) => direction.p75Meters !== null && direction.p75Meters <= PLANE_CHECK_MAX_P75_METERS);
  return { confirmed, ...result };
}

/*
 * Seed pose consistency (issue #45, run 2026-12-05_212551). The saved planes cannot vouch for an absolute residual: on real phone data even two
 * independent halves of one cloud, at the identity pose, leave 13-31 mm of plane P75 (voxel quantisation plus depth noise), and the seeded merges
 * that physically succeeded sit at 36-65 mm. What the geometry CAN tell is whether the tags' pose is the best pose in its neighbourhood: the median
 * plane residual is measured at the seed and at a ring of poses around it. On the four real pairs available (three merged runs and 212551) the seed
 * was within 1.5 % of the ring's best, while a pose misplaced by 10 cm (or 8 cm in height, or 8 degrees) had 7-42 % to gain from the ring.
 */
export const SEED_RING_TRANSLATION_METERS = 0.06;
export const SEED_RING_HEIGHT_METERS = 0.04;
export const SEED_RING_YAW_RADIANS = 0.07;
/** The seed may be this much worse than the best ring pose (relative to its own median) and still count as the best pose in its neighbourhood. */
export const SEED_RING_MAX_GAIN = 0.04;
/** A median plane residual above this is a gross mismatch whatever the neighbourhood looks like (real merges: 20-30 mm). */
export const SEED_MAX_MEDIAN_METERS = 0.04;
export const SEED_CONSISTENCY_MIN_PAIRS = 200;

export interface SeedPoseConsistency {
  consistent: boolean;
  pairs: number;
  seedMedianMeters: number | null;
  ringBestMedianMeters: number | null;
  /** (seed - ringBest) / seed: how much of its own residual the best neighbouring pose would save; negative when the seed is the best */
  ringGain: number | null;
  ringBestOffset: string | null;
  reason: 'consistent' | 'too_few_pairs' | 'direction_unobserved' | 'residual_too_large' | 'neighbour_pose_fits_better';
}

export function checkSeedPoseConsistency(
  base: Surface,
  extension: Surface,
  seed: { yaw: number; tx: number; ty: number; tz: number },
): SeedPoseConsistency {
  const cellOf = (x: number, y: number, z: number): number => ((x + 65536) * 131072 + (y + 65536)) * 131072 + (z + 65536);
  const grid = new Map<number, number[]>();
  const savedCount = Math.min(base.positions.length, base.normals.length) / 3;
  for (let index = 0; index < savedCount; index += 1) {
    const key = cellOf(Math.floor(base.positions[index * 3] / NEIGHBOUR_METERS), Math.floor(base.positions[index * 3 + 1] / NEIGHBOUR_METERS),
      Math.floor(base.positions[index * 3 + 2] / NEIGHBOUR_METERS));
    const bucket = grid.get(key);
    if (bucket === undefined) grid.set(key, [index]);
    else bucket.push(index);
  }
  const count = Math.min(extension.positions.length, extension.normals.length) / 3;
  const median = (t: { yaw: number; tx: number; ty: number; tz: number }): { pairs: number; median: number | null } => {
    const c = Math.cos(t.yaw), s = Math.sin(t.yaw);
    const residuals: number[] = [];
    for (let index = 0; index < count; index += 1) {
      const x = extension.positions[index * 3], y = extension.positions[index * 3 + 1];
      const px = c * x - s * y + t.tx, py = s * x + c * y + t.ty, pz = extension.positions[index * 3 + 2] + t.tz;
      const nx = c * extension.normals[index * 3] - s * extension.normals[index * 3 + 1];
      const ny = s * extension.normals[index * 3] + c * extension.normals[index * 3 + 1];
      const nz = extension.normals[index * 3 + 2];
      const gx = Math.floor(px / NEIGHBOUR_METERS), gy = Math.floor(py / NEIGHBOUR_METERS), gz = Math.floor(pz / NEIGHBOUR_METERS);
      let best = NEIGHBOUR_METERS * NEIGHBOUR_METERS;
      let found = -1;
      for (let dx = -1; dx <= 1; dx += 1) for (let dy = -1; dy <= 1; dy += 1) for (let dz = -1; dz <= 1; dz += 1) {
        const bucket = grid.get(cellOf(gx + dx, gy + dy, gz + dz));
        if (bucket === undefined) continue;
        for (const other of bucket) {
          const o = other * 3;
          if (!(Math.abs(nx * base.normals[o] + ny * base.normals[o + 1] + nz * base.normals[o + 2]) >= NORMAL_COSINE)) continue;
          const distance = (px - base.positions[o]) ** 2 + (py - base.positions[o + 1]) ** 2 + (pz - base.positions[o + 2]) ** 2;
          if (distance < best) { best = distance; found = other; }
        }
      }
      if (found < 0) continue;
      const o = found * 3;
      const length = Math.hypot(base.normals[o], base.normals[o + 1], base.normals[o + 2]);
      residuals.push(Math.abs((px - base.positions[o]) * base.normals[o] + (py - base.positions[o + 1]) * base.normals[o + 1] + (pz - base.positions[o + 2]) * base.normals[o + 2]) / length);
    }
    if (residuals.length === 0) return { pairs: 0, median: null };
    residuals.sort((a, b) => a - b);
    return { pairs: residuals.length, median: residuals[Math.floor(residuals.length / 2)] };
  };
  const here = median(seed);
  const none = (reason: SeedPoseConsistency['reason']): SeedPoseConsistency => ({
    consistent: false, pairs: here.pairs, seedMedianMeters: here.median, ringBestMedianMeters: null, ringGain: null, ringBestOffset: null, reason,
  });
  if (here.median === null || here.pairs < SEED_CONSISTENCY_MIN_PAIRS) return none('too_few_pairs');
  /* One surface cannot vouch for a slide along itself: the height, and both horizontal directions of the walls, must each be observed. */
  const directions = checkContinuationPlanes(base, extension, seed);
  if ([directions.horizontal, directions.wallA, directions.wallB].some(direction => direction.pairs < PLANE_CHECK_MIN_PAIRS)) return none('direction_unobserved');
  if (here.median > SEED_MAX_MEDIAN_METERS) return none('residual_too_large');
  const ring: Array<[string, { yaw: number; tx: number; ty: number; tz: number }]> = [
    ['x+', { ...seed, tx: seed.tx + SEED_RING_TRANSLATION_METERS }], ['x-', { ...seed, tx: seed.tx - SEED_RING_TRANSLATION_METERS }],
    ['y+', { ...seed, ty: seed.ty + SEED_RING_TRANSLATION_METERS }], ['y-', { ...seed, ty: seed.ty - SEED_RING_TRANSLATION_METERS }],
    ['z+', { ...seed, tz: seed.tz + SEED_RING_HEIGHT_METERS }], ['z-', { ...seed, tz: seed.tz - SEED_RING_HEIGHT_METERS }],
    ['yaw+', { ...seed, yaw: seed.yaw + SEED_RING_YAW_RADIANS }], ['yaw-', { ...seed, yaw: seed.yaw - SEED_RING_YAW_RADIANS }],
  ];
  let bestMedian = here.median, bestOffset = 'seed';
  for (const [name, pose] of ring) {
    const result = median(pose);
    if (result.median !== null && result.pairs >= SEED_CONSISTENCY_MIN_PAIRS && result.median < bestMedian) { bestMedian = result.median; bestOffset = name; }
  }
  /* a median of exactly zero (clouds that coincide) cannot be improved on */
  const gain = here.median > 0 ? (here.median - bestMedian) / here.median : 0;
  return {
    consistent: gain <= SEED_RING_MAX_GAIN, pairs: here.pairs, seedMedianMeters: here.median, ringBestMedianMeters: bestMedian, ringGain: gain,
    ringBestOffset: bestOffset, reason: gain <= SEED_RING_MAX_GAIN ? 'consistent' : 'neighbour_pose_fits_better',
  };
}
