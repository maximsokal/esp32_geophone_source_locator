import { readFileSync, writeFileSync } from 'node:fs';
import { resolve } from 'node:path';

import { describe, expect, it } from 'vitest';

import {
  decodeOccupancySolverArtifact,
  encodeOccupancySolverArtifact,
  occupancyCrc32,
  buildSessionOccupancyArtifact,
  coarsenOccupancyForSolver,
  corroboratedOccupiedPositions,
  solverOccupancyDiagnostics,
  deriveSolverOccupancy,
  OCCUPANCY_SOLVER_COARSE_VOXEL_SIZE_METERS,
} from '../../src/xr/occupancySolverArtifact';
import { createProjectFrameRegistration, projectRegistrationSnapshot } from './support/projectFrameRegistration';

/*
 * MAX-162: the compact occupancy artifact is produced here and parsed on the
 * ESP32 by components/scan_occupancy. The golden vector below is shared with
 * the C host test (tests/host/scan_occupancy_test.c) so both sides agree on
 * the exact byte layout. Regenerate with WRITE_GOLDEN_VECTORS=1 after an
 * intentional format change (and bump the schema).
 */
const VECTOR_PATH = resolve(__dirname, '../../../tests/vectors/scan_occupancy_v2.bin');
const LEGACY_VECTOR_PATH = resolve(__dirname, '../../../tests/vectors/scan_occupancy_v1.bin');

function goldenSnapshot() {
  return {
    // voxel 0.18 m: (0,0,0) and (1,-1,2) FREE, (0,1,-1) OCCUPIED
    freeAirPositions: new Float32Array([0.09, 0.09, 0.09, 0.27, -0.09, 0.45]),
    occupiedSurfacePositions: new Float32Array([0.09, 0.27, -0.09]),
    occupancyEnvelopeBounds: { min: [-1, -1, -0.5] as const, max: [1, 1, 0.5] as const },
    occupancySolverCandidateBelowSurfaceMeters: 2,
    occupancyCellsSaturated: false,
    occupancyFineVoxelSizeMeters: 0.18,
    occupancyVoxelSizeMeters: 0.18,
  };
}

const GOLDEN_OPTIONS = {
  frameId: 'scan-crc32:deadbeef',
  createdAtMs: 1700000000000,
  registration: {
    frame: 'project_z_up' as const,
    source: 'test',
    geometry_computed_at_ms: 123456,
    sensor_to_scan: [1, 0, 0, 0.5, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1],
    residual_m: 0.01,
    threshold_m: 0.05,
  },
};

function projectGoldenBytes(): Uint8Array {
  const { occupancyRegistration } = createProjectFrameRegistration();
  return encodeOccupancySolverArtifact(projectRegistrationSnapshot(), {
    frameId: 'scan-crc32:deadbeef',
    createdAtMs: 1700000000000,
    registration: occupancyRegistration,
  });
}

function rewriteHeader(bytes: Uint8Array, update: (header: Record<string, unknown>) => void): Uint8Array {
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  const headerLength = view.getUint32(8, true);
  const payloadLength = view.getUint32(12, true);
  const header = JSON.parse(new TextDecoder().decode(bytes.subarray(20, 20 + headerLength))) as Record<string, unknown>;
  update(header);
  const encodedHeader = new TextEncoder().encode(JSON.stringify(header));
  const result = new Uint8Array(20 + encodedHeader.length + payloadLength);
  result.set(bytes.subarray(0, 20));
  result.set(encodedHeader, 20);
  result.set(bytes.subarray(20 + headerLength), 20 + encodedHeader.length);
  const resultView = new DataView(result.buffer);
  resultView.setUint32(8, encodedHeader.length, true);
  resultView.setUint32(16, occupancyCrc32(result, 20), true);
  return result;
}

type TestVoxel = readonly [number, number, number];

function makeVoxelArtifact(
  voxelSizeJson: string,
  free: readonly TestVoxel[],
  occupied: readonly TestVoxel[],
): Uint8Array {
  const header = new TextEncoder().encode(
    `{"schema":1,"frame_id":"voxel-test","voxel_size_m":${voxelSizeJson},` +
    `"below_surface_m":0,"envelope":null,"free_count":${free.length},` +
    `"occupied_count":${occupied.length},"saturated":false,"created_at_ms":1,"registration":null}`,
  );
  const cells = [...free, ...occupied];
  const result = new Uint8Array(20 + header.length + cells.length * 6);
  result.set(new TextEncoder().encode('GOCCUPY1'), 0);
  const view = new DataView(result.buffer);
  view.setUint32(8, header.length, true);
  view.setUint32(12, cells.length * 6, true);
  result.set(header, 20);
  let offset = 20 + header.length;
  for (const [x, y, z] of cells) {
    view.setInt16(offset, x, true);
    view.setInt16(offset + 2, y, true);
    view.setInt16(offset + 4, z, true);
    offset += 6;
  }
  view.setUint32(16, occupancyCrc32(result, 20), true);
  return result;
}

