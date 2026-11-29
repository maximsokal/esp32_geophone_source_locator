/**
 * MAX-162: compact, loss-free FREE/OCCUPIED occupancy for ESP32-side source
 * localization -- a bounded derivative of the saved scan, never the raw
 * depth stream.
 *
 * Binary layout (little endian), mirrored by components/scan_occupancy:
 *
 *   0  "GOCCUPY1"                 magic/version
 *   8  u32 header_length          UTF-8 JSON header bytes
 *   12 u32 payload_length         = 6 * (free_count + occupied_count + restored_count)
 *   16 u32 crc32                  over every byte from offset 20 to the end
 *   20 header JSON
 *   .. free_count     x (i16 ix, i16 iy, i16 iz)   FREE voxel indices
 *   .. occupied_count x (i16 ix, i16 iy, i16 iz)   OCCUPIED voxel indices (measured)
 *   .. restored_count x (i16 ix, i16 iy, i16 iz)   RESTORED voxel indices
 *
 * RESTORED cells are small gaps in a measured flat surface, deduced from the measurements around them (see
 * occupancyGapRestoration.ts). They are a list of their own, never part of the measured OCCUPIED cells, so their origin
 * survives any reordering of either list. Every solver treats them as UNKNOWN. The encoder uses schema 3 with
 * restored_count and a third list when there are restored cells, and schema 2 for the two-list format.
 *
 * A voxel index is floor(coordinate / voxel_size_m) in the scan's project
 * frame (meters, Z up). UNKNOWN is implicit: every cell of the candidate
 * volume (the envelope extended below_surface_m downward) that is neither
 * FREE nor OCCUPIED. UNKNOWN is never stored as FREE.
 *
 * Schema 2 and 3 registrations map sensor Z-up coordinates into the project
 * Z-up frame. Schema 1 registered artifacts remain readable, but their
 * ambiguous-frame registration is ignored by both readers.
 */

import type { ScanPointCloudSnapshot } from './depthPointCloud';
import { localFloorMatrixToProject } from './projectFrame';
import { registrationTransformIssue } from './registrationApplicability';
import { crc32 } from './crc32';
import { createScanIdentity, type ScanIdentity } from './scanIdentity';
import { restoreSurfaceGaps } from './occupancyGapRestoration';

const MAGIC = new TextEncoder().encode('GOCCUPY1');
const FIXED_HEADER_BYTES = 20;
export const OCCUPANCY_ARTIFACT_SCHEMA = 3;
const REGISTERED_OCCUPANCY_ARTIFACT_SCHEMA = 2;
export const LEGACY_OCCUPANCY_ARTIFACT_SCHEMA = 1;
export const MAX_OCCUPANCY_ARTIFACT_BYTES = 1024 * 1024;
/* Sanity bound only: production clamps fine voxels to 0.08..0.50 m, fixtures may use coarser grids. */
const MAX_OCCUPANCY_VOXEL_SIZE_METERS = 10;
/** Same lower bound as the ESP32 parser: a finer cell is not physical and would make the ray sampler unbounded. */
const MIN_OCCUPANCY_VOXEL_SIZE_METERS = 0.001;

/** An envelope must be finite and ordered (min <= max per axis); an inverted box would veto every source candidate. */
function assertOrderedEnvelope(min: readonly number[], max: readonly number[]): void {
  for (let axis = 0; axis < 3; axis += 1) {
    if (!Number.isFinite(min[axis]) || !Number.isFinite(max[axis]) || min[axis] > max[axis]) {
      throw new Error('Invalid occupancy envelope: bounds must be finite with min <= max on every axis.');
    }
  }
}
const INT16_MIN = -32768;
const INT16_MAX = 32767;
/*
 * The ESP32 receives the phone's own FREE/OCCUPIED grid (0.18 m by default): re-gridding it to 0.25 m inflated the
 * occupied volume about 1.5 times and moved cells away from the measurement. A whole session holds at most 50,000
 * cells (300 KB of payload), so the grid fits MAX_OCCUPANCY_ARTIFACT_BYTES. Only a scan grown beyond that by several
 * Continues is re-gridded to this size (see coarsenOccupancyForSolver).
 */
export const OCCUPANCY_SOLVER_COARSE_VOXEL_SIZE_METERS = 0.25;
/** Room kept in the byte budget for the JSON header and the registration. */
const OCCUPANCY_HEADER_RESERVE_BYTES = 4096;

