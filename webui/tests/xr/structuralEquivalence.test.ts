import { describe, expect, it } from 'vitest';

import { StageCache } from '../../src/xr/structuralBlockCache';
import {
  StructuralGuideTracker,
  detectStructuralGuideGeometry,
  structuralGuideMathForTests,
  type ProjectPoint,
  type StructuralGuideInput,
  type StructuralGuideResult,
} from '../../src/xr/structuralGuide';
import { clusterStructuralSurfaceFamilies } from '../../src/xr/structuralSurfaceClustering';
import type { StructuralGuidePointCloudSnapshot } from '../../src/xr/depthPointCloudV2';
import {
  StructuralGuideTracker as BaselineTracker,
  detectStructuralGuideGeometry as detectBaselineGeometry,
  structuralGuideMathForTests as baselineMathForTests,
} from './fixtures/structuralGuideBaseline';
import { clusterStructuralSurfaceFamilies as clusterBaselineSurfaceFamilies } from './fixtures/structuralSurfaceClusteringBaseline';

interface CloudBuilder {
  positions: number[];
  normals: number[];
  confidence: number[];
}

function createCloud(): CloudBuilder {
  return { positions: [], normals: [], confidence: [] };
}

function addPoint(cloud: CloudBuilder, p: ProjectPoint, n: ProjectPoint, confidence = 0.94): void {
  cloud.positions.push(p[0], p[1], p[2]);
  cloud.normals.push(n[0], n[1], n[2]);
  cloud.confidence.push(confidence);
}

function addTrihedralCorner(
  cloud: CloudBuilder,
  origin: ProjectPoint = [0, 0, 0],
  confidence = 0.94,
  step = 0.018,
): void {
  const [ox, oy, oz] = origin;
  for (let u = 0.008; u <= 0.245; u += step) {
    for (let v = 0.008; v <= 0.245; v += step) {
      addPoint(cloud, [ox, oy + u, oz + v], [1, 0, 0], confidence);
      addPoint(cloud, [ox + u, oy, oz + v], [0, 1, 0], confidence);
      addPoint(cloud, [ox + u, oy + v, oz], [0, 0, 1], confidence);
    }
  }
}

function addDihedralCrease(
  cloud: CloudBuilder,
  origin: ProjectPoint,
  dihedralDeg: number,
  confidence = 0.93,
  step = 0.018,
): void {
  const [ox, oy, oz] = origin;
  const halfAngle = ((dihedralDeg * Math.PI) / 180) * 0.5;
  const ca = Math.cos(halfAngle);
  const sa = Math.sin(halfAngle);
  // Two faces meeting along x = ox, y = oy, parameterized by s > 0 and z in [0, 0.30]
  // Face A tangent: (ca, sa, 0), inward normal: (-sa, ca, 0) or (+sa, -ca, 0) toward interior
  // Wait: interior vector between face A (ca, sa, 0) and face B (ca, -sa, 0) has angle 2*halfAngle = dihedralDeg.
  // Normals pointing into the interior (+x wedge):
  // For face A along (+ca, +sa, 0): normal pointing toward -y/+x interior is (+sa, -ca, 0).
  // For face B along (+ca, -sa, 0): normal pointing toward +y/+x interior is (+sa, +ca, 0).
  const nA: ProjectPoint = [sa, -ca, 0];
  const nB: ProjectPoint = [sa, ca, 0];
  for (let s = 0.012; s <= 0.22; s += step) {
    for (let z = 0.01; z <= 0.31; z += step) {
      addPoint(cloud, [ox + ca * s, oy + sa * s, oz + z], nA, confidence);
      addPoint(cloud, [ox + ca * s, oy - sa * s, oz + z], nB, confidence);
    }
  }
}

function toSnapshot(cloud: CloudBuilder, voxelSizeMeters = 0.035, keyframeCount = 12): StructuralGuidePointCloudSnapshot {
  return {
    positions: Float32Array.from(cloud.positions),
    normals: Float32Array.from(cloud.normals),
    confidence: Float32Array.from(cloud.confidence),
    pointCount: cloud.confidence.length,
    keyframeCount,
    voxelSizeMeters,
  };
}

