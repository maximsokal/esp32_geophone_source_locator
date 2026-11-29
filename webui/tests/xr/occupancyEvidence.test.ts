import { describe, expect, it } from 'vitest';

import {
  enumerateUnknownCandidatePositions,
  SparseOccupancyGrid,
  occupancyMathForTests,
  type OccupancyDepthFrameLike,
  type OccupancyFrameContext,
  type OccupancyViewLike,
} from '../../src/xr/occupancyEvidence';
import { deriveSolverOccupancy } from '../../src/xr/occupancySolverArtifact';
import { DepthPointCloudAccumulator } from '../../src/xr/depthPointCloud';

const projection = new Float32Array([
  1, 0, 0, 0,
  0, 1, 0, 0,
  0, 0, 1, 0,
  0, 0, 0, 1,
]);
const identity = new Float32Array(projection);
const view: OccupancyViewLike = {
  projectionMatrix: projection,
  transform: { matrix: identity },
};

function flatDepth(depthMeters = 1.5): OccupancyDepthFrameLike {
  return {
    width: 160,
    height: 90,
    getDepthInMeters: () => depthMeters,
  };
}

function context(
  keyframeId: number,
  evidenceKeyframe = true,
  cameraProjectPosition: readonly [number, number, number] = [0, 0, 0],
  frameWeight = 1,
): OccupancyFrameContext {
  return {
    keyframeId,
    evidenceKeyframe,
    frameWeight,
    cameraProjectPosition,
    maxDepthMeters: 5,
  };
}

const roomBounds = {
  min: [-1.8, 0, -1.8] as const,
  max: [1.8, 2.2, 1.8] as const,
};

function translatedView(x: number): OccupancyViewLike {
  return {
    projectionMatrix: projection,
    transform: {
      matrix: new Float32Array([
        1, 0, 0, 0,
        0, 1, 0, 0,
        0, 0, 1, 0,
        x, 0, 0, 1,
      ]),
    },
  };
}

describe('occupancy log-odds and ray traversal', () => {
  it('round-trips probabilities through log odds', () => {
    for (const probability of [0.1, 0.3, 0.5, 0.7, 0.95]) {
      const logOdds = occupancyMathForTests.probabilityToLogOdds(probability);
      expect(occupancyMathForTests.logOddsToProbability(logOdds)).toBeCloseTo(probability, 10);
    }
  });

  it('traces a 3D segment without duplicate voxels and includes both ends', () => {
    const keys = occupancyMathForTests.traceSegmentVoxelKeys(
      [0.01, 0.01, 0.01],
      [0.91, 0.73, 0.55],
      0.18,
    );
    expect(keys[0]).toBe('0:0:0');
    expect(keys.at(-1)).toBe('5:4:3');
    expect(new Set(keys).size).toBe(keys.length);
    expect(keys.length).toBeGreaterThan(5);
  });

  it('handles a negative-direction ray deterministically', () => {
    const keys = occupancyMathForTests.traceSegmentVoxelKeys(
      [0.41, 0.41, 0.41],
      [-0.41, -0.23, -0.05],
      0.18,
    );
    expect(keys[0]).toBe('2:2:2');
    expect(keys.at(-1)).toBe('-3:-2:-1');
    expect(new Set(keys).size).toBe(keys.length);
  });
});

