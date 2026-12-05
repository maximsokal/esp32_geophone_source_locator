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
import { mergeQuality } from '../xr/support/mergeQuality';

/* Issue #45, run 2026-12-05_212551, through the browser: the REAL scan A, the REAL continuation B and the seed the five tags gave are put where the phone had
   them (the saved scan on the device, the durable Continue checkpoint in IndexedDB); the production recovery, the production continuation worker, the
   save and the server readback do the rest. Only the device's HTTP side is the fake used by every other journey. */
const FIXTURES = fileURLToPath(new URL('../fixtures/phone-lab-2026-12-05-212551/', import.meta.url));
const bytesOf = (name: string) => new Uint8Array(readFileSync(resolve(FIXTURES, name)));
const evidence = JSON.parse(new TextDecoder().decode(bytesOf('seed-first.json'))) as {
  seed: { yaw: number; tx: number; ty: number; tz: number }; relock: unknown; firstDepthLock?: unknown; tagCorrespondences: unknown[];
};
const KEY = 'OBJ_0001:S000001';
let currentLogs: string[] = [];
test.afterEach(async ({}, info) => {
  if (info.status === 'passed') return;
  mkdirSync(new URL('../../../.test-build/merge-212551-logs/', import.meta.url), { recursive: true });
  writeFileSync(new URL(`../../../.test-build/merge-212551-logs/${info.title.replace(/[^a-z0-9]+/gi, '_')}.txt`, import.meta.url), currentLogs.join('\n'));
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
    key: KEY, schema: 1, scanId: 'draft-212551', generation: 1, intent: 'continue', baseId, acceptedFrames: 103, stablePoints: 2003, savedAtMs: Date.now(),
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

test('MERGE-212551-04: the real A and B are merged by the production worker, saved, and read back from the device with their unique regions', async ({ page, api }) => {
  test.setTimeout(120_000);
  const b = decodeScanArtifact(bytesOf('b-first.bin'));
  const { server, a, savedTags } = await setup(page, api, bytesOf('b-first.bin'));
  await page.reload();
  await expect(page.locator('.device-dot')).toHaveClass(/online/);
  await openSavedSessionScan(page, 'en');
  await expect.poll(() => server.saveCalls, { timeout: 60_000 }).toBeGreaterThanOrEqual(1);

  // the device holds ONE new scan: A + B, read back and decoded exactly as a later session would
  const readBack = decodeScanArtifact(server.serverScanBytes);
  expect(server.serverFrameId).not.toBe(server.frameIdA);
  expect(createScanIdentity(server.serverScanBytes).frameId).toBe(server.serverFrameId);
  expect(readBack.pointCount).toBeGreaterThan(a.pointCount);
  expect(readBack.pointCount).toBeLessThan(a.pointCount + b.pointCount);
  const quality = mergeQuality(a, b, evidence.seed, readBack);
  expect(quality.uniqueARetained, 'A own region').toBeGreaterThanOrEqual(0.9);
  expect(quality.uniqueBRetained, 'B own region').toBeGreaterThanOrEqual(0.9);
  expect(quality.holeFree).toBeGreaterThanOrEqual(0.9);
  expect(quality.normalsPreserved).toBeGreaterThanOrEqual(0.85);
  expect(readBack.occupiedSurfaceVoxelCount).toBeGreaterThanOrEqual(a.occupiedSurfaceVoxelCount);

  // the tag file belongs to the scan that was written with it, and the five devices keep their saved coordinates
  await expect.poll(() => decodeTagPositions(server.tagsText)?.scan_frame_id, { timeout: 15_000 }).toBe(server.serverFrameId);
  const tags = decodeTagPositions(server.tagsText)!;
  expect(tags.nodes.map((n) => n.tag_id)).toEqual([0, 1, 2, 3, 4]);
  for (const node of tags.nodes) {
    const before = savedTags.nodes.find((n) => n.tag_id === node.tag_id)!;
    expect(Math.hypot(node.x_mm - before.x_mm, node.y_mm - before.y_mm, node.z_mm - before.z_mm), `tag ${node.tag_id}`).toBeLessThanOrEqual(1);
  }
  // the refusal memory was not written for a merge that succeeded, and the draft is gone only now that the result is confirmed saved
  await expect.poll(() => readCheckpoint(page, KEY), { timeout: 30_000 }).toBeNull();
});

test('DRAFT-RETRY-03: a draft refused for its content is not merged again by a reload, keeps A and the draft, and is tried again when the draft changes', async ({ page, context, api }) => {
  test.setTimeout(150_000);
  const original = decodeScanArtifact(bytesOf('b-first.bin'));
  // the same cloud with its normals turned by 90 degrees: incompatible surfaces, a deterministic refusal
  const turned = { ...original, normals: Float32Array.from(original.normals, (v, i) => i % 3 === 0 ? -original.normals[i + 1] : i % 3 === 1 ? original.normals[i - 1] : v) };
  const { encodeScanArtifact } = await import('../../src/xr/scanArtifact');
  const turnedBytes = encodeScanArtifact(turned);
  const { server, logs } = await setup(page, api, turnedBytes);
  /* long events are sent in numbered parts: an event is counted once, by its first part */
  const count = (name: string) => (logs.join(String.fromCharCode(10)).match(new RegExp(name + '(?: ~\\d+\\.1/\\d+~ ' + name + ')? \\|', 'g')) ?? []).length;

  await page.reload();
  await openSavedSessionScan(page, 'en');
  await expect.poll(() => count('SCAN_CONTINUATION_REJECTED'), { timeout: 60_000 }).toBe(1);
  expect(server.saveCalls).toBe(0);
  expect(server.serverFrameId).toBe(server.frameIdA);
  expect((await readCheckpoint(page, KEY))?.baseId).toBe(server.frameIdA);   // the draft is kept
  expect(await page.evaluate(() => localStorage.getItem('geolocator-continuation-rejections'))).toContain(KEY);

  // reload twice: the same draft, the same saved scan, the same seed: no second merge, only the skip, and the draft is still there
  for (let i = 0; i < 2; i += 1) {
    const reopened = await context.newPage();
    await reopened.route('https://cdn.jsdelivr.net/npm/@huggingface/transformers@3.8.1/+esm', (route) => route.fulfill({ contentType: 'text/javascript', body: 'export {};' }));
    await reopened.goto('/');
    await expect(reopened.locator('.device-dot')).toHaveClass(/online/);
    await openSavedSessionScan(reopened, 'en');
    await expect.poll(() => count('SCAN_CHECKPOINT_RECOVERY_SKIPPED'), { timeout: 30_000 }).toBeGreaterThanOrEqual(i + 1);
    await reopened.close();
  }
  expect(count('SCAN_CONTINUATION_REJECTED'), 'no second attempt').toBe(1);
  expect(logs.join(String.fromCharCode(10))).toContain('same_inputs_already_rejected');
  expect(server.saveCalls).toBe(0);
  expect(server.serverFrameId).toBe(server.frameIdA);
  expect((await readCheckpoint(page, KEY))?.baseId).toBe(server.frameIdA);

  // new evidence (a different draft: the real B) is a different input and IS tried again
  await seedCheckpoint(page, server.frameIdA, bytesOf('b-first.bin'), evidence.seed);
  const third = await context.newPage();
  await third.route('https://cdn.jsdelivr.net/npm/@huggingface/transformers@3.8.1/+esm', (route) => route.fulfill({ contentType: 'text/javascript', body: 'export {};' }));
  await third.goto('/');
  await openSavedSessionScan(third, 'en');
  await expect.poll(() => server.saveCalls, { timeout: 60_000 }).toBeGreaterThanOrEqual(1);
  await third.close();
});
