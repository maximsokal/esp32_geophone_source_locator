import type { Matrix3, TagPoseResult } from './tagPose';
import { tagNodeForId } from './tagBindings.gen';
import type { TagObservationFusion } from './tagObservationFusion';

/**
 * Live (during the AR scan) view of the AprilTags, independent of any saved recording, localization geometry or registration.
 * It never feeds registration: confirmed 3D positions still come from the multi-view observation store and its fusion.
 *
 *   DETECTED_2D    decoded, no usable pose yet (shown at its capture-time image position, provisional)
 *   POSE_ESTIMATED a plausible pose; the tag square is anchored in the WebXR world and re-projected every frame
 *   CONFIRMED_3D   the multi-view fusion confirmed it (set from outside)
 *   LOST           not decoded for `staleMs`; the last anchored square is kept (devices do not move) and drawn dimmed
 */
export type LiveTagStatus = 'DETECTED_2D' | 'POSE_ESTIMATED' | 'CONFIRMED_3D' | 'LOST';
export type Vec3 = readonly [number, number, number];
export type Quad3 = readonly [Vec3, Vec3, Vec3, Vec3];
export type Quad2 = readonly [readonly [number, number], readonly [number, number], readonly [number, number], readonly [number, number]];

export interface LiveTagState {
  tagId: number;
  node: string;
  status: LiveTagStatus;
  /** Status before LOST, restored when the tag is decoded again. */
  statusBeforeLost: Exclude<LiveTagStatus, 'LOST'>;
  spatiallyExcluded: boolean;
  lastSeenMs: number;
  detectionCount: number;
  poseCount: number;
  /** Capture-time image corners (u, v normalized, v down), order BL, BR, TR, TL. */
  corners2d: Quad2;
  /** Smoothed tag square in the WebXR local-floor frame, order BL, BR, TR, TL. Null until a pose was accepted. */
  cornersWorld: Quad3 | null;
  /**
   * Whether `cornersWorld` may be drawn as a position in the world. False while the newest pose contradicts the anchor (outliers not yet agreeing
   * with each other) and after the viewer's own tracking was lost: the square would then be projected through a world that has moved. A fresh
   * 2D recognition is shown regardless; trust returns with a pose that agrees with the anchor or that re-anchors it.
   */
  worldTrusted: boolean;
  distanceM: number | null;
  lastReprojectionError: number | null;
}

export interface LiveTagInput {
  tagId: number;
  corners: Quad2;
  pose: TagPoseResult;
  /** Edge length of the black square in metres. */
  sizeM: number;
  capturedAtMs: number;
}

export interface LiveTagTrackerOptions {
  staleMs?: number;
  /** A pose whose RMS corner reprojection error (normalized image units) is above this is not trusted for anchoring. */
  maxReprojectionErrorNorm?: number;
  minDistanceM?: number;
  maxDistanceM?: number;
  /** Exponential smoothing weight of a new accepted pose (1 = no smoothing). */
  smoothing?: number;
  /** A new pose farther than this from the anchored square is an outlier until it repeats `reanchorAfter` times. */
  jumpM?: number;
  reanchorAfter?: number;
  /** A viewer pose step between two consecutive frames beyond this (metres) is a re-basing of the world, not hand motion. */
  viewerJumpM?: number;
}

const DEFAULTS: Required<LiveTagTrackerOptions> = {
  staleMs: 1500, maxReprojectionErrorNorm: 0.02, minDistanceM: 0.08, maxDistanceM: 4, smoothing: 0.4, jumpM: 0.1, reanchorAfter: 3, viewerJumpM: 0.15,
};

/** World corners of a tag square (centre + rotation) in tag-plane order BL, BR, TR, TL. R is row-major, columns = tag x/y axes. */
export function tagWorldCorners(position: Vec3, rotation: Matrix3, sizeM: number): Quad3 {
  const h = sizeM / 2;
  const at = (x: number, y: number): Vec3 => [
    position[0] + rotation[0] * x + rotation[1] * y,
    position[1] + rotation[3] * x + rotation[4] * y,
    position[2] + rotation[6] * x + rotation[7] * y,
  ];
  return [at(-h, -h), at(h, -h), at(h, h), at(-h, h)];
}

/** WebXR local-floor point -> GeoLocator project frame (X = XR X, Y = -XR Z, Z = XR Y). */
export function xrToProject(point: Vec3): Vec3 { return [point[0], -point[2], point[1]]; }

const centre = (quad: Quad3): Vec3 => [0, 1, 2].map((axis) => quad.reduce((sum, corner) => sum + corner[axis], 0) / 4) as unknown as Vec3;
const distance = (a: Vec3, b: Vec3): number => Math.hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);