/*
 * An OCCUPIED cell is sent only when something else supports it: a stable measured surface point within this distance of
 * the cell, or depth hits from this many camera directions at least 8 degrees apart. A surface point needs 2 such views;
 * a cell with no surface needs one more. A rejected cell becomes UNKNOWN, never FREE. The saved scan keeps every cell.
 */
export const OCCUPANCY_SURFACE_SUPPORT_METERS = 0.25;
export const OCCUPANCY_MIN_INDEPENDENT_HIT_VIEWS = 3;

export interface OccupancyRegistration {
  /** Omitted only by legacy in-memory callers; those matrices are local-floor. */
  frame?: 'webxr_local_floor' | 'project_z_up';
  /** How the transform was obtained, e.g. 'apriltag'. */
  source: string;
  /** The frozen session geometry version this registration was made against. */
  geometry_computed_at_ms: number;
  /** Row-major sensor Z-up -> project Z-up matrix encoded since schema 2. */
  sensor_to_scan: number[];
  /** RMS registration residual (meters). */
  residual_m: number;
  /**
   * Acceptance threshold (meters) the residual was judged against. REQUIRED (finite, > 0, and
   * `residual_m <= threshold_m + 1e-9`) for every registration written to or read from a schema 2 or 3
   * artifact; it is optional in the type only because the preview builders reuse this shape for
   * in-memory transform checks that never reach the occupancy encoder.
   */
  threshold_m?: number;
}

export interface OccupancyArtifactHeader {
  schema: number;
  frame_id: string;
  voxel_size_m: number;
  below_surface_m: number;
  envelope: { min: [number, number, number]; max: [number, number, number] } | null;
  free_count: number;
  occupied_count: number;
  /** Absent when there is no restored cell. */
  restored_count?: number;
  saturated: boolean;
  created_at_ms: number;
  registration: OccupancyRegistration | null;
  /** SHA-256 of the scan this occupancy was derived from (lowercase hex); absent in artifacts written before issue #34. */
  scan_sha256?: string;
}

export interface DecodedOccupancyArtifact {
  header: OccupancyArtifactHeader;
  free: Int16Array;
  occupied: Int16Array;
  /** Cells deduced from the surface around them: neither measured nor FREE; empty when the artifact has none. */
  restored: Int16Array;
  legacyRegistrationIgnored: boolean;
}

const REGISTRATION_QUALITY_EPSILON_M = 1e-9;
let occupancyDecodeInvocations = 0;
let occupancyCrcInvocations = 0;
let occupancyCrcBytesVisited = 0;

export function getOccupancyArtifactMetrics(): Readonly<{
  decodeInvocations: number;
  crcInvocations: number;
  crcBytesVisited: number;
}> {
  return { decodeInvocations: occupancyDecodeInvocations, crcInvocations: occupancyCrcInvocations, crcBytesVisited: occupancyCrcBytesVisited };
}

export function resetOccupancyArtifactMetrics(): void {
  occupancyDecodeInvocations = 0;
  occupancyCrcInvocations = 0;
  occupancyCrcBytesVisited = 0;
}

function assertRegistrationQuality(value: OccupancyRegistration): void {
  const threshold = value.threshold_m;
  if (typeof threshold !== 'number' || !Number.isFinite(threshold) || !(threshold > 0)) {
    throw new Error('Occupancy registration needs a finite positive threshold_m.');
  }
  if (typeof value.residual_m !== 'number' || !Number.isFinite(value.residual_m) || value.residual_m < 0 ||
      value.residual_m > threshold + REGISTRATION_QUALITY_EPSILON_M) {
    throw new Error('Occupancy registration residual exceeds its threshold.');
  }
}

function registrationInProjectFrame(value: OccupancyRegistration | null): OccupancyRegistration | null {
  if (value === null) return null;
  const frame: unknown = value.frame;
  if (frame !== undefined && frame !== 'webxr_local_floor' && frame !== 'project_z_up') {
    throw new Error('Unknown occupancy registration frame; expected project_z_up.');
  }
  if (value.sensor_to_scan.length !== 16 || value.sensor_to_scan.some((entry) => !Number.isFinite(entry))) {
    throw new Error('Occupancy registration must be a finite 4x4 matrix.');
  }
  assertRegistrationQuality(value);
  const projectMatrix = frame === 'project_z_up'
    ? [...value.sensor_to_scan]
    : localFloorMatrixToProject(value.sensor_to_scan);
  const transformIssue = registrationTransformIssue(projectMatrix);
  if (transformIssue === 'reflected_transform') throw new Error('reflected_transform');
  if (transformIssue !== null) throw new Error('Occupancy registration transform must be a proper rigid transform.');
  return {
    ...value,
    frame: 'project_z_up',
    sensor_to_scan: projectMatrix,
  };
}

