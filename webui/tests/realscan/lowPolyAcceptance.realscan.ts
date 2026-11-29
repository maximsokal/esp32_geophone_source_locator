import { existsSync, mkdirSync, readdirSync, readFileSync, writeFileSync } from 'node:fs';
import { resolve } from 'node:path';
import { describe, expect, it } from 'vitest';

import { buildTsdfRequestArgs } from '../../src/components/ScanPointCloudViewport';
import { buildDirectionalTsdfMesh, measureSelfIntersections } from '../../src/xr/directionalTsdf';
import { buildFinalSurfaceNetsMesh, deepInFreeAir } from '../../src/xr/finalSurfaceNets';
import { analyzeMeshTopology } from '../../src/xr/meshRefine';
import { fineOccupancyVoxelSizeMeters } from '../../src/xr/occupancyScales';
import { decodeScanArtifact } from '../../src/xr/scanArtifact';

/*
 * ACCEPTANCE OF THE LOW-POLY FINAL MESH (Issue #43, owner decision of 2026-11-29), on the four saved phone scans, against the full TSDF built from the same
 * request the app builds. Run with `npm run test:real-scan`. Like the other real-scan replay it FAILS, never skips, when an original is missing; the scans
 * are private rooms, so nothing derived from them is committed. The table goes to .test-build/real-scan/low-poly.json.
 *
 * Distances are measured from samples spread over the triangle areas about 3 cm apart, so that large and small triangles are judged alike. "P95" and
 * "farthest" are distances to the nearest stable measured point, not an error against the true surface.
 */
/** Certified points within 8 cm of the mesh: the low-poly mesh may cover at most this much less than the full TSDF (0.1 percentage point). */
const COVERAGE_TOLERANCE = 0.001;
const COVERAGE_RADIUS_METERS = 0.08;
const FARTHEST_FROM_MEASUREMENT_METERS = 0.11;
/** At least this many times fewer triangles than the full TSDF. */
const MIN_TRIANGLE_REDUCTION = 5;

const SCANS = [
  ['2026-11-26_231509', 443963],
  ['2026-11-28_184250', 357487],
  ['2026-11-28_201052', 374143],
  ['2026-11-29_105215', 155059],
] as const;

const REPO = resolve(__dirname, '../../..');
const OUT = resolve(REPO, '.test-build/real-scan');

function loadScan(run: string, bytes: number): ReturnType<typeof decodeScanArtifact> {
  const directory = resolve(REPO, 'logs/phone-lab', run, 'saves');
  const name = existsSync(directory) ? readdirSync(directory).find((entry) => entry.endsWith(`_scan_${bytes}.bin`)) : undefined;
  if (name === undefined) throw new Error(`LOW-POLY ACCEPTANCE CANNOT RUN: the scan of ${bytes} bytes is missing in ${directory}. This is a failure, not a skip.`);
  return decodeScanArtifact(new Uint8Array(readFileSync(resolve(directory, name))));
}

function nearestWithin(points: ArrayLike<number>, count: number, cell: number): (point: readonly number[], radius: number) => number | null {
  const buckets = new Map<string, number[]>();
  const keyOf = (x: number, y: number, z: number): string => `${Math.floor(x / cell)},${Math.floor(y / cell)},${Math.floor(z / cell)}`;
  for (let i = 0; i < count; i += 1) {
    const key = keyOf(points[i * 3], points[i * 3 + 1], points[i * 3 + 2]);
    const bucket = buckets.get(key);
    if (bucket === undefined) buckets.set(key, [i]); else bucket.push(i);
  }
  return (point, radius) => {
    const reach = Math.ceil(radius / cell);
    let best = radius * radius;
    let found = false;
    for (let a = -reach; a <= reach; a += 1) for (let b = -reach; b <= reach; b += 1) for (let c = -reach; c <= reach; c += 1) {
      for (const i of buckets.get(keyOf(point[0] + a * cell, point[1] + b * cell, point[2] + c * cell)) ?? []) {
        const squared = (points[i * 3] - point[0]) ** 2 + (points[i * 3 + 1] - point[1]) ** 2 + (points[i * 3 + 2] - point[2]) ** 2;
        if (squared <= best) { best = squared; found = true; }
      }
    }
    return found ? Math.sqrt(best) : null;
  };
}

