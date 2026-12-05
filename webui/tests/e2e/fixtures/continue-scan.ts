import { encodeScanArtifact } from '../../../src/xr/scanArtifact';
import { createScanIdentity } from '../../../src/xr/scanIdentity';
import { encodeTagPositions } from '../../../src/xr/fiducial/tagPositionsArtifact';
import { makeValidScanSnapshot } from '../../xr/support/validScanSnapshot';
import type { Page } from '@playwright/test';

export const PODS = [
  { id: 'MAIN', role: 'anchor', x_mm: 0, y_mm: 0, z_mm: 0, dist_m: 0, valid: true },
  { id: 'G1', role: 'anchor', x_mm: -460, y_mm: 50, z_mm: 60, dist_m: 0.47, valid: true },
  { id: 'G2', role: 'anchor', x_mm: 340, y_mm: -50, z_mm: -270, dist_m: 0.44, valid: true },
  { id: 'G3', role: 'anchor', x_mm: -200, y_mm: -40, z_mm: -420, dist_m: 0.46, valid: true },
  { id: 'G4', role: 'anchor', x_mm: 520, y_mm: 70, z_mm: 100, dist_m: 0.53, valid: true },
];

export const TAG_POSITIONS = [
  [0.08, 0.12, -1.5],
  [-0.38, 0.18, -1.55],
  [0.42, -0.15, -1.45],
  [-0.12, -0.30, -1.46],
  [0.60, 0.22, -1.57],
] as const;

/**
 * Scan A:
 *  - Shared overlap O with B's front wall (y = 1.5) and angled right wall (y = 1.5 + x * 0.6)
 *  - Unique region U_A at x in [-3.2 .. -2.4] (B has zero points with x < -2.0)
 *  - Zero points with y > 1.85 (B's angled wall extends to y > 1.95, forming unique region U_B)
 */
export function makeScanASnapshot() {
  const base = makeValidScanSnapshot();
  const points: Array<{ x: number; y: number; z: number; nx: number; ny: number; nz: number }> = [];

  // Shared overlap O matching installJourneyXr's stationary sloped wall (1.5 + v * 0.6)
  // for v in [0.05 .. 0.60] (y_scan in [1.53 .. 1.86]). Stationary under camera X translation.
  for (let iv = 0; iv < 36; iv += 1) {
    const v = 0.05 + (iv / 35) * 0.55;
    const d = 1.5 + v * 0.6;
    const tz = -2 * d + (1 - 2 * v) * 0.6;
    const ty = 0.6;
    const invN = 1 / Math.hypot(ty, tz);
    const ny = tz * invN;
    const nz = -ty * invN;
    for (let iu = 0; iu < 32; iu += 1) {
      const u = 0.15 + (iu / 31) * 0.70;
      points.push({
        x: 0.25 + (2 * u - 1) * d,
        y: d,
        z: (1 - 2 * v) * d,
        nx: 0,
        ny,
        nz,
      });
    }
  }

  // Unique region U_A (40 points): x in [-3.2 .. -2.4], y = 0.4, z in [-0.3 .. 0.3]
  for (let ix = 0; ix < 8; ix += 1) {
    for (let iz = 0; iz < 5; iz += 1) {
      points.push({
        x: -3.2 + ix * 0.11,
        y: 0.4,
        z: -0.3 + iz * 0.15,
        nx: 0,
        ny: -1,
        nz: 0,
      });
    }
  }

  const totalCount = points.length;
  const positions = new Float32Array(totalCount * 3);
  const confidence = new Float32Array(totalCount);
  const normals = new Float32Array(totalCount * 3);
  const normalConfidence = new Float32Array(totalCount);
  for (let i = 0; i < totalCount; i += 1) {
    const p = points[i]!;
    positions[i * 3] = p.x;
    positions[i * 3 + 1] = p.y;
    positions[i * 3 + 2] = p.z;
    confidence[i] = 0.92;
    normals[i * 3] = p.nx;
    normals[i * 3 + 1] = p.ny;
    normals[i * 3 + 2] = p.nz;
    normalConfidence[i] = 0.88;
  }

  return {
    ...base,
    positions,
    confidence,
    normals,
    normalConfidence,
    pointCount: totalCount,
    rawPointCount: totalCount,
    promotedPointCount: totalCount,
    depthFrameCount: 60,
    sampledDepthFrames: 30,
    occupancyVoxelSizeMeters: 0.18,
    occupancyFineVoxelSizeMeters: 0.18,
    bounds: { min: [-3.2, 0.4, -1.0] as const, max: [0.65, 1.86, 1.0] as const },
    fullBounds: { min: [-3.2, 0.4, -1.0] as const, max: [0.65, 1.86, 1.0] as const },
  };
}

export function countPointsInRegion(
  positions: Float32Array,
  pointCount: number,
  predicate: (x: number, y: number, z: number) => boolean,
): number {
  let count = 0;
  for (let i = 0; i < pointCount; i += 1) {
    const x = positions[i * 3]!;
    const y = positions[i * 3 + 1]!;
    const z = positions[i * 3 + 2]!;
    if (predicate(x, y, z)) count += 1;
  }
  return count;
}

