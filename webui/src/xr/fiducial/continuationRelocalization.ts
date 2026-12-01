/**
 * Tag-locked re-localisation of a Continue scan (issue #45, gate 1).
 *
 * Continue starts a new WebXR session B. Its frame is not the saved scan's frame A, so before any depth of B is allowed into A the phone must
 * prove where B is relative to A. The proof is the AprilTags that were confirmed in A and are seen again now:
 *
 *  - only DISTINCT tag ids known in A count (one tag seen eight times is one tag), each seen reliably in B across separate camera frames.
 *    The sightings can share one viewpoint. A tag with a frame jump or no reliable entry in A does not count;
 *  - three correspondences constrain a rigid transform but do not protect against a wrong one, so the geometry is checked as well: the tags must
 *    not lie on a line, and every pair must be as far apart in B as it is in A (a moved or swapped tag shows up here);
 *  - the transform is yaw about the vertical plus a translation. Both frames are gravity aligned (WebXR local-floor and the project frame), so
 *    no tilt and, by construction, no reflection and no scale. The fit is closed form, so it does not depend on the order of arrival;
 *  - each possible triple seeds a fit; other tags are witnesses, and conflicting fits with equal support require more evidence.
 *
 * Pure: no WebXR, no React, no I/O. The caller owns the reference-space epoch and calls `evaluateRelock` with the observations of ONE epoch.
 */

import type { FusedTagObservation, TagObservation, TagObservationFusion } from './tagObservationFusion';
import { TAG_LAYOUT_MIN_SEPARATION_MM, triangleHeightMm } from './tagLayout';
import { MAX_TAG_POSITION_MM, type TagPositionsArtifact } from './tagPositionsArtifact';
import { xrToProject } from './liveTagTracker';

/** How many distinct, known, confirmed tags the lock needs. */
export const RELOCK_MIN_TAGS = 3;
/** A tag must be seen at least this often in B. One view is enough: the lock is cross-checked by the tags' mutual distances against A (15 mm tolerance) and by an RMS gate, and the 2026-11-22 run showed operators glance at each tag from one place. */
export const RELOCK_MIN_OBSERVATIONS = 3;
export const RELOCK_MIN_VIEWS = 1;
/** The best triangle of the tags must have at least this height (same as the saved layout's gate): nearer to a line cannot fix a rotation. */
export const RELOCK_MIN_TRIANGLE_HEIGHT_MM = 30;
/** A pair of tags may be this much farther or nearer in B than in A, or three sigma of the four positions when that is larger. */
export const RELOCK_MIN_DISTANCE_TOLERANCE_MM = 15;
/** The fitted tags must agree with the transform within this RMS. */
export const RELOCK_MAX_RMS_MM = 20;

export type RelockReason =
  | 'need_more_tags'
  | 'collinear'
  | 'distance_mismatch'
  | 'residual_too_high'
  | 'ambiguous';

export interface RelockBaseTag {
  tagId: number;
  /** The tag's position in the saved scan A, project frame (Z up), millimetres. */
  positionMm: readonly [number, number, number];
  /** 1-sigma position uncertainty in A, millimetres. */
  uncertaintyMm: number;
}

/**
 * How far back, per tag, a sighting still counts for the lock. Tracking drifts (phone run 2026-11-22: one tag seen 80 s apart was 19 cm apart in the session's
 * own frame, which pushed the RMS of an otherwise exact lock from 10 mm to over 20 mm and cost the lock two seconds after it was found). Each tag is judged by
 * its latest sightings only.
 */
export const RELOCK_TAG_RECENCY_MS = 15000;

/** Keeps, for each tag, the sightings within {@link RELOCK_TAG_RECENCY_MS} of that tag's newest one. */
export function recentTagObservations(observations: readonly TagObservation[], recencyMs = RELOCK_TAG_RECENCY_MS): TagObservation[] {
  const newest = new Map<number, number>();
  for (const observation of observations) {
    if (observation.capturedAtMs === undefined || !Number.isFinite(observation.capturedAtMs)) continue;
    newest.set(observation.tagId, Math.max(newest.get(observation.tagId) ?? Number.NEGATIVE_INFINITY, observation.capturedAtMs));
  }
  return observations.filter((observation) => {
    const latest = newest.get(observation.tagId);
    return latest === undefined || observation.capturedAtMs === undefined || !Number.isFinite(observation.capturedAtMs) || observation.capturedAtMs >= latest - recencyMs;
  });
}

