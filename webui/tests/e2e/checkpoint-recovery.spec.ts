import { test, expect, catalog } from './fixtures/device';
import { openSavedSessionScan } from './fixtures/saved-scan';
import { installJourneyXr, journeyXrState } from './fixtures/xr-session';
import { decodeScanArtifact, encodeScanArtifact } from '../../src/xr/scanArtifact';
import { createScanIdentity } from '../../src/xr/scanIdentity';
import { encodeTagPositions } from '../../src/xr/fiducial/tagPositionsArtifact';
import { tagSizeMmForId } from '../../src/xr/fiducial/tagBindings.gen';
import { makeValidScanSnapshot } from '../xr/support/validScanSnapshot';

const PODS = [
  { id: 'MAIN', role: 'anchor', x_mm: 0, y_mm: 0, z_mm: 0, dist_m: 0, valid: true },
  { id: 'G1', role: 'anchor', x_mm: -460, y_mm: 50, z_mm: 60, dist_m: 0.47, valid: true },
  { id: 'G2', role: 'anchor', x_mm: 340, y_mm: -50, z_mm: -270, dist_m: 0.44, valid: true },
];

const TAG_POSITIONS = [
  [0.08, 0.12, -1.5],
  [-0.38, 0.18, -1.55],
  [0.42, -0.15, -1.45],
] as const;

/**
 * Scan A:
 *  - Shared overlap O with B's front wall (y = 1.5) and angled right wall (y = 1.5 + x * 0.6)
 *  - Unique region U_A at x in [-3.2 .. -2.4] (B has zero points with x < -2.0)
 *  - Zero points with y > 1.85 (B's angled wall extends to y > 1.95, forming unique region U_B)
 */
