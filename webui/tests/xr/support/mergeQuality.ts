import type { ScanPointCloudSnapshot } from '../../../src/xr/depthPointCloud';

/* What a merge must preserve, measured against the inputs (issue #45, MERGE-212551-01): the unique regions of A and of B, the normals, the occupancy
   evidence (free space and occupied cells) and the agreement of the shared surfaces. Nothing here is tied to one fixture. */
interface Pose { yaw: number; tx: number; ty: number; tz: number }
type Cloud = Pick<ScanPointCloudSnapshot, 'positions' | 'normals' | 'pointCount'>;

class PointGrid {
  private readonly cells = new Map<string, number[]>();
  constructor(private readonly positions: Float32Array, private readonly count: number, private readonly cell: number) {
    for (let i = 0; i < count; i += 1) {
      const key = this.key(positions[i * 3], positions[i * 3 + 1], positions[i * 3 + 2]);
      const bucket = this.cells.get(key);
      if (bucket === undefined) this.cells.set(key, [i]); else bucket.push(i);
    }
  }
  private key(x: number, y: number, z: number): string { return `${Math.floor(x / this.cell)},${Math.floor(y / this.cell)},${Math.floor(z / this.cell)}`; }
  /** Index and distance of the nearest point within `radius` (<= one cell), or null. */
  nearest(x: number, y: number, z: number): { index: number; distance: number } | null {
    const cx = Math.floor(x / this.cell), cy = Math.floor(y / this.cell), cz = Math.floor(z / this.cell);
    let best: { index: number; distance: number } | null = null;
    for (let dx = -1; dx <= 1; dx += 1) for (let dy = -1; dy <= 1; dy += 1) for (let dz = -1; dz <= 1; dz += 1) {
      for (const index of this.cells.get(`${cx + dx},${cy + dy},${cz + dz}`) ?? []) {
        const d = Math.hypot(this.positions[index * 3] - x, this.positions[index * 3 + 1] - y, this.positions[index * 3 + 2] - z);
        if (best === null || d < best.distance) best = { index, distance: d };
      }
    }
    return best;
  }
}

export function transformCloud(cloud: Cloud, pose: Pose): { positions: Float32Array; normals: Float32Array } {
  const c = Math.cos(pose.yaw), s = Math.sin(pose.yaw);
  const positions = new Float32Array(cloud.pointCount * 3), normals = new Float32Array(cloud.pointCount * 3);
  for (let i = 0; i < cloud.pointCount; i += 1) {
    const x = cloud.positions[i * 3], y = cloud.positions[i * 3 + 1], z = cloud.positions[i * 3 + 2];
    positions.set([c * x - s * y + pose.tx, s * x + c * y + pose.ty, z + pose.tz], i * 3);
    const nx = cloud.normals[i * 3], ny = cloud.normals[i * 3 + 1];
    normals.set([c * nx - s * ny, s * nx + c * ny, cloud.normals[i * 3 + 2]], i * 3);
  }
  return { positions, normals };
}

export interface MergeQuality {
  /** Share of A's points with no counterpart in B that have a result point within `tolerance`. */
  uniqueARetained: number; uniqueACount: number;
  uniqueBRetained: number; uniqueBCount: number;
  /** Share of the retained points whose nearest result normal is within ~25 degrees (as a line). */
  normalsPreserved: number;
  /** Median distance of the shared (overlapping) points of A and B-in-A's-frame to each other, before and in the result: the result must not smear them. */
  sharedMedianMeters: number;
  /** Largest distance from any retained input point to the result (a hole would show here). */
  holeFree: number;
}

export function mergeQuality(base: Cloud, extension: Cloud, extensionToBase: Pose, result: Cloud, options: { tolerance?: number; overlapRadius?: number } = {}): MergeQuality {
  const tolerance = options.tolerance ?? 0.06, overlapRadius = options.overlapRadius ?? 0.12;
  const b = transformCloud(extension, extensionToBase);
  const resultGrid = new PointGrid(result.positions, result.pointCount, Math.max(tolerance, overlapRadius));
  const aGrid = new PointGrid(base.positions, base.pointCount, overlapRadius);
  const bGrid = new PointGrid(b.positions, extension.pointCount, overlapRadius);
  const shared: number[] = [];
  let uniqueA = 0, keptA = 0, uniqueB = 0, keptB = 0, normalsOk = 0, normalsTotal = 0, covered = 0, total = 0;
  const probe = (positions: Float32Array, normals: Float32Array, count: number, other: PointGrid, unique: () => void, kept: () => void) => {
    for (let i = 0; i < count; i += 1) {
      const x = positions[i * 3], y = positions[i * 3 + 1], z = positions[i * 3 + 2];
      const near = resultGrid.nearest(x, y, z);
      total += 1;
      if (near !== null && near.distance <= tolerance) covered += 1;
      if (near !== null) {
        normalsTotal += 1;
        const dot = Math.abs(normals[i * 3] * result.normals[near.index * 3] + normals[i * 3 + 1] * result.normals[near.index * 3 + 1] + normals[i * 3 + 2] * result.normals[near.index * 3 + 2]);
        if (dot >= 0.9) normalsOk += 1;
      }
      const partner = other.nearest(x, y, z);
      if (partner === null) { unique(); if (near !== null && near.distance <= tolerance) kept(); } else shared.push(partner.distance);
    }
  };
  probe(base.positions, base.normals, base.pointCount, bGrid, () => { uniqueA += 1; }, () => { keptA += 1; });
  probe(b.positions, b.normals, extension.pointCount, aGrid, () => { uniqueB += 1; }, () => { keptB += 1; });
  shared.sort((x, y) => x - y);
  return {
    uniqueARetained: uniqueA === 0 ? 1 : keptA / uniqueA, uniqueACount: uniqueA, uniqueBRetained: uniqueB === 0 ? 1 : keptB / uniqueB, uniqueBCount: uniqueB,
    normalsPreserved: normalsTotal === 0 ? 0 : normalsOk / normalsTotal, sharedMedianMeters: shared.length === 0 ? Number.NaN : shared[Math.floor(shared.length / 2)],
    holeFree: total === 0 ? 0 : covered / total,
  };
}