describe('occupancy envelope ordering (issue #33)', () => {
  const inverted = { ...projectRegistrationSnapshot(), occupancyEnvelopeBounds: { min: [2, -1, -1] as const, max: [-2, 1, 1] as const } };
  const options = { frameId: 'scan-crc32:deadbeef', createdAtMs: 1, registration: null };

  it('refuses to encode an inverted or non-finite envelope', () => {
    expect(() => encodeOccupancySolverArtifact(inverted, options)).toThrow(/envelope/);
    expect(() => encodeOccupancySolverArtifact({ ...inverted, occupancyEnvelopeBounds: { min: [0, 0, 0], max: [Number.NaN, 1, 1] } }, options)).toThrow(/envelope/);
  });

  it('refuses to decode a CRC-valid artifact whose envelope is inverted', () => {
    const header = new TextEncoder().encode(
      '{"schema":1,"frame_id":"inv","voxel_size_m":0.25,"below_surface_m":0,"envelope":{"min":[2,-1,-1],"max":[-2,1,1]},' +
      '"free_count":0,"occupied_count":0,"saturated":false,"created_at_ms":1,"registration":null}',
    );
    const bytes = new Uint8Array(20 + header.length);
    bytes.set(new TextEncoder().encode('GOCCUPY1'), 0);
    const view = new DataView(bytes.buffer);
    view.setUint32(8, header.length, true);
    bytes.set(header, 20);
    view.setUint32(16, occupancyCrc32(bytes, 20), true);
    expect(() => decodeOccupancySolverArtifact(bytes)).toThrow(/envelope/);
  });

  it('keeps an ordered flat envelope valid', () => {
    const flat = { ...projectRegistrationSnapshot(), occupancyEnvelopeBounds: { min: [0, 0, 1] as const, max: [2, 3, 1] as const } };
    expect(() => decodeOccupancySolverArtifact(encodeOccupancySolverArtifact(flat, options))).not.toThrow();
  });
});

describe('occupancy voxel size lower bound (issue #32, same policy as the ESP32 parser)', () => {
  it.each(['5e-324', '1e-50', '0.0009'])('rejects a positive but non-physical voxel size %s', (size) => {
    expect(() => decodeOccupancySolverArtifact(makeVoxelArtifact(size, [], []))).toThrow();
  });

  it('accepts exactly 1 mm and refuses to encode a finer cell', () => {
    expect(decodeOccupancySolverArtifact(makeVoxelArtifact('0.001', [], [])).header.voxel_size_m).toBe(0.001);
    expect(() => encodeOccupancySolverArtifact({ ...projectRegistrationSnapshot(), occupancyFineVoxelSizeMeters: 1e-50 }, {
      frameId: 'scan-crc32:deadbeef', createdAtMs: 1, registration: createProjectFrameRegistration().occupancyRegistration,
    })).toThrow();
  });
});

