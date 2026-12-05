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
/** The relative gain is measured against at least this median: noise-free clouds have a seed median of ~0 and every pose would "gain" 100 %. */
export const SEED_MEDIAN_FLOOR_METERS = 0.005;
/**
 * ...and a veto also needs a real saving. On the pooled median (thousands of pairs, the statistic that was calibrated on four real pairs: 0-1 mm at the
 * true pose, 5-9 mm when it is misplaced by 10 cm) a neighbour must save this much.
 */
export const SEED_RING_MIN_SAVING_METERS = 0.0025;
/**
 * A single direction (floor, wall A, wall B) has far fewer pairs, noisier real walls and a 4 cm voxel quantisation (each plane up to 2 cm off its true
 * position in each cloud independently): at the TRUE pose a neighbour saved up to 14 mm on one thin real direction, and 12 mm in a synthetic room.
 * A direction vetoes the seed alone only with a saving beyond that; misplaced by 10 cm it saved 18-42 mm on the real pairs and 40-60 mm synthetically.
 * (This is what sees a slide along the one thin direction that the pooled median, decided by the floor and the long walls, cannot.)
 */
export const SEED_DIRECTION_MIN_SAVING_METERS = 0.02;
/** A median plane residual above this is a gross mismatch whatever the neighbourhood looks like (real merges: 20-30 mm). */
export const SEED_MAX_MEDIAN_METERS = 0.04;
export const SEED_CONSISTENCY_MIN_PAIRS = 200;
/** A direction (floor, wall A, wall B) is judged on its own only with this many pairs common to the seed and the neighbouring pose. */
export const SEED_CLASS_MIN_PAIRS = 60;
/** The heading is observable only when the matched surface spreads this far (m) horizontally around its centroid: no lever arm, no heading. */
export const SEED_YAW_MIN_SPREAD_METERS = 0.6;
/** At most this many continued points enter the neighbourhood comparison (a deterministic stride); the median does not need more. */
export const SEED_MAX_SAMPLES = 6000;
/** A neighbouring pose that finds a partner for this much more of the continued points (and fits no worse) is the better pose. */
export const SEED_COVERAGE_GAIN = 1.2;
/** Probes of other poses at a distance (repeating or parallel surfaces: a pose one period away fits as well as the seed). */
export const SEED_FAR_PROBE_METERS = [0.12, 0.18, 0.24, 0.3] as const;

export interface SeedPoseConsistency {
  consistent: boolean;
  pairs: number;
  seedMedianMeters: number | null;
  ringBestMedianMeters: number | null;
  /** (seed - ringBest) / max(seed, floor): how much of its own residual the best neighbouring pose would save; negative when the seed is the best */
  ringGain: number | null;
  ringBestOffset: string | null;
  reason: 'consistent' | 'too_few_pairs' | 'direction_unobserved' | 'residual_too_large' | 'neighbour_pose_fits_better' | 'ambiguous_repetition';
  /** The direction whose own pairs preferred a neighbouring pose (floor, wallA, wallB) or 'all' for the pooled median. */
  vetoDirection?: 'all' | 'horizontal' | 'wallA' | 'wallB' | 'coverage';
  /** Parameters the matched surface cannot observe here (and which therefore neither vouch for nor veto the seed): 'yaw'. */
  unobserved?: string[];
  /** Pairs and median residual (m) of the seed per direction (floor, wallA, wallB); null where the direction has no pairs. */
  directions?: Array<{ pairs: number; medianMeters: number | null }>;
  /** For each judged direction, the neighbouring pose that saves the most residual: how much (m), what share, which pose. */
  neighbourBest?: Record<string, { savingMeters: number; gain: number; offset: string }>;
}

type Pose4 = { yaw: number; tx: number; ty: number; tz: number };
const DIRECTIONS = ['horizontal', 'wallA', 'wallB'] as const;

/**
 * The saved surface is probed at the seed and at poses around it, on the SAME continued points: a pose is compared only over the points that
 * found a partner at both poses, so a neighbour cannot win by matching an easier subset (coverage change), and each direction (floor, wall A,
 * wall B) is judged by its own pairs, because a pooled median is decided by the majority surface and cannot see a slide along it. The neighbourhood
 * has axis, diagonal and translation-plus-heading poses; heading is judged only when the matched surface has a lever arm; a few probes at a
 * distance expose repeating or parallel surfaces, where one period away fits as well as the seed (then the seed is not vouched for).
 */