export function occupancyCrc32(bytes: Uint8Array, start = 0): number {
  occupancyCrcInvocations += 1;
  occupancyCrcBytesVisited += bytes.length - start;
  return crc32(bytes, start);
}

function voxelIndices(positions: Float32Array, voxelSize: number, label: string): Int16Array {
  const result = new Int16Array(positions.length);
  for (let index = 0; index < positions.length; index += 1) {
    const cell = Math.floor(positions[index] / voxelSize);
    if (!Number.isFinite(cell) || cell < INT16_MIN || cell > INT16_MAX) {
      throw new Error(`${label} voxel index out of the int16 range.`);
    }
    result[index] = cell;
  }
  return result;
}

function assertUniqueVoxelKeys(...lists: Int16Array[]): void {
  const seen = new Set<number>();
  for (const values of lists) {
    for (let index = 0; index < values.length; index += 3) {
      const key = (((values[index] + 32768) * 65536 + (values[index + 1] + 32768)) * 65536) +
        values[index + 2] + 32768;
      if (seen.has(key)) throw new Error('Duplicate occupancy voxel key.');
      seen.add(key);
    }
  }
}

export interface OccupancyArtifactOptions {
  /** Identity of the exact saved scan this occupancy was derived from. */
  frameId: string;
  createdAtMs: number;
  registration?: OccupancyRegistration | null;
  /** SHA-256 of the exact saved scan (ScanIdentity.sha256): the ESP32 then refuses this occupancy for another scan with the same CRC32. */
  scanSha256?: string;
}

/**
 * FREE/OCCUPIED voxel centers are indexed at the FINE occupancy voxel size
 * (`occupancyFineVoxelSizeMeters`); `occupancyVoxelSizeMeters` may be a
 * coarser UNKNOWN display grid (MAX-213). Snapshots saved before the fine
 * size was recorded fall back to the display size, which equals it
 * whenever no UNKNOWN stride was applied.
 */
export function encodeOccupancySolverArtifact(
  snapshot: Pick<ScanPointCloudSnapshot,
    'freeAirPositions' | 'occupiedSurfacePositions' | 'occupancyEnvelopeBounds' |
    'occupancySolverCandidateBelowSurfaceMeters' | 'occupancyCellsSaturated' |
    'occupancyFineVoxelSizeMeters' | 'occupancyVoxelSizeMeters'> & {
    /** Centres of the restored cells (see occupancyGapRestoration.ts); never measured ones. */
    restoredSurfacePositions?: Float32Array;
  },
  options: OccupancyArtifactOptions,
): Uint8Array {
  const fineVoxelSizeMeters = snapshot.occupancyFineVoxelSizeMeters ?? snapshot.occupancyVoxelSizeMeters;
  if (!(fineVoxelSizeMeters >= MIN_OCCUPANCY_VOXEL_SIZE_METERS)) throw new Error('Invalid occupancy voxel size.');
  if (options.frameId.trim().length === 0) throw new Error('Occupancy artifact needs a frame id.');
  const registration = registrationInProjectFrame(options.registration ?? null);

  const free = voxelIndices(snapshot.freeAirPositions, fineVoxelSizeMeters, 'FREE');
  const occupied = voxelIndices(snapshot.occupiedSurfacePositions, fineVoxelSizeMeters, 'OCCUPIED');
  const restored = voxelIndices(snapshot.restoredSurfacePositions ?? new Float32Array(0), fineVoxelSizeMeters, 'RESTORED');
  const bounds = snapshot.occupancyEnvelopeBounds;
  if (bounds !== null && bounds !== undefined) assertOrderedEnvelope(bounds.min, bounds.max);
  const header: OccupancyArtifactHeader = {
    schema: restored.length > 0 ? OCCUPANCY_ARTIFACT_SCHEMA : REGISTERED_OCCUPANCY_ARTIFACT_SCHEMA,
    frame_id: options.frameId,
    voxel_size_m: fineVoxelSizeMeters,
    below_surface_m: snapshot.occupancySolverCandidateBelowSurfaceMeters ?? 0,
    envelope: bounds === null
      ? null
      : { min: [bounds.min[0], bounds.min[1], bounds.min[2]], max: [bounds.max[0], bounds.max[1], bounds.max[2]] },
    free_count: free.length / 3,
    occupied_count: occupied.length / 3,
    ...(restored.length === 0 ? {} : { restored_count: restored.length / 3 }),
    saturated: snapshot.occupancyCellsSaturated === true,
    created_at_ms: options.createdAtMs,
    registration,
    ...(options.scanSha256 === undefined ? {} : { scan_sha256: options.scanSha256 }),
  };
  if (header.scan_sha256 !== undefined && !/^[0-9a-f]{64}$/.test(header.scan_sha256)) throw new Error('Invalid scan SHA-256 for the occupancy artifact.');

  const headerBytes = new TextEncoder().encode(JSON.stringify(header));
  const payloadBytes = (free.length + occupied.length + restored.length) * Int16Array.BYTES_PER_ELEMENT;
  const total = FIXED_HEADER_BYTES + headerBytes.length + payloadBytes;
  if (total > MAX_OCCUPANCY_ARTIFACT_BYTES) throw new Error(`Occupancy artifact is too large (${total} bytes).`);

  const result = new Uint8Array(total);
  result.set(MAGIC, 0);
  const view = new DataView(result.buffer);
  view.setUint32(8, headerBytes.length, true);
  view.setUint32(12, payloadBytes, true);
  result.set(headerBytes, FIXED_HEADER_BYTES);
  let offset = FIXED_HEADER_BYTES + headerBytes.length;
  for (const values of [free, occupied, restored]) {
    for (let index = 0; index < values.length; index += 1) {
      view.setInt16(offset, values[index], true);
      offset += 2;
    }
  }
  view.setUint32(16, occupancyCrc32(result, FIXED_HEADER_BYTES), true);
  return result;
}

