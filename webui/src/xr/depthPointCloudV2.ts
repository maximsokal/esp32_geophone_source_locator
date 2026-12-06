import {
  estimateSurfaceFeatureComplexity,
  estimateSurfaceProbeComplexity,
  featureAwareCellQuota,
} from './surfaceFeatureDensity';
import { LiveMeshLedger, liveMeshCellMeters, type LiveMeshDelta } from './liveMeshBlocks';
import { metricFeatureProbeRadius } from './metricFeatureProbe';
import {
  classifyDepthNeighbourhood,
  creaseGateMeters,
  creaseResidualMeters,
  depthDiscontinuityGateMeters,
  type DepthStencilGeometry,
  clamp01,
  crossVector,
  depthToleranceMeters,
  lowDiscrepancySample2D,
  orientNormalToward,
  packInitialView,
  registerIndependentView,
  surfaceRenderConfidence,
  type ProjectVector,
} from './surfelEvidence';

export type ProjectPoint = readonly [number, number, number];
type VoxelIndexKey = number | string;

export interface PointCloudBounds {
  min: ProjectPoint;
  max: ProjectPoint;
}

export interface ScanPointCloudSnapshot {
  /** Final promoted + spatially supported surface points in project coordinates. */
  positions: Float32Array;
  confidence: Float32Array;
  normals: Float32Array;
  /**
   * MAX-253: per-point normal confidence (0 = unknown; the exported normal is
   * then only the direction toward the observing camera, a TSDF sign hint).
   */
  normalConfidence?: Float32Array;
  pointCount: number;
  /** Retained hypotheses that did not make the final stable surface. */
  tentativePositions: Float32Array;
  tentativeConfidence: Float32Array;
  tentativePointCount: number;
  rawPointCount: number;
  bounds: PointCloudBounds | null;
  fullBounds: PointCloudBounds | null;
  voxelSizeMeters: number;
  maxDepthMeters: number;
  depthFrameCount: number;
  sampledDepthFrames: number;
  capacityReached: boolean;
  maxPointCapacity: number;
  boundsTrimFraction: number;
  coverageCellCount: number;
  coverageCellSizeMeters: number;
  adaptivePointsPerCell: number;
  memoryBudgetPoints: number;
  candidateSampleCount: number;
  discardedSampleCount: number;
  replacementCount: number;
  rebalanceEvictionCount: number;
  coverageRejectedCount: number;
  promotedPointCount: number;
  readyCoverageCellCount: number;
  integrationKeyframes: number;
  polishFrames: number;
  residualRejectedSamples: number;
  staleTentativePruned: number;
  averageStableResidualMeters: number;
}

export interface StructuralGuidePointCloudSnapshot {
  /** Promoted surface hypotheses only; no occupancy or robust-bounds work. */
  positions: Float32Array;
  normals: Float32Array;
  confidence: Float32Array;
  pointCount: number;
  keyframeCount: number;
  voxelSizeMeters: number;
}

export interface LiveCoverageSnapshot {
  /** Positions converted to active WebXR reference-space coordinates. */
  positions: Float32Array;
  /** Per-surface confidence, deliberately independent of coverage readiness. */
  confidence: Float32Array;
  pointCount: number;
  active: boolean;
  visibleCoverageCells: number;
  readyCoverageCells: number;
  totalCoverageCells: number;
  minimumVisibleFrameHits: number;
  targetFrameHits: number;
  averageCandidatesPerSampledFrame: number;
  promotedPointCount: number;
  averageCoverageConfidence: number;
}

export interface DepthSampleView {
  projectionMatrix: ArrayLike<number>;
  transform: { matrix: ArrayLike<number> };
}

export interface CpuDepthInformationLike {
  width: number;
  height: number;
  getDepthInMeters(x: number, y: number): number;
  projectionMatrix?: ArrayLike<number>;
  transform?: { matrix: ArrayLike<number> };
}

export interface DepthFusionFrameContext {
  keyframeId: number;
  evidenceKeyframe: boolean;
  frameWeight: number;
  cameraProjectPosition: ProjectPoint;
}

export interface DepthFusionResult {
  changedPoints: number;
  acceptedSamples: number;
  createdPoints: number;
  promotedPoints: number;
  rejectedResiduals: number;
  /** Extra center probes issued around raw depth discontinuities this frame. */
  edgeSupersampleProbes: number;
  /** Extra center probes issued only around physically measured complex surface cells. */
  featureSupersampleProbes: number;
  /**
   * Base samples that landed in a SETTLED cell (ready and flat / gently bent)
   * and were dropped right after unprojection, before the expensive
   * neighbourhood, normal, association and fusion work.
   */
  settledSkippedSamples: number;
}

interface RepresentativePoint {
  id: string;
  x: number;
  y: number;
  z: number;
  normalX: number;
  normalY: number;
  normalZ: number;
  normalConfidence: number;
  /** False while no stencil could measure the orientation (normal = view-direction hint). */
  normalKnown: boolean;
  weight: number;
  acceptedSamples: number;
  independentViews: number;
  viewCodesPacked: number;
  viewCodeCount: number;
  lastProcessedKeyframe: number;
  lastEvidenceKeyframe: number;
  lastSeenEpoch: number;
  lastEvidenceEpoch: number;
  varianceX: number;
  varianceY: number;
  varianceZ: number;
  residualEwma: number;
  viewDirX: number;
  viewDirY: number;
  viewDirZ: number;
  maxViewAngleRadians: number;
  contradictionWeight: number;
  promoted: boolean;
  priority: number;
  voxelKey: string;
  voxelIndexKey: VoxelIndexKey;
  coverageKey: string;
}

interface CoverageCell {
  representatives: Map<string, RepresentativePoint>;
  lastEvidenceKeyframe: number;
  evidenceKeyframes: number;
  firstCameraX: number;
  firstCameraY: number;
  firstCameraZ: number;
  hasFirstCamera: boolean;
  maxBaselineMeters: number;
  /** Monotonic revision of fields consumed by retention feature complexity. */
  retentionComplexityRevision: number;
  /** Revision for which retentionComplexityCachedScore is valid. */
  retentionComplexityCachedRevision: number;
  retentionComplexityCachedScore: number;
  /** MAX-254: per-face readiness cached against retentionComplexityRevision. */
  facesReadyCachedRevision: number;
  facesReadyCachedValue: boolean;
}

interface CellQuality {
  confidence: number;
  visible: boolean;
  ready: boolean;
  promotedPoints: number;
}

interface LiveCoverageQualityScratch extends CellQuality { cell: CoverageCell; }
interface RankedCoveragePoint { point: RepresentativePoint; score: number; }

interface LocalQuality {
  accepted: boolean;
  score: number;
  edge: boolean;
  dominantAxis: 'u' | 'v' | 'none';
}

interface SurfaceNeighbourhood {
  quality: LocalQuality;
  left: number | null;
  right: number | null;
  up: number | null;
  down: number | null;
}

interface SurfaceNormalEstimate {
  normal: ProjectVector;
  confidence: number;
}

const DEFAULT_VOXEL_SIZE_METERS = 0.04;
const DEFAULT_MAX_DEPTH_METERS = 5.0;
const DEFAULT_MEMORY_BUDGET_POINTS = 60000;
const COVERAGE_CELL_METERS = 0.30;
const MAX_POINTS_PER_COVERAGE_CELL = 28;
const MIN_POINTS_PER_COVERAGE_CELL = 1;
export const MAX_SURFELS_PER_FINE_VOXEL = 3;

// Keep roughly the old 40x22 compute budget but remove its permanent lattice.
const BASE_DEPTH_SAMPLES_PER_FRAME = 880;
// Extra physical probes are hard-capped per sampled XR frame. The previous
// one-level recursion was bounded in depth but not in count: a pathological
// discontinuity-rich frame could issue two children for nearly every base probe.
export const MAX_EDGE_SUPERSAMPLE_PROBES_PER_FRAME = 64;
export const MAX_FEATURE_SUPERSAMPLE_PROBES_PER_FRAME = 96;
// One complex/noisy 30-cm coverage cell must not monopolize all 96 feature probes.
// Six opposite probe pairs are enough to densify one local feature in one frame
// while leaving budget for at least eight independent cells across the object.
export const MAX_FEATURE_SUPERSAMPLE_PROBES_PER_CELL_PER_FRAME = 12;
const FEATURE_PROBE_MIN_REPRESENTATIVES = 6;
const FEATURE_PROBE_COMPLEXITY_THRESHOLD = 0.22;
const GOLDEN_ANGLE_RADIANS = Math.PI * (3 - Math.sqrt(5));
const SAMPLE_MARGIN = 0.025;
const MIN_DEPTH_METERS = 0.18;
const EDGE_PROBE_PIXEL_OFFSET = 0.75;
const NORMAL_PROBE_PIXEL_OFFSET = 1.5;
const NORMAL_COMPATIBILITY_ABS_DOT = Math.cos((50 * Math.PI) / 180);
const PACKED_VOXEL_AXIS_OFFSET = 65536;
const PACKED_VOXEL_AXIS_RADIX = 131072;

const MAX_FUSION_WEIGHT = 12;
const MIN_OBSERVATION_WEIGHT = 0.025;
const PROMOTION_MIN_INDEPENDENT_VIEWS = 2;
const PROMOTION_MIN_FUSION_WEIGHT = 0.75;
const PROMOTION_MIN_VIEW_ANGLE_RADIANS = (8 * Math.PI) / 180;
const TARGET_INDEPENDENT_VIEWS = 3;
const CELL_READY_MIN_PROMOTED = 4;
const CELL_READY_BASELINE_METERS = 0.10;
const CELL_TARGET_BASELINE_METERS = 0.22;
/*
 * MAX-254: a coverage cell may hold several faces (edge, corner). Each face
 * (normal family with measured orientation, spatially supported) must have its
 * own CELL_READY_MIN_PROMOTED multi-view points; a corner cell with one face
 * seen from a single viewpoint is not ready.
 */
/*
 * Power budget: once a coverage cell is ready (every face has multi-view
 * support) and flat or only gently bent, more samples there only re-confirm
 * what is known -- the point set is already at its plateau. Such a SETTLED
 * cell (additionally: every surfel in it promoted with >= 3 independent views)
 * keeps 1 of SETTLED_SAMPLE_STRIDE base samples on the full path, enough
 * to keep polishing and to notice change (new geometry raises the cell's
 * complexity and unsettles it); the rest are dropped after unprojection.
 */