/** The yaw + translation that maps B into A in the project frame (Z up): metres, the convention of the continuation transform. */
export interface RelockTransform { yaw: number; tx: number; ty: number; tz: number }

export interface RelockState {
  phase: 'relocalizing' | 'locked';
  /** Distinct tags that count toward the lock right now (0..needed and above). */
  found: number;
  needed: number;
  foundTagIds: number[];
  reason: RelockReason | null;
  transform: RelockTransform | null;
  /** RMS of the fitted tags, millimetres, once a fit exists. */
  rmsMm: number | null;
  /** The tags the transform was fitted to; a tag dropped as inconsistent is not listed. */
  usedTagIds: number[];
  candidates?: { checked: number; geometryPassed: number; passed: number };
  seedTagIds?: number[];
  distinguishingTagIds?: number[];
}

export const INITIAL_RELOCK_STATE: RelockState = Object.freeze({
  phase: 'relocalizing', found: 0, needed: RELOCK_MIN_TAGS, foundTagIds: [], reason: 'need_more_tags', transform: null, rmsMm: null, usedTagIds: [],
}) as RelockState;

/**
 * The tags saved with scan A that may anchor a re-lock: the RELIABLE ones (confirmed, or seen often enough from enough views), in A's project frame. The artifact's layout is relative to MAIN and
 * axis-aligned with the scan, so a tag's position in A is MAIN's scan position plus its layout offset.
 */
export function relockBaseTags(artifact: TagPositionsArtifact | null, expectedScanId: string | null): RelockBaseTag[] {
  if (artifact === null || artifact.scan_frame_id === null || artifact.scan_frame_id !== expectedScanId) return [];
  const [mx, my, mz] = artifact.main_scan_position_mm;
  if (![mx, my, mz].every(Number.isFinite)) return [];
  const seen = new Set<number>();
  const tags: RelockBaseTag[] = [];
  for (const node of artifact.nodes) {
    /* Reliable in A by the same measure as in B: confirmed, or at least seen several times from several views. Real scans seldom confirm more than one
       tag (the phone run of 2026-11-22 saved 4 usable tags, only one of them 'confirmed'), and refusing the rest left a Continue with no lock at all. */
    const reliable = node.confirmed || (node.observations >= RELOCK_MIN_OBSERVATIONS && node.views >= RELOCK_MIN_VIEWS);
    if (!reliable || seen.has(node.tag_id)) continue;
    if (![node.x_mm, node.y_mm, node.z_mm].every(Number.isFinite)) continue;
    seen.add(node.tag_id);
    tags.push({ tagId: node.tag_id, positionMm: [mx + node.x_mm, my + node.y_mm, mz + node.z_mm], uncertaintyMm: Math.max(0, node.uncertainty_mm) });
  }
  return tags;
}

type Vec3 = readonly [number, number, number];
export interface RelockPair { tagId: number; a: Vec3; b: Vec3; sigmaMm: number }
type Pair = RelockPair;

const distance = (p: Vec3, q: Vec3): number => Math.hypot(p[0] - q[0], p[1] - q[1], p[2] - q[2]);

function reliableInB(tag: FusedTagObservation | undefined): tag is FusedTagObservation {
  return tag !== undefined && !tag.frameJump && tag.inlierCount >= RELOCK_MIN_OBSERVATIONS && tag.independentViewCount >= RELOCK_MIN_VIEWS &&
    tag.positionScan.every(Number.isFinite);
}

/** Best triangle height over all triples; 0 for fewer than three points. */
function bestTriangleHeightMm(points: readonly Vec3[]): number {
  let best = 0;
  for (let i = 0; i < points.length; i += 1) for (let j = i + 1; j < points.length; j += 1) for (let k = j + 1; k < points.length; k += 1) {
    best = Math.max(best, triangleHeightMm(points[i], points[j], points[k]));
  }
  return best;
}

export function assessRelockBase(artifact: TagPositionsArtifact | null, scanId: string | null) {
  const tags = relockBaseTags(artifact, scanId);
  const points = tags.map(({ positionMm }) => positionMm);
  const heightMm = bestTriangleHeightMm(points);
  const status = tags.length < RELOCK_MIN_TAGS ? 'insufficient_tags'
    : heightMm < RELOCK_MIN_TRIANGLE_HEIGHT_MM ? 'collinear' : 'ready';
  const suggestedTagIds = status === 'ready' || artifact === null || scanId === null || artifact.scan_frame_id !== scanId ? []
    : artifact.nodes.filter((node) => !tags.some(({ tagId }) => tagId === node.tag_id))
      .map((node) => {
        const [x, y, z] = artifact.main_scan_position_mm;
        return { id: node.tag_id, height: bestTriangleHeightMm([...points, [x + node.x_mm, y + node.y_mm, z + node.z_mm]]) };
      }).filter(({ height }) => height >= RELOCK_MIN_TRIANGLE_HEIGHT_MM)
      .sort((a, b) => b.height - a.height || a.id - b.id).map(({ id }) => id);
  return { status, tags, heightMm, suggestedTagIds } as const;
}

