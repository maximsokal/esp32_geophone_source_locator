import { existsSync, mkdirSync, readdirSync, readFileSync, writeFileSync } from 'node:fs';
import { resolve } from 'node:path';
import { describe, expect, it } from 'vitest';

import { decodeScanArtifact } from '../../src/xr/scanArtifact';
import { fineOccupancyVoxelSizeMeters } from '../../src/xr/occupancyScales';
import { RESTORE_MAX_GAP_CELLS } from '../../src/xr/occupancyGapRestoration';
import {
  buildSessionOccupancyArtifact, corroboratedOccupiedPositions, decodeOccupancySolverArtifact,
} from '../../src/xr/occupancySolverArtifact';

/*
 * ACCEPTANCE OF THE SOLVER OCCUPANCY (Issue #43, gaps in continuous surfaces) on the five saved phone scans, through the same function the app calls when it
 * saves a session. Run with `npm run test:real-scan`; like the other real-scan replays it FAILS, never skips, when an original is missing. The scans are
 * private rooms, so nothing derived from them is committed. The counts go to .test-build/real-scan/occupancy-gaps.json.
 *
 * It checks what must never happen on real data. It is no proof that a restored cell is really surface: only a look at the room can say that.
 */
const SCANS = [
  ['2026-11-26_231509', 443963],
  ['2026-11-28_184250', 357487],
  ['2026-11-28_201052', 374143],
  ['2026-11-29_105215', 155059],
  ['2026-11-29_122936', 433322],
] as const;

const REPO = resolve(__dirname, '../../..');
const OUT = resolve(REPO, '.test-build/real-scan');

function scanBytes(run: string, bytes: number): Uint8Array {
  const directory = resolve(REPO, 'logs/phone-lab', run, 'saves');
  const name = existsSync(directory) ? readdirSync(directory).find((entry) => entry.endsWith(`_scan_${bytes}.bin`)) : undefined;
  if (name === undefined) throw new Error(`OCCUPANCY ACCEPTANCE CANNOT RUN: the scan of ${bytes} bytes is missing in ${directory}. This is a failure, not a skip.`);
  return new Uint8Array(readFileSync(resolve(directory, name)));
}

/** Cell keys of xyz positions on the grid of the artifact. */
function cellsOfPositions(positions: Float32Array, size: number, length = positions.length): Set<string> {
  const cells = new Set<string>();
  for (let o = 0; o + 2 < length; o += 3) cells.add([0, 1, 2].map((a) => Math.floor(positions[o + a] / size)).join(','));
  return cells;
}

function cellsOfIndices(indices: Int16Array): Set<string> {
  const cells = new Set<string>();
  for (let o = 0; o + 2 < indices.length; o += 3) cells.add(`${indices[o]},${indices[o + 1]},${indices[o + 2]}`);
  return cells;
}

const outside = (cells: Set<string>, allowed: Set<string>): string[] => [...cells].filter((cell) => !allowed.has(cell));
const shared = (cells: Set<string>, other: Set<string>): string[] => [...cells].filter((cell) => other.has(cell));

function largestTouchingGroup(cells: Set<string>): number {
  const left = new Set(cells);
  let largest = 0;
  for (const first of cells) {
    if (!left.delete(first)) continue;
    const group = [first];
    for (let i = 0; i < group.length; i += 1) {
      const [x, y, z] = group[i].split(',').map(Number);
      for (let a = -1; a <= 1; a += 1) for (let b = -1; b <= 1; b += 1) for (let c = -1; c <= 1; c += 1) {
        const next = `${x + a},${y + b},${z + c}`;
        if (left.delete(next)) group.push(next);
      }
    }
    largest = Math.max(largest, group.length);
  }
  return largest;
}

describe('SOLVER OCCUPANCY ACCEPTANCE on the five saved phone scans (private, local, mandatory)', () => {
  const table: Record<string, unknown> = {};

  it.each(SCANS)('run %s: adds no free air, calls no measured surface free, and keeps restored cells apart from measured ones', (run, bytes) => {
    const raw = scanBytes(run, bytes);
    const scan = decodeScanArtifact(raw);
    const size = fineOccupancyVoxelSizeMeters(scan);
    const started = performance.now();
    const decoded = decodeOccupancySolverArtifact(buildSessionOccupancyArtifact(scan, raw, 1));
    const buildMs = Math.round(performance.now() - started);

    const free = cellsOfIndices(decoded.free), occupied = cellsOfIndices(decoded.occupied), restored = cellsOfIndices(decoded.restored);
    const sourceFree = cellsOfPositions(scan.freeAirPositions, size);
    const surface = cellsOfPositions(scan.positions, size, scan.pointCount * 3);
    const measuredInside = new Set([...surface, ...cellsOfPositions(scan.tentativePositions ?? new Float32Array(0), size),
      ...cellsOfPositions(scan.occupiedSurfacePositions, size)]);
    const measuredOccupied = cellsOfPositions(corroboratedOccupiedPositions(scan).positions, size);
    const largest = largestTouchingGroup(restored);
    table[run] = {
      voxelM: decoded.header.voxel_size_m, sourceFree: sourceFree.size, sentFree: free.size, freeWithSurfaceWithdrawn: shared(sourceFree, surface).length,
      sentOccupied: occupied.size, restored: restored.size, largestTouchingRestoredGroup: largest, buildMs,
    };
    mkdirSync(OUT, { recursive: true });
    writeFileSync(resolve(OUT, 'occupancy-gaps.json'), JSON.stringify(table, null, 2));

    expect(decoded.header.voxel_size_m, 'the artifact is on the phone grid').toBeCloseTo(size, 9);
    expect(outside(free, sourceFree), 'no new free cell').toEqual([]);
    expect(shared(free, surface), 'no free cell holds a stable measured point').toEqual([]);
    expect(outside(sourceFree, new Set([...free, ...surface])), 'free air is withdrawn only where a stable point is').toEqual([]);
    expect(occupied, 'measured occupied cells are exactly those of the corroboration rule').toEqual(measuredOccupied);
    expect(shared(restored, new Set([...free, ...occupied]))).toEqual([]);
    expect(outside(restored, measuredInside), 'nothing is restored where nothing was measured').toEqual([]);
    expect(shared(restored, sourceFree).filter((cell) => !surface.has(cell)), 'a free cell without a stable point is never restored').toEqual([]);
    expect(largest, 'no restored patch grows past the approved gap').toBeLessThanOrEqual(RESTORE_MAX_GAP_CELLS);
  });
});