describe('compact occupancy solver artifact (MAX-162)', () => {
  it.skipIf(process.env.WRITE_GOLDEN_VECTORS !== '1')('writes the registered v2 vector from the production encoder', () => {
    writeFileSync(VECTOR_PATH, projectGoldenBytes());
  });

  it('round-trips FREE/OCCUPIED voxel indices and metadata exactly', () => {
    const bytes = encodeOccupancySolverArtifact(goldenSnapshot(), GOLDEN_OPTIONS);
    const decoded = decodeOccupancySolverArtifact(bytes);
    expect(Array.from(decoded.free)).toEqual([0, 0, 0, 1, -1, 2]);
    expect(Array.from(decoded.occupied)).toEqual([0, 1, -1]);
    expect(decoded.header.voxel_size_m).toBe(0.18);
    expect(decoded.header.below_surface_m).toBe(2);
    expect(decoded.header.registration?.geometry_computed_at_ms).toBe(123456);
    expect(decoded.header.schema).toBe(2);
    expect(decoded.header.registration?.frame).toBe('project_z_up');
    expect(decoded.header.frame_id).toBe('scan-crc32:deadbeef');
  });

  it('matches the v2 golden vector shared with the ESP32 parser', () => {
    expect(Array.from(new Uint8Array(readFileSync(VECTOR_PATH)))).toEqual(Array.from(projectGoldenBytes()));
  });

  it('keeps schema-1 registration readable but explicitly ignored', () => {
    const legacy = decodeOccupancySolverArtifact(new Uint8Array(readFileSync(LEGACY_VECTOR_PATH)));
    expect(legacy.header.schema).toBe(1);
    expect(legacy.header.registration).toBeNull();
    expect(legacy.legacyRegistrationIgnored).toBe(true);

    const withoutRegistration = rewriteHeader(new Uint8Array(readFileSync(LEGACY_VECTOR_PATH)), (header) => {
      header.registration = null;
    });
    const unregistered = decodeOccupancySolverArtifact(withoutRegistration);
    expect(unregistered.header.registration).toBeNull();
    expect(unregistered.legacyRegistrationIgnored).toBe(false);
  });

  it('rejects unknown schemas and registration frames', () => {
    const bytes = projectGoldenBytes();
    expect(() => decodeOccupancySolverArtifact(rewriteHeader(bytes, (header) => {
      header.schema = 9;
    }))).toThrow(/schema/i);
    expect(() => decodeOccupancySolverArtifact(rewriteHeader(bytes, (header) => {
      (header.registration as Record<string, unknown>).frame = 'unknown';
    }))).toThrow(/frame/i);
  });

  it('rejects reflected registrations on both artifact write and read paths', () => {
    const reflected = [-1, 0, 0, 0.5, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1];
    const registration = { ...GOLDEN_OPTIONS.registration, sensor_to_scan: reflected };
    expect(() => encodeOccupancySolverArtifact(goldenSnapshot(), { ...GOLDEN_OPTIONS, registration })).toThrow('reflected_transform');

    const bytes = projectGoldenBytes();
    expect(() => decodeOccupancySolverArtifact(rewriteHeader(bytes, (header) => {
      (header.registration as Record<string, unknown>).sensor_to_scan = reflected;
    }))).toThrow('reflected_transform');
  });

  it('rejects corruption instead of reading garbage', () => {
    const bytes = encodeOccupancySolverArtifact(goldenSnapshot(), GOLDEN_OPTIONS);
    bytes[bytes.length - 1] ^= 0xff;
    expect(() => decodeOccupancySolverArtifact(bytes)).toThrow(/checksum/);
  });

  it('rejects duplicate FREE, OCCUPIED, and cross-state voxel keys', () => {
    const valid = decodeOccupancySolverArtifact(makeVoxelArtifact(
      '0.5', [[0, 0, 0], [1, -1, 2]], [[0, 1, -1]],
    ));
    expect(valid.header.voxel_size_m).toBe(0.5);
    expect(valid.free).toHaveLength(6);
    expect(valid.occupied).toHaveLength(3);

    expect(() => decodeOccupancySolverArtifact(makeVoxelArtifact(
      '0.18', [[4, -2, 7], [4, -2, 7]], [],
    ))).toThrow(/duplicate/i);
    expect(() => decodeOccupancySolverArtifact(makeVoxelArtifact(
      '0.18', [], [[-3, 8, 1], [-3, 8, 1]],
    ))).toThrow(/duplicate/i);
    expect(() => decodeOccupancySolverArtifact(makeVoxelArtifact(
      '0.18', [[11, -9, 2]], [[11, -9, 2]],
    ))).toThrow(/duplicate/i);
  });

  it('rejects non-finite, non-positive, and absurd voxel sizes', () => {
    expect(() => decodeOccupancySolverArtifact(makeVoxelArtifact('1e999', [], []))).toThrow(/voxel size/i);
    expect(() => decodeOccupancySolverArtifact(makeVoxelArtifact('0', [], []))).toThrow(/voxel size/i);
    expect(() => decodeOccupancySolverArtifact(makeVoxelArtifact('-0.18', [], []))).toThrow(/voxel size/i);
    expect(() => decodeOccupancySolverArtifact(makeVoxelArtifact('1e308', [], []))).toThrow(/voxel size/i);
  });

  it('writes threshold_m and refuses a registration whose residual exceeds it or that lacks one', () => {
    const decoded = decodeOccupancySolverArtifact(encodeOccupancySolverArtifact(goldenSnapshot(), GOLDEN_OPTIONS));
    expect(decoded.header.registration?.threshold_m).toBe(0.05);
    const withReg = (patch: Record<string, unknown>) => ({ ...GOLDEN_OPTIONS, registration: { ...GOLDEN_OPTIONS.registration, ...patch } });
    expect(() => encodeOccupancySolverArtifact(goldenSnapshot(), withReg({ residual_m: 0.3 }))).toThrow(/threshold/i);
    expect(() => encodeOccupancySolverArtifact(goldenSnapshot(), withReg({ threshold_m: undefined }))).toThrow(/threshold/i);
    expect(() => encodeOccupancySolverArtifact(goldenSnapshot(), withReg({ residual_m: 0.05 }))).not.toThrow();
  });

  it('keeps registration null until a real registration exists', () => {
    const bytes = encodeOccupancySolverArtifact(goldenSnapshot(), { frameId: 'f', createdAtMs: 1 });
    expect(decodeOccupancySolverArtifact(bytes).header.registration).toBeNull();
  });
});

/*
 * The grid the ESP32 receives: the phone's own grid, with only the corroborated OCCUPIED cells. It is re-gridded only
 * when it does not fit the byte budget, and then without inventing empty space -- FREE removes source candidates on the
 * device, UNKNOWN never does.
 */
