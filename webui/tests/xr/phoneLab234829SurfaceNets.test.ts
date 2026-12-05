import { readFileSync } from 'node:fs';
import { resolve } from 'node:path';
import { describe, expect, it } from 'vitest';
import { buildTsdfRequestArgs } from '../../src/components/ScanPointCloudViewport';
import { buildFinalSurfaceNetsMesh, deepInFreeAir } from '../../src/xr/finalSurfaceNets';
import { analyzeMeshTopology } from '../../src/xr/meshRefine';
import { fineOccupancyVoxelSizeMeters } from '../../src/xr/occupancyScales';
import { decodeScanArtifact } from '../../src/xr/scanArtifact';
import { registerAndMergeScanContinuation } from '../../src/xr/scanContinuation';
import { sampleMesh, shareNear, unsupportedShare } from '../support/meshMetrics';

/* Issue #45, run 2026-12-05_234829: the physical run showed the default low-poly mesh (Surface Nets, 10 cm lattice, reconstructionMethodSetting.ts), so this is
   judged through buildFinalSurfaceNetsMesh with the request the viewer builds (buildTsdfRequestArgs): the very function the reconstruction worker runs for
   method 'surface-nets'. A alone, the broken merge of the run and the fixed A+B are measured separately. */
const DIR = resolve(__dirname, '../fixtures/phone-lab-2026-12-05-234829');
const read = (name: string) => new Uint8Array(readFileSync(resolve(DIR, name)));
const evidence = JSON.parse(new TextDecoder().decode(read('seed.json'))) as {
  seed: { yaw: number; tx: number; ty: number; tz: number };
  tagCorrespondences: { tagId: number; a: [number, number, number]; b: [number, number, number]; sigmaMm: number }[];
};
const A = decodeScanArtifact(read('scan-a.bin'));
const B = decodeScanArtifact(read('b.bin'));
const broken = decodeScanArtifact(read('merged-broken.bin'));
const fixed = (() => {
  const r = registerAndMergeScanContinuation(A, B, undefined, evidence.seed, evidence.tagCorrespondences);
  if (!r.ok) throw new Error(r.reason);
  return r.snapshot;
})();

function bInA(): Float32Array {
  const { yaw, tx, ty, tz } = evidence.seed, c = Math.cos(yaw), s = Math.sin(yaw);
  const out = new Float32Array(B.tsdfPointCount * 3);
  for (let i = 0; i < B.tsdfPointCount; i += 1) {
    const x = B.tsdfPositions[i * 3], y = B.tsdfPositions[i * 3 + 1];
    out.set([c * x - s * y + tx, s * x + c * y + ty, B.tsdfPositions[i * 3 + 2] + tz], i * 3);
  }
  return out;
}
const aTsdf = A.tsdfPositions.slice(0, A.tsdfPointCount * 3);
function onlyIn(points: Float32Array, other: Float32Array, radius: number): Float32Array {
  const keep: number[] = [];
  for (let i = 0; i < points.length; i += 3) if (shareNear(points.slice(i, i + 3), other, radius) === 0) keep.push(points[i], points[i + 1], points[i + 2]);
  return new Float32Array(keep);
}
const uniqueB = onlyIn(bInA(), aTsdf, 0.15), uniqueA = onlyIn(aTsdf, bInA(), 0.15);
const RADIUS = 0.06;

async function measure(scan: typeof A) {
  const started = performance.now();
  const mesh = await buildFinalSurfaceNetsMesh(buildTsdfRequestArgs(scan as never) as never);
  const wallMs = performance.now() - started;
  const soup = mesh.trianglePositions;
  const samples = sampleMesh(soup, 'dense');
  const topology = analyzeMeshTopology(soup, 1e-5);
  const inFreeAir = deepInFreeAir(scan.freeAirPositions, fineOccupancyVoxelSizeMeters(scan));
  let faceCentresInFreeAir = 0;
  for (let o = 0; o + 8 < soup.length; o += 9) {
    if (inFreeAir([0, 1, 2].map((k) => (soup[o + k] + soup[o + 3 + k] + soup[o + 6 + k]) / 3))) faceCentresInFreeAir += 1;
  }
  return {
    mesh, soup,
    triangles: mesh.triangleCount, components: topology.components, largestComponentRatio: Number(topology.largestComponentRatio.toFixed(3)),
    nonManifoldEdges: topology.nonManifoldEdges, orientationConflicts: topology.orientationConflicts, degenerate: topology.degenerateTriangles,
    boundaryEdgeLengthMeters: Number(topology.boundaryEdgeLengthMeters.toFixed(2)),
    coverageA: Number(shareNear(uniqueA, samples, RADIUS).toFixed(4)), coverageB: Number(shareNear(uniqueB, samples, RADIUS).toFixed(4)),
    unsupportedShare12cm: Number(unsupportedShare(soup, new Float32Array([...A.positions.slice(0, A.pointCount * 3), ...bInA(), ...aTsdf]), 0.12).toFixed(4)),
    faceCentresInFreeAir, buildMs: Math.round(mesh.computeMs ?? 0), wallMs: Math.round(wallMs),
  };
}

describe('MESH-MERGE-234829-02 (Surface Nets, the setting of the physical run)', () => {
  it('measures A alone, the broken merge and the fixed A+B separately, and the fixed one covers both unique regions', async () => {
    const [a, brokenMeasured, fixedMeasured] = [await measure(A), await measure(broken), await measure(fixed)];
    const report = Object.fromEntries(Object.entries({ A: a, broken: brokenMeasured, fixed: fixedMeasured }).map(([k, { mesh, soup, ...rest }]) => [k, rest]));
    console.log('SURFACE_NETS', JSON.stringify({ uniqueA: uniqueA.length / 3, uniqueB: uniqueB.length / 3, ...report }));
    expect(uniqueB.length / 3).toBeGreaterThan(300);
    expect(a.mesh.reconstructionMethod).toBe('surface-nets');
    // the defect: neither A alone nor the broken merge reaches B's own region
    expect(a.coverageB).toBeLessThan(0.3);
    expect(brokenMeasured.coverageB).toBeLessThan(0.3);
    // the fix: B's own region is drawn, A's is kept
    expect(fixedMeasured.coverageB).toBeGreaterThanOrEqual(0.8);
    expect(fixedMeasured.coverageA).toBeGreaterThanOrEqual(a.coverageA - 0.05);
    expect(fixedMeasured.triangles).toBeGreaterThan(a.triangles * 1.5);
    // valid mesh; nothing drawn away from measurements; no face centre deep in certified free air (exact count, the production predicate)
    for (const m of [a, brokenMeasured, fixedMeasured]) {
      expect(m.nonManifoldEdges).toBe(0);
      expect(m.orientationConflicts).toBe(0);
      expect(m.degenerate / m.triangles, 'degenerate triangles (A alone has 3 as well)').toBeLessThan(0.01);
      expect(m.faceCentresInFreeAir).toBe(0);
      expect(m.soup.every(Number.isFinite)).toBe(true);
    }
    expect(fixedMeasured.unsupportedShare12cm).toBeLessThan(0.15);
  });
});