const SETTLED_MAX_COMPLEXITY = 0.15;
const SETTLED_SAMPLE_STRIDE = 4;
const CELL_FACE_FAMILY_DOT = Math.cos((24 * Math.PI) / 180);
const CELL_FACE_MIN_NORMAL_CONFIDENCE = 0.35;
const CELL_FACE_MIN_MEMBERS = 2;
const CELL_FACE_MIN_SPAN_METERS = 0.02;
const TENTATIVE_MAX_KEYFRAME_AGE = 7;
const TENTATIVE_PRUNE_INTERVAL_KEYFRAMES = 5;
const FINAL_SUPPORT_CELL_METERS = 0.12;
const MIN_NEIGHBOUR_SUPPORT = 2;
const MIN_FILTERED_POINTS = 80;
const ROBUST_BOUNDS_TRIM_FRACTION = 0.01;
const MIN_POINTS_FOR_ROBUST_BOUNDS = 1000;

// Live guide appears after genuine camera motion creates a second integration
// keyframe, but BEFORE promotion. Tentative red/yellow hypotheses therefore show
// the operator where evidence is weak instead of hiding everything until green.
const LIVE_GUIDE_MIN_KEYFRAMES = 2;
const LIVE_GUIDE_MIN_RETAINED = 120;
const LIVE_GUIDE_MIN_COVERAGE_CELLS = 5;
const LIVE_GUIDE_POINT_BUDGET = 12000;
const LIVE_GUIDE_MAX_POINTS_PER_CELL = 12;

function finite(value: number): boolean { return Number.isFinite(value); }
function clamp(value: number, min: number, max: number): number { return Math.min(max, Math.max(min, value)); }
function gridCoordinate(value: number, cellSizeMeters: number): number { return Math.floor(value / cellSizeMeters); }
function coordinateKey(x: number, y: number, z: number): string { return `${x}:${y}:${z}`; }
function packedVoxelIndexKey(x: number, y: number, z: number): VoxelIndexKey {
  if (
    x >= -PACKED_VOXEL_AXIS_OFFSET && x < PACKED_VOXEL_AXIS_OFFSET &&
    y >= -PACKED_VOXEL_AXIS_OFFSET && y < PACKED_VOXEL_AXIS_OFFSET &&
    z >= -PACKED_VOXEL_AXIS_OFFSET && z < PACKED_VOXEL_AXIS_OFFSET
  ) {
    return (
      ((x + PACKED_VOXEL_AXIS_OFFSET) * PACKED_VOXEL_AXIS_RADIX + (y + PACKED_VOXEL_AXIS_OFFSET)) *
      PACKED_VOXEL_AXIS_RADIX +
      (z + PACKED_VOXEL_AXIS_OFFSET)
    );
  }
  // The normal project-scale path is a collision-free exact integer (< 2^51).
  // Keep a string fallback so even pathological coordinates retain old semantics.
  return coordinateKey(x, y, z);
}
function cellKey(x: number, y: number, z: number, cellSizeMeters: number): string {
  return coordinateKey(gridCoordinate(x, cellSizeMeters), gridCoordinate(y, cellSizeMeters), gridCoordinate(z, cellSizeMeters));
}
function voxelCoordinates(x: number, y: number, z: number, size: number): readonly [number, number, number] {
  return [gridCoordinate(x, size), gridCoordinate(y, size), gridCoordinate(z, size)];
}
function voxelKey(x: number, y: number, z: number, size: number): string {
  const [vx, vy, vz] = voxelCoordinates(x, y, z, size);
  return coordinateKey(vx, vy, vz);
}
function voxelIndexKey(x: number, y: number, z: number, size: number): VoxelIndexKey {
  return packedVoxelIndexKey(
    gridCoordinate(x, size),
    gridCoordinate(y, size),
    gridCoordinate(z, size),
  );
}
function hashVoxel(x: number, y: number, z: number): number {
  let hash = 0x811c9dc5;
  hash = Math.imul(hash ^ x, 0x01000193);
  hash = Math.imul(hash ^ y, 0x01000193);
  hash = Math.imul(hash ^ z, 0x01000193);
  hash ^= hash >>> 16;
  hash = Math.imul(hash, 0x7feb352d);
  hash ^= hash >>> 15;
  hash = Math.imul(hash, 0x846ca68b);
  hash ^= hash >>> 16;
  return hash >>> 0;
}
function voxelPriority(x: number, y: number, z: number, size: number): number {
  const [vx, vy, vz] = voxelCoordinates(x, y, z, size);
  return (hashVoxel(vx, vy, vz) + 1) / 4294967297;
}
function representativeResidual(point: RepresentativePoint): number {
  const statistical = Math.sqrt(Math.max(0, (point.varianceX + point.varianceY + point.varianceZ) / 3));
  return Math.max(statistical, point.residualEwma * 0.55);
}
function representativeQuality(point: RepresentativePoint): number {
  return surfaceRenderConfidence({
    promoted: point.promoted,
    independentViews: point.independentViews,
    weight: point.weight,
    residualMeters: representativeResidual(point),
    maxViewAngleRadians: point.maxViewAngleRadians,
    contradictionWeight: point.contradictionWeight,
    normalConfidence: point.normalConfidence,
  });
}
function representativeScore(point: RepresentativePoint): number {
  const quality = Math.max(0.06, representativeQuality(point));
  const diversity = 1 + Math.min(point.independentViews, 4) * 0.35;
  return point.priority / (quality * diversity);
}
function mergeGateMeters(depthMeters: number, point: RepresentativePoint | null): number {
  const rangeGate = clamp(0.028 + 0.0024 * depthMeters * depthMeters, 0.034, 0.085);
  if (point === null) return rangeGate;
  const statistical = representativeResidual(point) * 2.5 + 0.010;
  return clamp(Math.max(rangeGate, statistical), 0.034, 0.095);
}
function promotionResidualLimitMeters(depthMeters: number): number {
  return clamp(0.018 + 0.0019 * depthMeters * depthMeters, 0.022, 0.062);
}
function rangeWeight(depthMeters: number): number { return 1 / (1 + 0.12 * depthMeters * depthMeters); }
function sortedAxis(positions: ArrayLike<number>, axis: 0 | 1 | 2): number[] {
  const values = new Array<number>(positions.length / 3);
  let out = 0;
  for (let index = axis; index < positions.length; index += 3) values[out++] = positions[index];
  values.sort((a, b) => a - b);
  return values;
}
function percentileIndex(count: number, fraction: number): number {
  if (count <= 1) return 0;
  return clamp(Math.round((count - 1) * fraction), 0, count - 1);
}
function supportNeighbourCount(support: ReadonlyMap<string, number>, x: number, y: number, z: number): number {
  const cx = gridCoordinate(x, FINAL_SUPPORT_CELL_METERS);
  const cy = gridCoordinate(y, FINAL_SUPPORT_CELL_METERS);
  const cz = gridCoordinate(z, FINAL_SUPPORT_CELL_METERS);
  let count = 0;
  for (let dx = -1; dx <= 1; dx += 1) for (let dy = -1; dy <= 1; dy += 1) for (let dz = -1; dz <= 1; dz += 1) {
    count += support.get(coordinateKey(cx + dx, cy + dy, cz + dz)) ?? 0;
  }
  return count;
}
function cameraDirection(x: number, y: number, z: number, camera: ProjectPoint): ProjectVector {
  const dx = camera[0] - x;
  const dy = camera[1] - y;
  const dz = camera[2] - z;
  const length = Math.hypot(dx, dy, dz) || 1;
  return [dx / length, dy / length, dz / length];
}
function safeDepth(depth: CpuDepthInformationLike, u: number, v: number): number | null {
  if (u <= 0 || u >= 1 || v <= 0 || v >= 1) return null;
  const value = depth.getDepthInMeters(u, v);
  return finite(value) && value >= MIN_DEPTH_METERS ? value : null;
}
/*
 * The CPU depth sampler returns the NEAREST depth pixel, so each read really
 * measures the ray through that pixel's centre (identity
 * normDepthBufferFromNormView assumed, as elsewhere in this accumulator).
 * Using those centres makes the stencil geometry exact even when the 1.5 px
 * offsets land 1 or 2 pixels away.
 */
function pixelCentre(coordinate: number, size: number): number {
  const count = Math.max(1, Math.floor(size));
  return (clamp(Math.trunc(coordinate * count), 0, count - 1) + 0.5) / count;
}
function stencilGeometry(
  depth: CpuDepthInformationLike,
  u: number,
  v: number,
  du: number,
  dv: number,
  p00: number,
  p11: number,
): DepthStencilGeometry {
  // Normalised image offset -> NDC (x2) -> view-space tangent (/p).
  const uScale = 2 / Math.abs(p00);
  const vScale = 2 / Math.abs(p11);
  const cu = pixelCentre(u, depth.width);
  const cv = pixelCentre(v, depth.height);
  return {
    left: (cu - pixelCentre(u - du, depth.width)) * uScale,
    right: (pixelCentre(u + du, depth.width) - cu) * uScale,
    up: (cv - pixelCentre(v - dv, depth.height)) * vScale,
    down: (pixelCentre(v + dv, depth.height) - cv) * vScale,
  };
}
function readSurfaceNeighbourhood(
  depth: CpuDepthInformationLike,
  u: number,
  v: number,
  center: number,
  p00: number,
  p11: number,
): SurfaceNeighbourhood {
  const du = NORMAL_PROBE_PIXEL_OFFSET / Math.max(1, depth.width);
  const dv = NORMAL_PROBE_PIXEL_OFFSET / Math.max(1, depth.height);
  const left = safeDepth(depth, u - du, v);
  const right = safeDepth(depth, u + du, v);
  const up = safeDepth(depth, u, v - dv);
  const down = safeDepth(depth, u, v + dv);
  return {
    quality: classifyDepthNeighbourhood(center, left, right, up, down, stencilGeometry(depth, u, v, du, dv, p00, p11)),
    left,
    right,
    up,
    down,
  };
}

function unprojectProjectPoint(
  u: number,
  v: number,
  depthMeters: number,
  p00: number,
  p11: number,
  p20: number,
  p21: number,
  worldFromView: ArrayLike<number>,
): ProjectPoint | null {
  const ndcX = u * 2 - 1;
  const ndcY = 1 - v * 2;
  const viewX = ((ndcX + p20) * depthMeters) / p00;
  const viewY = ((ndcY + p21) * depthMeters) / p11;
  const viewZ = -depthMeters;
  const worldX = Number(worldFromView[0]) * viewX + Number(worldFromView[4]) * viewY + Number(worldFromView[8]) * viewZ + Number(worldFromView[12]);
  const worldY = Number(worldFromView[1]) * viewX + Number(worldFromView[5]) * viewY + Number(worldFromView[9]) * viewZ + Number(worldFromView[13]);
  const worldZ = Number(worldFromView[2]) * viewX + Number(worldFromView[6]) * viewY + Number(worldFromView[10]) * viewZ + Number(worldFromView[14]);
  if (![worldX, worldY, worldZ].every(finite)) return null;
  return [worldX, -worldZ, worldY];
}