/** Mean |distance in B - distance in A| per tag, millimetres, and the worst pair against its tolerance. */
export function pairAgreement(pairs: readonly Pair[]): boolean {
  for (let i = 0; i < pairs.length; i++) for (let j = i + 1; j < pairs.length; j++) {
    const delta = Math.abs(distance(pairs[i].b, pairs[j].b) - distance(pairs[i].a, pairs[j].a));
    if (delta > Math.max(RELOCK_MIN_DISTANCE_TOLERANCE_MM, 3 * Math.hypot(pairs[i].sigmaMm, pairs[j].sigmaMm))) return false;
  }
  return true;
}

function residual(pair: Pair, { yaw, tx, ty, tz }: RelockTransform): number {
  const c = Math.cos(yaw), s = Math.sin(yaw);
  const [x,y,z] = pair.b;
  return distance([c * x - s * y + tx * 1000, s * x + c * y + ty * 1000, z + tz * 1000], pair.a);
}

export function supportHeight([p, q, r]: [Pair, Pair, Pair], horizontal = false): number {
  const project = (point: Vec3): Vec3 => horizontal ? [point[0], point[1], 0] : point;
  return Math.min(triangleHeightMm(project(p.a), project(q.a), project(r.a)),
    triangleHeightMm(project(p.b), project(q.b), project(r.b)));
}

export function* relockTriples<T>(items: readonly T[]): IterableIterator<[T,T,T]> {
  for (let i = 0; i < items.length; i++) for (let j = i + 1; j < items.length; j++) {
    for (let k = j + 1; k < items.length; k++) yield [items[i], items[j], items[k]];
  }
}

export function suggestRelockTag(base: readonly RelockBaseTag[], observedIds: readonly number[]): number | null {
  const observed = base.filter(tag => observedIds.includes(tag.tagId));
  const among = observed.length >= 2 ? observed : base;
  let best: { id: number; height: number } | null = null;
  for (const tag of base) {
    if (observedIds.includes(tag.tagId)) continue;
    let height = 0;
    for (const [a,b,c] of relockTriples([...among.filter(other => other !== tag), tag])) {
      const triple = [a,b,c];
      if (triple.includes(tag) && (observed.length !== 1 || triple.includes(observed[0]))) {
        height = Math.max(height, triangleHeightMm(a.positionMm,b.positionMm,c.positionMm));
      }
    }
    if (best === null || height > best.height || (height === best.height && tag.tagId < best.id)) {
      best = { id: tag.tagId, height };
    }
  }
  return best?.id ?? null;
}
/** Closed-form yaw + translation taking B onto A (least squares): the horizontal part is a 2D Procrustes fit, the vertical part a mean offset. */
export function fitYawTranslation(pairs: readonly Pair[]): { transformMm: { yaw: number; tx: number; ty: number; tz: number }; rmsMm: number; observableYaw: boolean } {
  const n = pairs.length;
  const cb = [0, 0, 0]; const ca = [0, 0, 0];
  for (const pair of pairs) for (let axis = 0; axis < 3; axis += 1) { cb[axis] += pair.b[axis] / n; ca[axis] += pair.a[axis] / n; }
  let sin = 0; let cos = 0;
  let energyA = 0, energyB = 0;
  for (const pair of pairs) {
    const bx = pair.b[0] - cb[0]; const by = pair.b[1] - cb[1];
    const ax = pair.a[0] - ca[0]; const ay = pair.a[1] - ca[1];
    energyA += ax * ax + ay * ay;
    energyB += bx * bx + by * by;
    cos += bx * ax + by * ay;
    sin += bx * ay - by * ax;
  }
  const yaw = Math.atan2(sin, cos);
  const c = Math.cos(yaw); const s = Math.sin(yaw);
  const tx = ca[0] - (c * cb[0] - s * cb[1]);
  const ty = ca[1] - (s * cb[0] + c * cb[1]);
  const tz = ca[2] - cb[2];
  let squares = 0;
  for (const pair of pairs) {
    const px = c * pair.b[0] - s * pair.b[1] + tx; const py = s * pair.b[0] + c * pair.b[1] + ty; const pz = pair.b[2] + tz;
    squares += (px - pair.a[0]) ** 2 + (py - pair.a[1]) ** 2 + (pz - pair.a[2]) ** 2;
  }
  return { transformMm: { yaw, tx, ty, tz }, rmsMm: Math.sqrt(squares / n),
    observableYaw: Math.hypot(sin, cos) > Number.EPSILON * Math.sqrt(energyA * energyB) };
}