function makeScanASnapshot() {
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

function countPointsInRegion(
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

test('recovers production worker Continue checkpoint across page destruction, merges unique A+B geometry, persists, and preserves A against stale checkpoints', async ({ page, context, api }) => {
  test.setTimeout(90_000);
  const snapA = makeScanASnapshot();
  const scanABytes = encodeScanArtifact(snapA);
  const frameIdA = createScanIdentity(scanABytes).frameId;

  // Verify A has U_A (x < -2.0) and zero points in U_B (y > 1.92)
  expect(countPointsInRegion(snapA.positions, snapA.pointCount, (x) => x < -2.0)).toBe(40);
  expect(countPointsInRegion(snapA.positions, snapA.pointCount, (_x, y) => y > 1.92)).toBe(0);

  let serverScanBytes = Uint8Array.from(scanABytes);
  let serverFrameId = frameIdA;
  let serverTagsText = encodeTagPositions({
    schema: 1, kind: 'tag_positions', frame: 'sensor_main_origin_z_up_mm', scan_frame_id: frameIdA,
    created_at_ms: 600, main_scan_position_mm: [80, 1500, 120], weakest_main_triangle_height_mm: 400,
    nodes: PODS.map((pod, id) => ({
      node_id: id, tag_id: id, x_mm: pod.x_mm, y_mm: pod.y_mm, z_mm: pod.z_mm,
      uncertainty_mm: id === 0 ? 0 : 10, confirmed: true, observations: 6, views: 1,
    })),
  });
  let saveCalls = 0;
  let loadCalls = 0;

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
      if (kind === 'scan') {
        await route.fulfill({ json: { ok: true, bytes: serverScanBytes.length, id: serverFrameId } });
      } else if (kind === 'tags') {
        await route.fulfill({ json: { ok: true, bytes: Buffer.byteLength(serverTagsText, 'utf8'), id: null } });
      } else {
        api.expectedHttpErrors.add('/api/control');
        await route.fulfill({ status: 404, json: { ok: false, error: 'ESP_ERR_NOT_FOUND' } });
      }
      return;
    }
    if (action === 'load') {
      if (kind === 'scan') {
        loadCalls += 1;
        await route.fulfill({ status: 200, contentType: 'application/octet-stream', body: Buffer.from(serverScanBytes) });
      } else if (kind === 'tags') {
        await route.fulfill({ status: 200, contentType: 'application/json', body: serverTagsText });
      } else {
        api.expectedHttpErrors.add('/api/control');
        await route.fulfill({ status: 404, json: { ok: false, error: 'ESP_ERR_NOT_FOUND' } });
      }
      return;
    }
    if (action === 'save' && kind === 'scan') {
      const body = route.request().postDataBuffer();
      if (body !== null && body.length > 0) {
        serverScanBytes = new Uint8Array(body);
        serverFrameId = createScanIdentity(serverScanBytes).frameId;
        saveCalls += 1;
      }
      await route.fulfill({ json: { ok: true, action: 'scan', id: serverFrameId, bytes: serverScanBytes.length } });
      return;
    }
    if (action === 'save' && kind === 'tags') {
      const body = route.request().postDataBuffer();
      if (body !== null && body.length > 0) serverTagsText = body.toString('utf8');
      await route.fulfill({ json: { ok: true, action: 'tags', bytes: Buffer.byteLength(serverTagsText, 'utf8') } });
      return;
    }
    await route.fulfill({ json: { ok: true, action: kind } });
  });

  // 1. Seed a STALE/incompatible checkpoint (wrong baseId) on page1 -> destroy page1 -> reopen page2 -> must NOT overwrite A!
  const page1 = page;
  await page1.goto('/');
  await expect(page1.locator('.device-dot')).toHaveClass(/online/);
  await openSavedSessionScan(page1, 'en');
  await expect(page1.getByRole('heading', { name: catalog.en['scan.search_volume_title'], exact: true })).toBeVisible();

  await page1.evaluate(async (bytesArr) => {
    const db = await new Promise<IDBDatabase>((resolve, reject) => {
      const req = indexedDB.open('geolocator-scan-checkpoints', 1);
      req.onupgradeneeded = () => {
        if (!req.result.objectStoreNames.contains('checkpoints')) req.result.createObjectStore('checkpoints');
      };
      req.onsuccess = () => resolve(req.result);
      req.onerror = () => reject(req.error);
    });
    await new Promise<void>((resolve, reject) => {
      const tx = db.transaction('checkpoints', 'readwrite');
      tx.objectStore('checkpoints').put({
        schema: 1,
        scanId: 'stale-other-scan',
        generation: 1,
        intent: 'continue',
        baseId: 'stale-other-scan',
        acceptedFrames: 50,
        stablePoints: 500,
        savedAtMs: Date.now(),
        relockTransform: { yaw: 0, tx: 0, ty: 0, tz: 0 },
        artifactBytes: new Uint8Array(bytesArr),
      }, 'OBJ_0001:S000001');
      tx.oncomplete = () => resolve();
      tx.onerror = () => reject(tx.error);
    });
    db.close();
  }, Array.from(scanABytes));
  await page1.close();

  // 2. Open page2 with production XR + worker depth fusion; verify stale checkpoint left A untouched,
  //    then start Continue scanning, capture B with unique U_B (y > 1.85), wait for production 5s worker checkpoint, and destroy page2!
  const page2 = await context.newPage();
  await page2.route('https://cdn.jsdelivr.net/npm/@huggingface/transformers@3.8.1/+esm',
    (route) => route.fulfill({ contentType: 'text/javascript', body: 'export {};' }));
  await installJourneyXr(
    page2,
    'alpha-blend',
    true,
    undefined,
    TAG_POSITIONS.map((position, id) => ({ position, size: tagSizeMmForId(id) / 1000 })),
    (_u, v) => 1.5 + v * 0.6,
  );
  await page2.goto('/');
  await expect(page2.locator('.device-dot')).toHaveClass(/online/);
  await openSavedSessionScan(page2, 'en');
  await page2.waitForTimeout(800);
  expect(saveCalls).toBe(0);
  expect(serverFrameId).toBe(frameIdA);

  await page2.getByRole('button', { name: catalog.en['xr.continue_scan'], exact: true }).click();
  await expect.poll(() => journeyXrState(page2)).toEqual({ requests: 1, active: true });

  // Drive XR frames so tag relock locks onto A and the worker depth fusion builds B (including U_B at y > 1.92)
  for (let i = 0; i < 42; i += 1) {
    await page2.evaluate((idx) => (window as unknown as { __journeyXr: { frame(n: number): void } }).__journeyXr.frame(idx), i);
    await page2.waitForTimeout(60);
  }

  // Wait for XrRuntimePanel's production 5s periodic worker checkpoint writer to persist the Continue checkpoint
  let checkpointWritten: { intent?: string; baseId?: string; stablePoints?: number; hasRelock?: boolean } | null = null;
  await expect.poll(async () => {
    checkpointWritten = await page2.evaluate(async () => {
      const db = await new Promise<IDBDatabase>((resolve, reject) => {
        const req = indexedDB.open('geolocator-scan-checkpoints', 1);
        req.onsuccess = () => resolve(req.result);
        req.onerror = () => reject(req.error);
      });
      const rec = await new Promise<Record<string, unknown> | null>((resolve) => {
        const tx = db.transaction('checkpoints', 'readonly');
        const getReq = tx.objectStore('checkpoints').get('OBJ_0001:S000001');
        getReq.onsuccess = () => resolve((getReq.result as Record<string, unknown> | undefined) ?? null);
      });
      db.close();
      if (rec === null) return null;
      return {
        intent: rec.intent as string | undefined,
        baseId: rec.baseId as string | undefined,
        stablePoints: rec.stablePoints as number | undefined,
        hasRelock: rec.relockTransform != null,
      };
    });
    return checkpointWritten?.intent === 'continue' &&
      checkpointWritten?.baseId === frameIdA &&
      (checkpointWritten?.stablePoints ?? 0) >= 120 &&
      checkpointWritten?.hasRelock === true;
  }, { timeout: 15_000 }).toBe(true);

  // Destroy page2 without clicking Finish
  await page2.close();

  // 3. Reopen page3 -> automatic Continue recovery -> real worker merge A+B -> server commit -> checkpoint cleanup -> reload readback
  const page3 = await context.newPage();
  await page3.goto('/');
  await expect(page3.locator('.device-dot')).toHaveClass(/online/);
  await openSavedSessionScan(page3, 'en');

  await expect.poll(() => saveCalls, { timeout: 15_000 }).toBe(1);
  expect(serverFrameId).not.toBe(frameIdA);

  // Consumed checkpoint must be cleaned up after verified commit
  await expect.poll(async () => page3.evaluate(async () => {
    const db = await new Promise<IDBDatabase>((resolve, reject) => {
      const req = indexedDB.open('geolocator-scan-checkpoints', 1);
      req.onsuccess = () => resolve(req.result);
      req.onerror = () => reject(req.error);
    });
    const value = await new Promise<unknown>((resolve) => {
      const tx = db.transaction('checkpoints', 'readonly');
      const getReq = tx.objectStore('checkpoints').get('OBJ_0001:S000001');
      getReq.onsuccess = () => resolve(getReq.result ?? null);
    });
    db.close();
    return value;
  }), { timeout: 10_000 }).toBeNull();

  // Reload and verify server readback serves the merged A+B scan containing BOTH unique regions U_A and U_B
  loadCalls = 0;
  await page3.reload();
  await expect(page3.locator('.device-dot')).toHaveClass(/online/);
  await openSavedSessionScan(page3, 'en');
  await expect.poll(() => loadCalls, { timeout: 10_000 }).toBeGreaterThanOrEqual(1);
  await expect(page3.getByRole('heading', { name: catalog.en['scan.search_volume_title'], exact: true })).toBeVisible();

  const persistedMerged = decodeScanArtifact(serverScanBytes);
  const uniqueACount = countPointsInRegion(persistedMerged.positions, persistedMerged.pointCount, (x) => x < -2.0);
  const uniqueBCount = countPointsInRegion(persistedMerged.positions, persistedMerged.pointCount, (_x, y) => y > 1.92);
  expect(uniqueACount).toBeGreaterThan(0);
  expect(uniqueBCount).toBeGreaterThan(0);
  expect(persistedMerged.pointCount).toBeGreaterThan(snapA.pointCount);
});
