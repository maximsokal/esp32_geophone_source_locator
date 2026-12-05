import { readFileSync } from 'node:fs';
import { resolve } from 'node:path';
import { describe, expect, it } from 'vitest';
import { buildTsdfRequestArgs } from '../../src/components/ScanPointCloudViewport';
import { buildDirectionalTsdfMesh } from '../../src/xr/directionalTsdf';
import { deepInFreeAir } from '../../src/xr/finalSurfaceNets';
import { fineOccupancyVoxelSizeMeters } from '../../src/xr/occupancyScales';
import { decodeScanArtifact } from '../../src/xr/scanArtifact';
import { registerAndMergeScanContinuation } from '../../src/xr/scanContinuation';
import { sampleMesh, shareNear, topologyMetrics, unsupportedShare } from '../support/meshMetrics';

/* Issue #45, run 2026-12-05_234829 (MESH-MERGE-234829-02): the production TSDF reconstruction of A alone and of A+B, judged against regions that only A or
   only B measured. The mesh of the merged scan must cover B's own region (it was missing entirely) and must not weaken A's. */
const DIR = resolve(__dirname, '../fixtures/phone-lab-2026-12-05-234829');
const read = (name: string) => new Uint8Array(readFileSync(resolve(DIR, name)));
const evidence = JSON.parse(new TextDecoder().decode(read('seed.json'))) as {
  seed: { yaw: number; tx: number; ty: number; tz: number };
  tagCorrespondences: { tagId: number; a: [number, number, number]; b: [number, number, number]; sigmaMm: number }[];
};
const A = decodeScanArtifact(read('scan-a.bin'));
const B = decodeScanArtifact(read('b.bin'));
const broken = decodeScanArtifact(read('merged-broken.bin'));
const merged = (() => {
  const r = registerAndMergeScanContinuation(A, B, undefined, evidence.seed, evidence.tagCorrespondences);
  if (!r.ok) throw new Error(r.reason);
  return r.snapshot;
})();

const mesh = (snapshot: typeof A) => buildDirectionalTsdfMesh(buildTsdfRequestArgs(snapshot));

/** B's certified samples in A's frame, rotated by hand (independent of the production transform). */
function bInA(): Float32Array {
  const { yaw, tx, ty, tz } = evidence.seed, c = Math.cos(yaw), s = Math.sin(yaw);
  const out = new Float32Array(B.tsdfPointCount * 3);
  for (let i = 0; i < B.tsdfPointCount; i += 1) {
    const x = B.tsdfPositions[i * 3], y = B.tsdfPositions[i * 3 + 1], z = B.tsdfPositions[i * 3 + 2];
    out.set([c * x - s * y + tx, s * x + c * y + ty, z + tz], i * 3);
  }
  return out;
}
/** Samples of `points` that have no point of `other` within `radius`. */
function onlyIn(points: Float32Array, other: Float32Array, radius: number): Float32Array {
  const keep: number[] = [];
  for (let i = 0; i < points.length; i += 3) {
    if (shareNear(points.slice(i, i + 3), other, radius) === 0) keep.push(points[i], points[i + 1], points[i + 2]);
  }
  return new Float32Array(keep);
}

const RADIUS = 0.06;
const uniqueB = onlyIn(bInA(), A.tsdfPositions.slice(0, A.tsdfPointCount * 3), 0.15);
const uniqueA = onlyIn(A.tsdfPositions.slice(0, A.tsdfPointCount * 3), bInA(), 0.15);
const meshA = mesh(A), meshAB = mesh(merged), meshBroken = mesh(broken);
const near = (m: { trianglePositions: Float32Array }, points: Float32Array) => shareNear(points, sampleMesh(m.trianglePositions, 'dense'), RADIUS);

describe('MESH-MERGE-234829-02: the reconstruction of the merged scan covers both A and B', () => {
  it('has regions that only A and only B measured, so the comparison is meaningful', () => {
    expect(uniqueA.length / 3).toBeGreaterThan(30);
    expect(uniqueB.length / 3).toBeGreaterThan(300);
  });

  it('reproduces the defect on the broken artifact: its mesh barely reaches B\'s own region', () => {
    expect(near(meshBroken, uniqueB)).toBeLessThan(0.3);
  });

  it('A alone does not cover B\'s own region; A+B does, and keeps A\'s', () => {
    expect(near(meshA, uniqueB)).toBeLessThan(0.3);
    expect(near(meshAB, uniqueB), 'B region in merged mesh').toBeGreaterThanOrEqual(0.8);
    expect(near(meshAB, uniqueA), 'A region in merged mesh').toBeGreaterThanOrEqual(near(meshA, uniqueA) - 0.05);
    expect(meshAB.triangleCount).toBeGreaterThan(meshA.triangleCount * 1.5);
  });

  it('draws nothing unmeasured, and no face centre of the mesh lies in certified free air', () => {
    const measured = new Float32Array([...A.positions.slice(0, A.pointCount * 3), ...bInA(), ...A.tsdfPositions.slice(0, A.tsdfPointCount * 3)]);
    expect(unsupportedShare(meshAB.trianglePositions, measured, 0.12)).toBeLessThan(0.15);
    /* Actual guarantee: the centroid of every triangle is tested with the production predicate deepInFreeAir (its fine FREE cell and the six neighbours all
       certified free). It says nothing about triangle interiors, edges or corners, and a surface graze of a single FREE cell is not counted. */
    const soup = meshAB.trianglePositions, inFreeAir = deepInFreeAir(merged.freeAirPositions, fineOccupancyVoxelSizeMeters(merged));
    let centresInFreeAir = 0;
    for (let o = 0; o + 8 < soup.length; o += 9) {
      if (inFreeAir([0, 1, 2].map((k) => (soup[o + k] + soup[o + 3 + k] + soup[o + 6 + k]) / 3))) centresInFreeAir += 1;
    }
    expect(centresInFreeAir).toBe(0);
  });

  it('is a valid mesh: no non-manifold edges, no degenerate triangles, no stale A-only result', () => {
    const topology = topologyMetrics(meshAB.trianglePositions);
    expect(topology.nonManifoldEdges).toBe(0);
    expect(topology.degenerateTriangles).toBe(0);
    expect(meshAB.trianglePositions.every(Number.isFinite)).toBe(true);
    expect(meshAB.triangleCount).not.toBe(meshA.triangleCount);
  });
});

describe('MESH-MERGE-234829-02: measured coverage (reported)', () => {
  it('prints the actual coverage figures', () => {
    const figures = {
      uniqueA: uniqueA.length / 3, uniqueB: uniqueB.length / 3,
      triangles: { A: meshA.triangleCount, merged: meshAB.triangleCount, broken: meshBroken.triangleCount },
      coverageOfB: { A: near(meshA, uniqueB), merged: near(meshAB, uniqueB), broken: near(meshBroken, uniqueB) },
      coverageOfA: { A: near(meshA, uniqueA), merged: near(meshAB, uniqueA), broken: near(meshBroken, uniqueA) },
    };
    console.log('COVERAGE', JSON.stringify(figures));
    expect(figures.coverageOfB.merged).toBeGreaterThan(figures.coverageOfB.broken);
  });
});