export function decodeOccupancySolverArtifact(source: Uint8Array): DecodedOccupancyArtifact {
  occupancyDecodeInvocations += 1;
  if (source.byteLength < FIXED_HEADER_BYTES || source.byteLength > MAX_OCCUPANCY_ARTIFACT_BYTES) {
    throw new Error('Invalid occupancy artifact size.');
  }
  for (let index = 0; index < MAGIC.length; index += 1) {
    if (source[index] !== MAGIC[index]) throw new Error('Occupancy artifact magic/version mismatch.');
  }
  const view = new DataView(source.buffer, source.byteOffset, source.byteLength);
  const headerLength = view.getUint32(8, true);
  const payloadLength = view.getUint32(12, true);
  if (headerLength === 0 || FIXED_HEADER_BYTES + headerLength + payloadLength !== source.byteLength) {
    throw new Error('Occupancy artifact length table is inconsistent.');
  }
  // Keep the decoder's independent checksum pass: callers decode a freshly encoded artifact to validate its emitted bytes.
  if (occupancyCrc32(source, FIXED_HEADER_BYTES) !== view.getUint32(16, true)) {
    throw new Error('Occupancy artifact checksum mismatch.');
  }
  const header = JSON.parse(
    new TextDecoder().decode(source.subarray(FIXED_HEADER_BYTES, FIXED_HEADER_BYTES + headerLength)),
  ) as OccupancyArtifactHeader;
  if ((header.schema !== LEGACY_OCCUPANCY_ARTIFACT_SCHEMA && header.schema !== REGISTERED_OCCUPANCY_ARTIFACT_SCHEMA &&
      header.schema !== OCCUPANCY_ARTIFACT_SCHEMA) ||
      Object.hasOwn(header, 'restored_count') !== (header.schema === OCCUPANCY_ARTIFACT_SCHEMA)) {
    throw new Error('Unsupported occupancy artifact schema.');
  }
  if (!Number.isFinite(header.voxel_size_m) || !(header.voxel_size_m >= MIN_OCCUPANCY_VOXEL_SIZE_METERS) ||
      header.voxel_size_m > MAX_OCCUPANCY_VOXEL_SIZE_METERS) {
    throw new Error('Invalid occupancy voxel size.');
  }
  if (header.scan_sha256 !== undefined && header.scan_sha256 !== null &&
      (typeof header.scan_sha256 !== 'string' || !/^[0-9a-f]{64}$/.test(header.scan_sha256))) {
    throw new Error('Invalid occupancy scan_sha256.');
  }
  if (header.envelope !== null && header.envelope !== undefined) {
    const { min, max } = header.envelope as { min?: unknown; max?: unknown };
    if (!Array.isArray(min) || !Array.isArray(max) || min.length !== 3 || max.length !== 3) {
      throw new Error('Invalid occupancy envelope: expected 3-element min and max.');
    }
    assertOrderedEnvelope(min as number[], max as number[]);
  }
  const registrationPresent = header.registration !== null && header.registration !== undefined;
  const legacyRegistrationIgnored = header.schema === LEGACY_OCCUPANCY_ARTIFACT_SCHEMA && registrationPresent;
  const declaredRegistration = header.registration;
  if (header.schema >= REGISTERED_OCCUPANCY_ARTIFACT_SCHEMA && declaredRegistration !== null && declaredRegistration !== undefined &&
      (typeof declaredRegistration !== 'object' || declaredRegistration.frame !== 'project_z_up')) {
    throw new Error('Unknown occupancy registration frame; expected project_z_up.');
  }
  if (header.schema >= REGISTERED_OCCUPANCY_ARTIFACT_SCHEMA && declaredRegistration !== null && declaredRegistration !== undefined) {
    assertRegistrationQuality(declaredRegistration);
    const transformIssue = registrationTransformIssue(declaredRegistration.sensor_to_scan);
    if (transformIssue === 'reflected_transform') throw new Error('reflected_transform');
    if (transformIssue !== null) throw new Error('Occupancy registration transform must be a proper rigid transform.');
  }
  const restoredCount = header.schema === OCCUPANCY_ARTIFACT_SCHEMA ? header.restored_count : 0;
  if (restoredCount === undefined || !Number.isSafeInteger(restoredCount) || restoredCount < 0) throw new Error('Invalid occupancy restored_count.');
  if (payloadLength !== 6 * (header.free_count + header.occupied_count + restoredCount)) {
    throw new Error('Occupancy artifact counts disagree with the payload.');
  }
  let offset = FIXED_HEADER_BYTES + headerLength;
  const read = (count: number): Int16Array => {
    const values = new Int16Array(count * 3);
    for (let index = 0; index < values.length; index += 1) {
      values[index] = view.getInt16(offset, true);
      offset += 2;
    }
    return values;
  };
  const free = read(header.free_count);
  const occupied = read(header.occupied_count);
  const restored = read(restoredCount);
  assertUniqueVoxelKeys(free, occupied, restored);
  return {
    header: legacyRegistrationIgnored ? { ...header, registration: null } : header,
    free,
    occupied,
    restored,
    legacyRegistrationIgnored,
  };
}