/**
 * The state of the lock for the tags of ONE reference-space epoch of B. `fusion` is the fusion of B's observations (any thresholds: reliability for
 * the lock is judged here); `base` the confirmed tags of A. A caller that sees a reference-space reset starts over with an empty fusion.
 */
export function relockPairs(base: readonly RelockBaseTag[], fusion: TagObservationFusion): Pair[] {
  const baseById = new Map(base.map((tag) => [tag.tagId, tag]));
  const pairs: Pair[] = [];
  for (const [id, tag] of Object.entries(fusion.byTagId)) {
    const tagId = Number(id);
    const known = baseById.get(tagId);
    if (known === undefined || !reliableInB(tag)) continue;
    const projectM = xrToProject(tag.positionScan);
    pairs.push({
      tagId, a: known.positionMm, b: [projectM[0] * 1000, projectM[1] * 1000, projectM[2] * 1000],
      sigmaMm: Math.hypot(known.uncertaintyMm, tag.spreadM * 1000),
    });
  }
  pairs.sort((x, y) => x.tagId - y.tagId);
  return pairs;
}

export function evaluateRelock(base: readonly RelockBaseTag[], fusion: TagObservationFusion): RelockState {
  const pairs = relockPairs(base, fusion);
  const foundTagIds = pairs.map(pair => pair.tagId);
  const candidates = { checked: 0, geometryPassed: 0, passed: 0 };
  const waiting = (reason: RelockReason): RelockState => ({
    phase: 'relocalizing', found: pairs.length, needed: RELOCK_MIN_TAGS, foundTagIds,
    reason, transform: null, rmsMm: null, usedTagIds: [], candidates,
  });
  if (pairs.length < RELOCK_MIN_TAGS) return waiting('need_more_tags');

  const fit = (support: readonly Pair[]) => {
    const solved = fitYawTranslation(support);
    const { yaw, tx, ty, tz } = solved.transformMm;
    const transform = { yaw, tx: tx / 1000, ty: ty / 1000, tz: tz / 1000 };
    return { ...solved, transform };
  };
  const valid = (result: ReturnType<typeof fit>) => result.observableYaw && result.rmsMm <= RELOCK_MAX_RMS_MM;
  const accepted: Array<{ support: Pair[]; seed: number[]; transform: RelockTransform; rmsMm: number;
    height: number; horizontalHeight: number; uncertainty: number }> = [];
  let distancePassed = false;
  for (const triple of relockTriples(pairs)) {
    candidates.checked++;
    const height = supportHeight(triple);
    if (height < RELOCK_MIN_TRIANGLE_HEIGHT_MM) continue;
    const seedFit = fit(triple);
    if (!seedFit.observableYaw) continue;
    candidates.geometryPassed++;
    if (!pairAgreement(triple)) continue;
    distancePassed = true;
    if (!valid(seedFit)) continue;
    candidates.passed++;
    const horizontalHeight = supportHeight(triple, true);
    const spare = pairs.filter(p => !triple.includes(p) &&
      residual(p, seedFit.transform) <= RELOCK_MAX_RMS_MM && triple.every(anchor => pairAgreement([anchor, p])));
    // With five tags there are at most two spares. Test each compatible
    // enlargement as well as the seed, so incompatible spares cannot hide a fit.
    const enlargements = [triple, ...spare.map(p => [...triple, p]), ...(spare.length > 1 ? [[...triple, ...spare]] : [])];
    for (const support of enlargements) {
      if (!pairAgreement(support)) continue;
      const refined = support === triple ? seedFit : fit(support);
      if (!valid(refined) || support.some(p => !triple.includes(p) && residual(p, refined.transform) > RELOCK_MAX_RMS_MM)) continue;
      const uncertainty = Math.hypot(...support.map(p => p.sigmaMm)) / support.length;
      accepted.push({ support, seed: triple.map(p => p.tagId), transform: refined.transform,
        rmsMm: refined.rmsMm, height, horizontalHeight, uncertainty });
    }
  }
  if (accepted.length === 0) return waiting(candidates.geometryPassed === 0 ? 'collinear'
    : distancePassed ? 'residual_too_high' : 'distance_mismatch');

  accepted.sort((a,b) => b.support.length - a.support.length || b.horizontalHeight - a.horizontalHeight ||
    b.height - a.height || a.uncertainty - b.uncertainty || a.rmsMm - b.rmsMm);
  const best = accepted[0];
  const rivals = accepted.filter(other => {
    if (other.support.length !== best.support.length) return false;
    const delta = relockTransformDelta(best.transform, other.transform);
    return delta.shiftMm > RELOCK_ADOPT_MAX_SHIFT_MM || delta.turnRad > RELOCK_ADOPT_MAX_TURN_RAD;
  });
  if (rivals.length > 0) {
    const inversePosition = ([x,y,z]: Vec3, {yaw,tx,ty,tz}: RelockTransform): Vec3 => {
      const dx = x - 1000 * tx, dy = y - 1000 * ty;
      const c = Math.cos(yaw), s = Math.sin(yaw);
      return [c*dx + s*dy, -s*dx + c*dy, z - 1000 * tz];
    };
    const observed = new Set(foundTagIds);
    const distinguishingTagIds = base.map(tag => ({
      id: tag.tagId,
      separation: Math.max(...rivals.map(rival => distance(inversePosition(tag.positionMm,best.transform),
        inversePosition(tag.positionMm,rival.transform)))),
    })).filter(tag => tag.separation > RELOCK_MAX_RMS_MM)
      .sort((a,b) => Number(observed.has(a.id)) - Number(observed.has(b.id)) || b.separation - a.separation || a.id - b.id)
      .map(tag => tag.id);
    return { ...waiting('ambiguous'), distinguishingTagIds };
  }
  return {
    phase: 'locked', found: pairs.length, needed: RELOCK_MIN_TAGS, foundTagIds, reason: null,
    rmsMm: best.rmsMm, transform: best.transform, usedTagIds: best.support.map(p => p.tagId).sort((a,b) => a-b),
    candidates, seedTagIds: best.seed,
  };
}