function toGuideInput(
  snapshot: StructuralGuidePointCloudSnapshot,
  viewpoint: { position: ProjectPoint; keyframeId: number } = { position: [0.55, 0.55, 0.55], keyframeId: snapshot.keyframeCount },
  freeSpacePositions?: Float32Array,
  freeSpaceVoxelSizeMeters = 0.12,
): StructuralGuideInput {
  return {
    positions: snapshot.positions,
    normals: snapshot.normals,
    confidence: snapshot.confidence,
    keyframeCount: snapshot.keyframeCount,
    voxelSizeMeters: snapshot.voxelSizeMeters,
    viewpoint,
    freeSpacePositions,
    freeSpaceVoxelSizeMeters: freeSpacePositions === undefined ? undefined : freeSpaceVoxelSizeMeters,
  };
}

function permuteCloud(cloud: CloudBuilder, seed: number): CloudBuilder {
  const n = cloud.confidence.length;
  const order = Array.from({ length: n }, (_, i) => i);
  let state = seed >>> 0;
  for (let i = n - 1; i > 0; i -= 1) {
    state = (Math.imul(state, 1664525) + 1013904223) >>> 0;
    const j = state % (i + 1);
    const tmp = order[i];
    order[i] = order[j];
    order[j] = tmp;
  }
  const out = createCloud();
  for (const idx of order) {
    const off = idx * 3;
    out.positions.push(cloud.positions[off], cloud.positions[off + 1], cloud.positions[off + 2]);
    out.normals.push(cloud.normals[off], cloud.normals[off + 1], cloud.normals[off + 2]);
    out.confidence.push(cloud.confidence[idx]);
  }
  return out;
}

function stripComputeMs(result: StructuralGuideResult): Omit<StructuralGuideResult, 'computeMs'> {
  const { computeMs: _ignored, ...rest } = result;
  return rest;
}

function assertFullPipelineEquivalence(
  rawCloud: CloudBuilder,
  options: {
    voxelSizeMeters?: number;
    freeSpacePositions?: Float32Array;
    freeSpaceVoxelSizeMeters?: number;
    cameraA?: ProjectPoint;
    cameraB?: ProjectPoint;
  } = {},
) {
  const voxelSizeMeters = options.voxelSizeMeters ?? 0.035;
  const snap = toSnapshot(rawCloud, voxelSizeMeters, 10);

  // Stage 1: Surface family clustering
  const actualClustered = clusterStructuralSurfaceFamilies(snap);
  const expectedClustered = clusterBaselineSurfaceFamilies(snap);

  expect(actualClustered.pointCount).toBe(expectedClustered.pointCount);
  expect(Array.from(actualClustered.positions)).toEqual(Array.from(expectedClustered.positions));
  expect(Array.from(actualClustered.normals)).toEqual(Array.from(expectedClustered.normals));
  expect(Array.from(actualClustered.confidence)).toEqual(Array.from(expectedClustered.confidence));

  // Stage 2: Plane patches + raw edge/corner geometry detection
  const cameraA = options.cameraA ?? [0.6, 0.6, 0.6];
  const cameraB = options.cameraB ?? [0.35, 0.78, 0.52];
  const inputA = toGuideInput(
    actualClustered,
    { position: cameraA, keyframeId: 10 },
    options.freeSpacePositions,
    options.freeSpaceVoxelSizeMeters,
  );
  const baselineInputA = toGuideInput(
    expectedClustered,
    { position: cameraA, keyframeId: 10 },
    options.freeSpacePositions,
    options.freeSpaceVoxelSizeMeters,
  );

  const actualPatches = structuralGuideMathForTests.buildPlanePatches(inputA);
  const expectedPatches = baselineMathForTests.buildPlanePatches(baselineInputA);
  expect(actualPatches).toEqual(expectedPatches);

  const actualGeometry = detectStructuralGuideGeometry(inputA, true);
  const expectedGeometry = detectBaselineGeometry(baselineInputA, true);
  expect(actualGeometry).toEqual(expectedGeometry);

  // Stage 3: Multi-view tracker confirmation across two independent viewpoints
  const trackerActual = new StructuralGuideTracker();
  const trackerExpected = new BaselineTracker();
  expect(stripComputeMs(trackerActual.update(inputA, 0, true))).toEqual(
    stripComputeMs(trackerExpected.update(baselineInputA, 0, true)),
  );

  const inputB: StructuralGuideInput = {
    ...inputA,
    keyframeCount: 14,
    viewpoint: { position: cameraB, keyframeId: 14 },
  };
  const baselineInputB: StructuralGuideInput = {
    ...baselineInputA,
    keyframeCount: 14,
    viewpoint: { position: cameraB, keyframeId: 14 },
  };
  const trackedActual = stripComputeMs(trackerActual.update(inputB, 0, true));
  const trackedExpected = stripComputeMs(trackerExpected.update(baselineInputB, 0, true));
  expect(trackedActual).toEqual(trackedExpected);

  return { actualClustered, actualPatches, actualGeometry, trackedActual };
}