/** Identity of the exact saved scan an occupancy artifact was derived from. */
export function occupancyFrameIdForScan(scanArtifact: Uint8Array, identity?: ScanIdentity): string {
  return identity?.frameId ?? createScanIdentity(scanArtifact).frameId;
}

type OccupancyGridSnapshot = Pick<ScanPointCloudSnapshot,
  'freeAirPositions' | 'occupiedSurfacePositions' | 'occupancyEnvelopeBounds' |
  'occupancySolverCandidateBelowSurfaceMeters' | 'occupancyCellsSaturated' |
  'occupancyFineVoxelSizeMeters' | 'occupancyVoxelSizeMeters'>;

function cellKey(ix: number, iy: number, iz: number): string {
  return `${ix},${iy},${iz}`;
}

function cellSet(positions: Float32Array, size: number): Set<string> {
  const result = new Set<string>();
  for (let index = 0; index + 2 < positions.length; index += 3) {
    result.add(cellKey(Math.floor(positions[index] / size), Math.floor(positions[index + 1] / size),
      Math.floor(positions[index + 2] / size)));
  }
  return result;
}

type SurfaceSupportSnapshot = OccupancyGridSnapshot & Pick<ScanPointCloudSnapshot, 'positions' | 'pointCount' | 'occupiedSurfaceHitViews' | 'normals' | 'tentativePositions'>;