function judge(soup: Float32Array, scan: ReturnType<typeof decodeScanArtifact>) {
  const toStable = nearestWithin(scan.positions, scan.pointCount, 0.12);
  const inFreeAir = deepInFreeAir(scan.freeAirPositions, fineOccupancyVoxelSizeMeters(scan));
  const samples: number[] = [];
  const distances: Array<[number, number]> = [];
  let area = 0, farthest = 0, faceCentresInFreeAir = 0;
  for (let o = 0; o + 8 < soup.length; o += 9) {
    const a = [soup[o], soup[o + 1], soup[o + 2]], b = [soup[o + 3], soup[o + 4], soup[o + 5]], c = [soup[o + 6], soup[o + 7], soup[o + 8]];
    const e = b.map((value, k) => value - a[k]), f = c.map((value, k) => value - a[k]);
    const size = Math.hypot(e[1] * f[2] - e[2] * f[1], e[2] * f[0] - e[0] * f[2], e[0] * f[1] - e[1] * f[0]) / 2;
    if (!(size > 1e-12)) continue;
    if (inFreeAir([0, 1, 2].map((k) => (a[k] + b[k] + c[k]) / 3))) faceCentresInFreeAir += 1;
    const longest = Math.max(Math.hypot(...e), Math.hypot(...f), Math.hypot(c[0] - b[0], c[1] - b[1], c[2] - b[2]));
    const steps = Math.max(1, Math.ceil(longest / 0.03));
    const inside: number[][] = [];
    for (let u = 0; u < steps; u += 1) for (let v = 0; v < steps - u; v += 1) {
      inside.push([0, 1, 2].map((k) => a[k] + e[k] * (u + 1 / 3) / steps + f[k] * (v + 1 / 3) / steps));
      if (v < steps - u - 1) inside.push([0, 1, 2].map((k) => a[k] + e[k] * (u + 2 / 3) / steps + f[k] * (v + 2 / 3) / steps));
    }
    area += size;
    for (const point of inside) {
      const distance = toStable(point, 0.3) ?? 0.3;
      distances.push([distance, size / inside.length]);
      farthest = Math.max(farthest, distance);
      samples.push(...point);
    }
    samples.push(...a, ...b, ...c);
  }
  distances.sort((x, y) => x[0] - y[0]);
  let seen = 0, p95 = 0;
  for (const [distance, share] of distances) { seen += share; p95 = distance; if (seen >= 0.95 * area) break; }
  const toMesh = nearestWithin(samples, samples.length / 3, 0.1);
  let covered = 0;
  for (let i = 0; i < scan.tsdfPointCount; i += 1) {
    if (toMesh([scan.tsdfPositions[i * 3], scan.tsdfPositions[i * 3 + 1], scan.tsdfPositions[i * 3 + 2]], COVERAGE_RADIUS_METERS) !== null) covered += 1;
  }
  const topology = analyzeMeshTopology(soup, 1e-5);
  return {
    triangles: soup.length / 9, p95, farthest, faceCentresInFreeAir, coverage: covered / scan.tsdfPointCount,
    nonManifoldEdges: topology.nonManifoldEdges, orientationConflicts: topology.orientationConflicts,
    selfIntersections: measureSelfIntersections(soup, 0.05).intersectingPairCount,
  };
}

describe('LOW-POLY ACCEPTANCE on the four saved phone scans (private, local, mandatory)', () => {
  const table: Record<string, unknown> = {};

  it.each(SCANS)('run %s: no less accurate or complete than the full TSDF, sound, and at least five times lighter', async (run, bytes) => {
    const scan = loadScan(run, bytes);
    const reference = judge(buildDirectionalTsdfMesh(buildTsdfRequestArgs(scan as never) as never).trianglePositions, scan);
    const built = await buildFinalSurfaceNetsMesh(buildTsdfRequestArgs(scan as never) as never);
    const mesh = judge(built.trianglePositions, scan);
    table[run] = { tsdf: reference, lowPoly: { ...mesh, buildMs: Math.round(built.computeMs) } };
    mkdirSync(OUT, { recursive: true });
    writeFileSync(resolve(OUT, 'low-poly.json'), JSON.stringify(table, null, 2));

    expect(built.simplifierUnavailable).toBeUndefined();
    expect(mesh.coverage, 'coverage').toBeGreaterThanOrEqual(reference.coverage - COVERAGE_TOLERANCE);
    expect(mesh.p95, 'P95 distance to the nearest measured point').toBeLessThanOrEqual(reference.p95);
    expect(mesh.farthest, 'nothing drawn away from every measurement').toBeLessThanOrEqual(FARTHEST_FROM_MEASUREMENT_METERS);
    expect(mesh.faceCentresInFreeAir, 'no face deep in free air').toBe(0);
    expect(mesh.nonManifoldEdges).toBe(0);
    expect(mesh.orientationConflicts).toBe(0);
    expect(mesh.selfIntersections).toBe(0);
    expect(mesh.triangles * MIN_TRIANGLE_REDUCTION).toBeLessThanOrEqual(reference.triangles);
  });
});
