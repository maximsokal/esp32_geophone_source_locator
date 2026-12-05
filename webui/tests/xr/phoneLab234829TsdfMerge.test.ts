import { createHash } from 'node:crypto';
import { readFileSync } from 'node:fs';
import { resolve } from 'node:path';
import { describe, expect, it } from 'vitest';
import { decodeScanArtifact } from '../../src/xr/scanArtifact';
import { registerAndMergeScanContinuation } from '../../src/xr/scanContinuation';

/* Issue #45, physical run 2026-12-05_234829 (MESH-MERGE-234829-01): Continue merged, but the reconstructed mesh held only the first scan,
   because the extension's TSDF evidence was dropped whenever the transform (yaw 36.77 deg) did not map the voxel lattice onto itself.
   The artifacts are the REAL bytes of that run. The oracle below is independent of the production transform code. */
const DIR = resolve(__dirname, '../fixtures/phone-lab-2026-12-05-234829');
const read = (name: string) => new Uint8Array(readFileSync(resolve(DIR, name)));
const sha = (bytes: Uint8Array) => createHash('sha256').update(bytes).digest('hex');
const evidence = JSON.parse(new TextDecoder().decode(read('seed.json'))) as {
  seed: { yaw: number; tx: number; ty: number; tz: number };
  tagCorrespondences: { tagId: number; a: [number, number, number]; b: [number, number, number]; sigmaMm: number }[];
};
const base = decodeScanArtifact(read('scan-a.bin'));
const extension = decodeScanArtifact(read('b.bin'));
const brokenMerged = decodeScanArtifact(read('merged-broken.bin'));
const merge = () => registerAndMergeScanContinuation(base, extension, undefined, evidence.seed, evidence.tagCorrespondences);

/** Spatial hash for nearest-sample queries within one cell radius. */
class PointGrid {
  private readonly cells = new Map<string, number[]>();
  constructor(private readonly positions: Float32Array, private readonly cell: number) {
    for (let i = 0; i < positions.length / 3; i += 1) {
      const key = this.key(positions[i * 3], positions[i * 3 + 1], positions[i * 3 + 2]);
      const bucket = this.cells.get(key);
      if (bucket === undefined) this.cells.set(key, [i]); else bucket.push(i);
    }
  }
  private key(x: number, y: number, z: number): string { return `${Math.floor(x / this.cell)},${Math.floor(y / this.cell)},${Math.floor(z / this.cell)}`; }
  nearestIndex(x: number, y: number, z: number, radius: number): number {
    const cx = Math.floor(x / this.cell), cy = Math.floor(y / this.cell), cz = Math.floor(z / this.cell);
    let best = -1, bestDistance = radius;
    for (let dx = -1; dx <= 1; dx += 1) for (let dy = -1; dy <= 1; dy += 1) for (let dz = -1; dz <= 1; dz += 1) {
      for (const index of this.cells.get(`${cx + dx},${cy + dy},${cz + dz}`) ?? []) {
        const d = Math.hypot(this.positions[index * 3] - x, this.positions[index * 3 + 1] - y, this.positions[index * 3 + 2] - z);
        if (d <= bestDistance) { best = index; bestDistance = d; }
      }
    }
    return best;
  }
}

/** Independent oracle: B's certified TSDF samples in A's frame, rotated by hand about the vertical axis. */
function oracleExtension() {
  const { yaw, tx, ty, tz } = evidence.seed, c = Math.cos(yaw), s = Math.sin(yaw);
  const positions: number[] = [], normals: number[] = [];
  for (let i = 0; i < extension.tsdfPointCount; i += 1) {
    const [x, y, z] = [extension.tsdfPositions[i * 3], extension.tsdfPositions[i * 3 + 1], extension.tsdfPositions[i * 3 + 2]];
    const [nx, ny, nz] = [extension.tsdfNormals[i * 3], extension.tsdfNormals[i * 3 + 1], extension.tsdfNormals[i * 3 + 2]];
    positions.push(c * x - s * y + tx, s * x + c * y + ty, z + tz);
    normals.push(c * nx - s * ny, s * nx + c * ny, nz);
  }
  return { positions: new Float32Array(positions), normals: new Float32Array(normals) };
}