function subtract(a: ProjectPoint, b: ProjectPoint): ProjectVector {
  return [a[0] - b[0], a[1] - b[1], a[2] - b[2]];
}

/*
 * MAX-253: normals from a planarity-checked stencil.
 *
 * Each image axis contributes one tangent. Both neighbours are used only when
 * the centre lies on their inverse-depth chord (a plane at ANY slope does, so
 * steep faces keep a real normal). A crease on an axis means the two halves
 * belong to different faces: the half that stays planar over a second pixel
 * is used, never the average. Confidence follows the fit residual, not the
 * neighbour count. No measurable orientation -> null (unknown), never a
 * made-up normal.
 */
interface AxisTangent { tangent: ProjectVector; quality: number }

function estimateSurfaceNormal(
  depth: CpuDepthInformationLike,
  u: number,
  v: number,
  centerDepth: number,
  neighbours: SurfaceNeighbourhood,
  p00: number,
  p11: number,
  p20: number,
  p21: number,
  worldFromView: ArrayLike<number>,
  camera: ProjectPoint,
): SurfaceNormalEstimate | null {
  const du = NORMAL_PROBE_PIXEL_OFFSET / Math.max(1, depth.width);
  const dv = NORMAL_PROBE_PIXEL_OFFSET / Math.max(1, depth.height);
  const gate = creaseGateMeters(centerDepth);
  const discontinuity = depthDiscontinuityGateMeters(centerDepth);
  const cu = pixelCentre(u, depth.width);
  const cv = pixelCentre(v, depth.height);
  // Every read is the nearest pixel, so unproject at pixel centres for exact tangents.
  const at = (su: number, sv: number, d: number): ProjectPoint | null =>
    unprojectProjectPoint(pixelCentre(su, depth.width), pixelCentre(sv, depth.height), d, p00, p11, p20, p21, worldFromView);
  const center = unprojectProjectPoint(cu, cv, centerDepth, p00, p11, p20, p21, worldFromView);
  if (center === null) return null;

  const axis = (
    near: number | null,
    far: number | null,
    nearOffset: number,
    farOffset: number,
    step: readonly [number, number],
    scaleToTangent: number,
    size: number,
    coordinate: number,
  ): AxisTangent | null => {
    const usable = (value: number | null, offset: number): value is number =>
      value !== null && offset > 0 && Math.abs(value - centerDepth) < discontinuity;
    const nearOk = usable(near, nearOffset);
    const farOk = usable(far, farOffset);
    const nearPoint = nearOk ? at(u - step[0], v - step[1], near) : null;
    const farPoint = farOk ? at(u + step[0], v + step[1], far) : null;
    // One half of the stencil, extended one more pixel outward: usable only if
    // the inner neighbour lies on the chord centre->outer (that half is planar).
    // The tangent uses the outer sample, doubling the baseline against noise.
    const half = (sign: -1 | 1, inner: number, innerOffset: number): AxisTangent | null => {
      const su = u + sign * 2 * step[0];
      const sv = v + sign * 2 * step[1];
      const outerDepth = safeDepth(depth, su, sv);
      if (outerDepth === null || Math.abs(outerDepth - inner) >= discontinuity) return null;
      const outerOffset = Math.abs(pixelCentre(coordinate + sign * 2 * (step[0] + step[1]), size) - pixelCentre(coordinate + sign * (step[0] + step[1]), size)) * scaleToTangent;
      const halfResidual = creaseResidualMeters(inner, innerOffset, centerDepth, outerOffset, outerDepth);
      if (halfResidual === null || Math.abs(halfResidual) >= gate) return null;
      const outerPoint = at(su, sv, outerDepth);
      if (outerPoint === null) return null;
      const tangent = sign < 0 ? subtract(center, outerPoint) : subtract(outerPoint, center);
      return { tangent, quality: 0.5 + 0.35 * (1 - Math.abs(halfResidual) / gate) };
    };
    if (nearPoint !== null && farPoint !== null && near !== null && far !== null) {
      const residual = creaseResidualMeters(centerDepth, nearOffset, near, farOffset, far);
      if (residual !== null && Math.abs(residual) < gate) {
        return { tangent: subtract(farPoint, nearPoint), quality: 0.55 + 0.45 * (1 - Math.abs(residual) / gate) };
      }
      // Crease across this axis: keep the half that stays planar, never the average.
      const left = half(-1, near, nearOffset);
      const right = half(1, far, farOffset);
      if (left !== null && right !== null) return left.quality >= right.quality ? left : right;
      return left ?? right;
    }
    // Only one side measured (surface border, occlusion): a planar-checked
    // longer half if possible, otherwise a short, explicitly weak tangent.
    if (nearPoint !== null && near !== null) return half(-1, near, nearOffset) ?? { tangent: subtract(center, nearPoint), quality: 0.3 };
    if (farPoint !== null && far !== null) return half(1, far, farOffset) ?? { tangent: subtract(farPoint, center), quality: 0.3 };
    return null;
  };

  const geometry = stencilGeometry(depth, u, v, du, dv, p00, p11);
  const tangentU = axis(neighbours.left, neighbours.right, geometry.left, geometry.right, [du, 0], 2 / Math.abs(p00), depth.width, u);
  const tangentV = axis(neighbours.up, neighbours.down, geometry.up, geometry.down, [0, dv], 2 / Math.abs(p11), depth.height, v);
  if (tangentU === null || tangentV === null) return null;
  if (Math.hypot(...tangentU.tangent) < 1e-5 || Math.hypot(...tangentV.tangent) < 1e-5) return null;
  const crossed = crossVector(tangentU.tangent, tangentV.tangent);
  if (Math.hypot(...crossed) < 1e-10) return null;
  const towardCamera = cameraDirection(center[0], center[1], center[2], camera);
  const normal = orientNormalToward(crossed, towardCamera);
  return { normal, confidence: clamp01(Math.min(tangentU.quality, tangentV.quality)) };
}

export class DepthPointCloudAccumulator {
  private readonly voxelSizeMeters: number;
  private readonly memoryBudgetPoints: number;
  private maxDepthMeters: number;
  private readonly coverageCells = new Map<string, CoverageCell>();
  private readonly voxelIndex = new Map<VoxelIndexKey, RepresentativePoint[]>();
  private readonly representatives = new Map<string, RepresentativePoint>();
  private representativeCount = 0;
  private promotedRepresentativeCount = 0;
  /** Fair-share base quota. Feature cells may retain more, but never exceed global memory. */
  private adaptiveQuota = MAX_POINTS_PER_COVERAGE_CELL;
  private candidateSampleCount = 0;
  private discardedSampleCount = 0;
  private replacementCount = 0;
  private rebalanceEvictionCount = 0;
  private liveMeshFingerprint = -1;
  private coverageRejectedCount = 0;
  private residualRejectedSamples = 0;
  private staleTentativePruned = 0;
  private sampleEpoch = 0;
  private integrationKeyframes = 0;
  private polishFrames = 0;
  private lastPrunedKeyframe = 0;
  private nextId = 1;
  private liveCoveragePositions = new Float32Array(0);
  private liveCoverageConfidence = new Float32Array(0);
  private readonly liveCoverageQualityScratch: LiveCoverageQualityScratch[] = [];
  private readonly liveCoverageRankedScratch: RankedCoveragePoint[] = [];
  private readonly liveMeshLedger = new LiveMeshLedger();

  constructor(
    voxelSizeMeters = DEFAULT_VOXEL_SIZE_METERS,
    memoryBudgetPoints = DEFAULT_MEMORY_BUDGET_POINTS,
    maxDepthMeters = DEFAULT_MAX_DEPTH_METERS,
  ) {
    this.voxelSizeMeters = voxelSizeMeters;
    this.memoryBudgetPoints = Math.max(1000, Math.floor(memoryBudgetPoints));
    this.maxDepthMeters = maxDepthMeters;
  }

  reset(): void {
    this.liveMeshLedger.clear(); this.liveMeshFingerprint = -1;
    this.coverageCells.clear(); this.voxelIndex.clear(); this.representatives.clear();
    this.representativeCount = 0; this.promotedRepresentativeCount = 0;
    this.adaptiveQuota = MAX_POINTS_PER_COVERAGE_CELL;
    this.candidateSampleCount = 0; this.discardedSampleCount = 0; this.replacementCount = 0;
    this.rebalanceEvictionCount = 0; this.coverageRejectedCount = 0; this.residualRejectedSamples = 0;
    this.staleTentativePruned = 0; this.sampleEpoch = 0; this.integrationKeyframes = 0; this.polishFrames = 0;
    this.lastPrunedKeyframe = 0; this.nextId = 1;
  }
  setMaxDepthMeters(value: number): void { if (finite(value)) this.maxDepthMeters = clamp(value, 1, 8); }
  get maxDepth(): number { return this.maxDepthMeters; }
  get pointCount(): number { return this.representativeCount; }
  get memoryBudget(): number { return this.memoryBudgetPoints; }
  get coverageCount(): number { return this.coverageCells.size; }
  get pointsPerCoverageCell(): number { return this.adaptiveQuota; }
  get voxelSize(): number { return this.voxelSizeMeters; }
  get keyframeCount(): number { return this.integrationKeyframes; }
  get polishFrameCount(): number { return this.polishFrames; }
  get rejectedResidualCount(): number { return this.residualRejectedSamples; }
  get promotedCount(): number { return this.promotedRepresentativeCount; }
  get averageCandidatesPerSampledFrame(): number {
    return this.sampleEpoch > 0 ? this.candidateSampleCount / this.sampleEpoch : 0;
  }

