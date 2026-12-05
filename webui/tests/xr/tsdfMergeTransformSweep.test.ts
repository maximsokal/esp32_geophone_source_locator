import { readFileSync } from 'node:fs';
import { resolve } from 'node:path';
import { describe, expect, it } from 'vitest';
import { decodeScanArtifact } from '../../src/xr/scanArtifact';
import { mergeTsdf, preservesGrids, type RigidTransform } from '../../src/xr/scanContinuation';

/* MESH-MERGE-234829-04: the TSDF merge for arbitrary rigid transforms. Real A and B of run 234829; the oracle rotates by hand. */
const DIR = resolve(__dirname, '../fixtures/phone-lab-2026-12-05-234829');
const A = decodeScanArtifact(new Uint8Array(readFileSync(resolve(DIR, 'scan-a.bin'))));
const B = decodeScanArtifact(new Uint8Array(readFileSync(resolve(DIR, 'b.bin'))));

const rotate = (yaw: number, x: number, y: number): [number, number] => [Math.cos(yaw) * x - Math.sin(yaw) * y, Math.sin(yaw) * x + Math.cos(yaw) * y];
const key = (x: number, y: number, z: number, v: number) => `${Math.floor(x / v)}:${Math.floor(y / v)}:${Math.floor(z / v)}`;

/** Voxels (destination lattice) that the oracle says B's samples occupy, with the first normal found there. */
function oracleVoxels(t: RigidTransform, source = B) {
  const out = new Map<string, [number, number, number]>();
  for (let i = 0; i < source.tsdfPointCount; i += 1) {
    const [x, y] = rotate(t.yaw, source.tsdfPositions[i * 3], source.tsdfPositions[i * 3 + 1]);
    const [nx, ny] = rotate(t.yaw, source.tsdfNormals[i * 3], source.tsdfNormals[i * 3 + 1]);
    out.set(key(x + t.tx, y + t.ty, source.tsdfPositions[i * 3 + 2] + t.tz, A.voxelSizeMeters), [nx, ny, source.tsdfNormals[i * 3 + 2]]);
  }
  return out;
}
const voxelsOf = (m: { tsdfPositions: Float32Array; tsdfPointCount: number }) => {
  const set = new Set<string>();
  for (let i = 0; i < m.tsdfPointCount; i += 1) set.add(key(m.tsdfPositions[i * 3], m.tsdfPositions[i * 3 + 1], m.tsdfPositions[i * 3 + 2], A.voxelSizeMeters));
  return set;
};
const deg = (d: number) => d * Math.PI / 180;