describe('solver occupancy grid for the ESP32', () => {
  /* `surface`: stable measured points; by default one in every OCCUPIED cell */
  const fineSnapshot = (free: number[], occupied: number[], fine = 0.05, surface: number[] = occupied) => ({
    positions: new Float32Array(surface),
    normals: new Float32Array(surface.map((_, index) => (index % 3 === 2 ? 1 : 0))),
    tentativePositions: new Float32Array(0),
    pointCount: surface.length / 3,
    freeAirPositions: new Float32Array(free),
    occupiedSurfacePositions: new Float32Array(occupied),
    occupancyEnvelopeBounds: { min: [-2, -2, -2] as [number, number, number], max: [2, 2, 2] as [number, number, number] },
    occupancySolverCandidateBelowSurfaceMeters: 1,
    occupancyCellsSaturated: false,
    occupancyFineVoxelSizeMeters: fine,
    occupancyVoxelSizeMeters: fine,
  });
  /* Centres of every fine cell of [x0, x0 + span) x [y0, ..) x [z0, ..). */
  const block = (x0: number, y0: number, z0: number, span: number, fine: number) => {
    const out: number[] = [];
    const n = Math.round(span / fine);
    for (let i = 0; i < n; i += 1) for (let j = 0; j < n; j += 1) for (let k = 0; k < n; k += 1) {
      out.push(x0 + (i + 0.5) * fine, y0 + (j + 0.5) * fine, z0 + (k + 0.5) * fine);
    }
    return out;
  };
  const cells = (values: Float32Array, size: number) => {
    const set = new Set<string>();
    for (let i = 0; i < values.length; i += 3) {
      set.add([0, 1, 2].map((axis) => Math.floor(values[i + axis] / size)).join(':'));
    }
    return set;
  };

  it('a fully observed empty 0.25 m cell stays FREE, a partly observed one becomes UNKNOWN', () => {
    const fine = 0.05;
    const full = block(0, 0, 0, 0.25, fine);                    /* cell (0,0,0): every fine cell FREE */
    const partial = block(0.25, 0, 0, 0.25, fine).slice(0, -3); /* cell (1,0,0): one fine cell never seen */
    const coarse = coarsenOccupancyForSolver(fineSnapshot([...full, ...partial], []));
    expect(coarse.occupancyFineVoxelSizeMeters).toBe(OCCUPANCY_SOLVER_COARSE_VOXEL_SIZE_METERS);
    expect([...cells(coarse.freeAirPositions, 0.25)]).toEqual(['0:0:0']);
  });

  it('re-gridding: one OCCUPIED cell in a mostly FREE one gives UNKNOWN without a surface point, OCCUPIED with it, never FREE', () => {
    const fine = 0.05;
    const free = block(0, 0, 0, 0.25, fine).slice(3);
    const bare = coarsenOccupancyForSolver(fineSnapshot(free, [0.025, 0.025, 0.025], fine, []));
    expect(cells(bare.freeAirPositions, 0.25).size).toBe(0);
    expect(cells(bare.occupiedSurfacePositions, 0.25).size).toBe(0);
    const thin = coarsenOccupancyForSolver(fineSnapshot(free, [0.025, 0.025, 0.025]));
    expect(cells(thin.freeAirPositions, 0.25).size).toBe(0);
    expect([...cells(thin.occupiedSurfacePositions, 0.25)]).toEqual(['0:0:0']);
  });

  it('re-gridding follows the overlap of the cells, not their centres', () => {
    /* fine cell 1 spans [0.18, 0.36): its centre 0.27 is in coarse cell 1, but 0.07 of its 0.18 lie in coarse cell 0,
       where the measured surface (0.20) is. */
    const occupied = [0.27, 0.09, 0.09];
    const coarse = coarsenOccupancyForSolver(fineSnapshot([], occupied, 0.18, [0.2, 0.09, 0.09]));
    expect([...cells(coarse.occupiedSurfacePositions, 0.25)].sort()).toEqual(['0:0:0', '1:0:0']);
    expect(cells(coarse.freeAirPositions, 0.25).size).toBe(0);
  });

  it('non-nesting 0.18 m evidence is FREE at 0.25 m only where every overlapping fine cell is FREE', () => {
    const fine = 0.18;
    const free = block(-0.36, -0.36, -0.36, 1.08, fine); /* fine cells -2..3 per axis: covers coarse cells -1..2 fully */
    const coarse = coarsenOccupancyForSolver(fineSnapshot(free, [], fine));
    const result = cells(coarse.freeAirPositions, 0.25);
    expect(result.has('0:0:0')).toBe(true);
    expect(result.has('1:1:1')).toBe(true);
    /* Coarse cell 2 per axis spans [0.50, 0.75): fine cell 4 ([0.72, 0.90)) was never observed. */
    expect(result.has('2:0:0')).toBe(false);
    for (const key of result) {
      const [cx, cy, cz] = key.split(':').map(Number);
      for (const c of [cx, cy, cz]) {
        expect(c * 0.25).toBeGreaterThanOrEqual(-0.36);
        expect((c + 1) * 0.25).toBeLessThanOrEqual(0.72 + 1e-9);
      }
    }
  });

  it('evidence already 0.25 m or coarser is sent unchanged', () => {
    const snapshot = fineSnapshot([0.15, 0.15, 0.15], [0.15, 0.45, 0.15], 0.3);
    expect(coarsenOccupancyForSolver(snapshot)).toBe(snapshot);
  });

  it('the session artifact carries the phone 0.18 m grid: the same FREE cells and every supported OCCUPIED cell', () => {
    const fine = 0.18;
    const free = block(-0.36, -0.36, -0.36, 1.08, fine);
    const snapshot = fineSnapshot(free, [0.09, 0.09, -0.45], fine);
    const decoded = decodeOccupancySolverArtifact(buildSessionOccupancyArtifact(snapshot, new Uint8Array([1, 2, 3]), 1));
    expect(decoded.header.voxel_size_m).toBe(0.18);
    expect(decoded.header.free_count).toBe(free.length / 3);
    expect(Array.from(decoded.occupied)).toEqual([0, 0, -3]);
  });

  it('a grid over the byte budget is re-gridded, and one inside it is not', () => {
    const snapshot = fineSnapshot(block(-0.36, -0.36, -0.36, 1.08, 0.18), [], 0.18);
    expect(deriveSolverOccupancy(snapshot, 1024 * 1024).occupancyFineVoxelSizeMeters).toBe(0.18);
    expect(deriveSolverOccupancy(snapshot, 4096 + 6 * 216 - 1).occupancyFineVoxelSizeMeters).toBe(0.25);
  });

  it('an OCCUPIED cell farther than 25 cm from every stable point becomes UNKNOWN, unless three independent views hit it', () => {
    /* cells span x [0, 0.18), [0.36, 0.54), [0.54, 0.72), [1.62, 1.80); the only stable point is at x = 0.01 */
    const occupied = [0.09, 0.09, 0.09, 0.45, 0.09, 0.09, 0.63, 0.09, 0.09, 1.71, 0.09, 0.09];
    const surface = [0.01, 0.09, 0.09];
    const rows = (views?: number[]) => corroboratedOccupiedPositions({ ...fineSnapshot([], occupied, 0.18, surface), occupiedSurfaceHitViews: views });
    expect(rows()).toMatchObject({ keptBySurface: 1, keptByViews: 0, dropped: 3 });
    expect(rows([0, 3, 4, 2])).toMatchObject({ keptBySurface: 1, keptByViews: 2, dropped: 1 });
    expect(rows([0, 2, 2, 2])).toMatchObject({ keptBySurface: 1, keptByViews: 0, dropped: 3 });
  });

  it('reports for the phone log what the rule did, and the grid and volumes the artifact holds', () => {
    const snapshot = {
      ...fineSnapshot([0.27, 0.09, 0.09, 0.45, 0.09, 0.09], [0.09, 0.09, 0.09, 1.71, 0.09, 0.09, 2.79, 0.09, 0.09], 0.18, [0.09, 0.09, 0.09]),
      occupiedSurfaceHitViews: [1, 3, 2],
    };
    const decoded = decodeOccupancySolverArtifact(buildSessionOccupancyArtifact(snapshot, new Uint8Array([1]), 1));
    expect(solverOccupancyDiagnostics(snapshot, decoded)).toEqual({
      sourceOccupied: 3, keptBySurface: 1, keptByViews: 1, droppedToUnknown: 1, freeWithSurfaceToUnknown: 0, restoredCells: 0, hitViewsRecorded: true, voxelMm: 180,
      freeCells: 2, occupiedCells: 2, freeM3: 0.01, occupiedM3: 0.01,
    });
  });

  it('measures the 25 cm from the cell, not from its centre', () => {
    const occupied = [0.45, 0.09, 0.09];                       /* cell spans x [0.36, 0.54) */
    const at = (x: number) => corroboratedOccupiedPositions(fineSnapshot([], occupied, 0.18, [x, 0.09, 0.09])).keptBySurface;
    expect(at(0.115)).toBe(1);                                 /* 0.245 from the cell, 0.335 from its centre */
    expect(at(0.105)).toBe(0);                                 /* 0.255 from the cell */
  });

  it('dropping an unsupported OCCUPIED cell never adds a FREE cell, and the saved evidence is left as it was', () => {
    const snapshot = fineSnapshot([0.27, 0.09, 0.09], [0.09, 0.09, 0.09, 1.71, 0.09, 0.09], 0.18, [0.09, 0.09, 0.09]);
    const kept = Float32Array.from(snapshot.occupiedSurfacePositions);
    const derived = deriveSolverOccupancy(snapshot);
    expect(derived.freeAirPositions).toEqual(snapshot.freeAirPositions);
    expect(derived.occupiedSurfacePositions).toHaveLength(3);
    expect(snapshot.occupiedSurfacePositions).toEqual(kept);
  });
});