  sampleDepthFrame(
    depth: CpuDepthInformationLike,
    fallbackView: DepthSampleView,
    context: DepthFusionFrameContext,
  ): DepthFusionResult {
    const projection = depth.projectionMatrix !== undefined && depth.projectionMatrix.length >= 16
      ? depth.projectionMatrix : fallbackView.projectionMatrix;
    const worldFromView = depth.transform !== undefined && depth.transform.matrix.length >= 16
      ? depth.transform.matrix : fallbackView.transform.matrix;
    if (projection.length < 16 || worldFromView.length < 16) return this.emptyResult();

    const p00 = Number(projection[0]); const p11 = Number(projection[5]);
    const p20 = Number(projection[8]); const p21 = Number(projection[9]);
    if (!finite(p00) || !finite(p11) || Math.abs(p00) < 1e-6 || Math.abs(p11) < 1e-6) {
      return this.emptyResult();
    }

    this.sampleEpoch += 1;
    if (context.evidenceKeyframe) this.integrationKeyframes += 1; else this.polishFrames += 1;
    const phase = context.keyframeId * 131 + this.sampleEpoch * 17 + (context.evidenceKeyframe ? 0 : 71);
    let changedPoints = 0; let acceptedSamples = 0; let createdPoints = 0; let promotedPoints = 0;
    let edgeSupersampleProbes = 0; let featureSupersampleProbes = 0; let featureProbeSequence = 0;
    const residualBefore = this.residualRejectedSamples;
    // Probe-only physical normal complexity changes slowly inside one frame.
    // Tentative representatives may request bounded extra depth reads, while the
    // separate retention path below still requires multi-view maturity. Cache at
    // most one clustering pass per touched cell to bound CPU work.
    const featureScoreCache = new Map<string, number>();
    const settledCache = new Map<string, boolean>();
    let settledSkippedSamples = 0;
    const settled = (key: string): boolean => {
      let value = settledCache.get(key);
      if (value === undefined) {
        const cell = this.coverageCells.get(key);
        value = cell !== undefined && this.cellHasNothingLeftToLearn(cell) && this.cellQuality(cell).ready &&
          this.cellFeatureComplexity(cell) < SETTLED_MAX_COMPLEXITY;
        settledCache.set(key, value);
      }
      return value;
    };
    const featureProbeCountsByCell = new Map<string, number>();

    const featureScoreForProject = (project: ProjectPoint): number => {
      const key = cellKey(project[0], project[1], project[2], COVERAGE_CELL_METERS);
      const cached = featureScoreCache.get(key);
      if (cached !== undefined) return cached;
      const cell = this.coverageCells.get(key);
      if (cell === undefined || cell.representatives.size < FEATURE_PROBE_MIN_REPRESENTATIVES) {
        featureScoreCache.set(key, 0);
        return 0;
      }
      const score = estimateSurfaceProbeComplexity(cell.representatives.values()).score;
      featureScoreCache.set(key, score);
      return score;
    };

    const integrateAt = (u: number, v: number, allowAdaptiveExpansion: boolean, sampleIndex = -1): LocalQuality | null => {
      if (u <= SAMPLE_MARGIN || u >= 1 - SAMPLE_MARGIN || v <= SAMPLE_MARGIN || v >= 1 - SAMPLE_MARGIN) return null;
      const depthMeters = depth.getDepthInMeters(u, v);
      if (!finite(depthMeters) || depthMeters < MIN_DEPTH_METERS || depthMeters > this.maxDepthMeters) return null;
      const project = unprojectProjectPoint(u, v, depthMeters, p00, p11, p20, p21, worldFromView);
      if (project === null) return null;
      if (
        sampleIndex >= 0 &&
        (sampleIndex + this.sampleEpoch) % SETTLED_SAMPLE_STRIDE !== 0 &&
        settled(cellKey(project[0], project[1], project[2], COVERAGE_CELL_METERS))
      ) {
        settledSkippedSamples += 1;
        return null;
      }
      const neighbourhood = readSurfaceNeighbourhood(depth, u, v, depthMeters, p00, p11);
      const local = neighbourhood.quality;
      if (!local.accepted) { this.discardedSampleCount += 1; return local; }
      const normalEstimate = estimateSurfaceNormal(
        depth, u, v, depthMeters, neighbourhood, p00, p11, p20, p21, worldFromView,
        context.cameraProjectPosition,
      );

      this.candidateSampleCount += 1;
      const edgeWeight = local.edge ? 0.84 : 1;
      const normalWeight = normalEstimate === null ? 0.74 : 0.82 + normalEstimate.confidence * 0.18;
      const observationWeight = clamp01(context.frameWeight) * local.score * edgeWeight * normalWeight * rangeWeight(depthMeters);
      if (observationWeight < MIN_OBSERVATION_WEIGHT) { this.discardedSampleCount += 1; return local; }

      const outcome = this.observePoint(
        project[0], project[1], project[2], depthMeters, observationWeight,
        normalEstimate, context,
      );
      if (outcome.accepted) acceptedSamples += 1;
      if (outcome.changed) changedPoints += 1;
      if (outcome.created) createdPoints += 1;
      if (outcome.promoted) promotedPoints += 1;

      if (allowAdaptiveExpansion && outcome.accepted) {
        const featureCoverageKey = cellKey(project[0], project[1], project[2], COVERAGE_CELL_METERS);
        const cellFeatureProbes = featureProbeCountsByCell.get(featureCoverageKey) ?? 0;
        const complexity = featureScoreForProject(project);
        if (
          complexity >= FEATURE_PROBE_COMPLEXITY_THRESHOLD &&
          featureSupersampleProbes + 2 <= MAX_FEATURE_SUPERSAMPLE_PROBES_PER_FRAME &&
          cellFeatureProbes + 2 <= MAX_FEATURE_SUPERSAMPLE_PROBES_PER_CELL_PER_FRAME
        ) {
          // Opposite points on a deterministic rotating stencil provide local
          // density without introducing a permanent image-grid pattern. This is
          // still physical depth only: learned/native plane priors cannot enter
          // this accumulator or request probes. Per-cell fairness prevents one
          // noisy/complex patch from consuming the entire frame-wide budget.
          const probeRadius = metricFeatureProbeRadius({
            depthMeters,
            voxelSizeMeters: this.voxelSizeMeters,
            projectionScaleX: p00,
            projectionScaleY: p11,
            depthWidth: depth.width,
            depthHeight: depth.height,
          });
          if (probeRadius !== null) {
            const angle = (phase * 0.17320508075688773 + featureProbeSequence * GOLDEN_ANGLE_RADIANS) % (Math.PI * 2);
            featureProbeSequence += 1;
            const du = Math.cos(angle) * probeRadius.normalizedRadiusU;
            const dv = Math.sin(angle) * probeRadius.normalizedRadiusV;
            featureSupersampleProbes += 2;
            featureProbeCountsByCell.set(featureCoverageKey, cellFeatureProbes + 2);
            integrateAt(u - du, v - dv, false);
            integrateAt(u + du, v + dv, false);
            return local;
          }
        }
      }

      // A raw discontinuity remains useful for a narrow fallback supersample,
      // but now has a true frame-wide budget rather than only a recursion-depth
      // bound. Feature-confirmed cells above take priority over generic edges.
      if (
        allowAdaptiveExpansion && local.edge && local.dominantAxis !== 'none' &&
        edgeSupersampleProbes + 2 <= MAX_EDGE_SUPERSAMPLE_PROBES_PER_FRAME
      ) {
        const du = EDGE_PROBE_PIXEL_OFFSET / Math.max(1, depth.width);
        const dv = EDGE_PROBE_PIXEL_OFFSET / Math.max(1, depth.height);
        edgeSupersampleProbes += 2;
        if (local.dominantAxis === 'u') {
          integrateAt(u - du, v, false); integrateAt(u + du, v, false);
        } else {
          integrateAt(u, v - dv, false); integrateAt(u, v + dv, false);
        }
      }
      return local;
    };

    for (let index = 0; index < BASE_DEPTH_SAMPLES_PER_FRAME; index += 1) {
      const [u, v] = lowDiscrepancySample2D(index, SAMPLE_MARGIN, phase);
      integrateAt(u, v, true, index);
    }

    if (
      context.evidenceKeyframe &&
      context.keyframeId - this.lastPrunedKeyframe >= TENTATIVE_PRUNE_INTERVAL_KEYFRAMES
    ) {
      this.pruneStaleTentative(context.keyframeId);
      this.lastPrunedKeyframe = context.keyframeId;
    }
    return {
      changedPoints,
      acceptedSamples,
      createdPoints,
      promotedPoints,
      rejectedResiduals: this.residualRejectedSamples - residualBefore,
      edgeSupersampleProbes,
      featureSupersampleProbes,
      settledSkippedSamples,
    };
  }