describe('OctoMap-style free / occupied / unknown evidence', () => {
  it('keeps snapshot UNKNOWN enumeration on the shared world-origin fine grid policy', () => {
    const bounds = {
      min: [0, 0, 0] as const,
      max: [0.2, 0.2, 0.2] as const,
    };
    const enumerated = enumerateUnknownCandidatePositions(bounds, 0.1, () => true);
    const fromGrid = new SparseOccupancyGrid(0.1).snapshot(bounds);
    const noEnvelope = new SparseOccupancyGrid(0.1).snapshot(null);
    const noCandidates = enumerateUnknownCandidatePositions(null, 0.1, () => {
      throw new Error('No candidate cell should be classified without an envelope.');
    });
    const expected: number[] = [];
    for (let x = 0; x <= 2; x += 1) {
      for (let y = 0; y <= 2; y += 1) {
        for (let z = 0; z <= 2; z += 1) {
          expected.push((x + 0.5) * 0.1, (y + 0.5) * 0.1, (z + 0.5) * 0.1);
        }
      }
    }

    expect(enumerated.occupancyVoxelSizeMeters).toBe(0.1);
    expect(enumerated.unknownCandidateVoxelCount).toBe(27);
    expect(Array.from(enumerated.unknownCandidatePositions)).toEqual(Array.from(Float32Array.from(expected)));
    expect(fromGrid.occupancyVoxelSizeMeters).toBe(enumerated.occupancyVoxelSizeMeters);
    expect(fromGrid.unknownCandidateVoxelCount).toBe(enumerated.unknownCandidateVoxelCount);
    expect(Array.from(fromGrid.unknownCandidatePositions)).toEqual(Array.from(enumerated.unknownCandidatePositions));
    expect(noEnvelope.occupancyVoxelSizeMeters).toBe(0.1);
    expect(noEnvelope.unknownCandidateVoxelCount).toBe(0);
    expect(Array.from(noEnvelope.unknownCandidatePositions)).toEqual([]);
    expect(noCandidates.occupancyVoxelSizeMeters).toBe(noEnvelope.occupancyVoxelSizeMeters);
    expect(noCandidates.unknownCandidateVoxelCount).toBe(noEnvelope.unknownCandidateVoxelCount);
  });

  it('counts the hits of a cell from camera directions at least 8 degrees apart, not the repeated ones', () => {
    /* a wall at x = 0..: the camera looks along -Z from (x, 0, 0); in the project frame the wall is at y = 1.5 */
    const hitViews = (cameraX: readonly number[]) => {
      const grid = new SparseOccupancyGrid();
      cameraX.forEach((x, index) => grid.integrateDepthFrame(flatDepth(), translatedView(x), context(index + 1, true, [x, 0, 0])));
      const snapshot = grid.snapshot(null);
      expect(snapshot.occupiedSurfaceHitViews).toHaveLength(snapshot.occupiedSurfaceVoxelCount);
      expect(snapshot.occupiedSurfaceVoxelCount).toBeGreaterThan(0);
      return Math.max(...snapshot.occupiedSurfaceHitViews!);
    };
    /* the same place eight times: still one direction */
    expect(hitViews([0, 0, 0, 0, 0, 0, 0, 0])).toBe(1);
    /* places 0.6 m apart see a cell 1.5 m away from directions about 20 degrees apart */
    expect(hitViews([0, 0, 0.6, 0.6, -0.6, -0.6])).toBeGreaterThanOrEqual(3);
  });

  it('a continuous floor just above a cell boundary leaves holes; the sent grid withdraws FREE from measured surface and fills only enclosed gaps (issue #43)', () => {
    /* the camera walks 1.2 m above a floor 2 cm over a cell boundary; 3 cm depth noise; no object, no opening */
    const floorZ = 0.02, noise = 0.03;
    const camera = new Float32Array([1.4, 0, 0, 0, 0, 1.9, 0, 0, 0, 0, -1, -1, 0, 0, -0.1, 0]);
    let state = 11;
    const uniform = () => { state = (Math.imul(state, 1664525) + 1013904223) >>> 0; return (state + 0.5) / 4294967296; };
    const gauss = () => Math.sqrt(-2 * Math.log(uniform())) * Math.cos(2 * Math.PI * uniform());
    const grid = new SparseOccupancyGrid();
    for (let step = 0; step < 240; step += 1) {
      const t = step / 240;
      const yaw = 1.2 * Math.sin(t * Math.PI * 6), pitch = -(0.55 + 0.25 * Math.sin(t * Math.PI * 10));
      const at = [1.4 * Math.sin(t * Math.PI * 2), floorZ + 1.2, 1.0 * Math.cos(t * Math.PI * 2)];       /* WebXR: y up */
      const cy = Math.cos(yaw), sy = Math.sin(yaw), cp = Math.cos(pitch), sp = Math.sin(pitch);
      const m = new Float32Array([cy, 0, -sy, 0, sy * sp, cp, cy * sp, 0, sy * cp, -sp, cy * cp, 0, at[0], at[1], at[2], 1]);
      grid.integrateDepthFrame({
        width: 160, height: 90, projectionMatrix: camera, transform: { matrix: m },
        getDepthInMeters: (u: number, v: number) => {
          const vx = (u * 2 - 1) / camera[0], vy = (1 - v * 2) / camera[5];
          const up = m[1] * vx + m[5] * vy - m[9];
          if (up >= -1e-3) return 0;
          const d = (floorZ - at[1]) / up;
          return d > 0 && d < 5 ? d + noise * gauss() : 0;
        },
      }, { projectionMatrix: camera, transform: { matrix: m } }, context(step + 1, true, [at[0], -at[2], at[1]], 0.8));
    }
    const evidence = grid.snapshot(null);
    /* the stable surfels of that floor: a 4 cm grid over the central 2 m x 2 m, which the camera saw many times */
    const surface: number[] = [], normals: number[] = [];
    for (let x = -1.06; x < 1.06; x += 0.04) for (let y = -1.06; y < 1.06; y += 0.04) { surface.push(x, y, floorZ); normals.push(0, 0, 1); }
    const snapshot = {
      ...evidence, positions: new Float32Array(surface), normals: new Float32Array(normals), pointCount: surface.length / 3,
      tentativePositions: new Float32Array(0), occupancyEnvelopeBounds: null, occupancySolverCandidateBelowSurfaceMeters: 0,
    };
    const keys = (positions: Float32Array) => {
      const out = new Set<string>();
      for (let o = 0; o + 2 < positions.length; o += 3) out.add([0, 1, 2].map((a) => Math.floor(positions[o + a] / 0.18)).join(','));
      return out;
    };
    const surfelCells = keys(snapshot.positions);
    const freeOnSurface = [...keys(snapshot.freeAirPositions)].filter((k) => surfelCells.has(k));
    expect(freeOnSurface.length, 'the measured grid calls some cells of the floor itself FREE').toBeGreaterThan(0);
    const derived = deriveSolverOccupancy(snapshot);
    const sentFree = keys(derived.freeAirPositions), sentOccupied = keys(derived.occupiedSurfacePositions), restored = keys(derived.restoredSurfacePositions!);
    const holes = (covered: (k: string) => boolean): number => {
      let count = 0;
      for (let x = -5; x <= 4; x += 1) for (let y = -5; y <= 4; y += 1) if (!covered(`${x},${y},0`) && !covered(`${x},${y},-1`)) count += 1;
      return count;
    };
    expect(holes((k) => keys(evidence.occupiedSurfacePositions).has(k)), 'the measured grid has through holes in a continuous floor').toBeGreaterThan(3);
    expect([...sentFree].filter((k) => surfelCells.has(k)), 'no FREE where surface was measured').toEqual([]);
    for (const k of sentFree) expect(keys(evidence.freeAirPositions).has(k), 'no FREE that was not measured').toBe(true);
    expect(restored.size).toBeGreaterThan(0);
    expect(holes((k) => sentOccupied.has(k) || restored.has(k))).toBeLessThan(holes((k) => sentOccupied.has(k)));
    for (const k of restored) {
      expect(sentOccupied.has(k) || sentFree.has(k)).toBe(false);
      expect(k.endsWith(',0'), 'restored only on the floor layer').toBe(true);
    }
  });

  it('does not let polish frames alter occupancy', () => {
    const grid = new SparseOccupancyGrid();
    const result = grid.integrateDepthFrame(flatDepth(), view, context(1, false));
    expect(result.integrated).toBe(false);
    expect(grid.cellCount).toBe(0);
  });

  it('updates one evidence keyframe only once even if called repeatedly', () => {
    const grid = new SparseOccupancyGrid();
    const first = grid.integrateDepthFrame(flatDepth(), view, context(7));
    const cellsAfterFirst = grid.cellCount;
    const probabilityAfterFirst = grid.probabilityAt([0, 1.5, 0]);

    for (let repeat = 0; repeat < 20; repeat += 1) {
      const repeated = grid.integrateDepthFrame(flatDepth(), view, context(7));
      expect(repeated.integrated).toBe(false);
    }

    expect(first.integrated).toBe(true);
    expect(grid.cellCount).toBe(cellsAfterFirst);
    expect(grid.probabilityAt([0, 1.5, 0])).toBe(probabilityAfterFirst);
  });

  it('keeps a single-view observation uncertain instead of declaring space final', () => {
    const grid = new SparseOccupancyGrid();
    grid.integrateDepthFrame(flatDepth(), view, context(1));
    const snapshot = grid.snapshot(roomBounds);
    expect(snapshot.knownFreeVoxelCount).toBe(0);
    expect(snapshot.occupiedSurfaceVoxelCount).toBe(0);
    expect(snapshot.unknownCandidateVoxelCount).toBeGreaterThan(0);
  });

  it('needs repeated independent keyframes before carving known free air', () => {
    const grid = new SparseOccupancyGrid();
    grid.integrateDepthFrame(flatDepth(), view, context(1));
    grid.integrateDepthFrame(flatDepth(), view, context(2));
    expect(grid.snapshot(roomBounds).knownFreeVoxelCount).toBe(0);

    grid.integrateDepthFrame(flatDepth(), view, context(3));
    const snapshot = grid.snapshot(roomBounds);
    expect(snapshot.knownFreeVoxelCount).toBeGreaterThan(20);
  });

  it('promotes repeatedly measured depth endpoints to occupied surface evidence', () => {
    const grid = new SparseOccupancyGrid();
    grid.integrateDepthFrame(flatDepth(), view, context(1));
    grid.integrateDepthFrame(flatDepth(), view, context(2));
    grid.integrateDepthFrame(flatDepth(), view, context(3));
    const snapshot = grid.snapshot(roomBounds);
    expect(snapshot.occupiedSurfaceVoxelCount).toBeGreaterThan(10);
    expect(snapshot.occupiedSurfacePositions.length).toBeGreaterThan(0);
  });

  it('never ray-carves the unseen volume behind the measured surface', () => {
    const grid = new SparseOccupancyGrid();
    for (let keyframeId = 1; keyframeId <= 8; keyframeId += 1) {
      grid.integrateDepthFrame(flatDepth(), view, context(keyframeId));
    }
    expect(grid.classifyPoint([0, 1.95, 0])).toBe('unknown');
    expect(grid.probabilityAt([0, 1.95, 0])).toBe(0.5);
  });

  it('keeps known-free display voxels in front of the measured boundary', () => {
    const grid = new SparseOccupancyGrid();
    for (let keyframeId = 1; keyframeId <= 6; keyframeId += 1) {
      grid.integrateDepthFrame(flatDepth(), view, context(keyframeId));
    }
    const snapshot = grid.snapshot(roomBounds);
    let maximumFreeDepth = Number.NEGATIVE_INFINITY;
    for (let index = 1; index < snapshot.freeAirPositions.length; index += 3) {
      maximumFreeDepth = Math.max(maximumFreeDepth, snapshot.freeAirPositions[index]);
    }
    expect(maximumFreeDepth).toBeLessThan(1.5);
  });

  it('never labels the same display voxel both free and occupied', () => {
    const grid = new SparseOccupancyGrid();
    for (let keyframeId = 1; keyframeId <= 6; keyframeId += 1) {
      grid.integrateDepthFrame(flatDepth(), view, context(keyframeId));
    }
    const snapshot = grid.snapshot(roomBounds);
    const keys = (positions: Float32Array) => {
      const output = new Set<string>();
      for (let index = 0; index < positions.length; index += 3) {
        output.add(`${positions[index].toFixed(3)}:${positions[index + 1].toFixed(3)}:${positions[index + 2].toFixed(3)}`);
      }
      return output;
    };
    const free = keys(snapshot.freeAirPositions);
    const occupied = keys(snapshot.occupiedSurfacePositions);
    for (const key of occupied) expect(free.has(key)).toBe(false);
  });

  it('rejects depth beyond the configured rescue-scene range', () => {
    const grid = new SparseOccupancyGrid();
    const result = grid.integrateDepthFrame(flatDepth(6.0), view, context(1));
    expect(result.integrated).toBe(true);
    expect(result.sampledRays).toBe(0);
    expect(grid.cellCount).toBe(0);
  });

  it('keeps sparse occupancy memory within its hard cell budget', () => {
    const grid = new SparseOccupancyGrid(0.08, 1000);
    for (let keyframeId = 1; keyframeId <= 30; keyframeId += 1) {
      const translation = keyframeId * 0.23;
      grid.integrateDepthFrame(
        flatDepth(),
        translatedView(translation),
        context(keyframeId, true, [translation, 0, 0]),
      );
      expect(grid.cellCount).toBeLessThanOrEqual(1000);
    }
  });
});

describe('surface reconstruction + occupancy integration', () => {
  it('returns measured surface/free layers without inventing UNKNOWN thickness for a single plane', () => {
    const accumulator = new DepthPointCloudAccumulator();
    const depth = flatDepth();
    const cameras: Array<readonly [number, number, number]> = [
      [0, 0, 0],
      [0.45, 0, 0],
      [-0.45, 0, 0],
      [0.32, 0.20, 0],
    ];

    cameras.forEach((camera, index) => {
      accumulator.sampleDepthFrame(
        depth,
        view,
        {
          keyframeId: index + 1,
          evidenceKeyframe: true,
          frameWeight: 1,
          cameraProjectPosition: camera,
        },
      );
    });

    const snapshot = accumulator.snapshot(cameras.length, cameras.length);
    expect(snapshot.pointCount).toBeGreaterThan(0);
    expect(snapshot.occupancyVoxelSizeMeters).toBeGreaterThan(snapshot.voxelSizeMeters);
    expect(snapshot.knownFreeVoxelCount).toBeGreaterThan(0);
    expect(snapshot.occupiedSurfaceVoxelCount).toBeGreaterThan(0);
    expect(snapshot.unknownCandidateVoxelCount).toBe(0);
  });
});