/** The FREE cells that do not hold a stable surfel, and how many were withdrawn because they do. */
export function freeCellsWithoutSurface(snapshot: Pick<SurfaceSupportSnapshot,
  'freeAirPositions' | 'positions' | 'pointCount' | 'occupancyFineVoxelSizeMeters' | 'occupancyVoxelSizeMeters'>): { positions: Float32Array; withdrawn: number } {
  const fine = snapshot.occupancyFineVoxelSizeMeters ?? snapshot.occupancyVoxelSizeMeters;
  if (!(fine > 0)) throw new Error('Invalid occupancy voxel size.');
  const surface = cellSet(snapshot.positions.subarray(0, Math.min(snapshot.pointCount * 3, snapshot.positions.length)), fine);
  const free = snapshot.freeAirPositions;
  const kept: number[] = [];
  let withdrawn = 0;
  for (let offset = 0; offset + 2 < free.length; offset += 3) {
    if (surface.has(cellKey(Math.floor(free[offset] / fine), Math.floor(free[offset + 1] / fine), Math.floor(free[offset + 2] / fine)))) withdrawn += 1;
    else kept.push(free[offset], free[offset + 1], free[offset + 2]);
  }
  return { positions: withdrawn === 0 ? free : Float32Array.from(kept), withdrawn };
}

export interface CorroboratedOccupancy {
  /** Centres of the OCCUPIED cells that are sent, on the fine grid. */
  positions: Float32Array;
  keptBySurface: number;
  keptByViews: number;
  /** Cells that become UNKNOWN. */
  dropped: number;
}

/** The OCCUPIED cells that something besides their own hit count supports (see OCCUPANCY_SURFACE_SUPPORT_METERS). */
export function corroboratedOccupiedPositions(snapshot: Pick<SurfaceSupportSnapshot,
  'occupiedSurfacePositions' | 'occupiedSurfaceHitViews' | 'positions' | 'pointCount' |
  'occupancyFineVoxelSizeMeters' | 'occupancyVoxelSizeMeters'>): CorroboratedOccupancy {
  const fine = snapshot.occupancyFineVoxelSizeMeters ?? snapshot.occupancyVoxelSizeMeters;
  const occupied = snapshot.occupiedSurfacePositions;
  if (!(fine > 0)) throw new Error('Invalid occupancy voxel size.');
  const bucketSize = OCCUPANCY_SURFACE_SUPPORT_METERS + fine / 2;
  const buckets = new Map<string, number[]>();
  const surface = snapshot.positions;
  const surfaceCount = Math.min(snapshot.pointCount, Math.floor(surface.length / 3));
  for (let point = 0; point < surfaceCount; point += 1) {
    const key = cellKey(Math.floor(surface[point * 3] / bucketSize), Math.floor(surface[point * 3 + 1] / bucketSize),
      Math.floor(surface[point * 3 + 2] / bucketSize));
    const bucket = buckets.get(key);
    if (bucket === undefined) buckets.set(key, [point]); else bucket.push(point);
  }
  const limit = OCCUPANCY_SURFACE_SUPPORT_METERS * OCCUPANCY_SURFACE_SUPPORT_METERS + 1e-9;
  /* distance from the CELL (a box), not from its centre, to the measured point */
  const nearSurface = (offset: number): boolean => {
    const base = [0, 1, 2].map((axis) => Math.floor(occupied[offset + axis] / bucketSize));
    for (let dx = -1; dx <= 1; dx += 1) for (let dy = -1; dy <= 1; dy += 1) for (let dz = -1; dz <= 1; dz += 1) {
      for (const point of buckets.get(cellKey(base[0] + dx, base[1] + dy, base[2] + dz)) ?? []) {
        let squared = 0;
        for (let axis = 0; axis < 3; axis += 1) {
          const outside = Math.max(0, Math.abs(surface[point * 3 + axis] - occupied[offset + axis]) - fine / 2);
          squared += outside * outside;
        }
        if (squared <= limit) return true;
      }
    }
    return false;
  };
  const kept: number[] = [];
  let keptBySurface = 0, keptByViews = 0, dropped = 0;
  for (let cell = 0; cell * 3 + 2 < occupied.length; cell += 1) {
    if (nearSurface(cell * 3)) keptBySurface += 1;
    else if ((snapshot.occupiedSurfaceHitViews?.[cell] ?? 0) >= OCCUPANCY_MIN_INDEPENDENT_HIT_VIEWS) keptByViews += 1;
    else { dropped += 1; continue; }
    kept.push(occupied[cell * 3], occupied[cell * 3 + 1], occupied[cell * 3 + 2]);
  }
  return { positions: new Float32Array(kept), keptBySurface, keptByViews, dropped };
}