/*
 * Issue #43: holes in the voxelised floor. The fixtures are built on 0.18 m cells: a floor of surfels 3 cm apart, facing up, 2 cm above the lower face
 * of cell layer 0 (the surface near the far face of its cell, which the rays passing over it mark FREE).
 */
describe('small gaps in a measured flat surface (issue #43)', () => {
  const SIZE = 0.18;
  const HEIGHT = 0.02;
  const centre = (x: number, y: number, z: number): number[] => [(x + 0.5) * SIZE, (y + 0.5) * SIZE, (z + 0.5) * SIZE];
  const keyOf = (x: number, y: number, z: number): string => `${x},${y},${z}`;
  const cellKeys = (positions: ArrayLike<number>): Set<string> => {
    const out = new Set<string>();
    for (let o = 0; o + 2 < positions.length; o += 3) out.add(keyOf(...[0, 1, 2].map((a) => Math.floor(positions[o + a] / SIZE)) as [number, number, number]));
    return out;
  };
  interface Floor {
    /** floor columns, [0, width) x [0, depth) */
    width: number; depth: number;
    /** columns of the floor that have no measured OCCUPIED cell */
    unoccupied?: Array<[number, number]>;
    /** ...of which these have no surfel either */
    bare?: Array<[number, number]>;
    /** columns that are not floor at all (no surfel, no cell) */
    absent?: (x: number, y: number) => boolean;
    free?: number[]; depthHits?: Array<[number, number, number]>; extraSurface?: number[][];
  }
  const floor = (spec: Floor) => {
    const surface: number[] = [], normals: number[] = [], occupied: number[] = [];
    const listed = (list: Array<[number, number]> | undefined, x: number, y: number) => (list ?? []).some(([a, b]) => a === x && b === y);
    for (let x = 0; x < spec.width; x += 1) for (let y = 0; y < spec.depth; y += 1) {
      if (spec.absent?.(x, y) === true) continue;
      if (!listed(spec.unoccupied, x, y) && !listed(spec.bare, x, y)) occupied.push(...centre(x, y, 0));
      if (listed(spec.bare, x, y)) continue;
      for (let i = 0; i < 6; i += 1) for (let j = 0; j < 6; j += 1) { surface.push(x * SIZE + 0.015 + i * 0.03, y * SIZE + 0.015 + j * 0.03, HEIGHT); normals.push(0, 0, 1); }
    }
    for (const point of spec.extraSurface ?? []) { surface.push(point[0], point[1], point[2]); normals.push(0, 0, 1); }
    const source = [...occupied, ...(spec.depthHits ?? []).flatMap(([x, y, z]) => centre(x, y, z))];
    return {
      positions: new Float32Array(surface), normals: new Float32Array(normals), pointCount: surface.length / 3, tentativePositions: new Float32Array(0),
      freeAirPositions: new Float32Array(spec.free ?? []), occupiedSurfacePositions: new Float32Array(source),
      occupiedSurfaceHitViews: undefined, occupancyEnvelopeBounds: { min: [-1, -1, -1] as const, max: [4, 4, 1] as const },
      occupancySolverCandidateBelowSurfaceMeters: 2, occupancyCellsSaturated: false, occupancyFineVoxelSizeMeters: SIZE, occupancyVoxelSizeMeters: SIZE,
    };
  };
  const decodedOf = (snapshot: ReturnType<typeof floor>) => decodeOccupancySolverArtifact(buildSessionOccupancyArtifact(snapshot, new Uint8Array([1]), 1));
  const triples = (values: Int16Array): string[] => Array.from({ length: values.length / 3 }, (_, i) => keyOf(values[i * 3], values[i * 3 + 1], values[i * 3 + 2])).sort();

  it('a FREE cell that holds a stable surfel is never sent as FREE; FREE cells without one stay', () => {
    const snapshot = floor({ width: 3, depth: 3, unoccupied: [[1, 1]], free: [...centre(1, 1, 0), ...centre(1, 1, 3)] });
    const decoded = decodedOf(snapshot);
    expect(triples(decoded.free)).toEqual([keyOf(1, 1, 3)]);
    expect(cellKeys(snapshot.freeAirPositions).size, 'the saved scan keeps its evidence').toBe(2);
  });

  it('restores one enclosed cell with measured surface in it, as a class of its own: neither measured OCCUPIED nor FREE', () => {
    const decoded = decodedOf(floor({ width: 5, depth: 5, unoccupied: [[2, 2]], free: [...centre(2, 2, 0)] }));
    expect(triples(decoded.restored)).toEqual([keyOf(2, 2, 0)]);
    expect(triples(decoded.occupied)).toHaveLength(24);
    expect(triples(decoded.occupied)).not.toContain(keyOf(2, 2, 0));
    expect(decoded.header.restored_count).toBe(1);
  });

  it('restores a connected gap of four cells and refuses one of five', () => {
    const four: Array<[number, number]> = [[2, 2], [3, 2], [2, 3], [3, 3]];
    expect(triples(decodedOf(floor({ width: 6, depth: 6, unoccupied: four })).restored)).toEqual(four.map(([x, y]) => keyOf(x, y, 0)).sort());
    expect(decodedOf(floor({ width: 7, depth: 6, unoccupied: [...four, [4, 2]] })).restored).toHaveLength(0);
  });

  it('needs a measurement inside the cell: an unmeasured spot stays UNKNOWN, a depth hit there restores it', () => {
    expect(decodedOf(floor({ width: 5, depth: 5, bare: [[2, 2]] })).restored).toHaveLength(0);
    /* a point that did not become stable is a measurement inside the cell too */
    const withHit = floor({ width: 5, depth: 5, bare: [[2, 2]] });
    const tentative = { ...withHit, tentativePositions: new Float32Array(centre(2, 2, 0).map((v, axis) => (axis === 2 ? HEIGHT : v))) };
    expect(triples(decodedOf(tentative).restored)).toEqual([keyOf(2, 2, 0)]);
    /* 13 cm over the plane, still inside the cell: not a measurement of this surface */
    const above = { ...withHit, tentativePositions: new Float32Array(centre(2, 2, 0).map((v, axis) => (axis === 2 ? HEIGHT + 0.13 : v))) };
    expect(decodedOf(above).restored).toHaveLength(0);
  });

  it('keeps a real opening open: free air seen behind the surface, even with a stray measurement inside the cell', () => {
    const snapshot = floor({ width: 5, depth: 5, unoccupied: [[2, 2]], free: [...centre(2, 2, -1), ...centre(2, 2, -2)] });
    expect(decodedOf(snapshot).restored).toHaveLength(0);
  });

  it('keeps a real opening open: another surface measured under it, where the cell has no stable surfel of its own', () => {
    const lower: number[][] = [];
    for (let i = 0; i < 6; i += 1) for (let j = 0; j < 6; j += 1) lower.push([2 * SIZE + 0.015 + i * 0.03, 2 * SIZE + 0.015 + j * 0.03, HEIGHT - 0.3]);
    const snapshot = floor({ width: 5, depth: 5, bare: [[2, 2]], extraSurface: lower });
    const tentative = { ...snapshot, tentativePositions: new Float32Array(centre(2, 2, 0).map((v, axis) => (axis === 2 ? HEIGHT : v))) };
    expect(decodedOf(tentative).restored).toHaveLength(0);
  });

  it('does not extend past an edge, into the notch of an L, or across an opening that reaches the border', () => {
    /* each cell below has a stray measurement on the plane inside it, so only its open side keeps it out */
    const withStray = (spec: Floor, x: number, y: number) => ({ ...floor(spec), tentativePositions: new Float32Array(centre(x, y, 0).map((v, axis) => (axis === 2 ? HEIGHT : v))) });
    expect(decodedOf(withStray({ width: 4, depth: 5 }, 4, 2)).restored, 'past the edge of the surface').toHaveLength(0);
    /* L: the quadrant x >= 3, y >= 3 is not floor; its inner corner cell touches floor on two sides only */
    expect(decodedOf(withStray({ width: 6, depth: 6, absent: (x, y) => x >= 3 && y >= 3 }, 3, 3)).restored, 'the notch of an L').toHaveLength(0);
    /* a doorway: a one-cell-wide slot that reaches the border */
    expect(decodedOf(withStray({ width: 5, depth: 5, absent: (x, y) => x === 2 && y <= 2 }, 2, 2)).restored, 'a slot open to the border').toHaveLength(0);
    /* the control: the same stray measurement in a hole that is surrounded is restored */
    expect(decodedOf(withStray({ width: 5, depth: 5, bare: [[2, 2]] }, 2, 2)).restored).toHaveLength(3);
  });

  it('writes no third list and no restored_count when nothing is restored, so the bytes are what they were', () => {
    const bytes = encodeOccupancySolverArtifact(projectRegistrationSnapshot(), { frameId: 'scan-crc32:deadbeef', createdAtMs: 1 });
    const empty = encodeOccupancySolverArtifact({ ...projectRegistrationSnapshot(), restoredSurfacePositions: new Float32Array(0) }, { frameId: 'scan-crc32:deadbeef', createdAtMs: 1 });
    expect(Array.from(empty)).toEqual(Array.from(bytes));
    expect(new TextDecoder().decode(bytes)).not.toContain('restored');
    expect(decodeOccupancySolverArtifact(bytes).restored).toHaveLength(0);
  });

  const RESTORED_VECTOR_PATH = resolve(__dirname, '../../../tests/vectors/scan_occupancy_restored_v3.bin');
  /* one FREE, one measured OCCUPIED, two restored cells (the second above the envelope): the ESP32 host test reads these bytes */
  const restoredVector = (): Uint8Array => encodeOccupancySolverArtifact({
    freeAirPositions: new Float32Array(centre(0, 0, 0)), occupiedSurfacePositions: new Float32Array(centre(1, 0, 0)),
    restoredSurfacePositions: new Float32Array([...centre(2, 0, 0), ...centre(0, 0, 9)]),
    occupancyEnvelopeBounds: { min: [-1, -1, -0.5], max: [1, 1, 0.5] }, occupancySolverCandidateBelowSurfaceMeters: 2,
    occupancyCellsSaturated: false, occupancyFineVoxelSizeMeters: SIZE, occupancyVoxelSizeMeters: SIZE,
  }, { frameId: 'scan-crc32:deadbeef', createdAtMs: 1700000000000 });

  it('versions the third list separately and rejects a mislabeled schema 2 payload', () => {
    const bytes = restoredVector();
    expect(decodeOccupancySolverArtifact(bytes).header.schema).toBe(3);
    expect(() => decodeOccupancySolverArtifact(rewriteHeader(bytes, (header) => {
      header.schema = 2;
    }))).toThrow(/schema/i);
  });

  it.skipIf(process.env.WRITE_GOLDEN_VECTORS !== '1')('writes the restored-cells vector from the production encoder', () => {
    writeFileSync(RESTORED_VECTOR_PATH, restoredVector());
  });

  it('matches the restored-cells golden vector shared with the ESP32 parser, and rejects a restored cell that is also measured or FREE', () => {
    expect(Array.from(new Uint8Array(readFileSync(RESTORED_VECTOR_PATH)))).toEqual(Array.from(restoredVector()));
    const decoded = decodeOccupancySolverArtifact(restoredVector());
    expect(Array.from(decoded.restored)).toEqual([2, 0, 0, 0, 0, 9]);
    expect(Array.from(decoded.occupied)).toEqual([1, 0, 0]);
    for (const doubled of [centre(1, 0, 0), centre(0, 0, 0)]) {
      expect(() => decodeOccupancySolverArtifact(encodeOccupancySolverArtifact({
        freeAirPositions: new Float32Array(centre(0, 0, 0)), occupiedSurfacePositions: new Float32Array(centre(1, 0, 0)),
        restoredSurfacePositions: new Float32Array(doubled), occupancyEnvelopeBounds: null, occupancySolverCandidateBelowSurfaceMeters: 0,
        occupancyCellsSaturated: false, occupancyFineVoxelSizeMeters: SIZE, occupancyVoxelSizeMeters: SIZE,
      }, { frameId: 'x', createdAtMs: 1 }))).toThrow(/duplicate/i);
    }
  });
});