describe('MESH-MERGE-234829-01: the extension TSDF evidence survives a Continue with a non-lattice transform', () => {
  it('uses exactly the logged artifacts', () => {
    expect(sha(read('scan-a.bin'))).toBe('6cecfb61bb8152ec4cf760fc1e59c77c3059b654c353bf8eb349d5bb657c298b');
    expect(sha(read('b.bin'))).toBe('ff17ee3d83c3dd506082f7a4941810ba6fd7e812fb6f308a0888254f7e576016');
    expect(sha(read('merged-broken.bin'))).toBe('3d4e413736387695554e6ccf321f85942fbcba8352e55efe20a62ba4b003c690');
    expect([base.pointCount, base.tsdfPointCount, extension.pointCount, extension.tsdfPointCount]).toEqual([822, 507, 3087, 2071]);
    expect(brokenMerged.tsdfPointCount).toBe(473);
  });

  it('the transform is not grid-preserving, and the merge still carries the extension\'s certified TSDF samples', () => {
    const result = merge();
    expect(result.ok, result.ok ? '' : result.reason).toBe(true);
    if (!result.ok) return;
    const merged = result.snapshot;
    expect(Math.abs(result.extensionToBase.yaw / (Math.PI / 2) - Math.round(result.extensionToBase.yaw / (Math.PI / 2)))).toBeGreaterThan(0.1);
    // the broken output kept 473 samples (A only, deduplicated); A + B must be far above that
    expect(merged.tsdfPointCount).toBeGreaterThan(base.tsdfPointCount + 500);
    expect(merged.tsdfPointCount).toBeLessThanOrEqual(base.tsdfPointCount + extension.tsdfPointCount);
    // arrays stay parallel and finite
    for (const array of [merged.tsdfConfidence, merged.tsdfResidualMeters, merged.tsdfNormalConfidence, merged.tsdfCoverageConfidence, merged.tsdfCoverageReady]) {
      expect(array.length).toBe(merged.tsdfPointCount);
    }
    expect(merged.tsdfPositions.length).toBe(merged.tsdfPointCount * 3);
    expect(merged.tsdfPositions.every(Number.isFinite)).toBe(true);
    expect(merged.tsdfNormals.every(Number.isFinite)).toBe(true);
  });

  it('every B sample appears at its independently transformed position with its transformed normal; A is kept; nothing is invented', () => {
    const result = merge();
    if (!result.ok) throw new Error(result.reason);
    const merged = result.snapshot;
    const tolerance = base.voxelSizeMeters * Math.sqrt(3);
    const mergedGrid = new PointGrid(merged.tsdfPositions, tolerance);
    const nearest = (grid: PointGrid, positions: Float32Array, i: number) => grid.nearestIndex(positions[i * 3], positions[i * 3 + 1], positions[i * 3 + 2], tolerance);
    // B -> merged
    const oracle = oracleExtension();
    let bFound = 0, bNormalOk = 0;
    for (let i = 0; i < extension.tsdfPointCount; i += 1) {
      const hit = nearest(mergedGrid, oracle.positions, i);
      if (hit < 0) continue;
      bFound += 1;
      const dot = oracle.normals[i * 3] * merged.tsdfNormals[hit * 3] + oracle.normals[i * 3 + 1] * merged.tsdfNormals[hit * 3 + 1] + oracle.normals[i * 3 + 2] * merged.tsdfNormals[hit * 3 + 2];
      if (dot > 0.7) bNormalOk += 1;
    }
    expect(bFound / extension.tsdfPointCount, 'B represented').toBeGreaterThanOrEqual(0.98);
    expect(bNormalOk / extension.tsdfPointCount, 'B normals transformed with the points').toBeGreaterThanOrEqual(0.85);
    // A -> merged
    let aFound = 0;
    for (let i = 0; i < base.tsdfPointCount; i += 1) if (nearest(mergedGrid, base.tsdfPositions, i) >= 0) aFound += 1;
    expect(aFound / base.tsdfPointCount, 'A kept').toBeGreaterThanOrEqual(0.98);
    // merged -> (A or oracle B): no fabricated geometry
    const aGrid = new PointGrid(base.tsdfPositions, tolerance), bGrid = new PointGrid(oracle.positions, tolerance);
    let invented = 0;
    for (let i = 0; i < merged.tsdfPointCount; i += 1) {
      if (nearest(aGrid, merged.tsdfPositions, i) < 0 && nearest(bGrid, merged.tsdfPositions, i) < 0) invented += 1;
    }
    expect(invented).toBe(0);
  });

  it('the overlap is deduplicated: one atomic sample per destination voxel', () => {
    const result = merge();
    if (!result.ok) throw new Error(result.reason);
    const merged = result.snapshot, voxel = merged.voxelSizeMeters;
    const keys = new Set<string>();
    for (let i = 0; i < merged.tsdfPointCount; i += 1) {
      keys.add([0, 1, 2].map((a) => Math.floor(merged.tsdfPositions[i * 3 + a] / voxel)).join(':'));
    }
    expect(keys.size).toBe(merged.tsdfPointCount);
  });
});