/** What the solver artifact holds and what the corroboration rule did to get there, for the phone log. */
export function solverOccupancyDiagnostics(
  snapshot: Parameters<typeof corroboratedOccupiedPositions>[0] & Parameters<typeof freeCellsWithoutSurface>[0],
  artifact: DecodedOccupancyArtifact,
) {
  const rule = corroboratedOccupiedPositions(snapshot);
  const size = artifact.header.voxel_size_m;
  const restoredCells = artifact.restored.length / 3;
  const volume = (cells: number): number => Math.round(cells * size ** 3 * 100) / 100;
  return {
    sourceOccupied: snapshot.occupiedSurfacePositions.length / 3,
    keptBySurface: rule.keptBySurface,
    keptByViews: rule.keptByViews,
    droppedToUnknown: rule.dropped,
    freeWithSurfaceToUnknown: freeCellsWithoutSurface(snapshot).withdrawn,
    restoredCells,
    hitViewsRecorded: snapshot.occupiedSurfaceHitViews !== undefined,
    voxelMm: Math.round(size * 1000),
    freeCells: artifact.header.free_count,
    occupiedCells: artifact.header.occupied_count,
    freeM3: volume(artifact.header.free_count),
    occupiedM3: volume(artifact.header.occupied_count),
  };
}

/** Volume that every cell of a `targetSize` grid shares with the fine cells at `positions`. */
function overlapVolumes(positions: Float32Array, fine: number, targetSize: number): Map<string, number> {
  const volumes = new Map<string, number>();
  const epsilon = fine * 1e-6;
  for (let offset = 0; offset + 2 < positions.length; offset += 3) {
    const low = [0, 1, 2].map((axis) => (Math.floor(positions[offset + axis] / fine)) * fine);
    const first = low.map((value) => Math.floor((value + epsilon) / targetSize));
    const last = low.map((value) => Math.floor((value + fine - epsilon) / targetSize));
    for (let ix = first[0]; ix <= last[0]; ix += 1) for (let iy = first[1]; iy <= last[1]; iy += 1) for (let iz = first[2]; iz <= last[2]; iz += 1) {
      let volume = 1;
      [ix, iy, iz].forEach((cell, axis) => {
        volume *= Math.min(low[axis] + fine, (cell + 1) * targetSize) - Math.max(low[axis], cell * targetSize);
      });
      const key = cellKey(ix, iy, iz);
      volumes.set(key, (volumes.get(key) ?? 0) + volume);
    }
  }
  return volumes;
}

/*
 * Re-grids the FREE / OCCUPIED evidence at `targetSize` without ever inventing empty space: FREE excludes source
 * candidates on the ESP32, so a coarse cell is FREE only when every fine cell overlapping it was observed FREE (and none
 * of them is OCCUPIED). OCCUPIED follows the exact overlap of the cells, not their centres: a coarse cell is OCCUPIED
 * when fine OCCUPIED cells overlap it and either a measured surface point lies in it (a thin surface stays) or they
 * fill no less of it than fine FREE cells do. Every other cell stays UNKNOWN, which the device never treats as empty.
 */
