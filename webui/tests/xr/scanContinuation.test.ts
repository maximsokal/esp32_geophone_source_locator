import { readFileSync, writeFileSync } from 'node:fs';
import { resolve } from 'node:path';

import { describe, expect, it } from 'vitest';

import {
  decodeOccupancySolverArtifact,
  encodeOccupancySolverArtifact,
} from '../../src/xr/occupancySolverArtifact';
import { enumerateUnknownCandidatePositions } from '../../src/xr/occupancyEvidence';
import { decodeScanArtifact, encodeScanArtifact, MAX_SCAN_ARTIFACT_BYTES } from '../../src/xr/scanArtifact';
import {
  buildContinuationSpatialHash,
  nearestContinuationPoint,
} from '../../src/xr/continuationSpatialIndex';
import { registerAndMergeScanContinuation } from '../../src/xr/scanContinuation';
import { analyzeSurfaceComponents } from '../../src/xr/surfaceComponents';
import { computeOperationalSurfaceEnvelope } from '../../src/xr/surfaceOperationalEnvelope';
import { STRUCTURAL_MIN_CONFIDENCE } from '../../src/xr/structuralSurfacePreprocess';
import type { ScanPointCloudSnapshot } from '../../src/xr/webxrRuntime';

const CONTINUATION_VECTOR_PATH = resolve(__dirname, '../../../tests/vectors/scan_occupancy_continuation_v2.bin');
const CONTINUATION_ARTIFACT_OPTIONS = {
  frameId: 'scan-continuation-fine-free-v2',
  createdAtMs: 1700000000001,
  registration: {
    frame: 'project_z_up' as const,
    source: 'continuation-parity-test',
    geometry_computed_at_ms: 123456,
    sensor_to_scan: [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1],
    residual_m: 0.01,
    threshold_m: 0.05,
  },
};

type ContinuationOccupancyFixture = Partial<Pick<ScanPointCloudSnapshot,
  'freeAirPositions' | 'occupiedSurfacePositions' | 'unknownCandidatePositions' |
  'occupancyVoxelSizeMeters' | 'occupancyFineVoxelSizeMeters' | 'occupancyEnvelopeBounds' |
  'occupancySolverCandidateBelowSurfaceMeters' | 'occupancyCellsSaturated' | 'occupancyDroppedCellUpdates' |
  'occupancyEnvelopeComponentCount' | 'occupancyQuarantinedSurfaceComponentCount' |
  'occupancyQuarantinedSurfacePointCount' | 'occupancyBridgeRescanComponentCount' |
  'occupancyBridgeEvidenceTruncated'>>;
type ContinuationAnnotations = Partial<Pick<ScanPointCloudSnapshot,
  'confidence' | 'normals' | 'normalConfidence' | 'manualControlPoints' | 'operatorEdges'>>;

function cloudPoints(count = 240): Float32Array {
  const points = new Float32Array(count * 3);
  for (let index = 0; index < count; index += 1) {
    const xCell = index % 20;
    const yCell = Math.floor(index / 20);
    const offset = index * 3;
    points[offset] = xCell * 0.075 + 0.012 * Math.sin(yCell * 0.7);
    points[offset + 1] = yCell * 0.085 + 0.018 * Math.sin(xCell * 0.43);
    points[offset + 2] = 0.18 * Math.sin(xCell * 0.31) + 0.11 * Math.cos(yCell * 0.53) + 0.015 * yCell;
  }
  return points;
}

function periodicGridPoints(): Float32Array {
  const points = new Float32Array(20 * 20 * 3);
  let index = 0;
  for (let x = 0; x < 20; x += 1) {
    for (let y = 0; y < 20; y += 1) {
      const offset = index++ * 3;
      points[offset] = x * 0.1;
      points[offset + 1] = y * 0.1;
      points[offset + 2] = 0;
    }
  }
  return points;
}

function partialOverlapPair(
  appendedLengthMeters: number,
  yaw = 23 * Math.PI / 180,
  translation: readonly [number, number, number] = [0.8, -0.5, 0.3],
  overlapStartIndex = 24,
): {
  base: ScanPointCloudSnapshot;
  extension: ScanPointCloudSnapshot;
  yaw: number;
  translation: readonly [number, number, number];
} {
  const world: number[] = [];
  const overlap: number[] = [];
  for (let xIndex = 0; xIndex < 30; xIndex += 1) {
    for (let yIndex = 0; yIndex < 20; yIndex += 1) {
      const x = (2 * xIndex) / 29;
      const y = (2 * yIndex) / 19;
      const z = 0.18 * Math.sin(xIndex * 0.43 + yIndex * 0.67) +
        0.13 * Math.cos(xIndex * 0.83 - yIndex * 0.29) +
        0.04 * Math.sin(xIndex * yIndex * 0.17);
      world.push(x, y, z);
      if (xIndex >= overlapStartIndex) overlap.push(x, y, z);
    }
  }
  if (appendedLengthMeters > 0) {
    for (let index = 0; index < 300; index += 1) {
      const fraction = (value: number): number => {
        const scaled = Math.sin(value * 12.9898) * 43_758.5453;
        return scaled - Math.floor(scaled);
      };
      const x = 5 + fraction(index * 3 + 1) * appendedLengthMeters;
      const y = 3 + fraction(index * 7 + 4) * 2;
      const z = 1.2 + fraction(index * 11 + 9) * 1.2;
      overlap.push(x, y, z);
    }
  }
  return {
    base: snapshot(new Float32Array(world)),
    extension: snapshot(transformIntoSession(new Float32Array(overlap), yaw, translation)),
    yaw,
    translation,
  };
}

function normalsFor(points: Float32Array): Float32Array {
  const normals = new Float32Array(points.length);
  for (let offset = 0; offset < normals.length; offset += 3) {
    normals[offset] = 0;
    normals[offset + 1] = 0;
    normals[offset + 2] = 1;
  }
  return normals;
}

function confidenceFor(points: Float32Array): Float32Array {
  const confidence = new Float32Array(points.length / 3);
  confidence.fill(0.92);
  return confidence;
}

function transformIntoSession(
  world: Float32Array,
  yaw: number,
  translation: readonly [number, number, number],
): Float32Array {
  // Create session-local coordinates such that the tested rigid transform maps
  // them back to the world/saved frame: world = R(yaw) * local + t.
  const result = new Float32Array(world.length);
  const c = Math.cos(yaw);
  const s = Math.sin(yaw);
  for (let offset = 0; offset < world.length; offset += 3) {
    const wx = world[offset] - translation[0];
    const wy = world[offset + 1] - translation[1];
    result[offset] = c * wx + s * wy;
    result[offset + 1] = -s * wx + c * wy;
    result[offset + 2] = world[offset + 2] - translation[2];
  }
  return result;
}

function offsetPositions(points: Float32Array, offset: readonly [number, number, number]): Float32Array {
  const result = points.slice();
  for (let index = 0; index < result.length; index += 3) {
    result[index] += offset[0];
    result[index + 1] += offset[1];
    result[index + 2] += offset[2];
  }
  return result;
}

function boundsFor(points: Float32Array): ScanPointCloudSnapshot['bounds'] {
  let minX = Number.POSITIVE_INFINITY, minY = Number.POSITIVE_INFINITY, minZ = Number.POSITIVE_INFINITY;
  let maxX = Number.NEGATIVE_INFINITY, maxY = Number.NEGATIVE_INFINITY, maxZ = Number.NEGATIVE_INFINITY;
  for (let offset = 0; offset < points.length; offset += 3) {
    minX = Math.min(minX, points[offset]); minY = Math.min(minY, points[offset + 1]); minZ = Math.min(minZ, points[offset + 2]);
    maxX = Math.max(maxX, points[offset]); maxY = Math.max(maxY, points[offset + 1]); maxZ = Math.max(maxZ, points[offset + 2]);
  }
  return { min: [minX, minY, minZ], max: [maxX, maxY, maxZ] };
}

function snapshot(
  positions: Float32Array,
  occupancy: ContinuationOccupancyFixture & ContinuationAnnotations = {},
): ScanPointCloudSnapshot {
  const confidence = occupancy.confidence ?? confidenceFor(positions);
  const normals = occupancy.normals ?? normalsFor(positions);
  const freeAirPositions = occupancy.freeAirPositions ?? new Float32Array(0);
  const occupiedSurfacePositions = occupancy.occupiedSurfacePositions ?? new Float32Array(0);
  const unknownCandidatePositions = occupancy.unknownCandidatePositions ?? new Float32Array(0);
  return {
    positions,
    confidence,
    normals,
    ...(occupancy.normalConfidence === undefined ? {} : { normalConfidence: occupancy.normalConfidence }),
    pointCount: positions.length / 3,
    tentativePositions: new Float32Array(0),
    tentativeConfidence: new Float32Array(0),
    tentativePointCount: 0,
    rawPointCount: positions.length / 3,
    bounds: boundsFor(positions),
    fullBounds: boundsFor(positions),
    voxelSizeMeters: 0.04,
    maxDepthMeters: 5,
    depthFrameCount: 100,
    sampledDepthFrames: 40,
    capacityReached: false,
    maxPointCapacity: 60000,
    boundsTrimFraction: 0,
    coverageCellCount: 20,
    coverageCellSizeMeters: 0.3,
    adaptivePointsPerCell: 28,
    memoryBudgetPoints: 60000,
    candidateSampleCount: 1000,
    discardedSampleCount: 100,
    replacementCount: 10,
    rebalanceEvictionCount: 0,
    coverageRejectedCount: 0,
    promotedPointCount: positions.length / 3,
    readyCoverageCellCount: 12,
    integrationKeyframes: 20,
    polishFrames: 5,
    residualRejectedSamples: 50,
    staleTentativePruned: 3,
    averageStableResidualMeters: 0.012,
    occupancyVoxelSizeMeters: occupancy.occupancyVoxelSizeMeters ?? 0.18,
    occupancyFineVoxelSizeMeters: occupancy.occupancyFineVoxelSizeMeters,
    occupancySolverCandidateBelowSurfaceMeters: occupancy.occupancySolverCandidateBelowSurfaceMeters,
    knownFreeVoxelCount: freeAirPositions.length / 3,
    occupiedSurfaceVoxelCount: occupiedSurfacePositions.length / 3,
    unknownCandidateVoxelCount: unknownCandidatePositions.length / 3,
    freeAirPositions,
    occupiedSurfacePositions,
    unknownCandidatePositions,
    occupancyEnvelopeBounds: occupancy.occupancyEnvelopeBounds === undefined
      ? boundsFor(positions)
      : occupancy.occupancyEnvelopeBounds,
    occupancyEnvelopeComponentCount: occupancy.occupancyEnvelopeComponentCount ?? 1,
    occupancyQuarantinedSurfaceComponentCount: occupancy.occupancyQuarantinedSurfaceComponentCount ?? 0,
    occupancyQuarantinedSurfacePointCount: occupancy.occupancyQuarantinedSurfacePointCount ?? 0,
    occupancyBridgeRescanComponentCount: occupancy.occupancyBridgeRescanComponentCount ?? 0,
    occupancyBridgeEvidenceTruncated: occupancy.occupancyBridgeEvidenceTruncated ?? false,
    occupancyCellsSaturated: occupancy.occupancyCellsSaturated,
    occupancyDroppedCellUpdates: occupancy.occupancyDroppedCellUpdates,
    tsdfPositions: positions.slice(),
    tsdfNormals: normals.slice(),
    tsdfConfidence: confidence.slice(),
    tsdfResidualMeters: new Float32Array(confidence.length).fill(0.012),
    tsdfNormalConfidence: new Float32Array(confidence.length).fill(0.9),
    tsdfCoverageConfidence: new Float32Array(confidence.length).fill(0.9),
    tsdfCoverageReady: new Uint8Array(confidence.length).fill(1),
    tsdfPointCount: confidence.length,
    manualControlPoints: occupancy.manualControlPoints ?? [],
    operatorEdges: occupancy.operatorEdges ?? [],
  };
}