/** Fake ESP32 scan/tag store with server readback, shared by the Continue browser scenarios. */
export function installContinueServer(api: { overrides: Map<string, (route: import('@playwright/test').Route) => Promise<void> | void>; expectedHttpErrors: Set<string> },
  snapA: ReturnType<typeof makeScanASnapshot>) {
  const scanABytes = encodeScanArtifact(snapA);
  const frameIdA = createScanIdentity(scanABytes).frameId;
  const state = {
    frameIdA, scanABytes, serverScanBytes: Uint8Array.from(scanABytes), serverFrameId: frameIdA, saveCalls: 0, loadCalls: 0,
    tagsText: encodeTagPositions({
      schema: 1, kind: 'tag_positions', frame: 'sensor_main_origin_z_up_mm', scan_frame_id: frameIdA,
      created_at_ms: 600, main_scan_position_mm: [80, 1500, 120], weakest_main_triangle_height_mm: 400,
      nodes: PODS.map((pod, id) => ({
        node_id: id, tag_id: id, x_mm: pod.x_mm, y_mm: pod.y_mm, z_mm: pod.z_mm,
        uncertainty_mm: id === 0 ? 0 : 10, confirmed: true, observations: 6, views: 1,
      })),
    }),
  };
  api.overrides.set('GET /api/localization/runs', async (route) => {
    await route.fulfill({ json: { geometry: { available: true, pods: PODS }, cs_pairs: { available: false, pairs: [] }, picks: [], runs: [] } });
  });
  api.overrides.set('GET /api/seismic/session', async (route) => {
    api.expectedHttpErrors.add('/api/seismic/session');
    await route.fulfill({ status: 404, json: { ok: false, error: 'ESP_ERR_NOT_FOUND' } });
  });
  api.overrides.set('POST /api/control', async (route) => {
    const query = new URL(route.request().url()).searchParams;
    if (!query.has('scan')) { await route.fallback(); return; }
    const action = query.get('scan');
    const kind = query.get('kind') ?? 'scan';
    if (action === 'info') {
      if (kind === 'scan') await route.fulfill({ json: { ok: true, bytes: state.serverScanBytes.length, id: state.serverFrameId } });
      else if (kind === 'tags') await route.fulfill({ json: { ok: true, bytes: Buffer.byteLength(state.tagsText, 'utf8'), id: null } });
      else { api.expectedHttpErrors.add('/api/control'); await route.fulfill({ status: 404, json: { ok: false, error: 'ESP_ERR_NOT_FOUND' } }); }
      return;
    }
    if (action === 'load') {
      if (kind === 'scan') { state.loadCalls += 1; await route.fulfill({ status: 200, contentType: 'application/octet-stream', body: Buffer.from(state.serverScanBytes) }); }
      else if (kind === 'tags') await route.fulfill({ status: 200, contentType: 'application/json', body: state.tagsText });
      else { api.expectedHttpErrors.add('/api/control'); await route.fulfill({ status: 404, json: { ok: false, error: 'ESP_ERR_NOT_FOUND' } }); }
      return;
    }
    if (action === 'save' && kind === 'scan') {
      const body = route.request().postDataBuffer();
      if (body !== null && body.length > 0) {
        state.serverScanBytes = new Uint8Array(body);
        state.serverFrameId = createScanIdentity(state.serverScanBytes).frameId;
        state.saveCalls += 1;
      }
      await route.fulfill({ json: { ok: true, action: 'scan', id: state.serverFrameId, bytes: state.serverScanBytes.length } });
      return;
    }
    if (action === 'save' && kind === 'tags') {
      const body = route.request().postDataBuffer();
      if (body !== null && body.length > 0) state.tagsText = body.toString('utf8');
      await route.fulfill({ json: { ok: true, action: 'tags', bytes: Buffer.byteLength(state.tagsText, 'utf8') } });
      return;
    }
    await route.fulfill({ json: { ok: true, action: kind } });
  });
  return state;
}

export async function readCheckpoint(page: Page, key = 'OBJ_0001:S000001') {
  return page.evaluate(async (k) => {
    const db = await new Promise<IDBDatabase>((resolve, reject) => {
      const req = indexedDB.open('geolocator-scan-checkpoints', 1);
      req.onsuccess = () => resolve(req.result);
      req.onerror = () => reject(req.error);
    });
    const rec = await new Promise<Record<string, unknown> | null>((resolve) => {
      const tx = db.transaction('checkpoints', 'readonly');
      const get = tx.objectStore('checkpoints').get(k);
      get.onsuccess = () => resolve((get.result as Record<string, unknown> | undefined) ?? null);
    });
    db.close();
    if (rec === null) return null;
    return { intent: rec.intent as string, baseId: rec.baseId as string | null, stablePoints: rec.stablePoints as number,
      hasRelock: rec.relockTransform != null, spatial: (rec.spatial as { state: string; reason: string | null; autoMergeEligible: boolean } | undefined) ?? null };
  }, key);
}