  liveCoverageSnapshot(pointBudget = LIVE_GUIDE_POINT_BUDGET): LiveCoverageSnapshot {
    const promotedPointCount = this.promotedRepresentativeCount;
    const active =
      this.integrationKeyframes >= LIVE_GUIDE_MIN_KEYFRAMES &&
      this.representativeCount >= LIVE_GUIDE_MIN_RETAINED &&
      this.coverageCells.size >= LIVE_GUIDE_MIN_COVERAGE_CELLS;
    let visibleCoverageCells = 0; let readyCoverageCells = 0; let confidenceSum = 0;
    let qualityCount = 0;
    for (const cell of this.coverageCells.values()) {
      let quality = this.liveCoverageQualityScratch[qualityCount];
      if (quality === undefined) {
        quality = { cell, confidence: 0, visible: false, ready: false, promotedPoints: 0 };
        this.liveCoverageQualityScratch.push(quality);
      }
      quality.cell = cell;
      // A live visualization refresh must not invalidate a cache or sort full
      // cell contents. On a stale face-readiness cache, report the display-only
      // cell as not ready until the fusion path refreshes the exact result.
      this.cellQuality(cell, quality, false);
      qualityCount += 1;
      if (quality.visible) { visibleCoverageCells += 1; confidenceSum += quality.confidence; }
      if (quality.ready) readyCoverageCells += 1;
    }
    this.liveCoverageQualityScratch.length = qualityCount;
    const averageCoverageConfidence = visibleCoverageCells > 0 ? confidenceSum / visibleCoverageCells : 0;
    if (!active || visibleCoverageCells === 0) return {
      positions: this.liveCoveragePositions.subarray(0, 0), confidence: this.liveCoverageConfidence.subarray(0, 0), pointCount: 0, active,
      visibleCoverageCells, readyCoverageCells, totalCoverageCells: this.coverageCells.size,
      minimumVisibleFrameHits: PROMOTION_MIN_INDEPENDENT_VIEWS, targetFrameHits: TARGET_INDEPENDENT_VIEWS,
      averageCandidatesPerSampledFrame: this.averageCandidatesPerSampledFrame,
      promotedPointCount, averageCoverageConfidence,
    };

    const budget = clamp(Number.isFinite(pointBudget) ? Math.floor(pointBudget) : LIVE_GUIDE_POINT_BUDGET, 0, LIVE_GUIDE_POINT_BUDGET);
    if (budget === 0) return {
      positions: this.liveCoveragePositions.subarray(0, 0), confidence: this.liveCoverageConfidence.subarray(0, 0), pointCount: 0, active,
      visibleCoverageCells, readyCoverageCells, totalCoverageCells: this.coverageCells.size,
      minimumVisibleFrameHits: PROMOTION_MIN_INDEPENDENT_VIEWS, targetFrameHits: TARGET_INDEPENDENT_VIEWS,
      averageCandidatesPerSampledFrame: this.averageCandidatesPerSampledFrame,
      promotedPointCount, averageCoverageConfidence,
    };

    const perCellBudget = Math.floor(budget / visibleCoverageCells);
    const remainderBudget = budget - perCellBudget * visibleCoverageCells;
    let outputCapacity = 0;
    let visibleCellIndex = 0;
    for (const quality of this.liveCoverageQualityScratch) {
      if (!quality.visible) continue;
      const cellBudget = Math.min(
        LIVE_GUIDE_MAX_POINTS_PER_CELL,
        perCellBudget + Math.floor((visibleCellIndex + 1) * remainderBudget / visibleCoverageCells) -
          Math.floor(visibleCellIndex * remainderBudget / visibleCoverageCells),
      );
      visibleCellIndex += 1;
      if (cellBudget === 0) continue;
      const take = Math.min(
        Math.max(1, Math.round(cellBudget * (0.45 + 0.55 * Math.max(0.2, quality.confidence)))),
        quality.cell.representatives.size,
      );
      outputCapacity = Math.min(budget, outputCapacity + take);
      if (outputCapacity === budget) break;
    }
    this.ensureLiveCoverageCapacity(outputCapacity);
    const positions = this.liveCoveragePositions;
    const confidence = this.liveCoverageConfidence;
    let pointCount = 0;
    visibleCellIndex = 0;
    for (const quality of this.liveCoverageQualityScratch) {
      const cell = quality.cell;
      if (!quality.visible) continue;
      const cellBudget = Math.min(
        LIVE_GUIDE_MAX_POINTS_PER_CELL,
        perCellBudget + Math.floor((visibleCellIndex + 1) * remainderBudget / visibleCoverageCells) -
          Math.floor(visibleCellIndex * remainderBudget / visibleCoverageCells),
      );
      visibleCellIndex += 1;
      if (cellBudget === 0) continue;
      const take = Math.min(
        Math.max(1, Math.round(cellBudget * (0.45 + 0.55 * Math.max(0.2, quality.confidence)))),
        cell.representatives.size,
      );
      let rankedCount = 0;
      for (const point of cell.representatives.values()) {
        const score = representativeScore(point);
        let insertAt = rankedCount;
        while (insertAt > 0 && score < this.liveCoverageRankedScratch[insertAt - 1].score) insertAt -= 1;
        if (insertAt >= take && rankedCount >= take) continue;
        if (rankedCount < take) rankedCount += 1;
        for (let index = rankedCount - 1; index > insertAt; index -= 1) {
          const previous = this.liveCoverageRankedScratch[index - 1];
          let slot = this.liveCoverageRankedScratch[index];
          if (slot === undefined) { slot = { point: previous.point, score: previous.score }; this.liveCoverageRankedScratch[index] = slot; }
          slot.point = previous.point;slot.score = previous.score;
        }
        let selected = this.liveCoverageRankedScratch[insertAt];
        if (selected === undefined) { selected = { point, score }; this.liveCoverageRankedScratch[insertAt] = selected; }
        selected.point = point;selected.score = score;
      }
      for (let index = 0; index < rankedCount && pointCount < budget; index += 1) {
        const point = this.liveCoverageRankedScratch[index].point; const offset = pointCount * 3;
        positions[offset] = point.x;
        positions[offset + 1] = point.z;
        positions[offset + 2] = -point.y;
        confidence[pointCount] = representativeQuality(point);
        pointCount += 1;
      }
      if (pointCount >= budget) break;
    }
    return {
      positions: this.liveCoveragePositions.subarray(0, pointCount * 3),
      confidence: this.liveCoverageConfidence.subarray(0, pointCount),
      pointCount,
      active,
      visibleCoverageCells,
      readyCoverageCells,
      totalCoverageCells: this.coverageCells.size,
      minimumVisibleFrameHits: PROMOTION_MIN_INDEPENDENT_VIEWS,
      targetFrameHits: TARGET_INDEPENDENT_VIEWS,
      averageCandidatesPerSampledFrame: this.averageCandidatesPerSampledFrame,
      promotedPointCount,
      averageCoverageConfidence,
    };
  }

  /**
   * The live surface for the translucent AR mesh: the representatives whose orientation was measured, in the PROJECT frame (the frame the surfel
   * triangulation works in), at most `maxPoints`, evenly thinned. Fresh arrays: the caller transfers them to a worker. Null while nothing usable exists.
   */
  liveMeshPointSample(maxPoints: number): { positions: Float32Array; normals: Float32Array; confidence: Float32Array; voxelSizeMeters: number } | null {
    const limit = clamp(Number.isFinite(maxPoints) ? Math.floor(maxPoints) : 0, 0, LIVE_GUIDE_POINT_BUDGET);
    if (limit < 16) return null;
    let eligible = 0;
    for (const cell of this.coverageCells.values()) for (const point of cell.representatives.values()) if (point.normalKnown) eligible += 1;
    if (eligible < 16) return null;
    const stride = Math.max(1, eligible / limit);
    const count = Math.min(limit, eligible);
    const positions = new Float32Array(count * 3);
    const normals = new Float32Array(count * 3);
    const confidence = new Float32Array(count);
    let seen = 0; let taken = 0; let nextPick = 0;
    for (const cell of this.coverageCells.values()) {
      for (const point of cell.representatives.values()) {
        if (!point.normalKnown) continue;
        if (seen >= Math.floor(nextPick) && taken < count) {
          const o = taken * 3;
          positions[o] = point.x; positions[o + 1] = point.y; positions[o + 2] = point.z;
          normals[o] = point.normalX; normals[o + 1] = point.normalY; normals[o + 2] = point.normalZ;
          confidence[taken] = representativeQuality(point);
          taken += 1; nextPick += stride;
        }
        seen += 1;
      }
    }
    return { positions: positions.subarray(0, taken * 3), normals: normals.subarray(0, taken * 3), confidence: confidence.subarray(0, taken), voxelSizeMeters: this.voxelSizeMeters };
  }

  /**
   * The live mesh as blocks (liveMeshBlocks.ts): what changed since the last delta, in a lattice fixed at the project origin. Every representative whose
   * orientation was measured takes part; nothing is thinned by position in a list, so a place contributes the same whatever else was measured. `resync`
   * starts the hand-over again (a new scan, a cleared mesh, a lost delta); `cellScale` is the budget coarsening. Null while there is no surface yet.
   */
  liveMeshInput(_maxPoints: number, resync = false, cellScale = 1, canCoarsen = true): LiveMeshDelta | null {
    const cellMeters = liveMeshCellMeters(this.voxelSizeMeters, cellScale);
    /* The representatives change only through these (insert, replace, evict); when none did since the last hand-over there is nothing to compare. */
    const fingerprint = this.representatives.size * 1_000_003 + this.replacementCount * 31 + this.rebalanceEvictionCount;
    if (fingerprint === this.liveMeshFingerprint) { const held = this.liveMeshLedger.unchanged(cellMeters, resync, canCoarsen); if (held !== null) return held; }
    this.liveMeshFingerprint = fingerprint;
    return this.liveMeshLedger.update((emit) => {
      for (const cell of this.coverageCells.values()) for (const point of cell.representatives.values()) if (point.normalKnown) emit(point.x, point.y, point.z);
    }, cellMeters, resync, canCoarsen);
  }

  private ensureLiveCoverageCapacity(pointCount: number): void {
    const currentPointCapacity = Math.floor(this.liveCoveragePositions.length / 3);
    if (currentPointCapacity >= pointCount) return;
    let nextPointCapacity = Math.max(16, currentPointCapacity);
    while (nextPointCapacity < pointCount) nextPointCapacity = Math.min(LIVE_GUIDE_POINT_BUDGET, nextPointCapacity * 2);
    this.liveCoveragePositions = new Float32Array(nextPointCapacity * 3);
    this.liveCoverageConfidence = new Float32Array(nextPointCapacity);
  }

  structuralGuideSnapshot(): StructuralGuidePointCloudSnapshot {
    // The live guide must not call the full final snapshot: final snapshot also
    // builds tentative arrays, support maps, robust sorted bounds and occupancy
    // in the wrapper. Here we copy only the promoted surfel state required by
    // the off-main-thread plane/corner detector.
    // MAX-253: a point without a measured orientation carries no structural
    // evidence (plane fits, edge families), so it is not exported here.
    let count = 0;
    for (const point of this.representatives.values()) {
      if (point.promoted && point.normalKnown) count += 1;
    }
    const positions = new Float32Array(count * 3);
    const normals = new Float32Array(count * 3);
    const confidence = new Float32Array(count);
    let write = 0;
    for (const point of this.representatives.values()) {
      if (!point.promoted || !point.normalKnown) continue;
      const offset = write * 3;
      positions[offset] = point.x;
      positions[offset + 1] = point.y;
      positions[offset + 2] = point.z;
      normals[offset] = point.normalX;
      normals[offset + 1] = point.normalY;
      normals[offset + 2] = point.normalZ;
      confidence[write] = representativeQuality(point);
      write += 1;
    }
    return {
      positions,
      normals,
      confidence,
      pointCount: write,
      keyframeCount: this.integrationKeyframes,
      voxelSizeMeters: this.voxelSizeMeters,
    };
  }

  continuationSample(maxPoints = 1800): Float32Array {
    const count = Math.min(clamp(Number.isFinite(maxPoints) ? Math.floor(maxPoints) : 0,0,1800), this.promotedRepresentativeCount);
    const positions = new Float32Array(count*3);
    if (count === 0) return positions;
    let seen = 0;
    let taken = 0;
    for (const point of this.representatives.values()) {
      if (!point.promoted) continue;
      if (seen++ < Math.floor(taken*this.promotedRepresentativeCount/count)) continue;
      const offset = taken++*3;
      positions[offset] = point.x;
      positions[offset+1] = point.y;
      positions[offset+2] = point.z;
      if (taken === count) break;
    }
    return positions.subarray(0,taken*3);
  }