export function coarsenOccupancyForSolver<T extends OccupancyGridSnapshot & Partial<Pick<ScanPointCloudSnapshot, 'positions' | 'pointCount'>>>(
  snapshot: T, targetSize = OCCUPANCY_SOLVER_COARSE_VOXEL_SIZE_METERS): T {
  const fine = snapshot.occupancyFineVoxelSizeMeters ?? snapshot.occupancyVoxelSizeMeters;
  if (!(fine > 0) || !(targetSize > 0) || fine >= targetSize) return snapshot;
  const fineFree = cellSet(snapshot.freeAirPositions, fine);
  const occupiedOverlap = overlapVolumes(snapshot.occupiedSurfacePositions, fine, targetSize);
  const freeOverlap = overlapVolumes(snapshot.freeAirPositions, fine, targetSize);
  const surfaceCells = cellSet((snapshot.positions ?? new Float32Array(0)).subarray(0, (snapshot.pointCount ?? 0) * 3), targetSize);
  const coarseOccupied = new Set<string>();
  for (const [key, volume] of occupiedOverlap) {
    if (surfaceCells.has(key) || volume >= (freeOverlap.get(key) ?? 0) * (1 - 1e-6)) coarseOccupied.add(key);
  }
  const candidates = cellSet(snapshot.freeAirPositions, targetSize);
  const epsilon = fine * 1e-6;
  const free: number[] = [];
  for (const key of candidates) {
    if (coarseOccupied.has(key)) continue;
    const [cx, cy, cz] = key.split(',').map(Number);
    const low = [cx, cy, cz].map((cell) => Math.floor((cell * targetSize + epsilon) / fine));
    const high = [cx, cy, cz].map((cell) => Math.floor(((cell + 1) * targetSize - epsilon) / fine));
    let covered = true;
    for (let ix = low[0]; covered && ix <= high[0]; ix += 1) {
      for (let iy = low[1]; covered && iy <= high[1]; iy += 1) {
        for (let iz = low[2]; covered && iz <= high[2]; iz += 1) {
          if (!fineFree.has(cellKey(ix, iy, iz))) covered = false;
        }
      }
    }
    if (covered) free.push((cx + 0.5) * targetSize, (cy + 0.5) * targetSize, (cz + 0.5) * targetSize);
  }
  const occupied: number[] = [];
  for (const key of coarseOccupied) {
    const [cx, cy, cz] = key.split(',').map(Number);
    occupied.push((cx + 0.5) * targetSize, (cy + 0.5) * targetSize, (cz + 0.5) * targetSize);
  }
  return {
    ...snapshot,
    freeAirPositions: new Float32Array(free),
    occupiedSurfacePositions: new Float32Array(occupied),
    occupancyFineVoxelSizeMeters: targetSize,
    occupancyVoxelSizeMeters: targetSize,
  };
}

/**
 * The grid the ESP32 receives, on the phone's own cells: the corroborated OCCUPIED cells; the FREE cells, except those
 * that hold a stable surfel (a measured surface is in them, whatever the rays that passed it say: they become UNKNOWN);
 * and, as a class of their own, the restored cells of small gaps in a measured flat surface. Re-gridded only when it
 * does not fit `maxBytes`; a re-gridded artifact carries no restored cell. The saved scan keeps its evidence as it was.
 */
export function deriveSolverOccupancy<T extends SurfaceSupportSnapshot>(snapshot: T, maxBytes = MAX_OCCUPANCY_ARTIFACT_BYTES):
  T & { restoredSurfacePositions?: Float32Array } {
  const fine = snapshot.occupancyFineVoxelSizeMeters ?? snapshot.occupancyVoxelSizeMeters;
  const occupied = corroboratedOccupiedPositions(snapshot).positions;
  const free = freeCellsWithoutSurface(snapshot).positions;
  const corroborated: T = { ...snapshot, freeAirPositions: free, occupiedSurfacePositions: occupied };
  const restored = restoreSurfaceGaps({
    voxelSizeMeters: fine, positions: snapshot.positions, normals: snapshot.normals, pointCount: snapshot.pointCount,
    tentativePositions: snapshot.tentativePositions, occupied, free, depthHits: snapshot.occupiedSurfacePositions,
  }).positions;
  const payloadBytes = (free.length + occupied.length + restored.length) * Int16Array.BYTES_PER_ELEMENT;
  return payloadBytes + OCCUPANCY_HEADER_RESERVE_BYTES <= maxBytes
    ? { ...corroborated, restoredSurfacePositions: restored }
    : coarsenOccupancyForSolver(corroborated);
}

/**
 * MAX-162: the compact occupancy saved beside a session's scan, bound to
 * exactly that scan by its CRC. Until an AprilTag sensor<->scan
 * registration exists (MAX-145) `registration` stays null and the ESP32
 * keeps the constraint disabled (fail closed).
 */
export function buildSessionOccupancyArtifact(
  snapshot: SurfaceSupportSnapshot,
  scanArtifact: Uint8Array | ScanIdentity,
  createdAtMs: number,
  registration: OccupancyRegistration | null = null,
  identity?: ScanIdentity,
): Uint8Array {
  const scanIdentity = scanArtifact instanceof Uint8Array ? identity ?? createScanIdentity(scanArtifact) : scanArtifact;
  return encodeOccupancySolverArtifact(deriveSolverOccupancy(snapshot), {
    frameId: scanIdentity.frameId,
    createdAtMs,
    registration,
    ...(scanIdentity.sha256 === undefined ? {} : { scanSha256: scanIdentity.sha256 }),
  });
}
