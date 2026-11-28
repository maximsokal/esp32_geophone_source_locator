import { describe, expect, it } from 'vitest';

import type { StructuralGuidePointCloudSnapshot } from '../../src/xr/depthPointCloudV2';
import { StructuralGuidePipeline } from '../../src/xr/structuralGuidePipeline';
import { prepareStructuralGuideReadiness } from '../../src/xr/structuralGuideReadiness';
import { MESH_MIN_POINTS } from '../../src/xr/surfaceComponents';

function flatMeasuredGrid(size = 10, spacing = 0.04): StructuralGuidePointCloudSnapshot {
  const positions: number[] = [];
  const normals: number[] = [];
  const confidence: number[] = [];
  for (let y = 0; y < size; y += 1) {
    for (let x = 0; x < size; x += 1) {
      positions.push(x * spacing, y * spacing, 0);
      normals.push(0, 0, 1);
      confidence.push(0.94);
    }
  }
  return {
    positions: Float32Array.from(positions),
    normals: Float32Array.from(normals),
    confidence: Float32Array.from(confidence),
    pointCount: confidence.length,
    keyframeCount: 8,
    voxelSizeMeters: 0.04,
  };
}

/* two flat patches sampled every 5 cm with 9 cm between their edges: apart under the fixed link radius, within the radius that 5 cm spacing gives */
function twoPatches(): StructuralGuidePointCloudSnapshot {
  const positions: number[] = [];
  const normals: number[] = [];
  const confidence: number[] = [];
  for (const [side, edge] of [[0, -0.045], [1, 0.045]] as const) {
    for (let column = 0; column < 10; column += 1) {
      for (let row = -4; row <= 4; row += 1) {
        positions.push(edge + (side === 0 ? -0.05 : 0.05) * column, row * 0.05, 0.001);
        normals.push(0, 0, 1);
        confidence.push(0.94);
      }
    }
  }
  return {
    positions: Float32Array.from(positions), normals: Float32Array.from(normals), confidence: Float32Array.from(confidence),
    pointCount: confidence.length, keyframeCount: 8, voxelSizeMeters: 0.04,
  };
}

/** the gap between them, seen as empty air: the centres of 2 cm FREE voxels, as the scan reports them */
function gapFreeAir(): Float32Array {
  const free: number[] = [];
  for (let i = -2; i <= 1; i += 1) {
    for (let j = -15; j < 15; j += 1) {
      for (let k = -3; k <= 2; k += 1) free.push((i + 0.5) * 0.02, (j + 0.5) * 0.02, (k + 0.5) * 0.02);
    }
  }
  return Float32Array.from(free);
}

const liveMeshComponentPoints = (freeSpacePositions?: Float32Array): number => {
  const raw = twoPatches();
  const { result } = new StructuralGuidePipeline().analyze({
    type: 'analyze', requestId: 1, epoch: 0, positions: raw.positions, normals: raw.normals, confidence: raw.confidence,
    keyframeCount: raw.keyframeCount, voxelSizeMeters: raw.voxelSizeMeters, freeSpacePositions, freeSpaceVoxelSizeMeters: 0.02,
  });
  return result.surfaceReadiness.bestMeshComponent!.pointCount;
};

describe('separate structural and mesh readiness preparation', () => {
  it('the live mesh branch does not link surfaces through the FREE air the worker was sent', () => {
    const joined = liveMeshComponentPoints();
    const apart = liveMeshComponentPoints(gapFreeAir());
    expect(joined).toBeGreaterThan(twoPatches().pointCount * 0.75);
    expect(apart).toBeLessThanOrEqual(twoPatches().pointCount / 2);
  });

  it('uses family-clustered certified surfels for S and unclustered certified physical surfels for M', () => {
    const raw = flatMeasuredGrid();
    const prepared = prepareStructuralGuideReadiness(raw);

    expect(prepared.rawPointCount).toBe(100);
    expect(prepared.meshSurface.pointCount).toBeGreaterThanOrEqual(MESH_MIN_POINTS);
    expect(prepared.clusteredSurface.pointCount).toBeLessThan(prepared.meshSurface.pointCount);
    expect(prepared.structuralSurface.pointCount).toBeLessThanOrEqual(prepared.clusteredSurface.pointCount);

    expect(prepared.surfaceReadiness.bestMeshComponent).not.toBeNull();
    expect(prepared.surfaceReadiness.bestMeshComponent!.meshEligible).toBe(true);
    expect(prepared.surfaceReadiness.bestMeshComponent!.pointCount).toBe(prepared.meshSurface.pointCount);

    expect(prepared.surfaceReadiness.structuralComponent).not.toBeNull();
    expect(prepared.surfaceReadiness.structuralComponent!.pointCount).toBeGreaterThan(0);
    expect(prepared.surfaceReadiness.structuralComponent!.pointCount)
      .toBeLessThanOrEqual(prepared.structuralSurface.pointCount);
    expect(prepared.surfaceReadiness.structuralComponent!.pointCount)
      .toBeLessThan(prepared.surfaceReadiness.bestMeshComponent!.pointCount);
  });

  it('does not let the structural family reduction make a physically mesh-ready slab report M below 100%', () => {
    const prepared = prepareStructuralGuideReadiness(flatMeasuredGrid());
    expect(prepared.surfaceReadiness.bestMeshComponent?.meshReadiness).toBe(1);
    expect(prepared.surfaceReadiness.bestMeshComponent?.meshEligible).toBe(true);
  });
});