describe('occupancy artifact names the SHA-256 of its scan (issue #34)', () => {
  const sha = 'ab'.repeat(32);
  const options = { frameId: 'scan-crc32:deadbeef', createdAtMs: 1, registration: null };

  it('writes scan_sha256 into the header when it is given and reads it back', () => {
    const bytes = encodeOccupancySolverArtifact(projectRegistrationSnapshot(), { ...options, scanSha256: sha });
    expect(decodeOccupancySolverArtifact(bytes).header.scan_sha256).toBe(sha);
  });

  it('writes nothing for a digest-less scan identity, so older artifacts and the golden vector are unchanged', () => {
    const bytes = encodeOccupancySolverArtifact(projectRegistrationSnapshot(), options);
    expect(decodeOccupancySolverArtifact(bytes).header.scan_sha256).toBeUndefined();
    expect(new TextDecoder().decode(bytes)).not.toContain('scan_sha256');
  });

  it('refuses to write a malformed digest and refuses to read one', () => {
    for (const bad of ['', 'AB'.repeat(32), 'ab'.repeat(31), 'zz'.repeat(32)]) {
      expect(() => encodeOccupancySolverArtifact(projectRegistrationSnapshot(), { ...options, scanSha256: bad })).toThrow(/SHA-256/);
    }
    const header = new TextEncoder().encode(
      '{"schema":1,"frame_id":"x","voxel_size_m":0.25,"below_surface_m":0,"envelope":null,"free_count":0,"occupied_count":0,' +
      '"saturated":false,"created_at_ms":1,"registration":null,"scan_sha256":"nope"}',
    );
    const bytes = new Uint8Array(20 + header.length);
    bytes.set(new TextEncoder().encode('GOCCUPY1'), 0);
    const view = new DataView(bytes.buffer);
    view.setUint32(8, header.length, true);
    bytes.set(header, 20);
    view.setUint32(16, occupancyCrc32(bytes, 20), true);
    expect(() => decodeOccupancySolverArtifact(bytes)).toThrow(/scan_sha256/);
  });

  it('buildSessionOccupancyArtifact carries the digest of the identity it is given', () => {
    const identity = { byteLength: 3, crc32: 1, frameId: 'scan-crc32:00000001', sha256: sha };
    const bytes = buildSessionOccupancyArtifact(projectRegistrationSnapshot() as never, identity, 5);
    expect(decodeOccupancySolverArtifact(bytes).header.scan_sha256).toBe(sha);
  });
});