/**
 * Whether a lock that was granted still holds for the tags seen now. A tag that has jumped (the frame shifted), or a re-fit that moves the transform
 * by more than a tolerance, ends the lock: B must not keep feeding A through a frame that has changed under it. A re-fit inside the tolerance is NOT a loss:
 * more sightings of the same tags refine the fit (phone run 2026-11-22: the lock was dropped two seconds after it was found, because tags 0.3 m apart move
 * the yaw by a degree with a 9 mm change of one tag, and the merge then fell back to the ambiguous overlap search).
 */
/** A new fit within this of the held lock is the same lock, better informed: it replaces it. Further away the frame moved and the lock is void. */
export const RELOCK_ADOPT_MAX_SHIFT_MM = 100;
export const RELOCK_ADOPT_MAX_TURN_RAD = 0.05;

export function relockTransformDelta(held: RelockTransform, candidate: RelockTransform) {
  const yaw = candidate.yaw - held.yaw;
  return {
    shiftMm: Math.hypot(candidate.tx - held.tx, candidate.ty - held.ty, candidate.tz - held.tz) * 1000,
    turnRad: Math.abs(Math.atan2(Math.sin(yaw), Math.cos(yaw))),
  };
}

export function withinRelockBounds(reference: RelockTransform, transform: RelockTransform): boolean {
  const { shiftMm, turnRad } = relockTransformDelta(reference, transform);
  return shiftMm <= RELOCK_ADOPT_MAX_SHIFT_MM && turnRad <= RELOCK_ADOPT_MAX_TURN_RAD;
}

export type SavedRelockPosition = { tagId: number; positionMm: Vec3; confirmed: boolean };