export class LiveTagTracker {
  private readonly options: Required<LiveTagTrackerOptions>;
  private readonly tags = new Map<number, LiveTagState>();
  /** Centres of consecutive poses that disagreed with the anchor. A re-anchor needs them to agree with each other, not merely to be many. */
  private readonly pendingJump = new Map<number, Vec3[]>();
  private confirmed = new Set<number>();
  private excluded: ReadonlySet<number> = new Set();
  private viewerTracking = true;
  private viewerPosition: Vec3 | null = null;
  /** Frames in which the viewer pose jumped (diagnostic). */
  viewerJumps = 0;
  outliersRejected = 0;

  constructor(options: LiveTagTrackerOptions = {}) {
    this.options = { ...DEFAULTS, ...options };
  }

  reset(): void {
    this.tags.clear(); this.pendingJump.clear(); this.confirmed = new Set(); this.excluded = new Set(); this.outliersRejected = 0; this.viewerTracking = true; this.viewerPosition = null; this.viewerJumps = 0;
  }

  /** Replace live eligibility without waiting for another sighting. */
  setConfirmed(ids: readonly number[], excluded: ReadonlySet<number> = new Set()): void {
    this.confirmed = new Set(ids);
    this.excluded = excluded;
    for (const state of this.tags.values()) {
      this.updateStatus(state);
    }
  }

  /** The viewer's own pose tracking. When it is lost the world the squares were anchored in cannot be assumed to be still there. */
  setViewerTracking(tracking: boolean): void {
    if (this.viewerTracking && !tracking) for (const state of this.tags.values()) state.worldTrusted = false;
    this.viewerTracking = tracking;
  }

  /**
   * The viewer pose of this frame. A hand cannot move the phone this far between two frames, so a larger step is the tracking re-basing the world
   * (drift correction, relocalisation): every square anchored before it would be projected through a world that is no longer there, and flies away
   * until the detector has seen the tag again. They are withdrawn at once; trust returns with poses measured in the new world.
   */
  setViewerPosition(position: Vec3 | null): void {
    if (position !== null && this.viewerPosition !== null && distance(position, this.viewerPosition) > this.options.viewerJumpM) {
      for (const state of this.tags.values()) state.worldTrusted = false;
      this.viewerJumps += 1;
    }
    this.viewerPosition = position;
  }

  isSpatiallyExcluded(tagId: number): boolean { return this.excluded.has(tagId); }

  private updateStatus(state: LiveTagState): void {
    state.spatiallyExcluded = this.isSpatiallyExcluded(state.tagId);
    state.statusBeforeLost = state.cornersWorld === null ? 'DETECTED_2D'
      : this.confirmed.has(state.tagId) && !state.spatiallyExcluded ? 'CONFIRMED_3D' : 'POSE_ESTIMATED';
    if (state.status !== 'LOST') state.status = state.statusBeforeLost;
  }

  /** Returns true when the tag was seen for the first time in this session. */
  ingest(input: LiveTagInput): boolean {
    const { tagId, corners, pose, sizeM, capturedAtMs } = input;
    let state = this.tags.get(tagId);
    const first = state === undefined;
    if (state === undefined) {
      state = {
        tagId, node: tagNodeForId(tagId), status: 'DETECTED_2D', statusBeforeLost: 'DETECTED_2D', spatiallyExcluded: false, lastSeenMs: capturedAtMs, detectionCount: 0, poseCount: 0,
        corners2d: corners, cornersWorld: null, worldTrusted: false, distanceM: null, lastReprojectionError: null,
      };
      this.tags.set(tagId, state);
    }
    state.lastSeenMs = capturedAtMs;
    state.detectionCount += 1;
    state.corners2d = corners;
    if (pose.ok) {
      state.lastReprojectionError = pose.reprojectionErrorNorm;
      state.distanceM = pose.distanceM;
      const plausible = Array.isArray(pose.rotationScan) && pose.rotationScan.length === 9 && pose.rotationScan.every(Number.isFinite) &&
        pose.reprojectionErrorNorm <= this.options.maxReprojectionErrorNorm &&
        pose.distanceM >= this.options.minDistanceM && pose.distanceM <= this.options.maxDistanceM;
      if (plausible) this.anchor(state, tagWorldCorners(pose.positionScan, pose.rotationScan, sizeM));
    }
    state.status = state.statusBeforeLost;
    this.updateStatus(state);
    return first;
  }

