import { mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import type { Page } from '@playwright/test';
import { test, expect } from './fixtures/device';
import { openSavedSessionScan } from './fixtures/saved-scan';
import { installContinueServer, readCheckpoint } from './fixtures/continue-scan';
import { decodeScanArtifact } from '../../src/xr/scanArtifact';
import { createScanIdentity } from '../../src/xr/scanIdentity';
import { decodeTagPositions, encodeTagPositions } from '../../src/xr/fiducial/tagPositionsArtifact';
import { tsdfGeometryFingerprint } from '../../src/xr/tsdfMeshCache';
import { shareNear } from '../support/meshMetrics';

/* Issue #45, run 2026-12-05_212551, through the browser: the REAL scan A, the REAL continuation B and the seed the five tags gave are put where the phone had
   them (the saved scan on the device, the durable Continue checkpoint in IndexedDB); the production recovery, the production continuation worker, the
   save and the server readback do the rest. Only the device's HTTP side is the fake used by every other journey. */
const FIXTURES = fileURLToPath(new URL('../fixtures/phone-lab-2026-12-05-234829/', import.meta.url));
const bytesOf = (name: string) => new Uint8Array(readFileSync(resolve(FIXTURES, name)));
const evidence = JSON.parse(new TextDecoder().decode(bytesOf('seed.json'))) as {
  seed: { yaw: number; tx: number; ty: number; tz: number }; relock: unknown; firstDepthLock?: unknown; tagCorrespondences: unknown[];
};
const KEY = 'OBJ_0001:S000001';
let currentLogs: string[] = [];
test.afterEach(async ({}, info) => {
  if (info.status === 'passed') return;
  mkdirSync(new URL('../../../.test-build/merge-234829-logs/', import.meta.url), { recursive: true });
  writeFileSync(new URL(`../../../.test-build/merge-234829-logs/${info.title.replace(/[^a-z0-9]+/gi, '_')}.txt`, import.meta.url), currentLogs.join('\n'));
});

async function seedCheckpoint(page: Page, baseId: string, bBytes: Uint8Array, relockTransform: typeof evidence.seed) {
  await page.evaluate(async ({ record }) => {
    const db = await new Promise<IDBDatabase>((resolveDb, reject) => {
      const request = indexedDB.open('geolocator-scan-checkpoints', 1);
      request.onupgradeneeded = () => { if (!request.result.objectStoreNames.contains('checkpoints')) request.result.createObjectStore('checkpoints'); };
      request.onsuccess = () => resolveDb(request.result);
      request.onerror = () => reject(request.error);
    });
    await new Promise<void>((resolveTx, reject) => {
      const tx = db.transaction('checkpoints', 'readwrite');
      tx.objectStore('checkpoints').put({ ...record, artifactBytes: new Uint8Array(record.artifactBytes) }, record.key);
      tx.oncomplete = () => resolveTx();
      tx.onerror = () => reject(tx.error);
    });
    db.close();
  }, { record: {
    key: KEY, schema: 1, scanId: 'draft-234829', generation: 1, intent: 'continue', baseId, acceptedFrames: 120, stablePoints: 3087, savedAtMs: Date.now(),
    relockTransform, relock: evidence.relock, ...(evidence.firstDepthLock === undefined ? {} : { firstDepthLock: evidence.firstDepthLock }),
    tagCorrespondences: evidence.tagCorrespondences, spatial: { state: 'valid', reason: null, epoch: 1, autoMergeEligible: true },
    artifactBytes: Array.from(bBytes),
  } });
}

async function setup(page: Page, api: Parameters<typeof installContinueServer>[0], bBytes: Uint8Array) {
  const a = decodeScanArtifact(bytesOf('scan-a.bin'));
  const server = installContinueServer(api, a as never);
  // A's own tag layout (the five devices of that run), bound to the scan the device holds
  const savedTags = decodeTagPositions(new TextDecoder().decode(bytesOf('tags-a.json')))!;
  server.tagsText = encodeTagPositions({ ...savedTags, scan_frame_id: server.frameIdA });
  const logs: string[] = []; currentLogs = logs;
  api.overrides.set('POST /api/client-log', async (route) => { logs.push(route.request().postData() ?? ''); await route.fulfill({ status: 204 }); });
  await page.route('https://cdn.jsdelivr.net/npm/@huggingface/transformers@3.8.1/+esm', (route) => route.fulfill({ contentType: 'text/javascript', body: 'export {};' }));
  await page.goto('/');
  await expect(page.locator('.device-dot')).toHaveClass(/online/);
  await seedCheckpoint(page, server.frameIdA, bBytes, evidence.seed);
  return { server, a, logs, savedTags };
}


/** B's certified samples in A's frame, rotated by hand: independent of the production transform. */
function bInA(b: ReturnType<typeof decodeScanArtifact>): Float32Array {
  const { yaw, tx, ty, tz } = evidence.seed, c = Math.cos(yaw), s = Math.sin(yaw);
  const out = new Float32Array(b.tsdfPointCount * 3);
  for (let i = 0; i < b.tsdfPointCount; i += 1) {
    const x = b.tsdfPositions[i * 3], y = b.tsdfPositions[i * 3 + 1];
    out.set([c * x - s * y + tx, s * x + c * y + ty, b.tsdfPositions[i * 3 + 2] + tz], i * 3);
  }
  return out;
}

test('MESH-MERGE-234829-03: save A, Continue-merge the real B, read the saved scan back and reload: A and B TSDF both persist (the mesh itself is covered by MESH-MERGE-234829-02)', async ({ page, api }) => {
  test.setTimeout(180_000);
  const b = decodeScanArtifact(bytesOf('b.bin'));
  const { server, a, savedTags, logs } = await setup(page, api, bytesOf('b.bin'));
  await page.reload();
  await expect(page.locator('.device-dot')).toHaveClass(/online/);
  await openSavedSessionScan(page, 'en');
  await expect.poll(() => server.saveCalls, { timeout: 90_000 }).toBeGreaterThanOrEqual(1);

  // what the device holds is read back and decoded exactly as a later session would
  const readBack = decodeScanArtifact(server.serverScanBytes);
  expect(createScanIdentity(server.serverScanBytes).frameId).toBe(server.serverFrameId);
  expect(server.serverFrameId).not.toBe(server.frameIdA);
  expect(readBack.tsdfPointCount, 'the extension TSDF is persisted (the broken build kept 473)').toBeGreaterThan(a.tsdfPointCount + 500);
  const bTsdf = bInA(b), aTsdf = a.tsdfPositions.slice(0, a.tsdfPointCount * 3);
  const keepB: number[] = [];
  for (let i = 0; i < bTsdf.length; i += 3) if (shareNear(bTsdf.slice(i, i + 3), aTsdf, 0.15) === 0) keepB.push(bTsdf[i], bTsdf[i + 1], bTsdf[i + 2]);
  const uniqueB = new Float32Array(keepB);
  expect(uniqueB.length / 3).toBeGreaterThan(300);

  // the persisted TSDF holds B's own region (certified samples of B within one voxel of the independently transformed positions) and A's
  const persisted = readBack.tsdfPositions.slice(0, readBack.tsdfPointCount * 3);
  expect(shareNear(uniqueB, persisted, 0.05), 'B region persisted').toBeGreaterThanOrEqual(0.95);
  expect(shareNear(aTsdf, persisted, 0.05), 'A region persisted').toBeGreaterThanOrEqual(0.95);
  // a second decode of the same bytes (a reload) has the same geometry fingerprint: the TSDF mesh cache cannot serve a stale A-only mesh for it
  const again = decodeScanArtifact(server.serverScanBytes);
  expect(tsdfGeometryFingerprint(again)).toBe(tsdfGeometryFingerprint(readBack));
  expect(tsdfGeometryFingerprint(readBack)).not.toBe(tsdfGeometryFingerprint(a));

  // the production app logged what it did with the TSDF evidence
  await expect.poll(() => logs.join(String.fromCharCode(10)).includes('SCAN_TSDF_MERGE_ADMISSION'), { timeout: 15_000 }).toBe(true);
  expect(logs.join(String.fromCharCode(10))).toContain('SCAN_OCCUPANCY_MERGE_COVERAGE');
  expect(logs.join(String.fromCharCode(10))).not.toContain('SCAN_TSDF_MERGE_EXTENSION_EXCLUDED');

  // five devices keep their saved coordinates under the new scan identity
  await expect.poll(() => decodeTagPositions(server.tagsText)?.scan_frame_id, { timeout: 15_000 }).toBe(server.serverFrameId);
  const tags = decodeTagPositions(server.tagsText)!;
  expect(tags.nodes.map((n) => n.tag_id)).toEqual([0, 1, 2, 3, 4]);
  for (const node of tags.nodes) {
    const before = savedTags.nodes.find((n) => n.tag_id === node.tag_id)!;
    expect(Math.hypot(node.x_mm - before.x_mm, node.y_mm - before.y_mm, node.z_mm - before.z_mm), `tag ${node.tag_id}`).toBeLessThanOrEqual(1);
  }

  // reload: the saved merged scan is what a new session opens, and it reads back identically
  await page.reload();
  await expect(page.locator('.device-dot')).toHaveClass(/online/);
  await openSavedSessionScan(page, 'en');
  const afterReload = decodeScanArtifact(server.serverScanBytes);
  expect(afterReload.tsdfPointCount).toBe(readBack.tsdfPointCount);
  expect(Array.from(afterReload.tsdfPositions)).toEqual(Array.from(readBack.tsdfPositions));
  expect(await readCheckpoint(page, KEY)).toBeNull();
});