/** Test the centres that will actually be published against the final B -> A transform. */
export function continuationTagFusion(fusion: TagObservationFusion, saved: readonly SavedRelockPosition[], transform: RelockTransform): TagObservationFusion {
  const byTagId: TagObservationFusion['byTagId'] = {};
  const placed = saved.map(tag => tag.positionMm);
  const origin = saved.find(tag => tag.tagId === 0)?.positionMm;
  const { yaw, tx, ty, tz } = transform;
  const c = Math.cos(yaw), s = Math.sin(yaw);
  for (const tag of Object.values(fusion.byTagId)) {
    if (tag === undefined || tag.frameJump || !tag.positionScan.every(Number.isFinite)) continue;
    const [x,y,z] = xrToProject(tag.positionScan);
    const position: Vec3 = [1000 * (c*x-s*y+tx), 1000 * (s*x+c*y+ty), 1000 * (z+tz)];
    const historical = saved.find(item => item.tagId === tag.tagId);
    if (historical !== undefined) {
      if (distance(position, historical.positionMm) > RELOCK_MAX_RMS_MM) continue;
    } else {
      const rounded: Vec3 = [Math.round(position[0]), Math.round(position[1]), Math.round(position[2])];
      if (!tag.confirmed || (origin !== undefined && rounded.some((mm, axis) => Math.abs(mm - origin[axis]) > MAX_TAG_POSITION_MM)) ||
          placed.some(other => distance(rounded, other) < TAG_LAYOUT_MIN_SEPARATION_MM)) continue;
      placed.push(rounded);
    }
    byTagId[tag.tagId as keyof typeof byTagId] = tag;
  }
  return { ...fusion, byTagId };
}

export function relockStillHolds(locked: RelockTransform, current: RelockState, toleranceMm = RELOCK_ADOPT_MAX_SHIFT_MM, maxTurnRad = RELOCK_ADOPT_MAX_TURN_RAD): boolean {
  /* Fewer tags in view, or too few reliable ones, contradicts nothing. Three or more tags that disagree with each other or with A do: the frame under B has changed. */
  if (current.phase !== 'locked' || current.transform === null) {
    return !(current.found >= RELOCK_MIN_TAGS && (current.reason === 'distance_mismatch' || current.reason === 'residual_too_high'));
  }
  const { shiftMm, turnRad } = relockTransformDelta(locked, current.transform);
  return shiftMm <= toleranceMm && turnRad <= maxTurnRad;
}

export interface HeldRelock {
  transform: RelockTransform;
  usedTagIds: readonly number[];
  seedTagIds?: readonly number[];
  /** The accepted observations of the fit, even if a support tag leaves the current view. */
  fusion: TagObservationFusion;
}

export type RelockCorrespondence = Readonly<Pair>;

/** Capture the evidence used by the applied lock, independent of the final tag view. */
export function frozenRelockCorrespondences(base: readonly RelockBaseTag[], held: HeldRelock): RelockCorrespondence[] {
  return relockPairs(base, held.fusion).filter(pair => held.usedTagIds.includes(pair.tagId))
    .map(pair => ({ ...pair, a: [...pair.a], b: [...pair.b] }));
}

/** Test the proposed transform itself, with the same triangle geometry and RMS as the live fit. */
export function contradictsRelock(transform: RelockTransform, pairs: readonly RelockCorrespondence[]): boolean {
  let usable = false;
  for (const triple of relockTriples(pairs)) {
    if (supportHeight(triple) < RELOCK_MIN_TRIANGLE_HEIGHT_MM || !pairAgreement(triple) || !fitYawTranslation(triple).observableYaw) continue;
    usable = true;
    const squared = triple.reduce((sum, pair) => sum + residual(pair, transform) ** 2, 0);
    if (Math.sqrt(squared / RELOCK_MIN_TAGS) <= RELOCK_MAX_RMS_MM) return false;
  }
  // A lack of usable evidence is not a measured disagreement.
  return usable;
}

/** Check each spare against the applied transform and its original support. This never fits or changes the lock. */
export function consistentRelockTagIds(base: readonly RelockBaseTag[], fusion: TagObservationFusion, held: HeldRelock): number[] {
  const support = relockPairs(base, held.fusion).filter((pair) => held.usedTagIds.includes(pair.tagId));
  const consistent = relockPairs(base, fusion).filter(candidate => !held.usedTagIds.includes(candidate.tagId) &&
    residual(candidate, held.transform) <= RELOCK_MAX_RMS_MM && support.every(anchor => pairAgreement([anchor, candidate])));
  return [...held.usedTagIds, ...consistent.map((pair) => pair.tagId)].sort((a, b) => a - b);
}

/** A tag the lock was fitted to has since jumped: the frame shifted under it, so the lock is void whatever the other tags say. */
export function relockLostByJump(usedTagIds: readonly number[], fusion: TagObservationFusion): boolean {
  return usedTagIds.some((tagId) => fusion.byTagId[tagId as 0 | 1 | 2 | 3 | 4]?.frameJump === true);
}