  private anchor(state: LiveTagState, next: Quad3): void {
    const previous = state.cornersWorld;
    if (previous === null) {
      state.cornersWorld = next; state.worldTrusted = true; state.poseCount += 1; this.pendingJump.delete(state.tagId); return;
    }
    const nextCentre = centre(next);
    if (distance(centre(previous), nextCentre) > this.options.jumpM) {
      /* Poses that disagree with the anchor AND with each other (a world that keeps drifting) never re-anchor: only a cluster does. */
      const agreeing = (this.pendingJump.get(state.tagId) ?? []).filter((c) => distance(c, nextCentre) <= this.options.jumpM);
      agreeing.push(nextCentre);
      state.worldTrusted = false;
      this.outliersRejected += 1;
      if (agreeing.length >= this.options.reanchorAfter) { state.cornersWorld = next; state.worldTrusted = true; state.poseCount += 1; this.pendingJump.delete(state.tagId); return; }
      this.pendingJump.set(state.tagId, agreeing);
      return;
    }
    this.pendingJump.delete(state.tagId);
    state.worldTrusted = true;
    const w = this.options.smoothing;
    state.cornersWorld = previous.map((corner, index) => [0, 1, 2].map((axis) => corner[axis] * (1 - w) + next[index][axis] * w)) as unknown as Quad3;
    state.poseCount += 1;
  }

  /** Marks tags that have not decoded for `staleMs` (or 500 ms for unanchored 2D detections) as LOST; returns their ids when newly lost. */
  tick(nowMs: number): number[] {
    const lost: number[] = [];
    const max2dStaleMs = Math.min(this.options.staleMs, 500);
    for (const state of this.tags.values()) {
      const limit = state.cornersWorld === null || !state.worldTrusted ? max2dStaleMs : this.options.staleMs;
      if (state.status !== 'LOST' && nowMs - state.lastSeenMs > limit) { state.status = 'LOST'; lost.push(state.tagId); }
    }
    return lost;
  }

  states(): LiveTagState[] {
    return [...this.tags.values()].sort((a, b) => a.tagId - b.tagId);
  }
}

export type OverlayStyle = 'provisional' | 'anchored' | 'confirmed' | 'lost';
export interface OverlayQuad {
  tagId: number;
  node: string;
  style: OverlayStyle;
  /** Viewport-normalized (u, v) of BL, BR, TR, TL. */
  points: [number, number][];
}

export type ProjectToViewport = (projectPoint: Vec3) => { u: number; v: number } | null;

/**
 * Quads to draw this frame. A tag with an anchored square is re-projected with the CURRENT camera, so it stays on the sensor
 * while the phone moves; a tag without a pose is drawn at its capture-time image position (provisional).
 */
export function liveTagOverlayQuads(states: readonly LiveTagState[], project: ProjectToViewport): OverlayQuad[] {
  const quads: OverlayQuad[] = [];
  for (const state of states) {
    let points: [number, number][] | null = null;
    let fresh2d = false;
    if (state.cornersWorld !== null && state.worldTrusted) {
      const projected = state.cornersWorld.map((corner) => project(xrToProject(corner)));
      if (projected.every((p) => p !== null)) points = projected.map((p) => [p!.u, p!.v] as [number, number]);
    } else if (state.status !== 'LOST') {
      /* No trusted world position (none yet, contradicted, or the viewer lost tracking): the recognition of this moment, as recognised, never a stale 3D square. */
      points = state.corners2d.map(([u, v]) => [u, v] as [number, number]);
      fresh2d = true;
    }
    if (points === null) continue;
    const style: OverlayStyle = state.status === 'LOST' ? 'lost' : state.spatiallyExcluded || fresh2d ? 'provisional' : state.status === 'CONFIRMED_3D' ? 'confirmed'
      : state.cornersWorld !== null ? 'anchored' : 'provisional';
    quads.push({ tagId: state.tagId, node: state.node, style, points });
  }
  return quads;
}

/** A sensor position taken from a tag confirmed during the live scan (WebXR local-floor metres). Held in memory for the result view. */
export interface TagSensorAnchor {
  tagId: number;
  node: string;
  positionScan: readonly [number, number, number];
  spreadM: number;
  observationCount: number;
  independentViewCount: number;
  /** Confirmed from several viewpoints (the fusion rule). false = a sighting with a position, not yet confirmed: shown as provisional. */
  confirmed: boolean;
}

/** Every fused tag becomes an anchor; `confirmed` tells a confirmed position from a preliminary one. */
export function tagSensorAnchorsFromFusion(fusion: TagObservationFusion): TagSensorAnchor[] {
  return Object.values(fusion.byTagId)
    .filter((tag) => tag !== undefined)
    .map((tag) => ({
      tagId: tag!.tagId, node: tagNodeForId(tag!.tagId), positionScan: [...tag!.positionScan] as [number, number, number],
      spreadM: tag!.spreadM, observationCount: tag!.observationCount, independentViewCount: tag!.independentViewCount, confirmed: tag!.confirmed,
    }))
    .sort((a, b) => a.tagId - b.tagId);
}