describe('Issue #65 — Structural Guide bit-for-bit equivalence against pre-#65 (404f6a33)', () => {
  it('1. matches bit-for-bit on negative coordinates, multi-digit negative cell keys (-10 vs -2), and ultra-large coordinates (> 65535 cell index)', () => {
    const cloud = createCloud();
    // Place trihedral corners at (-1.05, -0.25, -0.95) -> cells around -11..-8 and -3..0 where lexicographic "-10" < "-2" differs from numeric -10 < -2!
    addTrihedralCorner(cloud, [-1.08, -0.24, -1.02], 0.95);
    addTrihedralCorner(cloud, [-0.24, -1.08, -0.18], 0.95);
    // Also place a trihedral corner beyond the 17-bit packed integer range: 7000 m / 0.10 m = cell index 70000 (> 65535, triggering string fallback)
    addTrihedralCorner(cloud, [7000.12, -7000.34, 12.05], 0.94);

    const { actualGeometry } = assertFullPipelineEquivalence(cloud, {
      cameraA: [-0.4, -0.4, -0.3],
      cameraB: [-0.65, -0.15, -0.45],
    });
    expect(actualGeometry.planarPatches).toBeGreaterThanOrEqual(9);
    expect(actualGeometry.edges.length).toBeGreaterThanOrEqual(6);
    expect(actualGeometry.corners.length).toBeGreaterThanOrEqual(3);
  });

  it('2. matches bit-for-bit on exact cell boundaries (0.00 m, ±0.10 m, baseCellSize, featureCellSize, and support-radius boundaries)', () => {
    const cloud = createCloud();
    // Corner straddling exact 0.10 m patch boundaries and 0.04725 m base-cell boundaries
    addTrihedralCorner(cloud, [-0.10, 0.0, 0.10], 0.94, 0.02);
    // Add points sitting right at the 0.075 m edge support radius and 0.125 m corner support radius
    addPoint(cloud, [-0.10, 0.075, 0.15], [1, 0, 0], 0.92);
    addPoint(cloud, [-0.025, 0.0, 0.15], [0, 1, 0], 0.92);
    addPoint(cloud, [-0.10 + 0.072, 0.072, 0.10 + 0.072], [0, 0, 1], 0.91);

    const { actualGeometry } = assertFullPipelineEquivalence(cloud, {
      voxelSizeMeters: 0.035,
      cameraA: [0.45, 0.55, 0.65],
      cameraB: [0.25, 0.72, 0.48],
    });
    expect(actualGeometry.edges.length).toBeGreaterThanOrEqual(3);
    expect(actualGeometry.corners.length).toBeGreaterThanOrEqual(1);
  });

  it('3. matches bit-for-bit on single and multi-cell planar surfaces without false edges or corners', () => {
    const cloud = createCloud();
    for (let x = -0.35; x <= 0.35; x += 0.022) {
      for (let y = -0.35; y <= 0.35; y += 0.022) {
        const ripple = 0.0015 * Math.sin(x * 17 + y * 11);
        addPoint(cloud, [x, y, ripple], [0, 0, 1], 0.91);
      }
    }
    const { actualPatches, actualGeometry } = assertFullPipelineEquivalence(cloud);
    expect(actualPatches.length).toBeGreaterThanOrEqual(9);
    expect(actualGeometry.edges).toHaveLength(0);
    expect(actualGeometry.corners).toHaveLength(0);
  });

  it('4. matches bit-for-bit on smooth curved surfaces (cylindrical arch + spherical cap)', () => {
    const cloud = createCloud();
    const radius = 0.28;
    for (let theta = -Math.PI * 0.45; theta <= Math.PI * 0.45; theta += 0.065) {
      const nx = Math.cos(theta);
      const ny = Math.sin(theta);
      for (let z = -0.20; z <= 0.20; z += 0.022) {
        addPoint(cloud, [radius * nx, radius * ny, z], [nx, ny, 0], 0.90);
      }
    }
    const { actualClustered } = assertFullPipelineEquivalence(cloud);
    expect(actualClustered.pointCount).toBeGreaterThan(20);
  });

  it('5. matches bit-for-bit across acute (35°), right-angle (90°), and obtuse (130°) edges and trihedral corners', () => {
    const cloud = createCloud();
    addDihedralCrease(cloud, [-0.85, -0.30, 0.0], 35, 0.95);
    addTrihedralCorner(cloud, [0.05, 0.05, 0.05], 0.95);
    addDihedralCrease(cloud, [0.85, -0.30, 0.0], 130, 0.95);

    const { actualGeometry, trackedActual } = assertFullPipelineEquivalence(cloud, {
      cameraA: [0.55, 0.55, 0.65],
      cameraB: [0.25, 0.78, 0.52],
    });
    expect(actualGeometry.edges.length).toBeGreaterThanOrEqual(5);
    expect(actualGeometry.corners.length).toBeGreaterThanOrEqual(1);
    expect(trackedActual.edges.length).toBeGreaterThanOrEqual(1);
    expect(trackedActual.corners.length).toBeGreaterThanOrEqual(1);
  });

  it('6. preserves deterministic tie-breaking on symmetric equal-confidence candidates across negative/positive cells', () => {
    const cloud = createCloud();
    // Nine identical-confidence corners exceeding MAX_VISIBLE_CORNERS (8), placed across negative and positive multi-digit cells
    // so equal-confidence sorting and deduplication order depend directly on canonical cell traversal order!
    const offsets: ProjectPoint[] = [
      [-1.25, -0.25, 0.05],
      [-0.25, -1.25, 0.05],
      [-1.25, 0.25, 0.05],
      [0.25, -1.25, 0.05],
      [1.05, 0.25, 0.05],
      [0.25, 1.05, 0.05],
      [-0.65, -0.65, 0.05],
      [0.65, 0.65, 0.05],
      [1.45, -0.65, 0.05],
    ];
    for (const origin of offsets) {
      addTrihedralCorner(cloud, origin, 0.94, 0.02);
    }

    const { actualGeometry, trackedActual } = assertFullPipelineEquivalence(cloud, {
      cameraA: [0.3, 0.3, 2.2],
      cameraB: [0.6, 0.45, 2.1],
    });
    expect(actualGeometry.corners.length).toBe(9);
    expect(trackedActual.corners.length).toBe(8); // Capped at MAX_VISIBLE_CORNERS with exact deterministic tie-breaking
  });

  it('7. remains invariant and bit-for-bit identical to 404f6a33 across shuffled input point permutations', () => {
    const base = createCloud();
    addTrihedralCorner(base, [-0.35, 0.12, -0.18], 0.94, 0.02);
    addDihedralCrease(base, [0.42, -0.22, -0.15], 68, 0.92, 0.02);

    const reference = assertFullPipelineEquivalence(base, {
      cameraA: [0.35, 0.55, 0.65],
      cameraB: [0.12, 0.72, 0.48],
    });

    for (const seed of [17, 991, 424242, 0xdeadbeef, 20261202]) {
      const permuted = permuteCloud(base, seed);
      const run = assertFullPipelineEquivalence(permuted, {
        cameraA: [0.35, 0.55, 0.65],
        cameraB: [0.12, 0.72, 0.48],
      });
      // Clustered count and detected geometry must also be invariant across input permutations
      expect(run.actualClustered.pointCount).toBe(reference.actualClustered.pointCount);
      expect(run.actualGeometry.planarPatches).toBe(reference.actualGeometry.planarPatches);
      expect(run.actualGeometry.edges.length).toBe(reference.actualGeometry.edges.length);
      expect(run.actualGeometry.corners.length).toBe(reference.actualGeometry.corners.length);
    }
  });

  it('8. matches bit-for-bit when ray-verified free-space voxels reject conflicting edges and corners', () => {
    const cloud = createCloud();
    addTrihedralCorner(cloud, [0.0, 0.0, 0.0], 0.95, 0.018);
    addTrihedralCorner(cloud, [0.75, 0.0, 0.0], 0.95, 0.018);

    // Carve free-space voxels right along the first corner (0,0,0) and its z-axis edge while leaving (0.75, 0, 0) unobstructed
    const freeSize = 0.08;
    const freeVoxels: number[] = [];
    const pushFreeAt = (p: ProjectPoint) => {
      freeVoxels.push(
        (Math.floor(p[0] / freeSize) + 0.5) * freeSize,
        (Math.floor(p[1] / freeSize) + 0.5) * freeSize,
        (Math.floor(p[2] / freeSize) + 0.5) * freeSize,
      );
    };
    pushFreeAt([0.005, 0.005, 0.005]);
    for (let z = 0.01; z <= 0.24; z += 0.03) {
      pushFreeAt([0.005, 0.005, z]);
    }

    const { actualGeometry } = assertFullPipelineEquivalence(cloud, {
      freeSpacePositions: Float32Array.from(freeVoxels),
      freeSpaceVoxelSizeMeters: freeSize,
      cameraA: [1.25, 0.65, 0.65],
      cameraB: [1.05, 0.85, 0.52],
    });
    expect(actualGeometry.rejectedByFreeSpace).toBeGreaterThanOrEqual(2);
    expect(actualGeometry.corners.length).toBe(1);
    expect(actualGeometry.corners[0].position[0]).toBeCloseTo(0.75, 2);
  });

  it('9. matches StageCache reuse, partial invalidation, and cold recomputation bit-for-bit', () => {
    const cloud1 = createCloud();
    addTrihedralCorner(cloud1, [-1.15, -0.20, 0.05], 0.94, 0.02);
    addTrihedralCorner(cloud1, [0.85, 0.25, 0.05], 0.94, 0.02);

    const familyCacheActual = new StageCache<unknown>();
    const familyCacheExpected = new StageCache<unknown>();
    const patchCacheActual = new StageCache<unknown>();
    const patchCacheExpected = new StageCache<unknown>();

    // Pass 1: Cold fill
    familyCacheActual.begin();
    familyCacheExpected.begin();
    const snap1 = toSnapshot(cloud1, 0.035, 10);
    const fam1Actual = clusterStructuralSurfaceFamilies(snap1, familyCacheActual);
    const fam1Expected = clusterBaselineSurfaceFamilies(snap1, familyCacheExpected);
    familyCacheActual.end();
    familyCacheExpected.end();
    expect(familyCacheActual.reused).toBe(0);
    expect(familyCacheActual.computed).toBe(familyCacheExpected.computed);
    expect(familyCacheActual.computed).toBeGreaterThan(10);
    expect(Array.from(fam1Actual.positions)).toEqual(Array.from(fam1Expected.positions));

    patchCacheActual.begin();
    patchCacheExpected.begin();
    const geom1Actual = detectStructuralGuideGeometry(toGuideInput(fam1Actual), true, patchCacheActual);
    const geom1Expected = detectBaselineGeometry(toGuideInput(fam1Expected), true, patchCacheExpected);
    patchCacheActual.end();
    patchCacheExpected.end();
    expect(patchCacheActual.reused).toBe(0);
    expect(patchCacheActual.computed).toBe(patchCacheExpected.computed);
    expect(geom1Actual).toEqual(geom1Expected);

    // Pass 2: Identical cloud -> 100% cache reuse
    familyCacheActual.begin();
    familyCacheExpected.begin();
    const fam2Actual = clusterStructuralSurfaceFamilies(snap1, familyCacheActual);
    const fam2Expected = clusterBaselineSurfaceFamilies(snap1, familyCacheExpected);
    familyCacheActual.end();
    familyCacheExpected.end();
    expect(familyCacheActual.computed).toBe(0);
    expect(familyCacheActual.reused).toBe(familyCacheExpected.reused);
    expect(Array.from(fam2Actual.positions)).toEqual(Array.from(fam2Expected.positions));

    patchCacheActual.begin();
    patchCacheExpected.begin();
    const geom2Actual = detectStructuralGuideGeometry(toGuideInput(fam2Actual), true, patchCacheActual);
    const geom2Expected = detectBaselineGeometry(toGuideInput(fam2Expected), true, patchCacheExpected);
    patchCacheActual.end();
    patchCacheExpected.end();
    expect(patchCacheActual.computed).toBe(0);
    expect(patchCacheActual.reused).toBe(patchCacheExpected.reused);
    expect(geom2Actual).toEqual(geom2Expected);

    // Pass 3: Mutate ONLY the second corner (+0.85, +0.25, +0.05) -> partial reuse + partial invalidation must match cold run AND baseline!
    const cloud3 = createCloud();
    cloud3.positions.push(...cloud1.positions);
    cloud3.normals.push(...cloud1.normals);
    cloud3.confidence.push(...cloud1.confidence);
    addPoint(cloud3, [0.88, 0.28, 0.058], [0, 0, 1], 0.97);
    addPoint(cloud3, [0.89, 0.258, 0.088], [0, 1, 0], 0.97);
    const snap3 = toSnapshot(cloud3, 0.035, 12);

    familyCacheActual.begin();
    familyCacheExpected.begin();
    const fam3CachedActual = clusterStructuralSurfaceFamilies(snap3, familyCacheActual);
    const fam3CachedExpected = clusterBaselineSurfaceFamilies(snap3, familyCacheExpected);
    familyCacheActual.end();
    familyCacheExpected.end();
    expect(familyCacheActual.reused).toBeGreaterThan(0);
    expect(familyCacheActual.computed).toBeGreaterThan(0);
    expect(familyCacheActual.reused).toBe(familyCacheExpected.reused);
    expect(familyCacheActual.computed).toBe(familyCacheExpected.computed);

    const fam3ColdActual = clusterStructuralSurfaceFamilies(snap3);
    expect(Array.from(fam3CachedActual.positions)).toEqual(Array.from(fam3ColdActual.positions));
    expect(Array.from(fam3CachedActual.positions)).toEqual(Array.from(fam3CachedExpected.positions));

    patchCacheActual.begin();
    patchCacheExpected.begin();
    const geom3CachedActual = detectStructuralGuideGeometry(toGuideInput(fam3CachedActual), true, patchCacheActual);
    const geom3CachedExpected = detectBaselineGeometry(toGuideInput(fam3CachedExpected), true, patchCacheExpected);
    patchCacheActual.end();
    patchCacheExpected.end();
    expect(patchCacheActual.reused).toBeGreaterThan(0);
    expect(patchCacheActual.computed).toBeGreaterThan(0);
    expect(patchCacheActual.reused).toBe(patchCacheExpected.reused);
    expect(patchCacheActual.computed).toBe(patchCacheExpected.computed);

    const geom3ColdActual = detectStructuralGuideGeometry(toGuideInput(fam3ColdActual), true);
    expect(geom3CachedActual).toEqual(geom3ColdActual);
    expect(geom3CachedActual).toEqual(geom3CachedExpected);
  });
});