export function checkSeedPoseConsistency(
  base: Surface,
  extension: Surface,
  seed: Pose4,
): SeedPoseConsistency {
  const cellOf = (x: number, y: number, z: number): number => ((x + 65536) * 131072 + (y + 65536)) * 131072 + (z + 65536);
  const grid = new Map<number, number[]>();
  const savedCount = Math.min(base.positions.length, base.normals.length) / 3;
  let wxx = 0, wxy = 0, wyy = 0;
  for (let index = 0; index < savedCount; index += 1) {
    const key = cellOf(Math.floor(base.positions[index * 3] / NEIGHBOUR_METERS), Math.floor(base.positions[index * 3 + 1] / NEIGHBOUR_METERS),
      Math.floor(base.positions[index * 3 + 2] / NEIGHBOUR_METERS));
    const bucket = grid.get(key);
    if (bucket === undefined) grid.set(key, [index]);
    else bucket.push(index);
    const bx = base.normals[index * 3], by = base.normals[index * 3 + 1], bz = base.normals[index * 3 + 2];
    const length = Math.hypot(bx, by, bz);
    if (length > 0 && Math.abs(bz) / length < HORIZONTAL_NORMAL_Z) { const h = Math.hypot(bx, by); if (h > 0) { wxx += (bx * bx) / (h * h); wxy += (bx * by) / (h * h); wyy += (by * by) / (h * h); } }
  }
  /* the main wall direction of the SAVED surface (a line has no sign): fixed for every pose, so classes are the same everywhere */
  const main = 0.5 * Math.atan2(2 * wxy, wxx - wyy);
  const total = Math.min(extension.positions.length, extension.normals.length) / 3;
  /* Sampled per direction class (by the normal at the seed), so a thin class - the one facing the slide that matters - is kept whole while the
     floor and the dominant wall are thinned by a deterministic stride. */
  const indices: number[] = [];
  const classOf: number[] = [];
  {
    const c = Math.cos(seed.yaw), s = Math.sin(seed.yaw);
    const all: number[][] = [[], [], []];
    for (let index = 0; index < total; index += 1) {
      const nx = c * extension.normals[index * 3] - s * extension.normals[index * 3 + 1];
      const ny = s * extension.normals[index * 3] + c * extension.normals[index * 3 + 1];
      const nz = extension.normals[index * 3 + 2];
      const length = Math.hypot(nx, ny, nz) || 1;
      if (Math.abs(nz) / length >= HORIZONTAL_NORMAL_Z) { all[0].push(index); continue; }
      const along = Math.abs(nx * Math.cos(main) + ny * Math.sin(main)), across = Math.abs(ny * Math.cos(main) - nx * Math.sin(main));
      all[along >= across ? 1 : 2].push(index);
    }
    all.forEach((members, k) => {
      const stride = Math.max(1, Math.ceil(members.length / (SEED_MAX_SAMPLES / 3)));
      for (let m = 0; m < members.length; m += stride) { indices.push(members[m]); classOf.push(k); }
    });
  }
  const classes = Int8Array.from(classOf);
  /** residual of every sampled point at a pose (NaN: no partner), and the horizontal spread of the matched points */
  const measure = (t: Pose4): { residuals: Float32Array; matched: number; spread: number } => {
    const c = Math.cos(t.yaw), s = Math.sin(t.yaw);
    const residuals = new Float32Array(indices.length).fill(Number.NaN);
    let matched = 0, sx = 0, sy = 0, sxx = 0, syy = 0;
    indices.forEach((index, slot) => {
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
      if (found < 0) return;
      const o = found * 3;
      const length = Math.hypot(base.normals[o], base.normals[o + 1], base.normals[o + 2]);
      residuals[slot] = Math.abs((px - base.positions[o]) * base.normals[o] + (py - base.positions[o + 1]) * base.normals[o + 1] + (pz - base.positions[o + 2]) * base.normals[o + 2]) / length;
      matched += 1; sx += px; sy += py; sxx += px * px; syy += py * py;
    });
    const spread = matched === 0 ? 0 : Math.sqrt(Math.max(0, sxx / matched - (sx / matched) ** 2) + Math.max(0, syy / matched - (sy / matched) ** 2));
    return { residuals, matched, spread };
  };
  const medianOver = (values: number[]): number => { values.sort((a, b) => a - b); return values[Math.floor(values.length / 2)]; };
  /** medians of the seed and of a pose over the points both matched: pooled and per direction */
  const compare = (seedResiduals: Float32Array, other: Float32Array): { pooled: [number, number, number] | null; byClass: Array<[number, number, number] | null> } => {
    const pooledSeed: number[] = [], pooledOther: number[] = [];
    const seedBy: number[][] = [[], [], []], otherBy: number[][] = [[], [], []];
    for (let slot = 0; slot < seedResiduals.length; slot += 1) {
      const a = seedResiduals[slot], b = other[slot];
      if (Number.isNaN(a) || Number.isNaN(b)) continue;
      pooledSeed.push(a); pooledOther.push(b); seedBy[classes[slot]].push(a); otherBy[classes[slot]].push(b);
    }
    const stat = (x: number[], y: number[], minimum: number): [number, number, number] | null => x.length < minimum ? null : [medianOver(x), medianOver(y), x.length];
    return { pooled: stat(pooledSeed, pooledOther, SEED_CONSISTENCY_MIN_PAIRS), byClass: [0, 1, 2].map((k) => stat(seedBy[k], otherBy[k], SEED_CLASS_MIN_PAIRS)) };
  };

  const here = measure(seed);
  const seedValues = Array.from(here.residuals).filter((v) => !Number.isNaN(v));
  const seedMedian = seedValues.length === 0 ? null : medianOver(seedValues);
  const none = (reason: SeedPoseConsistency['reason']): SeedPoseConsistency => ({
    consistent: false, pairs: here.matched, seedMedianMeters: seedMedian, ringBestMedianMeters: null, ringGain: null, ringBestOffset: null, reason,
  });
  if (seedMedian === null || here.matched < SEED_CONSISTENCY_MIN_PAIRS) return none('too_few_pairs');
  /* One surface cannot vouch for a slide along itself: the height, and both horizontal directions of the walls, must each be observed. */
  const observed = checkContinuationPlanes(base, extension, seed);
  if (DIRECTIONS.some((name) => observed[name].pairs < PLANE_CHECK_MIN_PAIRS)) return none('direction_unobserved');
  if (seedMedian > SEED_MAX_MEDIAN_METERS) return none('residual_too_large');

  const t = SEED_RING_TRANSLATION_METERS, z = SEED_RING_HEIGHT_METERS, w = SEED_RING_YAW_RADIANS;
  const at = (dx: number, dy: number, dz: number, dyaw: number): Pose4 => ({ yaw: seed.yaw + dyaw, tx: seed.tx + dx, ty: seed.ty + dy, tz: seed.tz + dz });
  const yawObservable = here.spread >= SEED_YAW_MIN_SPREAD_METERS;
  const ring: Array<[string, Pose4]> = [
    ['x+', at(t, 0, 0, 0)], ['x-', at(-t, 0, 0, 0)], ['y+', at(0, t, 0, 0)], ['y-', at(0, -t, 0, 0)], ['z+', at(0, 0, z, 0)], ['z-', at(0, 0, -z, 0)],
    ['x+y+', at(t * 0.71, t * 0.71, 0, 0)], ['x+y-', at(t * 0.71, -t * 0.71, 0, 0)], ['x-y+', at(-t * 0.71, t * 0.71, 0, 0)], ['x-y-', at(-t * 0.71, -t * 0.71, 0, 0)],
  ];
  if (yawObservable) ring.push(['yaw+', at(0, 0, 0, w)], ['yaw-', at(0, 0, 0, -w)],
    ['x+yaw+', at(t * 0.71, 0, 0, w * 0.71)], ['x-yaw-', at(-t * 0.71, 0, 0, -w * 0.71)], ['y+yaw+', at(0, t * 0.71, 0, w * 0.71)], ['y-yaw-', at(0, -t * 0.71, 0, -w * 0.71)]);

  const judged = [false, false, false];
  const neighbourBest: NonNullable<SeedPoseConsistency['neighbourBest']> = {};
  let bestGain = 0, bestOffset = 'seed', bestMedian = seedMedian, vetoDirection: SeedPoseConsistency['vetoDirection'];
  for (const [name, pose] of ring) {
    const probe = measure(pose);
    /* Coverage: a pose that is wrong leaves points without a partner (or on the wrong one); a neighbour that matches clearly MORE of the continued
       points with no worse a residual is the better pose even where the residual of the common points cannot say (the 18 cm search saturates). */
    if (probe.matched >= here.matched * SEED_COVERAGE_GAIN) {
      const own = Array.from(probe.residuals).filter((v) => !Number.isNaN(v));
      if (medianOver(own) <= seedMedian * 1.1 + 0.002) {
        const gain = probe.matched / here.matched - 1;
        if (gain > bestGain) { bestGain = gain; bestOffset = name; bestMedian = medianOver(own); vetoDirection = 'coverage'; }
      }
    }
    const other = compare(here.residuals, probe.residuals);
    other.byClass.forEach((stat, k) => { if (stat !== null) judged[k] = true; });
    const candidates: Array<['all' | typeof DIRECTIONS[number], [number, number, number] | null]> = [['all', other.pooled], ...DIRECTIONS.map((d, k) => [d, other.byClass[k]] as ['all' | typeof DIRECTIONS[number], [number, number, number] | null])];
    for (const [direction, stat] of candidates) {
      if (stat === null) continue;
      const [seedMedianHere, poseMedian] = stat;
      const saving = seedMedianHere - poseMedian;
      const gain = saving / Math.max(seedMedianHere, SEED_MEDIAN_FLOOR_METERS);
      if (saving > (neighbourBest[direction]?.savingMeters ?? 0)) neighbourBest[direction] = { savingMeters: saving, gain, offset: name };
      if (saving >= (direction === 'all' ? SEED_RING_MIN_SAVING_METERS : SEED_DIRECTION_MIN_SAVING_METERS) && gain > bestGain) { bestGain = gain; bestOffset = name; bestMedian = poseMedian; vetoDirection = direction; }
    }
  }
  const unobserved = yawObservable ? undefined : ['yaw'];
  const directions = [0, 1, 2].map((k) => {
    const own: number[] = [];
    for (let slot = 0; slot < here.residuals.length; slot += 1) if (classes[slot] === k && !Number.isNaN(here.residuals[slot])) own.push(here.residuals[slot]);
    return { pairs: own.length, medianMeters: own.length === 0 ? null : medianOver(own) };
  });
  if (bestGain > SEED_RING_MAX_GAIN) {
    return { consistent: false, pairs: here.matched, seedMedianMeters: seedMedian, ringBestMedianMeters: bestMedian, ringGain: bestGain, ringBestOffset: bestOffset, reason: 'neighbour_pose_fits_better', vetoDirection, directions, neighbourBest, ...(unobserved ? { unobserved } : {}) };
  }
  /* A direction that no neighbouring pose could be compared on (too few pairs common to both poses, e.g. a thin overlap) was never tested: no vouching. */
  const unjudged = DIRECTIONS.filter((_name, k) => !judged[k]);
  if (unjudged.length > 0) {
    return { consistent: false, pairs: here.matched, seedMedianMeters: seedMedian, ringBestMedianMeters: bestMedian, ringGain: bestGain, ringBestOffset: bestOffset,
      reason: 'direction_unobserved', directions, unobserved: [...(unobserved ?? []), ...unjudged] };
  }
  /* Repeating or parallel surfaces: a pose one period away along a wall normal fits about as well as the seed for the walls facing that way, so the seed
     is one of several equally good poses. Only the class whose normal lies along the slide can tell (a slide along a wall changes nothing for it). */
  const alongWall: Array<['wallA' | 'wallB', number, number, 1 | 2]> = [['wallA', Math.cos(main), Math.sin(main), 1], ['wallB', -Math.sin(main), Math.cos(main), 2]];
  for (const [name, ux, uy, classIndex] of alongWall) for (const distance of SEED_FAR_PROBE_METERS) for (const sign of [1, -1]) {
    const other = compare(here.residuals, measure(at(sign * distance * ux, sign * distance * uy, 0, 0)).residuals).byClass[classIndex];
    if (other === null) continue;
    const [seedMedianHere, poseMedian] = other;
    /* Only a direction that fits well at the seed can be "one of several equally good poses"; a poorly fitting one (real walls: 3-4 cm) vouches for nothing either way. */
    if (seedMedianHere <= SEED_MAX_MEDIAN_METERS / 2 && poseMedian <= seedMedianHere + SEED_RING_MIN_SAVING_METERS * 0.5 && seedMedianHere > 0) {
      return { consistent: false, pairs: here.matched, seedMedianMeters: seedMedian, ringBestMedianMeters: poseMedian, ringGain: (seedMedianHere - poseMedian) / Math.max(seedMedianHere, SEED_MEDIAN_FLOOR_METERS),
        ringBestOffset: `${name}${sign > 0 ? '+' : '-'}${Math.round(distance * 100)}cm`, vetoDirection: name, reason: 'ambiguous_repetition', directions, ...(unobserved ? { unobserved } : {}) };
    }
  }
  return { consistent: true, pairs: here.matched, seedMedianMeters: seedMedian, ringBestMedianMeters: bestMedian, ringGain: bestGain, ringBestOffset: bestOffset, reason: 'consistent', directions, neighbourBest, ...(unobserved ? { unobserved } : {}) };
}
