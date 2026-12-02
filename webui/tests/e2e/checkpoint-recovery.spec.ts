import { test, expect, catalog } from './fixtures/device';
import { openSavedSessionScan } from './fixtures/saved-scan';

const PODS = [
  { id: 'MAIN', role: 'anchor', x_mm: 0, y_mm: 0, z_mm: 0, dist_m: 0, valid: true },
  { id: 'G1', role: 'anchor', x_mm: 2800, y_mm: 0, z_mm: 0, dist_m: 2.8, valid: true },
  { id: 'G2', role: 'anchor', x_mm: 0, y_mm: 4100, z_mm: 0, dist_m: 4.1, valid: true },
];
import { decodeScanArtifact, encodeScanArtifact } from '../../src/xr/scanArtifact';
import { createScanIdentity } from '../../src/xr/scanIdentity';
import { encodeTagPositions } from '../../src/xr/fiducial/tagPositionsArtifact';
import { makeValidScanSnapshot } from '../xr/support/validScanSnapshot';

function makeDenseScanSnapshot(extraPoints: number) {
  const base = makeValidScanSnapshot();
  const baseCount = 220;
  const totalCount = baseCount + extraPoints;
  const positions = new Float32Array(totalCount * 3);
  const confidence = new Float32Array(totalCount);
  const normals = new Float32Array(totalCount * 3);
  const normalConfidence = new Float32Array(totalCount);
  for (let i = 0; i < totalCount; i += 1) {
    let x = 0;
    let y = 0;
    let z = 0;
    let nx = 0;
    let ny = 1;
    let nz = 0;
    if (i < 100) {
      x = (i % 10) * 0.2;
      z = Math.floor(i / 10) * 0.2;
    } else if (i < 160) {
      const k = i - 100;
      y = 0.1 + (k % 6) * 0.12;
      z = Math.floor(k / 6) * 0.2;
      nx = 1;
      ny = 0;
    } else if (i < 220) {
      const k = i - 160;
      x = Math.floor(k / 6) * 0.2;
      y = 0.1 + (k % 6) * 0.12;
      ny = 0;
      nz = 1;
    } else {
      const k = i - 220;
      x = (k % 10) * 0.2;
      z = 2.0 + Math.floor(k / 10) * 0.2;
    }
    positions[i * 3] = x;
    positions[i * 3 + 1] = y;
    positions[i * 3 + 2] = z;
    confidence[i] = 0.92;
    normals[i * 3] = nx;
    normals[i * 3 + 1] = ny;
    normals[i * 3 + 2] = nz;
    normalConfidence[i] = 0.88;
  }
  const maxZ = extraPoints > 0 ? 2.0 + Math.floor((extraPoints - 1) / 10) * 0.2 : 1.8;
  return {
    ...base,
    positions,
    confidence,
    normals,
    normalConfidence,
    pointCount: totalCount,
    rawPointCount: totalCount,
    promotedPointCount: totalCount,
    depthFrameCount: 60 + extraPoints,
    sampledDepthFrames: 30 + Math.floor(extraPoints / 2),
    bounds: { min: [0, 0, 0] as const, max: [1.8, 0.7, maxZ] as const },
    fullBounds: { min: [0, 0, 0] as const, max: [1.8, 0.7, maxZ] as const },
  };
}

test('recovers durable Continue checkpoint across page destruction, merges A+B, persists, and preserves A against stale checkpoints', async ({ page, context, api }) => {
  const snapA = makeDenseScanSnapshot(0);
  const scanABytes = encodeScanArtifact(snapA);
  const frameIdA = createScanIdentity(scanABytes).frameId;

  const snapB = makeDenseScanSnapshot(40);
  const scanBBytes = encodeScanArtifact(snapB);

  let serverScanBytes = Uint8Array.from(scanABytes);
  let serverFrameId = frameIdA;
  let serverTagsText = encodeTagPositions({
    schema: 1, kind: 'tag_positions', frame: 'sensor_main_origin_z_up_mm', scan_frame_id: frameIdA,
    created_at_ms: 600, main_scan_position_mm: [0, 0, 0], weakest_main_triangle_height_mm: 2000,
    nodes: PODS.map((pod, id) => ({
      node_id: id, tag_id: id, x_mm: pod.x_mm ?? 0, y_mm: pod.y_mm ?? 0, z_mm: 0,
      uncertainty_mm: id === 0 ? 0 : 10, confirmed: id < 3, observations: id < 3 ? 6 : 1, views: 1,
    })),
  });
  let saveCalls = 0;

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

  const page1 = page;
  await page1.goto('/');
  await expect(page1.locator('.device-dot')).toHaveClass(/online/);
  await openSavedSessionScan(page1, 'en');
  await expect(page1.getByRole('heading', { name: catalog.en['scan.search_volume_title'], exact: true })).toBeVisible();

  // 1. Seed a STALE/incompatible checkpoint (wrong baseId) and destroy page1 -> must NOT overwrite scan A!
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
  }, Array.from(scanBBytes));
  await page1.close();

  const page2 = await context.newPage();
  await page2.goto('/');
  await expect(page2.locator('.device-dot')).toHaveClass(/online/);
  await openSavedSessionScan(page2, 'en');
  await page2.waitForTimeout(800);
  expect(saveCalls).toBe(0);
  expect(serverFrameId).toBe(frameIdA);

  // 2. Now seed a VALID Continue checkpoint bound to frameIdA with verified alignment -> destroy page2 -> reopen page3 -> merge A+B & persist!
  await page2.evaluate(async ({ bytesArr, baseId }) => {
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
        scanId: baseId,
        generation: 2,
        intent: 'continue',
        baseId,
        acceptedFrames: 118,
        stablePoints: 2070,
        savedAtMs: Date.now(),
        relockTransform: { yaw: 0, tx: 0, ty: 0, tz: 0 },
        artifactBytes: new Uint8Array(bytesArr),
      }, 'OBJ_0001:S000001');
      tx.oncomplete = () => resolve();
      tx.onerror = () => reject(tx.error);
    });
    db.close();
  }, { bytesArr: Array.from(scanBBytes), baseId: frameIdA });
  await page2.close();

  const page3 = await context.newPage();
  await page3.goto('/');
  await expect(page3.locator('.device-dot')).toHaveClass(/online/);
  await openSavedSessionScan(page3, 'en');

  // Wait for automatic Continue recovery + worker merge A+B + server commit
  await expect.poll(() => saveCalls, { timeout: 15_000 }).toBe(1);
  expect(serverFrameId).not.toBe(frameIdA);
  const mergedSnapshot = decodeScanArtifact(serverScanBytes);
  expect(mergedSnapshot.pointCount).toBeGreaterThanOrEqual(snapA.pointCount);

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

  // Reload and verify server readback serves the merged A+B scan
  await page3.reload();
  await expect(page3.locator('.device-dot')).toHaveClass(/online/);
  await openSavedSessionScan(page3, 'en');
  await expect(page3.getByRole('heading', { name: catalog.en['scan.search_volume_title'], exact: true })).toBeVisible();
  expect(saveCalls).toBe(1);
});