function denseContinuationPair(): { base: ScanPointCloudSnapshot; extension: ScanPointCloudSnapshot } {
  const anchors = partialOverlapPair(0, 0, [0, 0, 0], 0);
  // Keep low-confidence registration texture out of the structural surface voxels.
  const baseAnchors = offsetPositions(anchors.base.positions, [0, 0, 1]);
  const extensionAnchors = offsetPositions(anchors.extension.positions, [0, 0, 1]);
  const basePoints: number[] = [];
  for (let xCell = 0; xCell < 40; xCell += 1) {
    for (let yCell = 0; yCell < 20; yCell += 1) {
      const x = xCell * 0.04 + 0.005;
      const y = yCell * 0.04 + 0.005;
      const z = denseSurfaceHeight(xCell, yCell);
      basePoints.push(x, y, z);
    }
  }
  const basePositions = appendPositions(baseAnchors, new Float32Array(basePoints));
  const extensionPositions = extensionAnchors;
  const baseConfidence = new Float32Array(basePositions.length / 3).fill(0.2);
  baseConfidence.set(confidenceFor(new Float32Array(basePoints)), anchors.base.pointCount);
  const extensionConfidence = new Float32Array(extensionPositions.length / 3).fill(0.2);
  return {
    base: snapshot(basePositions, { confidence: baseConfidence }),
    extension: snapshot(extensionPositions, { confidence: extensionConfidence }),
  };
}

function denseSurfaceHeight(xCell: number, yCell: number): number {
  return 0.12 * Math.sin(xCell * 0.11) +
    0.08 * Math.cos(yCell * 0.17) +
    0.06 * Math.sin((xCell + yCell) * 0.08);
}

function operationalEnvelopeFor(surface: ScanPointCloudSnapshot) {
  const analysis = analyzeSurfaceComponents({
    positions: surface.positions,
    normals: surface.normals,
    confidence: surface.confidence,
    voxelSizeMeters: surface.voxelSizeMeters,
    minimumConfidence: STRUCTURAL_MIN_CONFIDENCE,
  });
  return computeOperationalSurfaceEnvelope(
    surface.positions,
    analysis,
    surface.voxelSizeMeters,
    boundsFor(surface.positions),
  );
}

function setOperationalEnvelopeDiagnostics(surface: ScanPointCloudSnapshot) {
  const envelope = operationalEnvelopeFor(surface);
  surface.occupancyEnvelopeBounds = envelope.bounds;
  surface.occupancyEnvelopeComponentCount = envelope.retainedComponentIds.length;
  surface.occupancyQuarantinedSurfaceComponentCount = envelope.quarantinedComponentIds.length;
  surface.occupancyQuarantinedSurfacePointCount = envelope.quarantinedPointCount;
  surface.occupancyBridgeRescanComponentCount = envelope.rescanBridgeComponentIds.length;
  surface.occupancyBridgeEvidenceTruncated = envelope.bridgeEvidenceTruncated;
  return envelope;
}

function expectOperationalEnvelopeDiagnostics(surface: ScanPointCloudSnapshot): void {
  const envelope = operationalEnvelopeFor(surface);
  expect(surface.occupancyEnvelopeBounds).toEqual(envelope.bounds);
  expect(surface.occupancyEnvelopeComponentCount).toBe(envelope.retainedComponentIds.length);
  expect(surface.occupancyQuarantinedSurfaceComponentCount).toBe(envelope.quarantinedComponentIds.length);
  expect(surface.occupancyQuarantinedSurfacePointCount).toBe(envelope.quarantinedPointCount);
  expect(surface.occupancyBridgeRescanComponentCount).toBe(envelope.rescanBridgeComponentIds.length);
  expect(surface.occupancyBridgeEvidenceTruncated).toBe(envelope.bridgeEvidenceTruncated);
}

function appendPositions(...arrays: readonly Float32Array[]): Float32Array {
  const result = new Float32Array(arrays.reduce((total, array) => total + array.length, 0));
  let offset = 0;
  for (const array of arrays) {
    result.set(array, offset);
    offset += array.length;
  }
  return result;
}

function pointsFromTriples(points: readonly (readonly [number, number, number])[]): Float32Array {
  return Float32Array.from(points.flatMap((point) => point));
}

function continuationParitySnapshot(): ScanPointCloudSnapshot {
  const pair = denseContinuationPair();
  const fineFree = new Float32Array([
    0.05, 0.05, 0.05,
    0.15, 0.05, 0.05,
    0.05, 0.35, 0.05,
    0.25, 0.35, 0.05,
  ]);
  const base = snapshot(pair.base.positions, {
    confidence: pair.base.confidence,
    normals: pair.base.normals,
    freeAirPositions: fineFree,
    occupancyFineVoxelSizeMeters: 0.1,
    occupancyVoxelSizeMeters: 0.4,
  });
  const extension = snapshot(pair.extension.positions, {
    confidence: pair.extension.confidence,
    normals: pair.extension.normals,
    occupancyFineVoxelSizeMeters: 0.1,
    occupancyVoxelSizeMeters: 0.4,
  });
  const result = registerAndMergeScanContinuation(base, extension);
  if (!result.ok) throw new Error(`Continuation parity fixture did not register: ${result.reason}`);
  return result.snapshot;
}

function continuationParityBytes(): Uint8Array {
  return encodeOccupancySolverArtifact(continuationParitySnapshot(), CONTINUATION_ARTIFACT_OPTIONS);
}

function weakBridgeContinuation(supportedBridge: boolean): {
  base: ScanPointCloudSnapshot;
  extension: ScanPointCloudSnapshot;
  baseEnvelope: ReturnType<typeof operationalEnvelopeFor>;
  extensionEnvelope: ReturnType<typeof operationalEnvelopeFor>;
} {
  const pair = denseContinuationPair();
  const weakBridge = pointsFromTriples([
    [1.405, 0.805, denseSurfaceHeight(35, 20)],
    [1.445, 0.845, denseSurfaceHeight(36, 21)],
  ]);
  const quarantinedIsland = pointsFromTriples([
    [1.405, 0.905, denseSurfaceHeight(35, 22.5)],
    [1.445, 0.905, denseSurfaceHeight(36, 22.5)],
    [1.405, 0.945, denseSurfaceHeight(35, 23.5)],
    [1.445, 0.945, denseSurfaceHeight(36, 23.5)],
  ]);
  const basePositions = appendPositions(pair.base.positions, weakBridge, quarantinedIsland);
  const baseConfidence = confidenceFor(basePositions);
  baseConfidence.set(pair.base.confidence);
  for (let index = pair.base.positions.length / 3; index < pair.base.positions.length / 3 + weakBridge.length / 3; index += 1) {
    baseConfidence[index] = 0.2;
  }
  const base = snapshot(basePositions, { confidence: baseConfidence });
  const extensionPositions = supportedBridge
    ? appendPositions(pair.extension.positions, supportedBridgePoints())
    : appendPositions(pair.extension.positions, pointsFromTriples([
      [2.10, 0.20, 0.01],
      [2.10, 0.20, 0.01],
      [2.10, 0.20, 0.01],
      [2.10, 0.20, 0.01],
    ]));
  const extensionConfidence = confidenceFor(extensionPositions);
  extensionConfidence.set(pair.extension.confidence);
  const extension = snapshot(extensionPositions, { confidence: extensionConfidence });
  const baseEnvelope = setOperationalEnvelopeDiagnostics(base);
  const extensionEnvelope = setOperationalEnvelopeDiagnostics(extension);
  return { base, extension, baseEnvelope, extensionEnvelope };
}

function supportedBridgePoints(): Float32Array {
  const points: number[] = [];
  for (let xCell = 32; xCell <= 39; xCell += 1) {
    for (let yCell = 14; yCell <= 28; yCell += 1) {
      points.push(
        xCell * 0.04 + 0.005,
        yCell * 0.04 + 0.005,
        denseSurfaceHeight(xCell, yCell),
      );
    }
  }
  return new Float32Array(points);
}

function hasVoxel(points: Float32Array, target: readonly [number, number, number], voxel = 0.18): boolean {
  const tx = Math.floor(target[0] / voxel), ty = Math.floor(target[1] / voxel), tz = Math.floor(target[2] / voxel);
  for (let offset = 0; offset < points.length; offset += 3) {
    if (
      Math.floor(points[offset] / voxel) === tx &&
      Math.floor(points[offset + 1] / voxel) === ty &&
      Math.floor(points[offset + 2] / voxel) === tz
    ) return true;
  }
  return false;
}

function pointIndexInVoxel(points: Float32Array, target: readonly [number, number, number], voxel: number): number {
  const cell = target.map((value) => Math.floor(value / voxel));
  for (let index = 0; index < points.length / 3; index += 1) {
    const offset = index * 3;
    if (
      Math.floor(points[offset] / voxel) === cell[0] &&
      Math.floor(points[offset + 1] / voxel) === cell[1] &&
      Math.floor(points[offset + 2] / voxel) === cell[2]
    ) return index;
  }
  return -1;
}

function setLargeTsdfEvidence(snapshotValue: ScanPointCloudSnapshot, count: number, y: number): void {
  snapshotValue.tsdfPositions = new Float32Array(count * 3);
  snapshotValue.tsdfNormals = new Float32Array(count * 3);
  snapshotValue.tsdfConfidence = new Float32Array(count).fill(0.82);
  snapshotValue.tsdfResidualMeters = new Float32Array(count).fill(0.018);
  snapshotValue.tsdfNormalConfidence = new Float32Array(count).fill(0.85);
  snapshotValue.tsdfCoverageConfidence = new Float32Array(count).fill(0.8);
  snapshotValue.tsdfCoverageReady = new Uint8Array(count).fill(1);
  snapshotValue.tsdfPointCount = count;
  for (let index = 0; index < count; index += 1) {
    const offset = index * 3;
    snapshotValue.tsdfPositions[offset] = index * 0.05;
    snapshotValue.tsdfPositions[offset + 1] = y;
    snapshotValue.tsdfNormals[offset + 2] = 1;
  }
}

function setOccupancyEvidence(snapshotValue: ScanPointCloudSnapshot, y: number): void {
  const count = 1_000;
  snapshotValue.freeAirPositions = new Float32Array(count * 3);
  snapshotValue.occupiedSurfacePositions = new Float32Array(count * 3);
  for (let index = 0; index < count; index += 1) {
    const offset = index * 3;
    snapshotValue.freeAirPositions[offset] = index * 0.2;
    snapshotValue.freeAirPositions[offset + 1] = y;
    snapshotValue.occupiedSurfacePositions[offset] = index * 0.2;
    snapshotValue.occupiedSurfacePositions[offset + 1] = y + 1;
  }
  snapshotValue.knownFreeVoxelCount = count;
  snapshotValue.occupiedSurfaceVoxelCount = count;
}

function classifyDecodedOccupancy(
  decoded: ReturnType<typeof decodeOccupancySolverArtifact>,
  point: readonly [number, number, number],
): 'free' | 'occupied' | 'unknown' {
  const cell = point.map((value) => Math.floor(value / decoded.header.voxel_size_m));
  const contains = (indices: Int16Array): boolean => {
    for (let offset = 0; offset < indices.length; offset += 3) {
      if (indices[offset] === cell[0] && indices[offset + 1] === cell[1] && indices[offset + 2] === cell[2]) return true;
    }
    return false;
  };
  if (contains(decoded.occupied)) return 'occupied';
  if (contains(decoded.free)) return 'free';
  return 'unknown';
}