  snapshot(depthFrameCount: number, sampledDepthFrames: number): ScanPointCloudSnapshot {
    const all = [...this.representatives.values()];
    const promoted = all.filter((point) => point.promoted);
    const support = new Map<string, number>();
    for (const point of promoted) {
      const key = cellKey(point.x, point.y, point.z, FINAL_SUPPORT_CELL_METERS);
      support.set(key, (support.get(key) ?? 0) + 1);
    }
    const supported = promoted.filter((point) =>
      point.independentViews >= TARGET_INDEPENDENT_VIEWS ||
      supportNeighbourCount(support, point.x, point.y, point.z) >= MIN_NEIGHBOUR_SUPPORT,
    );
    const finalPoints = supported.length >= MIN_FILTERED_POINTS ? supported : promoted;
    const finalIds = new Set(finalPoints.map((point) => point.id));
    const tentative = all.filter((point) => !finalIds.has(point.id));

    const finalPositions = new Float32Array(finalPoints.length * 3);
    const finalConfidence = new Float32Array(finalPoints.length);
    const finalNormals = new Float32Array(finalPoints.length * 3);
    const finalNormalConfidence = new Float32Array(finalPoints.length);
    let residualSum = 0;
    finalPoints.forEach((point, index) => {
      const offset = index * 3;
      finalPositions[offset] = point.x;
      finalPositions[offset + 1] = point.y;
      finalPositions[offset + 2] = point.z;
      finalConfidence[index] = representativeQuality(point);
      finalNormals[offset] = point.normalX;
      finalNormals[offset + 1] = point.normalY;
      finalNormals[offset + 2] = point.normalZ;
      finalNormalConfidence[index] = point.normalKnown ? point.normalConfidence : 0;
      residualSum += representativeResidual(point);
    });

    const tentativePositions = new Float32Array(tentative.length * 3);
    const tentativeConfidence = new Float32Array(tentative.length);
    tentative.forEach((point, index) => {
      const offset = index * 3;
      tentativePositions[offset] = point.x;
      tentativePositions[offset + 1] = point.y;
      tentativePositions[offset + 2] = point.z;
      tentativeConfidence[index] = representativeQuality(point);
    });

    let readyCoverageCellCount = 0;
    for (const cell of this.coverageCells.values()) if (this.cellQuality(cell).ready) readyCoverageCellCount += 1;
    const fullBounds = this.computeFullBounds(finalPositions);
    const bounds = this.computeRobustBounds(finalPositions) ?? fullBounds;
    return {
      positions: finalPositions,
      confidence: finalConfidence,
      normals: finalNormals,
      normalConfidence: finalNormalConfidence,
      pointCount: finalPoints.length,
      tentativePositions,
      tentativeConfidence,
      tentativePointCount: tentative.length,
      rawPointCount: all.length,
      bounds,
      fullBounds,
      voxelSizeMeters: this.voxelSizeMeters,
      maxDepthMeters: this.maxDepthMeters,
      depthFrameCount,
      sampledDepthFrames,
      capacityReached: this.coverageRejectedCount > 0,
      maxPointCapacity: this.memoryBudgetPoints,
      boundsTrimFraction: finalPoints.length >= MIN_POINTS_FOR_ROBUST_BOUNDS ? ROBUST_BOUNDS_TRIM_FRACTION : 0,
      coverageCellCount: this.coverageCells.size,
      coverageCellSizeMeters: COVERAGE_CELL_METERS,
      adaptivePointsPerCell: this.adaptiveQuota,
      memoryBudgetPoints: this.memoryBudgetPoints,
      candidateSampleCount: this.candidateSampleCount,
      discardedSampleCount: this.discardedSampleCount,
      replacementCount: this.replacementCount,
      rebalanceEvictionCount: this.rebalanceEvictionCount,
      coverageRejectedCount: this.coverageRejectedCount,
      promotedPointCount: promoted.length,
      readyCoverageCellCount,
      integrationKeyframes: this.integrationKeyframes,
      polishFrames: this.polishFrames,
      residualRejectedSamples: this.residualRejectedSamples,
      staleTentativePruned: this.staleTentativePruned,
      averageStableResidualMeters: finalPoints.length > 0 ? residualSum / finalPoints.length : 0,
    };
  }

  private observePoint(
    x: number,
    y: number,
    z: number,
    depthMeters: number,
    observationWeight: number,
    normalEstimate: SurfaceNormalEstimate | null,
    context: DepthFusionFrameContext,
  ): { accepted: boolean; changed: boolean; created: boolean; promoted: boolean } {
    const nearby = this.findNearbyRepresentative(x, y, z, normalEstimate);
    if (nearby !== null) {
      const residual = Math.hypot(x - nearby.x, y - nearby.y, z - nearby.z);
      if (residual <= mergeGateMeters(depthMeters, nearby)) {
        const before = nearby.promoted;
        this.fuseRepresentative(
          nearby, x, y, z, depthMeters, observationWeight, normalEstimate, context, residual,
        );
        return { accepted: true, changed: true, created: false, promoted: !before && nearby.promoted };
      }
      this.residualRejectedSamples += 1;
      if (!context.evidenceKeyframe) {
        this.discardedSampleCount += 1;
        return { accepted: false, changed: false, created: false, promoted: false };
      }
      this.registerContradictionIfApplicable(nearby, x, y, z, residual, depthMeters, context);
    }
    if (!context.evidenceKeyframe) {
      this.discardedSampleCount += 1;
      return { accepted: false, changed: false, created: false, promoted: false };
    }

    const coverageKey = cellKey(x, y, z, COVERAGE_CELL_METERS);
    let cell = this.coverageCells.get(coverageKey);
    if (cell === undefined) {
      if (this.coverageCells.size >= this.memoryBudgetPoints) {
        this.coverageRejectedCount += 1; this.discardedSampleCount += 1;
        return { accepted: false, changed: false, created: false, promoted: false };
      }
      cell = this.createCoverageCell();
      this.coverageCells.set(coverageKey, cell);
      this.updateAdaptiveQuota();
    }
    const key = voxelKey(x, y, z, this.voxelSizeMeters);
    const indexKey = voxelIndexKey(x, y, z, this.voxelSizeMeters);
    const bucket = this.voxelIndex.get(indexKey) ?? [];
    if (bucket.length >= MAX_SURFELS_PER_FINE_VOXEL) {
      let worst = bucket[0];
      let worstScore = representativeScore(worst);
      for (let index = 1; index < bucket.length; index += 1) {
        const score = representativeScore(bucket[index]);
        if (score > worstScore) { worst = bucket[index]; worstScore = score; }
      }
      const probeQuality = this.candidatePriority(x, y, z);
      if (probeQuality >= worstScore) {
        this.discardedSampleCount += 1;
        return { accepted: false, changed: false, created: false, promoted: false };
      }
      this.removeRepresentative(worst); this.replacementCount += 1;
    }

    const direction = cameraDirection(x, y, z, context.cameraProjectPosition);
    const initialView = packInitialView(direction);
    // Unknown orientation: keep only the camera direction as a sign hint, flagged unknown.
    const normal = normalEstimate?.normal ?? direction;
    const id = `${key}#${this.nextId++}`;
    const candidate: RepresentativePoint = {
      id, x, y, z,
      normalX: normal[0], normalY: normal[1], normalZ: normal[2],
      normalConfidence: normalEstimate?.confidence ?? 0,
      normalKnown: normalEstimate !== null,
      weight: Math.min(MAX_FUSION_WEIGHT, observationWeight),
      acceptedSamples: 1,
      independentViews: 1,
      viewCodesPacked: initialView.packed,
      viewCodeCount: initialView.count,
      lastProcessedKeyframe: context.keyframeId,
      lastEvidenceKeyframe: context.keyframeId,
      lastSeenEpoch: this.sampleEpoch,
      lastEvidenceEpoch: this.sampleEpoch,
      varianceX: 0, varianceY: 0, varianceZ: 0,
      residualEwma: mergeGateMeters(depthMeters, null) * 0.45,
      viewDirX: direction[0], viewDirY: direction[1], viewDirZ: direction[2],
      maxViewAngleRadians: 0,
      contradictionWeight: 0,
      promoted: false,
      priority: voxelPriority(x, y, z, this.voxelSizeMeters),
      voxelKey: key,
      voxelIndexKey: indexKey,
      coverageKey,
    };
    if (!this.insertCandidate(cell, candidate)) {
      this.discardedSampleCount += 1;
      return { accepted: false, changed: false, created: false, promoted: false };
    }
    this.recordCellEvidence(cell, context);
    return { accepted: true, changed: true, created: true, promoted: false };
  }

  private fuseRepresentative(
    point: RepresentativePoint,
    x: number,
    y: number,
    z: number,
    depthMeters: number,
    observationWeight: number,
    normalEstimate: SurfaceNormalEstimate | null,
    context: DepthFusionFrameContext,
    residual: number,
  ): void {
    const priorWeight = Math.min(MAX_FUSION_WEIGHT, Math.max(0.001, point.weight));
    const incoming = clamp(observationWeight, MIN_OBSERVATION_WEIGHT, 1);
    const effectivePrior = Math.min(priorWeight, MAX_FUSION_WEIGHT - incoming * 0.5);
    const total = effectivePrior + incoming;
    const alpha = incoming / total;
    const dx = x - point.x; const dy = y - point.y; const dz = z - point.z;
    point.x += alpha * dx; point.y += alpha * dy; point.z += alpha * dz;
    point.varianceX = (1 - alpha) * (point.varianceX + alpha * dx * dx);
    point.varianceY = (1 - alpha) * (point.varianceY + alpha * dy * dy);
    point.varianceZ = (1 - alpha) * (point.varianceZ + alpha * dz * dz);
    point.residualEwma += (residual - point.residualEwma) * (context.evidenceKeyframe ? 0.24 : 0.12);
    point.weight = Math.min(MAX_FUSION_WEIGHT, priorWeight + incoming);
    point.acceptedSamples += 1;
    point.lastSeenEpoch = this.sampleEpoch;
    point.contradictionWeight *= 0.84;

    if (normalEstimate !== null && !point.normalKnown) {
      // First real measurement replaces the view-direction hint outright.
      point.normalX = normalEstimate.normal[0];
      point.normalY = normalEstimate.normal[1];
      point.normalZ = normalEstimate.normal[2];
      point.normalConfidence = normalEstimate.confidence;
      point.normalKnown = true;
    } else if (normalEstimate !== null) {
      const beta = clamp01(alpha * (0.35 + normalEstimate.confidence * 0.65));
      // Surface-normal sign is view-dependent here: the fresh estimate is
      // oriented toward the current camera, while the stored surfel may have
      // been created from the opposite side. Association is intentionally
      // sign-invariant, therefore fusion must first align both normals to the
      // same hemisphere or n + (-n) can collapse into an unstable direction.
      const normalSign = (
        point.normalX * normalEstimate.normal[0] +
        point.normalY * normalEstimate.normal[1] +
        point.normalZ * normalEstimate.normal[2]
      ) < 0 ? -1 : 1;
      const nx = point.normalX * (1 - beta) + normalEstimate.normal[0] * normalSign * beta;
      const ny = point.normalY * (1 - beta) + normalEstimate.normal[1] * normalSign * beta;
      const nz = point.normalZ * (1 - beta) + normalEstimate.normal[2] * normalSign * beta;
      const length = Math.hypot(nx, ny, nz) || 1;
      point.normalX = nx / length; point.normalY = ny / length; point.normalZ = nz / length;
      point.normalConfidence = clamp01(
        point.normalConfidence + (normalEstimate.confidence - point.normalConfidence) * Math.max(0.08, alpha),
      );
    }

    if (context.evidenceKeyframe && point.lastProcessedKeyframe !== context.keyframeId) {
      point.lastProcessedKeyframe = context.keyframeId;
      const direction = cameraDirection(point.x, point.y, point.z, context.cameraProjectPosition);
      const evidence = registerIndependentView(point.viewCodesPacked, point.viewCodeCount, direction);
      if (evidence.independent) {
        point.viewCodesPacked = evidence.packed;
        point.viewCodeCount = evidence.count;
        point.independentViews = evidence.count;
        point.maxViewAngleRadians = Math.max(
          point.maxViewAngleRadians,
          Math.acos(clamp(
            point.viewDirX * direction[0] + point.viewDirY * direction[1] + point.viewDirZ * direction[2],
            -1, 1,
          )),
        );
        point.lastEvidenceKeyframe = context.keyframeId;
        point.lastEvidenceEpoch = this.sampleEpoch;
        const cell = this.coverageCells.get(point.coverageKey);
        if (cell !== undefined) this.recordCellEvidence(cell, context);
      }
    }

    const residualNow = representativeResidual(point);
    if (
      !point.promoted &&
      point.independentViews >= PROMOTION_MIN_INDEPENDENT_VIEWS &&
      point.maxViewAngleRadians >= PROMOTION_MIN_VIEW_ANGLE_RADIANS &&
      point.weight >= PROMOTION_MIN_FUSION_WEIGHT &&
      residualNow <= promotionResidualLimitMeters(depthMeters) &&
      point.contradictionWeight < 1.5
    ) {
      point.promoted = true;
      this.promotedRepresentativeCount += 1;
    }
    this.markRetentionComplexityDirty(this.coverageCells.get(point.coverageKey));
  }