describe('TSDF merge is independent of the voxel lattice: every certified extension voxel survives', () => {
  const yaws = [0, 15, 36.77, 45, 60, 90, 135, 180, -20, -90, -137.5, 270];
  const translations: [number, number, number][] = [[0, 0, 0], [0.04, -0.08, 0.04], [-0.6694996080782487, -0.1358242143841762, 0.04755149695905891], [0.013, 0.027, -0.019], [3.3, -2.1, 0.5]];
  for (const yaw of yaws) for (const [tx, ty, tz] of translations) {
    it(`yaw ${yaw} deg, shift (${tx}, ${ty}, ${tz})`, () => {
      const t = { yaw: deg(yaw), tx, ty, tz };
      const merged = mergeTsdf(A, B, t);
      const have = voxelsOf(merged);
      const want = oracleVoxels(t);
      // the oracle's destination voxels of B are all present (a voxel shared with A is still one sample, not two); float32 round-off may move a point across a voxel face
      let present = 0;
      for (const k of want.keys()) if (have.has(k)) present += 1;
      expect(present / want.size).toBeGreaterThanOrEqual(0.995);
      // A's voxels all remain
      const a = voxelsOf(A);
      let aPresent = 0;
      for (const k of a) if (have.has(k)) aPresent += 1;
      expect(aPresent / a.size).toBe(1);
      // one atomic sample per voxel, nothing fabricated
      expect(have.size).toBe(merged.tsdfPointCount);
      expect(merged.stats.admittedBase + merged.stats.admittedExtension).toBe(merged.tsdfPointCount);
      expect(merged.stats.gridPreserving).toBe(preservesGrids(A, t, B));
      for (const k of have) expect(a.has(k) || want.has(k) || [...neighbours(k)].some((n) => want.has(n)), k).toBe(true);
      // normals are rotated with the points: where only B owns a voxel, its normal is the oracle's
      let compared = 0, aligned = 0;
      for (let i = 0; i < merged.tsdfPointCount; i += 1) {
        const k = key(merged.tsdfPositions[i * 3], merged.tsdfPositions[i * 3 + 1], merged.tsdfPositions[i * 3 + 2], A.voxelSizeMeters);
        const n = want.get(k);
        if (n === undefined || a.has(k)) continue;
        compared += 1;
        if (n[0] * merged.tsdfNormals[i * 3] + n[1] * merged.tsdfNormals[i * 3 + 1] + n[2] * merged.tsdfNormals[i * 3 + 2] > 0.98) aligned += 1;
      }
      if (compared > 0) expect(aligned / compared).toBeGreaterThanOrEqual(0.97);
    });
  }

  it('is deterministic and keeps the grid-preserving result of a quarter turn on lattice shifts identical to the old behaviour (all samples carried)', () => {
    const t = { yaw: Math.PI / 2, tx: 0.36, ty: -0.72, tz: 0.36 };
    expect(preservesGrids(A, t, B)).toBe(true);
    const one = mergeTsdf(A, B, t), two = mergeTsdf(A, B, t);
    expect(Array.from(one.tsdfPositions)).toEqual(Array.from(two.tsdfPositions));
    expect(one.stats.gridReason).toBeNull();
    expect(one.stats.admittedExtension).toBeGreaterThan(1000);
  });

  it('repeated Continue merges accumulate: C merged onto (A+B) keeps A and B', () => {
    const first = mergeTsdf(A, B, { yaw: deg(36.77), tx: -0.67, ty: -0.14, tz: 0.05 });
    const base2 = { ...A, ...first };
    const second = mergeTsdf(base2, B, { yaw: deg(-61.3), tx: 1.2, ty: 0.37, tz: -0.02 });
    const have = voxelsOf(second);
    for (const k of voxelsOf(first)) expect(have.has(k)).toBe(true);
    expect(second.tsdfPointCount).toBeGreaterThan(first.tsdfPointCount);
  });

  it('a sparser extension (different acquisition density) and a disjoint qualified region both survive', () => {
    const keep: number[] = [];
    for (let i = 0; i < B.tsdfPointCount; i += 3) keep.push(i);
    const sparse = { ...B, tsdfPointCount: keep.length,
      tsdfPositions: Float32Array.from(keep.flatMap((i) => [B.tsdfPositions[i * 3], B.tsdfPositions[i * 3 + 1], B.tsdfPositions[i * 3 + 2]])),
      tsdfNormals: Float32Array.from(keep.flatMap((i) => [B.tsdfNormals[i * 3], B.tsdfNormals[i * 3 + 1], B.tsdfNormals[i * 3 + 2]])),
      tsdfConfidence: Float32Array.from(keep.map((i) => B.tsdfConfidence[i])), tsdfResidualMeters: Float32Array.from(keep.map((i) => B.tsdfResidualMeters[i])),
      tsdfNormalConfidence: Float32Array.from(keep.map((i) => B.tsdfNormalConfidence[i])), tsdfCoverageConfidence: Float32Array.from(keep.map((i) => B.tsdfCoverageConfidence[i])),
      tsdfCoverageReady: Uint8Array.from(keep.map((i) => B.tsdfCoverageReady[i])) };
    const t = { yaw: deg(23), tx: 20, ty: -15, tz: 0.3 };       // far from A: no overlap at all
    const merged = mergeTsdf(A, sparse, t);
    expect(merged.stats.admittedBase).toBe(voxelsOf(A).size);
    expect(merged.tsdfPointCount).toBeGreaterThan(voxelsOf(A).size + sparse.tsdfPointCount * 0.9);
  });
});

function* neighbours(k: string): Generator<string> {
  const [x, y, z] = k.split(':').map(Number);
  for (let dx = -1; dx <= 1; dx += 1) for (let dy = -1; dy <= 1; dy += 1) for (let dz = -1; dz <= 1; dz += 1) yield `${x + dx}:${y + dy}:${z + dz}`;
}