function classifiedGridForBounds(
  bounds: ScanPointCloudSnapshot['occupancyEnvelopeBounds'],
  voxelSizeMeters: number,
  leaveUnknownCell: boolean,
): { freeAirPositions: Float32Array; occupiedSurfacePositions: Float32Array; unknownCenter: readonly [number, number, number] | null } {
  if (bounds === null) throw new Error('Expected a merged physical envelope.');
  const min = bounds.min.map((value) => Math.floor(value / voxelSizeMeters));
  const max = bounds.max.map((value) => Math.floor(value / voxelSizeMeters));
  const unknownCell = leaveUnknownCell
    ? [
      Math.floor((min[0] + max[0]) / 2),
      Math.floor((min[1] + max[1]) / 2),
      Math.floor((min[2] + max[2]) / 2),
    ] as const
    : null;
  const freeAirPositions: number[] = [];
  const occupiedSurfacePositions: number[] = [];
  for (let x = min[0]; x <= max[0]; x += 1) {
    for (let y = min[1]; y <= max[1]; y += 1) {
      for (let z = min[2]; z <= max[2]; z += 1) {
        if (unknownCell !== null && x === unknownCell[0] && y === unknownCell[1] && z === unknownCell[2]) continue;
        const destination = (x + y + z) % 2 === 0 ? freeAirPositions : occupiedSurfacePositions;
        destination.push((x + 0.5) * voxelSizeMeters, (y + 0.5) * voxelSizeMeters, (z + 0.5) * voxelSizeMeters);
      }
    }
  }
  return {
    freeAirPositions: new Float32Array(freeAirPositions),
    occupiedSurfacePositions: new Float32Array(occupiedSurfacePositions),
    unknownCenter: unknownCell === null ? null : [
      (unknownCell[0] + 0.5) * voxelSizeMeters,
      (unknownCell[1] + 0.5) * voxelSizeMeters,
      (unknownCell[2] + 0.5) * voxelSizeMeters,
    ],
  };
}

function sortedIndices(values: Int16Array): number[] {
  const triples: number[][] = [];
  for (let offset = 0; offset < values.length; offset += 3) {
    triples.push([values[offset], values[offset + 1], values[offset + 2]]);
  }
  triples.sort((a, b) => a[0] - b[0] || a[1] - b[1] || a[2] - b[2]);
  return triples.flat();
}