  private registerContradictionIfApplicable(
    point: RepresentativePoint,
    x: number,
    y: number,
    z: number,
    residual: number,
    depthMeters: number,
    context: DepthFusionFrameContext,
  ): void {
    if (!context.evidenceKeyframe || point.lastProcessedKeyframe === context.keyframeId) return;
    if (voxelKey(x, y, z, this.voxelSizeMeters) !== point.voxelKey) return;
    if (residual < mergeGateMeters(depthMeters, point) * 1.7) return;
    point.lastProcessedKeyframe = context.keyframeId;
    point.contradictionWeight = Math.min(6, point.contradictionWeight + Math.max(0.25, context.frameWeight));
    if (point.promoted && point.contradictionWeight >= 2.75) {
      point.promoted = false;
      this.promotedRepresentativeCount = Math.max(0, this.promotedRepresentativeCount - 1);
      this.markRetentionComplexityDirty(this.coverageCells.get(point.coverageKey));
    }
  }

  private findNearbyRepresentative(
    x: number,
    y: number,
    z: number,
    normalEstimate: SurfaceNormalEstimate | null,
  ): RepresentativePoint | null {
    const size = this.voxelSizeMeters;
    const vx = gridCoordinate(x, size);
    const vy = gridCoordinate(y, size);
    const vz = gridCoordinate(z, size);
    const normal = normalEstimate !== null && normalEstimate.confidence >= 0.35
      ? normalEstimate.normal
      : null;
    let best: RepresentativePoint | null = null;
    let bestDistanceSquared = Number.POSITIVE_INFINITY;
    for (let dx = -1; dx <= 1; dx += 1) for (let dy = -1; dy <= 1; dy += 1) for (let dz = -1; dz <= 1; dz += 1) {
      const bucket = this.voxelIndex.get(packedVoxelIndexKey(vx + dx, vy + dy, vz + dz));
      if (bucket === undefined) continue;
      for (const point of bucket) {
        const ddx = x - point.x;
        const ddy = y - point.y;
        const ddz = z - point.z;
        const distanceSquared = ddx * ddx + ddy * ddy + ddz * ddz;
        // Compatibility work cannot change the winner when this point is already
        // farther than the best compatible candidate found in the same scan order.
        if (distanceSquared >= bestDistanceSquared) continue;
        if (normal !== null && point.normalConfidence >= 0.35) {
          // Both stored surfel normals and fresh normal estimates are normalized.
          // Compare their absolute dot product directly instead of allocating
          // temporary vectors, re-normalizing twice and evaluating acos().
          // MAX-260: signed. Both normals face their observing cameras, so the
          // two faces of a knife edge (or two sides of a thin sheet) are
          // different surfaces even though their sign-less angle is small.
          const signedDot = point.normalX * normal[0] + point.normalY * normal[1] + point.normalZ * normal[2];
          if (signedDot < NORMAL_COMPATIBILITY_ABS_DOT) continue;
        }
        best = point;
        bestDistanceSquared = distanceSquared;
      }
    }
    return best;
  }

  private candidatePriority(x: number, y: number, z: number): number {
    return voxelPriority(x, y, z, this.voxelSizeMeters) / 0.08;
  }
  private createCoverageCell(): CoverageCell {
    return {
      representatives: new Map(), lastEvidenceKeyframe: -1, evidenceKeyframes: 0,
      firstCameraX: 0, firstCameraY: 0, firstCameraZ: 0, hasFirstCamera: false,
      maxBaselineMeters: 0,
      retentionComplexityRevision: 0,
      retentionComplexityCachedRevision: -1,
      retentionComplexityCachedScore: 0,
      facesReadyCachedRevision: -1,
      facesReadyCachedValue: false,
    };
  }
  private recordCellEvidence(cell: CoverageCell, context: DepthFusionFrameContext): void {
    if (!context.evidenceKeyframe || cell.lastEvidenceKeyframe === context.keyframeId) return;
    cell.lastEvidenceKeyframe = context.keyframeId; cell.evidenceKeyframes += 1;
    const camera = context.cameraProjectPosition;
    if (!cell.hasFirstCamera) {
      cell.firstCameraX = camera[0]; cell.firstCameraY = camera[1]; cell.firstCameraZ = camera[2];
      cell.hasFirstCamera = true; return;
    }
    cell.maxBaselineMeters = Math.max(
      cell.maxBaselineMeters,
      Math.hypot(camera[0] - cell.firstCameraX, camera[1] - cell.firstCameraY, camera[2] - cell.firstCameraZ),
    );
  }
  private cellQuality(cell: CoverageCell, result?: CellQuality, evaluateFaceReadiness = true): CellQuality {
    let promotedPoints = 0; let promotedQualitySum = 0; let allQualitySum = 0; let maxAngle = 0;
    for (const point of cell.representatives.values()) {
      const quality = representativeQuality(point);
      allQualitySum += quality;
      if (point.promoted) {
        promotedPoints += 1; promotedQualitySum += quality;
        maxAngle = Math.max(maxAngle, point.maxViewAngleRadians);
      }
    }
    const averagePointQuality = promotedPoints > 0
      ? promotedQualitySum / promotedPoints
      : (cell.representatives.size > 0 ? allQualitySum / cell.representatives.size : 0);
    const densityScore = clamp01(promotedPoints / CELL_READY_MIN_PROMOTED);
    const baselineScore = clamp01(cell.maxBaselineMeters / CELL_TARGET_BASELINE_METERS);
    const angleScore = clamp01(maxAngle / ((18 * Math.PI) / 180));
    const geometryDiversity = Math.max(baselineScore, angleScore * 0.75);
    const confidence = clamp01(densityScore * 0.40 + geometryDiversity * 0.34 + averagePointQuality * 0.26);
    const visible = cell.representatives.size > 0 && cell.evidenceKeyframes >= 1;
    const ready =
      promotedPoints >= CELL_READY_MIN_PROMOTED &&
      cell.evidenceKeyframes >= TARGET_INDEPENDENT_VIEWS &&
      cell.maxBaselineMeters >= CELL_READY_BASELINE_METERS &&
      confidence >= 0.72 &&
      (evaluateFaceReadiness
        ? this.everyCellFaceReady(cell)
        : cell.facesReadyCachedRevision === cell.retentionComplexityRevision && cell.facesReadyCachedValue);
    if (result !== undefined) {
      result.confidence = confidence;result.visible = visible;result.ready = ready;result.promotedPoints = promotedPoints;
      return result;
    }
    return { confidence, visible, ready, promotedPoints };
  }

  private everyCellFaceReady(cell: CoverageCell): boolean {
    if (cell.facesReadyCachedRevision === cell.retentionComplexityRevision) return cell.facesReadyCachedValue;
    const measured = [...cell.representatives.values()]
      .filter((point) => point.normalKnown && point.normalConfidence >= CELL_FACE_MIN_NORMAL_CONFIDENCE)
      .sort((a, b) =>
        b.normalConfidence - a.normalConfidence || a.normalX - b.normalX || a.normalY - b.normalY ||
        a.normalZ - b.normalZ || a.x - b.x || a.y - b.y || a.z - b.z);
    const faces: Array<{ nx: number; ny: number; nz: number; members: number; promoted: number; minX: number; minY: number; minZ: number; maxX: number; maxY: number; maxZ: number }> = [];
    for (const point of measured) {
      let best: (typeof faces)[number] | null = null; let bestDot = CELL_FACE_FAMILY_DOT;
      for (const face of faces) {
        const length = Math.hypot(face.nx, face.ny, face.nz) || 1;
        const similarity = Math.abs((face.nx * point.normalX + face.ny * point.normalY + face.nz * point.normalZ) / length);
        if (similarity >= bestDot) { best = face; bestDot = similarity; }
      }
      if (best === null) {
        faces.push({ nx: point.normalX, ny: point.normalY, nz: point.normalZ, members: 1, promoted: point.promoted ? 1 : 0, minX: point.x, minY: point.y, minZ: point.z, maxX: point.x, maxY: point.y, maxZ: point.z });
        continue;
      }
      const sign = best.nx * point.normalX + best.ny * point.normalY + best.nz * point.normalZ < 0 ? -1 : 1;
      best.nx += point.normalX * sign; best.ny += point.normalY * sign; best.nz += point.normalZ * sign;
      best.members += 1; if (point.promoted) best.promoted += 1;
      best.minX = Math.min(best.minX, point.x); best.minY = Math.min(best.minY, point.y); best.minZ = Math.min(best.minZ, point.z);
      best.maxX = Math.max(best.maxX, point.x); best.maxY = Math.max(best.maxY, point.y); best.maxZ = Math.max(best.maxZ, point.z);
    }
    const ready = faces.every((face) =>
      face.members < CELL_FACE_MIN_MEMBERS ||
      Math.hypot(face.maxX - face.minX, face.maxY - face.minY, face.maxZ - face.minZ) < CELL_FACE_MIN_SPAN_METERS ||
      face.promoted >= CELL_READY_MIN_PROMOTED);
    cell.facesReadyCachedRevision = cell.retentionComplexityRevision;
    cell.facesReadyCachedValue = ready;
    return ready;
  }