describe('saved 3D scan continuation', () => {
  it('searches a valid two-cell correspondence and keeps the Euclidean radius authoritative', () => {
    const target = { x: 0.241, y: 0, z: 0, sourceIndex: 0 };
    const hash = buildContinuationSpatialHash([target], 0.12);
    const inside = nearestContinuationPoint(
      { x: 0.119, y: 0, z: 0, sourceIndex: 1 }, hash, 0.12, 0.18,
    );
    expect(inside?.point).toBe(target);
    expect(inside?.distanceSquared).toBeCloseTo(0.122 ** 2, 12);

    const outside = buildContinuationSpatialHash([{ ...target, x: 0.3005 }], 0.12);
    expect(nearestContinuationPoint(
      { x: 0.119, y: 0, z: 0, sourceIndex: 1 }, outside, 0.12, 0.18,
    )).toBeNull();
  });

  it('keeps valid radius membership invariant across registration-grid origins', () => {
    const source = { x: 0.119, y: -0.037, z: 0.091, sourceIndex: 1 };
    const target = { x: 0.25, y: 0.024, z: 0.142, sourceIndex: 0 };
    const expectedDistanceSquared = 0.131 ** 2 + 0.061 ** 2 + 0.051 ** 2;
    for (const ox of [0, 0.04, 0.08, 0.119]) {
      for (const oy of [0, 0.04, 0.08, 0.119]) {
        for (const oz of [0, 0.04, 0.08, 0.119]) {
          const translatedTarget = { ...target, x: target.x + ox, y: target.y + oy, z: target.z + oz };
          const translatedSource = { ...source, x: source.x + ox, y: source.y + oy, z: source.z + oz };
          const match = nearestContinuationPoint(
            translatedSource,
            buildContinuationSpatialHash([translatedTarget], 0.12),
            0.12,
            0.18,
          );
          expect(match?.point.sourceIndex).toBe(0);
          expect(match?.distanceSquared).toBeCloseTo(expectedDistanceSquared, 12);
        }
      }
    }
  });

  it('keeps registration acceptance, inlier count, and RMS invariant under grid-origin shifts', () => {
    const fixture = partialOverlapPair(0);
    const reference = registerAndMergeScanContinuation(fixture.base, fixture.extension);
    expect(reference.ok).toBe(true);
    if (!reference.ok) return;

    for (const offset of [[0.037, 0.071, 0.113], [0.119, 0.041, 0.083]] as const) {
      const shiftedBase = snapshot(offsetPositions(fixture.base.positions, offset));
      const shiftedExtension = snapshot(offsetPositions(fixture.extension.positions, offset));
      const shifted = registerAndMergeScanContinuation(shiftedBase, shiftedExtension);
      expect(shifted.ok).toBe(true);
      if (!shifted.ok) continue;
      expect(shifted.diagnostics.inliers).toBe(reference.diagnostics.inliers);
      expect(shifted.diagnostics.rmsMeters).toBeCloseTo(reference.diagnostics.rmsMeters, 6);
      expect(shifted.extensionToBase.yaw).toBeCloseTo(reference.extensionToBase.yaw, 6);
      const cosine = Math.cos(reference.extensionToBase.yaw);
      const sine = Math.sin(reference.extensionToBase.yaw);
      expect(shifted.extensionToBase.tx).toBeCloseTo(
        reference.extensionToBase.tx + offset[0] - (cosine * offset[0] - sine * offset[1]), 6,
      );
      expect(shifted.extensionToBase.ty).toBeCloseTo(
        reference.extensionToBase.ty + offset[1] - (sine * offset[0] + cosine * offset[1]), 6,
      );
      expect(shifted.extensionToBase.tz).toBeCloseTo(reference.extensionToBase.tz, 6);
    }
  });

  it('rejects a periodic overlap when a materially different transform scores equally', () => {
    const grid = periodicGridPoints();
    const result = registerAndMergeScanContinuation(snapshot(grid), snapshot(grid));
    expect(result.ok, result.ok ? JSON.stringify({ diagnostics: result.diagnostics, transform: result.extensionToBase }) : result.reason).toBe(false);
    if (!result.ok) {
      expect(result.diagnostics?.rejectionReason).toBe('ambiguous_overlap');
      expect(result.refusal).toBe('ambiguous_transform');
      expect(result.reason).toContain('more overlap');
      expect(result.reason).toContain('distinctive geometry');
    }
  });

  it('accepts the periodic overlap after a distinctive anchor breaks the symmetry', () => {
    const grid = periodicGridPoints();
    const anchored = new Float32Array(grid.length + 3);
    anchored.set(grid);
    anchored.set([2.3, 1.7, 0.6], grid.length);
    const result = registerAndMergeScanContinuation(snapshot(anchored), snapshot(anchored));
    expect(result.ok).toBe(true);
    if (result.ok) {
      expect(result.diagnostics.inliers).toBe(anchored.length / 3);
      expect(result.diagnostics.secondBestMargin?.inlierDifference).toBeGreaterThan(0);
    }
  });

  describe('a transform found from known tags registers the merge (issue #45)', () => {
    it('merges a periodic overlap that the search must refuse as ambiguous, because the tags already say where B is', () => {
      const grid = periodicGridPoints();
      const searched = registerAndMergeScanContinuation(snapshot(grid), snapshot(grid));
      expect(searched.ok).toBe(false);                                           /* the phone run of 2026-11-22 failed exactly like this */
      const seeded = registerAndMergeScanContinuation(snapshot(grid), snapshot(grid), undefined, { yaw: 0, tx: 0, ty: 0, tz: 0 });
      expect(seeded.ok, seeded.ok ? '' : seeded.reason).toBe(true);
      if (!seeded.ok) return;
      expect(seeded.extensionToBase.yaw).toBeCloseTo(0, 6);
      expect(seeded.extensionToBase.tx).toBeCloseTo(0, 6);
      expect(seeded.diagnostics.secondBestMargin).toBeNull();
      expect(seeded.diagnostics.runtimeOperations?.yawHypotheses).toBe(0);         /* no search at all */
      expect(seeded.diagnostics.inliers).toBe(grid.length / 3);
    });

    it('uses the tag alignment for an ordinary partial overlap too, and stays at it', () => {
      const fixture = partialOverlapPair(0);
      const truth = { yaw: fixture.yaw, tx: fixture.translation[0], ty: fixture.translation[1], tz: fixture.translation[2] };
      const result = registerAndMergeScanContinuation(fixture.base, fixture.extension, undefined, truth);
      expect(result.ok, result.ok ? '' : result.reason).toBe(true);
      if (!result.ok) return;
      expect(Math.abs(result.extensionToBase.yaw - truth.yaw)).toBeLessThan(0.01);
      expect(Math.hypot(result.extensionToBase.tx - truth.tx, result.extensionToBase.ty - truth.ty, result.extensionToBase.tz - truth.tz)).toBeLessThan(0.02);
      expect(result.diagnostics.runtimeOperations?.yawHypotheses).toBe(0);
    });

    it('polishes a tag alignment that is a few centimetres off, towards the truth', () => {
      const fixture = partialOverlapPair(0);
      const truth = { yaw: fixture.yaw, tx: fixture.translation[0], ty: fixture.translation[1], tz: fixture.translation[2] };
      const seed = { ...truth, tx: truth.tx + 0.05, ty: truth.ty - 0.04 };
      const result = registerAndMergeScanContinuation(fixture.base, fixture.extension, undefined, seed);
      expect(result.ok).toBe(true);
      if (!result.ok) return;
      const errorOf = (t: { tx: number; ty: number; tz: number }): number => Math.hypot(t.tx - truth.tx, t.ty - truth.ty, t.tz - truth.tz);
      expect(errorOf(result.extensionToBase)).toBeLessThan(errorOf(seed));
    });

    it('refuses a tag alignment the saved geometry contradicts: 1.5 m off is not merged, and no search silently replaces it', () => {
      const fixture = partialOverlapPair(0);
      const wrong = { yaw: fixture.yaw, tx: fixture.translation[0] + 1.5, ty: fixture.translation[1], tz: fixture.translation[2] };
      const result = registerAndMergeScanContinuation(fixture.base, fixture.extension, undefined, wrong);
      expect(result.ok).toBe(false);
      if (!result.ok) {
        expect(result.reason, 'refused by the overlap check or by the spread of what matched, never merged').toMatch(/alignment rejected|too little horizontal spread/);
        expect(result.diagnostics?.runtimeOperations?.yawHypotheses).toBe(0);
      }
    });

    it('CONT-05/08 a tag alignment 0.11 m off (just beyond what the overlap may refine), where the overlap clearly prefers another pose, is refused as a disagreement (the overlap may refine the tags, never overrule them silently)', () => {
      const fixture = partialOverlapPair(0);
      const wrong = { yaw: fixture.yaw, tx: fixture.translation[0] + 0.11, ty: fixture.translation[1], tz: fixture.translation[2] };
      const result = registerAndMergeScanContinuation(fixture.base, fixture.extension, undefined, wrong);
      expect(result.ok).toBe(false);
      if (!result.ok) {
        expect(result.diagnostics?.rejectionReason).toBe('seed_overlap_disagreement');
        expect(result.refusal).toBe('tag_geometry_contradiction');
        expect(result.diagnostics?.seedAgreement?.refinedInliers).toBeGreaterThan((result.diagnostics?.seedAgreement?.seedInliers ?? 0) * 1.15);
        expect(result.reason).toContain('different alignment than the tags');
      }
    });

    it('a seeded overlap that is only a narrow strip is refused for its spread, however well the seed fits (a strip fixes neither yaw nor sliding)', () => {
      const strip = new Float32Array(144 * 3);
      for (let index = 0; index < 144; index += 1) { strip[index * 3] = index * 0.02; strip[index * 3 + 1] = 0.4; strip[index * 3 + 2] = 0.02 * Math.sin(index * 0.4); }
      const result = registerAndMergeScanContinuation(snapshot(strip), snapshot(strip), undefined, { yaw: 0, tx: 0, ty: 0, tz: 0 });
      expect(result.ok).toBe(false);
      if (!result.ok) { expect(result.diagnostics?.rejectionReason).toBe('insufficient_conditioning'); expect(result.refusal).toBe('overlap_too_small'); }
    });

    it('an RMS of 8 cm is not proof of a tag-fixed alignment: the same noisy pair that the unseeded limit (11 cm) would let through is refused when the tags fix the pose', () => {
      const fixture = partialOverlapPair(0);
      const noisy = new Float32Array(fixture.extension.positions);
      for (let i = 0; i < noisy.length; i += 1) { const v = Math.sin(i * 12.9898) * 43758.5453; noisy[i] += (v - Math.floor(v) - 0.5) * 2 * 0.12; }
      const truth = { yaw: fixture.yaw, tx: fixture.translation[0], ty: fixture.translation[1], tz: fixture.translation[2] };
      const result = registerAndMergeScanContinuation(fixture.base, snapshot(noisy), undefined, truth);
      expect(result.ok).toBe(false);
      if (!result.ok) {
        expect(result.diagnostics!.rmsMeters).toBeGreaterThan(0.07);
        expect(result.diagnostics!.rmsMeters).toBeLessThan(0.11);
        expect(result.diagnostics!.inliers, 'enough matches: the RMS is what refuses it').toBeGreaterThanOrEqual(30);
        expect(result.reason).toContain('alignment rejected');
        expect(result.diagnostics!.failedGates, 'the record names the threshold that refused it').toEqual(['rms']);
        expect(['residual_too_high', 'incompatible_surfaces']).toContain(result.refusal);
      }
    });

    it('CONT-09 no overlap at all: refused with the matches and overlap it had', () => {
      const fixture = partialOverlapPair(0, 0.2, [30, 30, 0]);
      const result = registerAndMergeScanContinuation(fixture.base, fixture.extension, undefined, { yaw: 0, tx: 0, ty: 0, tz: 0 });
      expect(result.ok).toBe(false);
    });

    it('a null seed is the old behaviour exactly', () => {
      const fixture = partialOverlapPair(0);
      const without = registerAndMergeScanContinuation(fixture.base, fixture.extension);
      const withNull = registerAndMergeScanContinuation(fixture.base, fixture.extension, undefined, null);
      expect(withNull.ok).toBe(without.ok);
      if (without.ok && withNull.ok) expect(withNull.extensionToBase).toEqual(without.extensionToBase);
    });
  });

  it('rejects a narrow horizontal strip before arbitrary yaw can be accepted', () => {
    const strip = new Float32Array(144 * 3);
    for (let index = 0; index < 144; index += 1) {
      strip[index * 3] = index * 0.02;
      strip[index * 3 + 1] = 0.4;
      strip[index * 3 + 2] = 0.02 * Math.sin(index * 0.4);
    }
    const result = registerAndMergeScanContinuation(snapshot(strip), snapshot(strip));
    expect(result.ok, result.ok ? JSON.stringify({ diagnostics: result.diagnostics, transform: result.extensionToBase }) : result.reason).toBe(false);
    if (!result.ok) {
      expect(result.diagnostics?.rejectionReason).toBe('insufficient_conditioning');
      expect(result.refusal).toBe('overlap_too_small');
      expect(result.diagnostics?.conditioning?.horizontalMinorVarianceMeters2).toBeLessThan(0.0025);
    }
  });

  it('initializes from partial-overlap translation votes despite large appended geometry', () => {
    let referenceTransform: readonly [number, number, number] | null = null;
    for (const appendedLength of [0, 1, 2, 4]) {
      const fixture = partialOverlapPair(appendedLength);
      const result = registerAndMergeScanContinuation(fixture.base, fixture.extension);
      expect(result.ok, `appended=${appendedLength} m, result=${JSON.stringify(result.ok ? result.diagnostics : { reason: result.reason, diagnostics: result.diagnostics })}`).toBe(true);
      if (!result.ok) continue;
      expect(Math.abs(result.extensionToBase.yaw - fixture.yaw), JSON.stringify({ appendedLength, transform: result.extensionToBase, diagnostics: result.diagnostics })).toBeLessThan(0.05);
      expect(result.extensionToBase.tx).toBeCloseTo(fixture.translation[0], 1);
      expect(result.extensionToBase.ty).toBeCloseTo(fixture.translation[1], 1);
      expect(result.extensionToBase.tz).toBeCloseTo(fixture.translation[2], 1);
      expect(result.diagnostics.inliers).toBeGreaterThanOrEqual(90);
      expect(result.diagnostics.overlapRatio).toBeGreaterThanOrEqual(0.18);
      const current = [result.extensionToBase.tx, result.extensionToBase.ty, result.extensionToBase.tz] as const;
      if (referenceTransform === null) referenceTransform = current;
      else expect(Math.hypot(current[0] - referenceTransform[0], current[1] - referenceTransform[1], current[2] - referenceTransform[2])).toBeLessThan(0.08);
      expect(result.diagnostics.runtimeOperations?.yawHypotheses).toBe(72);
      expect(result.diagnostics.runtimeOperations?.translationVotes).toBeLessThanOrEqual(72 * (160 * 160 + 900 * 4));
      expect(result.diagnostics.runtimeOperations?.scoredHypotheses).toBeLessThanOrEqual(72 * (10 + 6));
      expect(result.diagnostics.runtimeOperations?.refinedHypotheses).toBeLessThanOrEqual(13);
      expect(result.diagnostics.runtimeOperations?.coarseScratchBytes).toBe(2_723_840);
      expect(result.diagnostics.runtimeOperations?.descriptorScratchBytes).toBe(28_800);
      expect(result.diagnostics.runtimeOperations?.localDescriptorDistanceChecks).toBeLessThanOrEqual(2 * 900 * 899);
    }
  });

  it('converges from many 14 cm partial-overlap matches across nominal 12 cm cells', () => {
    const fixture = partialOverlapPair(1, 0, [0.14, 0, 0]);
    const result = registerAndMergeScanContinuation(fixture.base, fixture.extension);
    expect(result.ok).toBe(true);
    if (!result.ok) return;
    expect(Math.abs(result.extensionToBase.yaw)).toBeLessThan(0.01);
    expect(result.extensionToBase.tx).toBeCloseTo(0.14, 2);
    expect(result.extensionToBase.ty).toBeCloseTo(0, 2);
    expect(result.extensionToBase.tz).toBeCloseTo(0, 2);
    expect(result.diagnostics.inliers).toBeGreaterThanOrEqual(90);
    expect(result.diagnostics.rmsMeters).toBeLessThan(0.11);
  });

  it('registers a gravity-aligned session using yaw + translation and survives artifact round-trip', () => {
    const world = cloudPoints();
    const yaw = 27 * Math.PI / 180;
    const translation: readonly [number, number, number] = [0.43, -0.28, 0.17];
    const base = snapshot(world);
    const extension = snapshot(transformIntoSession(world, yaw, translation));

    const result = registerAndMergeScanContinuation(base, extension);
    expect(result.ok).toBe(true);
    if (!result.ok) return;
    expect(result.diagnostics.inliers).toBeGreaterThanOrEqual(180);
    expect(result.diagnostics.overlapRatio).toBeGreaterThan(0.7);
    expect(result.diagnostics.rmsMeters).toBeLessThan(0.05);
    expect(result.snapshot.pointCount).toBeGreaterThanOrEqual(base.pointCount * 0.85);
    // MAX-416: the accepted B->A transform is returned explicitly, not reconstructed from diagnostics.
    expect(result.extensionToBase.yaw).toBeCloseTo(result.diagnostics.yawRadians, 12);
    expect([result.extensionToBase.tx, result.extensionToBase.ty, result.extensionToBase.tz]).toEqual([...result.diagnostics.translation]);
    expect(Math.abs(Math.abs(result.extensionToBase.yaw) - yaw), JSON.stringify({ transform: result.extensionToBase, diagnostics: result.diagnostics })).toBeLessThan(0.05);

    const restored = decodeScanArtifact(encodeScanArtifact(result.snapshot));
    expect(restored.pointCount).toBe(result.snapshot.pointCount);
    expect(restored.knownFreeVoxelCount).toBe(result.snapshot.knownFreeVoxelCount);
    expect(restored.unknownCandidateVoxelCount).toBe(result.snapshot.unknownCandidateVoxelCount);
  });

  it('five Continues in a row, each saved and reloaded: the area grows, nothing already saved is lost or moved, and the errors do not add up', () => {
    const height = (x: number, y: number): number => 0.16 * Math.sin(x * 2.9 + y * 1.3) + 0.11 * Math.cos(y * 4.1 - x * 1.7) + 0.05 * Math.sin(x * y * 2.3);
    /* what one session sees: 2.4 m of a long relief, one point per surface voxel at irregular places, different in every session */
    const view = (session: number): Float32Array => {
      let state = ((session + 1) * 2654435761) >>> 0;
      const next = (): number => { state = (Math.imul(state, 1664525) + 1013904223) >>> 0; return state / 4294967296; };
      const out: number[] = [];
      const taken = new Set<string>();
      for (let column = 0; column < 60; column += 1) for (let row = 0; row < 50; row += 1) {
        const x = session * 0.8 + (column + next()) * 0.04, y = (row + next()) * 0.04;
        const key = [x, y, height(x, y)].map((value) => Math.floor(Math.fround(value) / 0.04)).join(':');
        if (taken.has(key)) continue;
        taken.add(key);
        out.push(x, y, height(x, y));
      }
      return new Float32Array(out);
    };
    const keysOf = (positions: Float32Array): Set<string> => new Set(Array.from({ length: positions.length / 3 }, (_, i) => `${positions[i * 3]},${positions[i * 3 + 1]},${positions[i * 3 + 2]}`));
    let saved = decodeScanArtifact(encodeScanArtifact(snapshot(view(0))));
    for (let session = 1; session <= 5; session += 1) {
      const yaw = (session * 17 * Math.PI) / 180;
      const translation: readonly [number, number, number] = [0.3 * session, -0.2, 0.05 * session];
      const extension = snapshot(transformIntoSession(view(session), yaw, translation));
      const seed = { yaw, tx: translation[0] + 0.025, ty: translation[1] - 0.015, tz: translation[2] + 0.008 };
      const result = registerAndMergeScanContinuation(saved, extension, undefined, seed);
      expect(result.ok, result.ok ? '' : `Continue ${session}: ${result.reason}`).toBe(true);
      if (!result.ok) return;
      const { tx, ty, tz } = result.extensionToBase;
      /* sampled surfaces: a pose is good to a few centimetres, and the fifth is no worse than the others */
      expect(Math.hypot(tx - translation[0], ty - translation[1], tz - translation[2]), `Continue ${session}`).toBeLessThan(0.04);
      expect(Math.abs(result.extensionToBase.yaw - yaw), `Continue ${session}`).toBeLessThan(0.03);
      const reloaded = decodeScanArtifact(encodeScanArtifact(result.snapshot));
      expect(reloaded.positions).toEqual(result.snapshot.positions);
      const kept = keysOf(reloaded.positions);
      expect([...keysOf(saved.positions)].filter((key) => !kept.has(key)), `Continue ${session} lost saved points`).toEqual([]);
      expect(reloaded.pointCount).toBeGreaterThan(saved.pointCount + 100);
      saved = reloaded;
    }
    expect(saved.bounds.max[0], 'the sixth view reaches 6.4 m').toBeGreaterThan(6.3);
    let worst = 0;
    for (let i = 0; i < saved.positions.length; i += 3) worst = Math.max(worst, Math.abs(saved.positions[i + 2] - height(saved.positions[i], saved.positions[i + 1])));
    expect(worst, 'every saved point stays near the true surface').toBeLessThan(0.05);
    const voxels = new Set(Array.from({ length: saved.pointCount }, (_, i) => [0, 1, 2].map((axis) => Math.floor(saved.positions[i * 3 + axis] / saved.voxelSizeMeters)).join(':')));
    expect(saved.pointCount - voxels.size, 'no second layer of samples').toBe(0);
  });

  describe('a continuation that covers only a corner of a much larger saved scan', () => {
    type Face = 'floor' | 'wallX' | 'wallY';
    /* a room 5 m by 4 m with two walls, one sample about every 5 cm at irregular places; `session` samples other points, `within` limits the view */
    const room = (session: number, within: number, faces: readonly Face[]): ScanPointCloudSnapshot => {
      let state = (session * 2654435761 + 5) >>> 0;
      const next = (): number => { state = (Math.imul(state, 1664525) + 1013904223) >>> 0; return state / 4294967296; };
      const positions: number[] = [], normals: number[] = [];
      const sheet = (width: number, height: number, place: (u: number, v: number, n: number) => number[], normal: number[]): void => {
        for (let u = 0; u < Math.min(width, within); u += 0.05) for (let v = 0; v < Math.min(height, within); v += 0.05) {
          positions.push(...place(u + next() * 0.05, v + next() * 0.05, (next() - 0.5) * 0.006));
          normals.push(...normal);
        }
      };
      if (faces.includes('floor')) sheet(5, 4, (u, v, n) => [u, v, n + 0.012 * Math.sin(u * 9) * Math.cos(v * 7)], [0, 0, 1]);
      if (faces.includes('wallX')) sheet(4, 2.2, (u, v, n) => [n + 0.012 * Math.sin(u * 8), u, v], [1, 0, 0]);
      if (faces.includes('wallY')) sheet(5, 2.2, (u, v, n) => [u, n + 0.012 * Math.cos(v * 6), v], [0, 1, 0]);
      return snapshot(new Float32Array(positions), { normals: new Float32Array(normals) });
    };
    const yaw = 0.5;
    const translation: readonly [number, number, number] = [0.7, -0.4, 0.1];
    const placed = (seen: ScanPointCloudSnapshot): ScanPointCloudSnapshot => {
      const rotated = new Float32Array(seen.normals.length);
      for (let i = 0; i < rotated.length; i += 3) {
        rotated[i] = Math.cos(yaw) * seen.normals[i] + Math.sin(yaw) * seen.normals[i + 1];
        rotated[i + 1] = -Math.sin(yaw) * seen.normals[i] + Math.cos(yaw) * seen.normals[i + 1];
        rotated[i + 2] = seen.normals[i + 2];
      }
      return snapshot(transformIntoSession(seen.positions, yaw, translation), { normals: rotated });
    };
    const seed = { yaw: yaw + 0.02, tx: translation[0] + 0.025, ty: translation[1] - 0.02, tz: translation[2] + 0.01 };
    const all: Face[] = ['floor', 'wallX', 'wallY'];

    it('is accepted from the sample near the seed, confirmed by the saved planes in every direction', () => {
      const result = registerAndMergeScanContinuation(room(1, 9, all), placed(room(2, 1.2, all)), undefined, seed);
      expect(result.ok, result.ok ? '' : result.reason).toBe(true);
      if (!result.ok) return;
      expect(result.diagnostics.nearbyAttempt?.accepted).toBe(true);
      expect(result.diagnostics.nearbyAttempt?.planes.confirmed).toBe(true);
      const { tx, ty, tz } = result.extensionToBase;
      expect(Math.hypot(tx - translation[0], ty - translation[1], tz - translation[2])).toBeLessThan(0.025);
      expect(Math.abs(result.extensionToBase.yaw - yaw)).toBeLessThan(0.015);
    });

    it('stays refused, with the numbers of the first attempt, when only a floor and one wall are seen: nothing confirms the slide along the wall', () => {
      const result = registerAndMergeScanContinuation(room(1, 9, all), placed(room(2, 1.2, ['floor', 'wallX'])), undefined, seed);
      expect(result.ok).toBe(false);
      if (result.ok) return;
      expect(result.diagnostics?.nearbyAttempt?.accepted).toBe(false);
      /* the record says which threshold refused it, unless a named reason already does */
      expect(result.diagnostics?.rejectionReason ?? result.diagnostics?.failedGates?.join('+')).toMatch(/seed_overlap_disagreement|rms|inliers|overlap|conditioning/);
      expect(result.diagnostics?.nearbyAttempt?.planes.confirmed).toBe(false);
      expect(result.diagnostics!.rmsMeters, 'the first attempt is what is reported').not.toBe(result.diagnostics!.nearbyAttempt!.rmsMeters);
    });

    it('measures the overlap ratio of the second attempt against the same number of samples: a small saved region does not raise it', () => {
      /* a 0.45 m corner (fewer than 900 saved points near the seed) and much more floor that the saved scan has never seen */
      const seen = room(2, 0.45, all);
      const beyond = room(3, 2.2, ['floor']);
      const positions = Float32Array.from([...seen.positions, ...Array.from(beyond.positions, (value, i) => (i % 3 === 0 ? -value - 0.4 : i % 3 === 1 ? -value - 0.4 : value))]);
      const normals = Float32Array.from([...seen.normals, ...beyond.normals]);
      const result = registerAndMergeScanContinuation(room(1, 9, all), placed(snapshot(positions, { normals })), undefined, seed);
      const attempt = result.diagnostics?.nearbyAttempt;
      expect(attempt, result.ok ? 'accepted at once' : result.reason).toBeDefined();
      expect(attempt!.overlapRatio).toBeCloseTo(attempt!.inliers / 900, 10);
    });

    it('makes no second attempt when the whole-scan sample already accepts', () => {
      const fixture = partialOverlapPair(0);
      const truth = { yaw: fixture.yaw, tx: fixture.translation[0], ty: fixture.translation[1], tz: fixture.translation[2] };
      const result = registerAndMergeScanContinuation(fixture.base, fixture.extension, undefined, truth);
      expect(result.ok).toBe(true);
      if (result.ok) expect(result.diagnostics.nearbyAttempt).toBeUndefined();
    });
  });

  it('rejects an unrelated continuation instead of silently mixing coordinate frames', () => {
    const base = snapshot(cloudPoints());
    const unrelated = cloudPoints();
    for (let offset = 0; offset < unrelated.length; offset += 3) {
      unrelated[offset] = unrelated[offset] * 1.7 + 4.0;
      unrelated[offset + 1] = unrelated[offset + 1] * 0.55 - 3.0;
      unrelated[offset + 2] = unrelated[offset + 2] * 2.2 + 1.3;
    }
    const result = registerAndMergeScanContinuation(base, snapshot(unrelated));
    expect(result.ok, result.ok ? JSON.stringify({ diagnostics: result.diagnostics, transform: result.extensionToBase }) : result.reason).toBe(false);
  });

  it('keeps OCCUPIED authoritative over FREE and UNKNOWN when two accepted scans disagree', () => {
    const geometry = cloudPoints();
    const conflict: readonly [number, number, number] = [2.02, 2.02, 0.54];
    const base = snapshot(geometry, {
      freeAirPositions: new Float32Array(conflict),
      unknownCandidatePositions: new Float32Array(conflict),
    });
    const extension = snapshot(geometry, {
      occupiedSurfacePositions: new Float32Array(conflict),
    });

    const result = registerAndMergeScanContinuation(base, extension);
    expect(result.ok).toBe(true);
    if (!result.ok) return;
    expect(hasVoxel(result.snapshot.occupiedSurfacePositions, conflict)).toBe(true);
    expect(hasVoxel(result.snapshot.freeAirPositions, conflict)).toBe(false);
    expect(hasVoxel(result.snapshot.unknownCandidatePositions, conflict)).toBe(false);
  });

  it('refuses continuation when saved occupancy arrays are truncated', () => {
    const base = snapshot(cloudPoints());
    base.knownFreeVoxelCount = 5;
    base.freeAirPositions = new Float32Array([0, 0, 0]);
    const result = registerAndMergeScanContinuation(base, snapshot(cloudPoints()));
    expect(result.ok).toBe(false);
    if (!result.ok) expect(result.reason).toContain('display-truncated');
  });

  it('preserves per-surfel normal confidence through reload and keeps the base on equal-quality overlap', () => {
    const basePoints = cloudPoints();
    const extensionPoints = new Float32Array(basePoints.length + 3);
    extensionPoints.set(basePoints);
    extensionPoints.set([4, 4, 4], basePoints.length);
    const base = snapshot(basePoints, { normalConfidence: new Float32Array(basePoints.length / 3).fill(0.35) });
    const extensionConfidence = new Float32Array(extensionPoints.length / 3).fill(0.8);
    extensionConfidence[extensionConfidence.length - 1] = 0.97;
    const extension = snapshot(extensionPoints, { normalConfidence: extensionConfidence });
    const loadedBase = decodeScanArtifact(encodeScanArtifact(base));
    const loadedExtension = decodeScanArtifact(encodeScanArtifact(extension));

    const result = registerAndMergeScanContinuation(loadedBase, loadedExtension);
    expect(result.ok).toBe(true);
    if (!result.ok) return;
    expect(result.snapshot.normalConfidence).toBeInstanceOf(Float32Array);
    expect(result.snapshot.normalConfidence).toHaveLength(result.snapshot.pointCount);
    const overlappingIndex = pointIndexInVoxel(result.snapshot.positions, [0, 0, 0.1], 0.04);
    const addedIndex = pointIndexInVoxel(result.snapshot.positions, [4, 4, 4], 0.04);
    expect(result.snapshot.normalConfidence?.[overlappingIndex]).toBeCloseTo(0.35);
    expect(result.snapshot.normalConfidence?.[addedIndex]).toBeCloseTo(0.97);
    const roundTrip = decodeScanArtifact(encodeScanArtifact(result.snapshot));
    expect(roundTrip.normalConfidence).toEqual(result.snapshot.normalConfidence);
  });

  it('prefers known normal confidence and uses zero only for a sample without it', () => {
    const points = cloudPoints();
    const withConfidence = snapshot(points, { normalConfidence: new Float32Array(points.length / 3).fill(0.6) });
    const withoutConfidence = snapshot(points);
    const missingBase = registerAndMergeScanContinuation(withoutConfidence, withConfidence);
    expect(missingBase.ok).toBe(true);
    if (missingBase.ok) {
      expect(missingBase.snapshot.normalConfidence).toHaveLength(missingBase.snapshot.pointCount);
      expect(missingBase.snapshot.normalConfidence?.every((value) => Math.abs(value - 0.6) < 1e-6)).toBe(true);
    }
    const extensionPoints = new Float32Array(points.length + 3);
    extensionPoints.set(points);
    extensionPoints.set([4, 4, 4], points.length);
    const missingExtension = registerAndMergeScanContinuation(withConfidence, snapshot(extensionPoints));
    expect(missingExtension.ok).toBe(true);
    if (missingExtension.ok) {
      expect(missingExtension.snapshot.normalConfidence).toHaveLength(missingExtension.snapshot.pointCount);
      const knownIndex = pointIndexInVoxel(missingExtension.snapshot.positions, [0, 0, 0.1], 0.04);
      const unknownIndex = pointIndexInVoxel(missingExtension.snapshot.positions, [4, 4, 4], 0.04);
      expect(missingExtension.snapshot.normalConfidence?.[knownIndex]).toBeCloseTo(0.6);
      expect(missingExtension.snapshot.normalConfidence?.[unknownIndex]).toBe(0);
    }
  });

  it('chooses one higher-quality surface sample atomically and lets the base win quality ties', () => {
    const basePoints = cloudPoints();
    const extensionPoints = new Float32Array(basePoints.length + 3);
    extensionPoints.set(basePoints);
    extensionPoints.set([0.03, 0.02, 0.12], basePoints.length);
    const base = snapshot(basePoints, { normalConfidence: new Float32Array(basePoints.length / 3) });
    const extensionNormalConfidence = new Float32Array(extensionPoints.length / 3);
    extensionNormalConfidence[extensionNormalConfidence.length - 1] = 0.95;
    const extension = snapshot(extensionPoints, { normalConfidence: extensionNormalConfidence });
    base.confidence[0] = 0.55;
    base.normals.set([1, 0, 0], 0);
    extension.confidence[extension.confidence.length - 1] = 0.95;
    extension.normals.set([0, 1, 0], extension.normals.length - 3);

    const betterExtension = registerAndMergeScanContinuation(base, extension);
    expect(betterExtension.ok).toBe(true);
    if (betterExtension.ok) {
      const index = pointIndexInVoxel(betterExtension.snapshot.positions, [0, 0, 0.1], 0.04);
      expect(index).toBeGreaterThanOrEqual(0);
      for (const [axis, expected] of [0.03, 0.02, 0.12].entries()) {
        expect(betterExtension.snapshot.positions[index * 3 + axis]).toBeCloseTo(expected);
      }
      expect(betterExtension.snapshot.confidence[index]).toBeCloseTo(0.95);
      expect(Array.from(betterExtension.snapshot.normals.slice(index * 3, index * 3 + 3))).toEqual([0, 1, 0]);
      expect(betterExtension.snapshot.normalConfidence?.[index]).toBeCloseTo(0.95);
    }

    base.confidence[0] = 0.99;
    base.normalConfidence![0] = 0.99;
    base.normals.set([0, 0, 1], 0);
    extension.confidence[extension.confidence.length - 1] = 0.55;
    extensionNormalConfidence[extensionNormalConfidence.length - 1] = 0;
    extension.normals.set([0, 1, 0], extension.normals.length - 3);
    const betterBase = registerAndMergeScanContinuation(base, extension);
    expect(betterBase.ok).toBe(true);
    if (betterBase.ok) {
      const index = pointIndexInVoxel(betterBase.snapshot.positions, [0, 0, 0.1], 0.04);
      expect(betterBase.snapshot.positions[index * 3]).toBeCloseTo(0);
      expect(betterBase.snapshot.positions[index * 3 + 1]).toBeCloseTo(0);
      expect(betterBase.snapshot.positions[index * 3 + 2]).toBeCloseTo(0.11);
      expect(Array.from(betterBase.snapshot.normals.slice(index * 3, index * 3 + 3))).toEqual([0, 0, 1]);
      expect(betterBase.snapshot.normalConfidence?.[index]).toBeCloseTo(0.99);
    }
  });

  it('keeps equal-quality crease samples atomic and independent of insertion order', () => {
    const basePoints = cloudPoints();
    const base = snapshot(basePoints, { normalConfidence: new Float32Array(basePoints.length / 3) });
    const makeExtension = (reverse: boolean): ScanPointCloudSnapshot => {
      const points = new Float32Array(basePoints.length + 6);
      points.set(basePoints);
      const samples = reverse
        ? [[0.01, 0.03, 0.02], [0.02, 0.02, 0.01]]
        : [[0.02, 0.02, 0.01], [0.01, 0.03, 0.02]];
      points.set(samples.flat(), basePoints.length);
      const normalConfidence = new Float32Array(points.length / 3);
      normalConfidence.fill(0.8, basePoints.length / 3);
      const result = snapshot(points, { normalConfidence });
      result.confidence.fill(0.9, basePoints.length / 3);
      result.normals.set(reverse ? [0, -1, 0, 0, 1, 0] : [0, 1, 0, 0, -1, 0], basePoints.length);
      return result;
    };
    const first = registerAndMergeScanContinuation(base, makeExtension(false));
    const second = registerAndMergeScanContinuation(base, makeExtension(true));
    expect(first.ok).toBe(true);
    expect(second.ok).toBe(true);
    if (!first.ok || !second.ok) return;
    const firstIndex = pointIndexInVoxel(first.snapshot.positions, [0, 0, 0], 0.04);
    const secondIndex = pointIndexInVoxel(second.snapshot.positions, [0, 0, 0], 0.04);
    const firstTuple = [
      ...first.snapshot.positions.slice(firstIndex * 3, firstIndex * 3 + 3),
      ...first.snapshot.normals.slice(firstIndex * 3, firstIndex * 3 + 3),
    ];
    const secondTuple = [
      ...second.snapshot.positions.slice(secondIndex * 3, secondIndex * 3 + 3),
      ...second.snapshot.normals.slice(secondIndex * 3, secondIndex * 3 + 3),
    ];
    expect(firstTuple).toEqual(secondTuple);
    for (const [index, expected] of [0.01, 0.03, 0.02, 0, -1, 0].entries()) {
      expect(firstTuple[index]).toBeCloseTo(expected);
    }
  });

  it('selects the TSDF tuple with better normal readiness and preserves every field from that source', () => {
    const points = cloudPoints();
    const base = snapshot(points);
    const extension = snapshot(points);
    base.tsdfNormals.set([1, 0, 0], 0);
    base.tsdfConfidence[0] = 0.4;
    base.tsdfResidualMeters[0] = 0.12;
    base.tsdfNormalConfidence[0] = 0;
    base.tsdfCoverageConfidence[0] = 0.2;
    base.tsdfCoverageReady[0] = 0;
    extension.tsdfPositions.set([0.03, 0.02, 0.12], 0);
    extension.tsdfNormals.set([0, 0, 1], 0);
    extension.tsdfConfidence[0] = 0.96;
    extension.tsdfResidualMeters[0] = 0.01;
    extension.tsdfNormalConfidence[0] = 0.95;
    extension.tsdfCoverageConfidence[0] = 0.99;
    extension.tsdfCoverageReady[0] = 1;

    const result = registerAndMergeScanContinuation(base, extension);
    expect(result.ok).toBe(true);
    if (!result.ok) return;
    const index = pointIndexInVoxel(result.snapshot.tsdfPositions, [0, 0, 0.1], 0.04);
    for (const [axis, expected] of [0.03, 0.02, 0.12].entries()) {
      expect(result.snapshot.tsdfPositions[index * 3 + axis]).toBeCloseTo(expected);
    }
    expect(Array.from(result.snapshot.tsdfNormals.slice(index * 3, index * 3 + 3))).toEqual([0, 0, 1]);
    expect(result.snapshot.tsdfConfidence[index]).toBeCloseTo(0.96);
    expect(result.snapshot.tsdfResidualMeters[index]).toBeCloseTo(0.01);
    expect(result.snapshot.tsdfNormalConfidence[index]).toBeCloseTo(0.95);
    expect(result.snapshot.tsdfCoverageConfidence[index]).toBeCloseTo(0.99);
    expect(result.snapshot.tsdfCoverageReady[index]).toBe(1);
  });

  it('keeps continuation annotations within total budgets and reports deterministic truncation', () => {
    const base = snapshot(cloudPoints(), {
      manualControlPoints: Array.from({ length: 250 }, (_, index) => ({ id: index + 1, position: [index, 0, 0] as const })),
      operatorEdges: Array.from({ length: 120 }, (_, index) => ({
        id: index + 1,
        start: [index, 0, 0] as const,
        end: [index + 0.1, 0, 0] as const,
        confidence: 1,
      })),
    });
    const extension = snapshot(cloudPoints(), {
      manualControlPoints: Array.from({ length: 20 }, (_, index) => ({ id: 100 - index, position: [index, 1, 0] as const })),
      operatorEdges: Array.from({ length: 20 }, (_, index) => ({
        id: 100 - index,
        start: [index, 1, 0] as const,
        end: [index + 0.1, 1, 0] as const,
        confidence: 0.9,
      })),
    });

    const result = registerAndMergeScanContinuation(base, extension);
    expect(result.ok).toBe(true);
    if (!result.ok) return;
    expect(result.snapshot.manualControlPoints).toHaveLength(256);
    expect(result.snapshot.manualControlPoints.slice(0, 250)).toEqual(base.manualControlPoints);
    expect(result.snapshot.manualControlPoints.slice(250).map((point) => point.id)).toEqual([251, 252, 253, 254, 255, 256]);
    expect(result.snapshot.operatorEdges).toHaveLength(128);
    expect(result.snapshot.operatorEdges.slice(0, 120)).toEqual(base.operatorEdges);
    expect(result.diagnostics.annotationsTruncated).toBe(true);
  });

  it('preserves distinct fine FREE/OCCUPIED cells when UNKNOWN uses a coarse grid', () => {
    const free = new Float32Array([
      0.05, 0.05, 0.05,
      0.15, 0.05, 0.05,
      0.25, 0.05, 0.05,
      0.35, 0.05, 0.05,
    ]);
    const occupied = new Float32Array([
      0.05, 0.15, 0.05,
      0.15, 0.15, 0.05,
      0.25, 0.15, 0.05,
      0.35, 0.15, 0.05,
    ]);
    const envelope = { min: [0, 0, 0] as const, max: [0.39, 0.39, 0.39] as const };
    const base = snapshot(cloudPoints(), {
      freeAirPositions: free,
      occupiedSurfacePositions: occupied,
      occupancyFineVoxelSizeMeters: 0.1,
      occupancyVoxelSizeMeters: 0.4,
      occupancyEnvelopeBounds: envelope,
      occupancyCellsSaturated: true,
      occupancyDroppedCellUpdates: 9,
      occupancyEnvelopeComponentCount: 2,
      occupancyQuarantinedSurfaceComponentCount: 1,
      occupancyQuarantinedSurfacePointCount: 4,
      occupancyBridgeRescanComponentCount: 2,
    });
    const extension = snapshot(cloudPoints(), {
      occupancyFineVoxelSizeMeters: 0.1,
      occupancyVoxelSizeMeters: 0.4,
      occupancyEnvelopeBounds: envelope,
      occupancyDroppedCellUpdates: 3,
      occupancyEnvelopeComponentCount: 3,
      occupancyQuarantinedSurfaceComponentCount: 2,
      occupancyQuarantinedSurfacePointCount: 5,
      occupancyBridgeRescanComponentCount: 1,
      occupancyBridgeEvidenceTruncated: true,
    });

    /* the extension saw the base's first OCCUPIED cell from more directions, and its second from fewer: the larger count stays */
    base.occupiedSurfaceHitViews = Array.from({ length: occupied.length / 3 }, () => 2);
    extension.occupiedSurfacePositions = occupied.slice(0, 6);
    extension.occupiedSurfaceVoxelCount = 2;
    extension.occupiedSurfaceHitViews = [4, 1];

    const result = registerAndMergeScanContinuation(base, extension);
    expect(result.ok).toBe(true);
    if (!result.ok) return;
    expect(result.snapshot.occupiedSurfaceHitViews).toEqual([4, 2, 2, 2]);
    expect(result.snapshot.knownFreeVoxelCount).toBe(4);
    expect(result.snapshot.occupiedSurfaceVoxelCount).toBe(4);
    expect(result.snapshot.unknownCandidateVoxelCount).toBe(result.snapshot.unknownCandidatePositions.length / 3);
    expect(result.snapshot.occupancyFineVoxelSizeMeters).toBe(0.1);
    expect(result.snapshot.occupancyCellsSaturated).toBe(true);
    expect(result.snapshot.occupancyDroppedCellUpdates).toBe(12);
    expectOperationalEnvelopeDiagnostics(result.snapshot);

    const decoded = decodeOccupancySolverArtifact(encodeOccupancySolverArtifact(result.snapshot, {
      frameId: 'fine-grid-continuation',
      createdAtMs: 1,
    }));
    expect(decoded.header.voxel_size_m).toBe(0.1);
    expect(sortedIndices(decoded.free)).toEqual([0, 0, 0, 1, 0, 0, 2, 0, 0, 3, 0, 0]);
    expect(sortedIndices(decoded.occupied)).toEqual([0, 1, 0, 1, 1, 0, 2, 1, 0, 3, 1, 0]);
  });

  it('accepts different UNKNOWN strides and regenerates them from the merged envelope policy', () => {
    const base = snapshot(cloudPoints(), {
      occupancyFineVoxelSizeMeters: 0.1,
      occupancyVoxelSizeMeters: 0.2,
      occupancyEnvelopeBounds: { min: [0, 0, 0], max: [5, 5, 5] },
    });
    const extension = snapshot(cloudPoints(), {
      occupancyFineVoxelSizeMeters: 0.1,
      occupancyVoxelSizeMeters: 0.4,
      occupancyEnvelopeBounds: { min: [0, 0, 0], max: [15.9, 15.9, 15.9] },
    });

    const result = registerAndMergeScanContinuation(base, extension);
    expect(result.ok).toBe(true);
    if (!result.ok) return;
    expect(result.snapshot.occupancyFineVoxelSizeMeters).toBe(0.1);
    const envelope = operationalEnvelopeFor(result.snapshot).bounds;
    const expectedUnknown = enumerateUnknownCandidatePositions(envelope, 0.1, () => true);
    expect(result.snapshot.occupancyVoxelSizeMeters).toBeCloseTo(expectedUnknown.occupancyVoxelSizeMeters, 6);
    expect(result.snapshot.unknownCandidateVoxelCount).toBe(expectedUnknown.unknownCandidateVoxelCount);
    expect(result.snapshot.unknownCandidateVoxelCount).toBe(result.snapshot.unknownCandidatePositions.length / 3);
    expect(result.snapshot.knownFreeVoxelCount).toBe(result.snapshot.freeAirPositions.length / 3);
    expect(result.snapshot.occupiedSurfaceVoxelCount).toBe(result.snapshot.occupiedSurfacePositions.length / 3);
  });

  it('keeps the physical envelope when boundary candidates are classified and UNKNOWN remains only at the center', () => {
    const surface = cloudPoints();
    const envelope = operationalEnvelopeFor(snapshot(surface)).bounds;
    const classified = classifiedGridForBounds(envelope, 0.1, true);
    const base = snapshot(surface, {
      freeAirPositions: classified.freeAirPositions,
      occupiedSurfacePositions: classified.occupiedSurfacePositions,
      occupancyFineVoxelSizeMeters: 0.1,
      occupancyVoxelSizeMeters: 0.1,
      occupancyEnvelopeBounds: envelope,
    });
    const extension = snapshot(surface, {
      occupancyFineVoxelSizeMeters: 0.1,
      occupancyVoxelSizeMeters: 0.1,
      occupancyEnvelopeBounds: envelope,
    });

    const result = registerAndMergeScanContinuation(base, extension);
    expect(result.ok).toBe(true);
    if (!result.ok) return;
    expect(result.snapshot.unknownCandidateVoxelCount).toBe(1);
    expect(result.snapshot.occupancyEnvelopeBounds).toEqual(envelope);
    const unknown = classified.unknownCenter;
    expect(unknown).not.toBeNull();
    if (unknown !== null) {
      for (let axis = 0; axis < 3; axis += 1) expect(result.snapshot.unknownCandidatePositions[axis]).toBeCloseTo(unknown[axis], 6);
    }
  });

  it('retains the envelope when the candidate volume is fully classified', () => {
    const surface = cloudPoints();
    const envelope = operationalEnvelopeFor(snapshot(surface)).bounds;
    const classified = classifiedGridForBounds(envelope, 0.1, false);
    const base = snapshot(surface, {
      freeAirPositions: classified.freeAirPositions,
      occupiedSurfacePositions: classified.occupiedSurfacePositions,
      occupancyFineVoxelSizeMeters: 0.1,
      occupancyVoxelSizeMeters: 0.1,
      occupancyEnvelopeBounds: envelope,
      occupancySolverCandidateBelowSurfaceMeters: 2,
    });
    const extension = snapshot(surface, {
      occupancyFineVoxelSizeMeters: 0.1,
      occupancyVoxelSizeMeters: 0.1,
      occupancyEnvelopeBounds: envelope,
      occupancySolverCandidateBelowSurfaceMeters: 1,
    });

    const result = registerAndMergeScanContinuation(base, extension);
    expect(result.ok).toBe(true);
    if (!result.ok) return;
    expect(result.snapshot.unknownCandidatePositions).toHaveLength(0);
    expect(result.snapshot.unknownCandidateVoxelCount).toBe(0);
    expect(result.snapshot.occupancyEnvelopeBounds).toEqual(envelope);
    expect(result.snapshot.occupancySolverCandidateBelowSurfaceMeters).toBe(2);
  });

  it('uses the merged stable-surface analysis instead of the transformed envelope union', () => {
    const world = cloudPoints();
    const yaw = Math.PI / 4;
    const translation: readonly [number, number, number] = [0.3, -0.2, 0.4];
    const baseEnvelope = { min: [0, 0, 0] as const, max: [0.1, 0.1, 0.1] as const };
    const extensionEnvelope = { min: [0, 0, 0] as const, max: [4, 1, 2] as const };
    const base = snapshot(world, {
      occupancyEnvelopeBounds: baseEnvelope,
      occupancyFineVoxelSizeMeters: 0.1,
      occupancyVoxelSizeMeters: 0.3,
    });
    const extension = snapshot(transformIntoSession(world, yaw, translation), {
      occupancyEnvelopeBounds: extensionEnvelope,
      unknownCandidatePositions: new Float32Array([0.15, 0.15, 0.15, 3.75, 0.75, 1.95]),
      occupancyFineVoxelSizeMeters: 0.1,
      occupancyVoxelSizeMeters: 0.3,
    });

    const result = registerAndMergeScanContinuation(base, extension);
    expect(result.ok).toBe(true);
    if (!result.ok) return;
    const { yawRadians, translation: registeredTranslation } = result.diagnostics;
    const c = Math.cos(yawRadians), s = Math.sin(yawRadians);
    const corners: Array<[number, number, number]> = [];
    for (let corner = 0; corner < 8; corner += 1) {
      const x = (corner & 1) === 0 ? extensionEnvelope.min[0] : extensionEnvelope.max[0];
      const y = (corner & 2) === 0 ? extensionEnvelope.min[1] : extensionEnvelope.max[1];
      const z = (corner & 4) === 0 ? extensionEnvelope.min[2] : extensionEnvelope.max[2];
      corners.push([
        c * x - s * y + registeredTranslation[0],
        s * x + c * y + registeredTranslation[1],
        z + registeredTranslation[2],
      ]);
    }
    const endpointMin = corners[0];
    const endpointMax = corners[7];
    const missedCorner = corners[1];
    expect(missedCorner[0]).toBeGreaterThan(Math.max(endpointMin[0], endpointMax[0]) + 0.2);

    const unionMin = [
      Math.min(baseEnvelope.min[0], ...corners.map((corner) => corner[0])),
      Math.min(baseEnvelope.min[1], ...corners.map((corner) => corner[1])),
      Math.min(baseEnvelope.min[2], ...corners.map((corner) => corner[2])),
    ];
    const unionMax = [
      Math.max(baseEnvelope.max[0], ...corners.map((corner) => corner[0])),
      Math.max(baseEnvelope.max[1], ...corners.map((corner) => corner[1])),
      Math.max(baseEnvelope.max[2], ...corners.map((corner) => corner[2])),
    ];
    const expectedEnvelope = operationalEnvelopeFor(result.snapshot).bounds;
    expect(result.snapshot.occupancyEnvelopeBounds).toEqual(expectedEnvelope);
    if (expectedEnvelope === null) throw new Error('Merged stable surface did not produce an operational envelope.');
    expect(expectedEnvelope.min[0]).not.toBeCloseTo(unionMin[0], 3);
    expect(expectedEnvelope.max[0]).not.toBeCloseTo(unionMax[0], 3);
  });

  it('recomputes an envelope from the merged surface when input envelope metadata is missing', () => {
    const base = snapshot(cloudPoints(), {
      occupancyEnvelopeBounds: null,
      occupancySolverCandidateBelowSurfaceMeters: 2,
    });
    const extension = snapshot(cloudPoints(), {
      occupancyEnvelopeBounds: null,
      occupancySolverCandidateBelowSurfaceMeters: 2,
    });

    const result = registerAndMergeScanContinuation(base, extension);
    expect(result.ok).toBe(true);
    if (!result.ok) return;
    expect(result.snapshot.occupancyEnvelopeBounds).toEqual(operationalEnvelopeFor(result.snapshot).bounds);
    expect(result.snapshot.occupancyEnvelopeBounds).not.toBeNull();
    expect(result.snapshot.occupancySolverCandidateBelowSurfaceMeters).toBe(2);
  });

  it('uses the defined transformed envelope and maximum below-surface distance', () => {
    const extensionEnvelope = { min: [1, 1, 1] as const, max: [2, 2, 2] as const };
    const base = snapshot(cloudPoints(), {
      occupancyEnvelopeBounds: null,
      occupancySolverCandidateBelowSurfaceMeters: 1,
    });
    const extension = snapshot(cloudPoints(), {
      occupancyEnvelopeBounds: extensionEnvelope,
      occupancySolverCandidateBelowSurfaceMeters: 2,
    });

    const result = registerAndMergeScanContinuation(base, extension);
    expect(result.ok).toBe(true);
    if (!result.ok) return;
    expect(result.snapshot.occupancyEnvelopeBounds).not.toBeNull();
    expect(result.snapshot.occupancySolverCandidateBelowSurfaceMeters).toBe(2);
  });

  it('recomputes merged component and bridge diagnostics after supported continuation closes the weak gap', () => {
    const fixture = weakBridgeContinuation(true);
    expect(fixture.baseEnvelope.quarantinedComponentIds.length).toBeGreaterThan(0);
    expect(fixture.baseEnvelope.quarantinedPointCount).toBeGreaterThan(0);
    expect(fixture.baseEnvelope.rescanBridgeComponentIds.length).toBeGreaterThan(0);
    expect(fixture.extensionEnvelope.rescanBridgeComponentIds).toHaveLength(0);

    const result = registerAndMergeScanContinuation(fixture.base, fixture.extension);
    expect(result.ok, result.ok ? '' : JSON.stringify(result.diagnostics)).toBe(true);
    if (!result.ok) return;
    expectOperationalEnvelopeDiagnostics(result.snapshot);
    const mergedEnvelope = operationalEnvelopeFor(result.snapshot);
    const mergedComponents = analyzeSurfaceComponents({
      positions: result.snapshot.positions,
      normals: result.snapshot.normals,
      confidence: result.snapshot.confidence,
      voxelSizeMeters: result.snapshot.voxelSizeMeters,
      minimumConfidence: STRUCTURAL_MIN_CONFIDENCE,
    });
    expect(result.snapshot.occupancyQuarantinedSurfaceComponentCount, JSON.stringify({
      retained: mergedEnvelope.retainedComponentIds,
      quarantined: mergedEnvelope.quarantinedComponentIds,
      rescan: mergedEnvelope.rescanBridgeComponentIds,
      components: mergedComponents.components.map(({ id, pointCount, occupiedCellCount, meshReadiness, majorExtentMeters, minorExtentMeters }) =>
        ({ id, pointCount, occupiedCellCount, meshReadiness, majorExtentMeters, minorExtentMeters })),
    })).toBe(0);
    expect(result.snapshot.occupancyBridgeRescanComponentCount).toBe(0);
    expect(result.snapshot.occupancyBridgeEvidenceTruncated).toBe(false);
  });

  it('keeps the bridge rescan warning when the continuation adds insufficient support', () => {
    const fixture = weakBridgeContinuation(false);
    expect(fixture.baseEnvelope.rescanBridgeComponentIds.length).toBeGreaterThan(0);
    expect(fixture.extensionEnvelope.quarantinedComponentIds).toHaveLength(0);

    const result = registerAndMergeScanContinuation(fixture.base, fixture.extension);
    expect(result.ok, result.ok ? '' : JSON.stringify(result.diagnostics)).toBe(true);
    if (!result.ok) return;
    expectOperationalEnvelopeDiagnostics(result.snapshot);
    expect(result.snapshot.occupancyQuarantinedSurfaceComponentCount).toBeGreaterThan(0);
    expect(result.snapshot.occupancyQuarantinedSurfacePointCount).toBeGreaterThan(fixture.baseEnvelope.quarantinedPointCount);
    expect(result.snapshot.occupancyBridgeRescanComponentCount).toBeGreaterThan(0);
  });

  it('discovers quarantined diagnostics only after the registered union becomes disconnected', () => {
    const anchors = partialOverlapPair(0, 0, [0, 0, 0], 0);
    const baseAnchors = offsetPositions(anchors.base.positions, [0, 0, 1]);
    const extensionAnchors = offsetPositions(anchors.extension.positions, [0, 0, 1]);
    const baseMesh: number[] = [];
    for (let xCell = 0; xCell < 40; xCell += 1) {
      for (let yCell = 0; yCell < 20; yCell += 1) {
        baseMesh.push(
          xCell * 0.04 + 0.005,
          yCell * 0.04 + 0.005,
          denseSurfaceHeight(xCell, yCell),
        );
      }
    }
    const quarantinedIsland = pointsFromTriples([
      [3.0, 3.0, 0.01],
      [3.0, 3.0, 0.015],
      [3.0, 3.0, 0.01],
      [3.0, 3.0, 0.015],
    ]);
    const basePositions = appendPositions(baseAnchors, new Float32Array(baseMesh));
    const baseConfidence = new Float32Array(basePositions.length / 3).fill(0.2);
    baseConfidence.set(confidenceFor(new Float32Array(baseMesh)), anchors.base.pointCount);
    const base = snapshot(basePositions, { confidence: baseConfidence });
    const extensionPositions = appendPositions(extensionAnchors, quarantinedIsland);
    const extensionConfidence = new Float32Array(extensionPositions.length / 3).fill(0.2);
    extensionConfidence.set(confidenceFor(quarantinedIsland), anchors.extension.pointCount);
    const extension = snapshot(extensionPositions, { confidence: extensionConfidence });
    const baseEnvelope = setOperationalEnvelopeDiagnostics(base);
    const extensionEnvelope = setOperationalEnvelopeDiagnostics(extension);
    expectOperationalEnvelopeDiagnostics(base);
    expectOperationalEnvelopeDiagnostics(extension);
    expect(baseEnvelope.quarantinedComponentIds).toHaveLength(0);
    expect(baseEnvelope.rescanBridgeComponentIds).toHaveLength(0);
    expect(extensionEnvelope.quarantinedComponentIds).toHaveLength(0);
    expect(extensionEnvelope.rescanBridgeComponentIds).toHaveLength(0);
    expect(base.occupancyQuarantinedSurfacePointCount).toBe(0);
    expect(extension.occupancyQuarantinedSurfacePointCount).toBe(0);

    const result = registerAndMergeScanContinuation(base, extension);
    expect(result.ok, result.ok ? '' : JSON.stringify(result.diagnostics)).toBe(true);
    if (!result.ok) return;
    expectOperationalEnvelopeDiagnostics(result.snapshot);
    const mergedEnvelope = operationalEnvelopeFor(result.snapshot);
    expect(result.snapshot.occupancyQuarantinedSurfaceComponentCount, JSON.stringify({
      retained: mergedEnvelope.retainedComponentIds,
      quarantined: mergedEnvelope.quarantinedComponentIds,
      rescan: mergedEnvelope.rescanBridgeComponentIds,
    })).toBeGreaterThan(0);
    const mergedComponents = analyzeSurfaceComponents({
      positions: result.snapshot.positions,
      normals: result.snapshot.normals,
      confidence: result.snapshot.confidence,
      voxelSizeMeters: result.snapshot.voxelSizeMeters,
      minimumConfidence: STRUCTURAL_MIN_CONFIDENCE,
    });
    expect(mergedComponents.componentCount).toBeGreaterThan(1);
  });

  it.skipIf(process.env.WRITE_GOLDEN_VECTORS !== '1')('writes the firmware continuation vector from the production merge and encoder', () => {
    writeFileSync(CONTINUATION_VECTOR_PATH, continuationParityBytes());
  });

  it('matches the firmware continuation vector and preserves the fine FREE candidate veto', () => {
    const bytes = continuationParityBytes();
    const decoded = decodeOccupancySolverArtifact(bytes);
    expect(classifyDecodedOccupancy(decoded, [0.05, 0.05, 0.05])).toBe('free');
    expect(decoded.header.voxel_size_m).toBe(0.1);
    expect(sortedIndices(decoded.free)).toEqual([0, 0, 0, 0, 3, 0, 1, 0, 0, 2, 3, 0]);
    expect(Array.from(bytes)).toEqual(Array.from(readFileSync(CONTINUATION_VECTOR_PATH)));
  });

  it('keeps a fine FREE veto through artifact encoding where coarse deduplication loses it', () => {
    const free = new Float32Array([
      0.05, 0.05, 0.05,
      0.15, 0.05, 0.05,
      0.05, 0.35, 0.05,
      0.25, 0.35, 0.05,
    ]);
    const base = snapshot(cloudPoints(), {
      freeAirPositions: free,
      occupancyFineVoxelSizeMeters: 0.1,
      occupancyVoxelSizeMeters: 0.4,
      occupancyEnvelopeBounds: { min: [0, 0, 0], max: [0.39, 0.39, 0.39] },
    });
    const extension = snapshot(cloudPoints(), {
      occupancyFineVoxelSizeMeters: 0.1,
      occupancyVoxelSizeMeters: 0.4,
      occupancyEnvelopeBounds: { min: [0, 0, 0], max: [0.39, 0.39, 0.39] },
    });
    // The former 0.4 m merge kept only the last of these four FREE centers.
    const legacy = snapshot(cloudPoints(), {
      freeAirPositions: free.slice(-3),
      occupancyFineVoxelSizeMeters: 0.1,
      occupancyVoxelSizeMeters: 0.4,
      occupancyEnvelopeBounds: { min: [0, 0, 0], max: [0.39, 0.39, 0.39] },
    });
    const legacyDecoded = decodeOccupancySolverArtifact(encodeOccupancySolverArtifact(legacy, {
      frameId: 'legacy-coarse-dedup',
      createdAtMs: 1,
    }));
    expect(classifyDecodedOccupancy(legacyDecoded, [0.05, 0.05, 0.05])).not.toBe('free');

    const result = registerAndMergeScanContinuation(base, extension);
    expect(result.ok).toBe(true);
    if (!result.ok) return;
    const decoded = decodeOccupancySolverArtifact(encodeOccupancySolverArtifact(result.snapshot, {
      frameId: 'free-veto-continuation',
      createdAtMs: 1,
    }));
    expect(classifyDecodedOccupancy(decoded, [0.05, 0.05, 0.05])).toBe('free');
  });

  it('rejects differing FINE occupancy sizes even when UNKNOWN sizes are otherwise compatible', () => {
    const base = snapshot(cloudPoints(), {
      occupancyFineVoxelSizeMeters: 0.1,
      occupancyVoxelSizeMeters: 0.2,
    });
    const extension = snapshot(cloudPoints(), {
      occupancyFineVoxelSizeMeters: 0.12,
      occupancyVoxelSizeMeters: 0.2,
    });

    const result = registerAndMergeScanContinuation(base, extension);
    expect(result.ok).toBe(false);
    if (!result.ok) expect(result.reason).toContain('different occupancy fine voxel sizes');
  });

  it('requires equal surface voxel scales in either continuation direction and round-trips the chosen scale', () => {
    for (const [baseVoxelSize, extensionVoxelSize] of [[0.04, 0.02], [0.02, 0.04]] as const) {
      const base = snapshot(cloudPoints());
      const extension = snapshot(cloudPoints());
      base.voxelSizeMeters = baseVoxelSize;
      extension.voxelSizeMeters = extensionVoxelSize;
      const result = registerAndMergeScanContinuation(base, extension);
      expect(result.ok).toBe(false);
      if (!result.ok) expect(result.reason).toContain('different surface voxel sizes');
    }

    const base = snapshot(cloudPoints());
    const extension = snapshot(cloudPoints());
    base.voxelSizeMeters = extension.voxelSizeMeters = 0.06;
    const accepted = registerAndMergeScanContinuation(base, extension);
    expect(accepted.ok).toBe(true);
    if (accepted.ok) {
      expect(accepted.snapshot.voxelSizeMeters).toBe(0.06);
      expect(decodeScanArtifact(encodeScanArtifact(accepted.snapshot)).voxelSizeMeters).toBe(0.06);
    }
  });

  it('rejects a near-limit merge before allocating merged arrays and reports every family estimate', () => {
    const fixture = partialOverlapPair(1);
    setLargeTsdfEvidence(fixture.base, 110_000, 10);
    setLargeTsdfEvidence(fixture.extension, 110_000, 30);
    setOccupancyEvidence(fixture.base, 2);
    setOccupancyEvidence(fixture.extension, 8);
    const baseBytes = encodeScanArtifact(fixture.base);
    const extensionBytes = encodeScanArtifact(fixture.extension);
    expect(baseBytes.byteLength).toBeLessThan(MAX_SCAN_ARTIFACT_BYTES);
    expect(extensionBytes.byteLength).toBeLessThan(MAX_SCAN_ARTIFACT_BYTES);
    expect(baseBytes.byteLength).toBeGreaterThan(4_000_000);
    expect(extensionBytes.byteLength).toBeGreaterThan(4_000_000);

    const result = registerAndMergeScanContinuation(fixture.base, fixture.extension);
    expect(result.ok).toBe(false);
    if (!result.ok) {
      expect(result.diagnostics?.rejectionReason).toBe('merged_budget_exceeded');
      expect(result.refusal, 'its own refusal cause').toBe('merged_too_large');
      expect(result.reason).toContain('merged artifact estimate');
      expect(result.diagnostics?.mergedBudgetEstimate?.estimatedBytes).toBeGreaterThan(MAX_SCAN_ARTIFACT_BYTES);
      expect(result.diagnostics?.mergedBudgetEstimate?.families.tsdfPositions).toBeGreaterThan(0);
      expect(result.diagnostics?.mergedBudgetEstimate?.families.tsdfCoverageReady).toBeGreaterThan(0);
      expect(result.diagnostics?.mergedBudgetEstimate?.families.freeAirPositions).toBeGreaterThan(0);
      expect(result.diagnostics?.mergedBudgetEstimate?.families.occupiedSurfacePositions).toBeGreaterThan(0);
      expect(result.diagnostics?.mergedBudgetEstimate?.families.unknownCandidatePositions).toBeGreaterThan(0);
      expect(result.diagnostics?.runtimeOperations?.scoredHypotheses).toBeLessThanOrEqual(72 * (10 + 6));
      expect(result.diagnostics?.runtimeOperations?.refinedHypotheses).toBeLessThanOrEqual(13);
      expect(result.diagnostics?.runtimeOperations?.coarseScratchBytes).toBe(2_723_840);
    }
  });
});