  /**
   * Every surfel in the cell is promoted, has a measured orientation and
   * TARGET_INDEPENDENT_VIEWS independent views: further samples can only
   * re-confirm it. Slowly maturing surfels (occluded concave vertices, grazing
   * faces) keep the cell on the full sampling path until they are done.
   */
  private cellHasNothingLeftToLearn(cell: CoverageCell): boolean {
    if (cell.representatives.size === 0) return false;
    for (const point of cell.representatives.values()) {
      if (!point.promoted || !point.normalKnown || point.independentViews < TARGET_INDEPENDENT_VIEWS) return false;
    }
    return true;
  }

  /** Diagnostic: readiness of the coverage cell containing a project point (null if no cell). */
  coverageCellReadyAt(point: ProjectPoint): boolean | null {
    const cell = this.coverageCells.get(cellKey(point[0], point[1], point[2], COVERAGE_CELL_METERS));
    return cell === undefined ? null : this.cellQuality(cell).ready;
  }

  private markRetentionComplexityDirty(cell: CoverageCell | undefined): void {
    if (cell === undefined) return;
    cell.retentionComplexityRevision += 1;
  }

  private cellFeatureComplexity(cell: CoverageCell, candidate?: RepresentativePoint): number {
    if (candidate === undefined) {
      if (cell.retentionComplexityCachedRevision === cell.retentionComplexityRevision) {
        return cell.retentionComplexityCachedScore;
      }
      const score = estimateSurfaceFeatureComplexity(cell.representatives.values()).score;
      cell.retentionComplexityCachedScore = score;
      cell.retentionComplexityCachedRevision = cell.retentionComplexityRevision;
      return score;
    }
    const existing = cell.representatives.values();
    const withCandidate: Iterable<RepresentativePoint> = {
      *[Symbol.iterator](): Iterator<RepresentativePoint> {
        yield* existing;
        yield candidate;
      },
    };
    return estimateSurfaceFeatureComplexity(withCandidate).score;
  }

  private cellRetentionQuota(cell: CoverageCell, candidate?: RepresentativePoint, baseQuota = this.adaptiveQuota): number {
    return featureAwareCellQuota(baseQuota, this.cellFeatureComplexity(cell, candidate));
  }

  private insertCandidate(cell: CoverageCell, candidate: RepresentativePoint): boolean {
    // The normal-family/curvature analysis is intentionally lazy. Most cells are
    // below their fair-share quota and global memory is not saturated, so their
    // normal sets never need to be clustered in this hot path.
    let projectedComplexity: number | null = null;
    const getProjectedComplexity = (): number => {
      if (projectedComplexity === null) projectedComplexity = this.cellFeatureComplexity(cell, candidate);
      return projectedComplexity;
    };

    let localQuota = this.adaptiveQuota;
    if (cell.representatives.size >= this.adaptiveQuota) {
      localQuota = featureAwareCellQuota(this.adaptiveQuota, getProjectedComplexity());
    }
    if (cell.representatives.size >= localQuota) {
      const worst = this.findWorstRepresentative(cell);
      if (worst === null || representativeScore(candidate) >= worst.score) return false;
      this.removeRepresentative(worst.point); this.replacementCount += 1;
    } else if (!this.ensureGlobalSlot(candidate.coverageKey, getProjectedComplexity)) return false;

    cell.representatives.set(candidate.id, candidate);
    this.markRetentionComplexityDirty(cell);
    this.representatives.set(candidate.id, candidate);
    const bucket = this.voxelIndex.get(candidate.voxelIndexKey) ?? [];
    bucket.push(candidate); this.voxelIndex.set(candidate.voxelIndexKey, bucket);
    this.representativeCount += 1; return true;
  }
  private desiredAdaptiveQuota(): number {
    return clamp(
      Math.floor(this.memoryBudgetPoints / Math.max(1, this.coverageCells.size)),
      MIN_POINTS_PER_COVERAGE_CELL,
      MAX_POINTS_PER_COVERAGE_CELL,
    );
  }
  private updateAdaptiveQuota(): void {
    const desired = this.desiredAdaptiveQuota();
    if (desired >= this.adaptiveQuota) return;
    this.adaptiveQuota = desired; this.trimAllCellsToQuota(desired);
  }
  private trimAllCellsToQuota(baseQuota: number): void {
    for (const cell of this.coverageCells.values()) {
      const localQuota = this.cellRetentionQuota(cell, undefined, baseQuota);
      if (cell.representatives.size <= localQuota) continue;
      const ranked = [...cell.representatives.values()].sort((a, b) => representativeScore(a) - representativeScore(b));
      for (let i = localQuota; i < ranked.length; i += 1) {
        this.removeRepresentative(ranked[i]); this.rebalanceEvictionCount += 1;
      }
    }
  }
  private ensureGlobalSlot(preferredCoverageKey: string, preferredComplexity: () => number): boolean {
    if (this.representativeCount < this.memoryBudgetPoints) return true;
    this.updateAdaptiveQuota();
    if (this.representativeCount < this.memoryBudgetPoints) return true;

    // Only after global saturation do we pay for normal-family analysis. Flat
    // requested cells skip donor complexity entirely because there is no feature
    // advantage to preserve; quality/surplus ranking remains the old fast path.
    const requestedComplexity = preferredComplexity();
    const useFeatureBias = requestedComplexity >= 0.15;
    let donor: RepresentativePoint | null = null;
    let donorEvictionScore = Number.NEGATIVE_INFINITY;
    for (const [coverageKey, cell] of this.coverageCells) {
      if (coverageKey === preferredCoverageKey || cell.representatives.size <= MIN_POINTS_PER_COVERAGE_CELL) continue;
      const worst = this.findWorstRepresentative(cell);
      if (worst === null) continue;
      const donorComplexity = useFeatureBias ? this.cellFeatureComplexity(cell) : 0;
      const complexityAdvantage = useFeatureBias
        ? clamp(requestedComplexity - donorComplexity, -1, 1)
        : 0;
      // More-complex requested cells preferentially borrow from flatter cells.
      // Existing point quality remains the primary eviction signal, so this is a
      // bounded bias rather than a rule that can protect bad feature evidence.
      const featureBias = 1 + complexityAdvantage * 0.65;
      const aboveBase = Math.max(0, cell.representatives.size - this.adaptiveQuota);
      const surplusBias = 1 + Math.min(0.35, aboveBase * 0.035);
      const evictionScore = worst.score * featureBias * surplusBias;
      if (evictionScore > donorEvictionScore) {
        donor = worst.point;
        donorEvictionScore = evictionScore;
      }
    }
    if (donor === null) { this.coverageRejectedCount += 1; return false; }
    this.removeRepresentative(donor); this.rebalanceEvictionCount += 1; return true;
  }
  private findWorstRepresentative(cell: CoverageCell): { point: RepresentativePoint; score: number } | null {
    let worst: RepresentativePoint | null = null; let score = Number.NEGATIVE_INFINITY;
    for (const point of cell.representatives.values()) {
      const current = representativeScore(point);
      if (current > score) { worst = point; score = current; }
    }
    return worst === null ? null : { point: worst, score };
  }
  private removeRepresentative(point: RepresentativePoint): void {
    const cell = this.coverageCells.get(point.coverageKey);
    const removedFromCell = cell?.representatives.delete(point.id) ?? false;
    if (removedFromCell) this.markRetentionComplexityDirty(cell);
    this.representatives.delete(point.id);
    const bucket = this.voxelIndex.get(point.voxelIndexKey);
    if (bucket !== undefined) {
      const index = bucket.indexOf(point);
      if (index >= 0) bucket.splice(index, 1);
      if (bucket.length === 0) this.voxelIndex.delete(point.voxelIndexKey);
    }
    if (point.promoted) {
      this.promotedRepresentativeCount = Math.max(0, this.promotedRepresentativeCount - 1);
    }
    this.representativeCount = Math.max(0, this.representativeCount - 1);
  }
  private pruneStaleTentative(currentKeyframe: number): void {
    const remove: RepresentativePoint[] = [];
    for (const point of this.representatives.values()) {
      if (!point.promoted && currentKeyframe - point.lastEvidenceKeyframe > TENTATIVE_MAX_KEYFRAME_AGE) remove.push(point);
    }
    for (const point of remove) { this.removeRepresentative(point); this.staleTentativePruned += 1; }
  }
  private computeFullBounds(positions: ArrayLike<number>): PointCloudBounds | null {
    if (positions.length < 3) return null;
    let minX = Infinity, minY = Infinity, minZ = Infinity;
    let maxX = -Infinity, maxY = -Infinity, maxZ = -Infinity;
    for (let i = 0; i < positions.length; i += 3) {
      const x = positions[i], y = positions[i + 1], z = positions[i + 2];
      minX = Math.min(minX, x); minY = Math.min(minY, y); minZ = Math.min(minZ, z);
      maxX = Math.max(maxX, x); maxY = Math.max(maxY, y); maxZ = Math.max(maxZ, z);
    }
    return { min: [minX, minY, minZ], max: [maxX, maxY, maxZ] };
  }
  private computeRobustBounds(positions: ArrayLike<number>): PointCloudBounds | null {
    const count = positions.length / 3;
    if (count < MIN_POINTS_FOR_ROBUST_BOUNDS) return null;
    const x = sortedAxis(positions, 0), y = sortedAxis(positions, 1), z = sortedAxis(positions, 2);
    const low = percentileIndex(count, ROBUST_BOUNDS_TRIM_FRACTION);
    const high = percentileIndex(count, 1 - ROBUST_BOUNDS_TRIM_FRACTION);
    return { min: [x[low], y[low], z[low]], max: [x[high], y[high], z[high]] };
  }
  private emptyResult(): DepthFusionResult {
    return {
      changedPoints: 0,
      acceptedSamples: 0,
      createdPoints: 0,
      promotedPoints: 0,
      rejectedResiduals: 0,
      edgeSupersampleProbes: 0,
      featureSupersampleProbes: 0,
      settledSkippedSamples: 0,
    };
  }
}
