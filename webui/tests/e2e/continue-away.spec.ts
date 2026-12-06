import { mkdirSync, writeFileSync } from 'node:fs';
import type { Page } from '@playwright/test';
import { test, expect, catalog } from './fixtures/device';
import { openSavedSessionScan } from './fixtures/saved-scan';
import { installJourneyXr, journeyXrState } from './fixtures/xr-session';
import { countPointsInRegion, installContinueServer, makeScanASnapshot, TAG_POSITIONS } from './fixtures/continue-scan';
import { decodeScanArtifact } from '../../src/xr/scanArtifact';
import { decodeTagPositions } from '../../src/xr/fiducial/tagPositionsArtifact';
import { tagSizeMmForId } from '../../src/xr/fiducial/tagBindings.gen';

/* Issue #45, run 2026-12-05_152829: after a valid Continue lock, leaving the tags for ~15 s raised a false
   "Tracking jumped" veto. Production runtime, fusion worker, depth workers and persistence run; only the XR device
   and the detector boundary (projected tag corners) are simulated, as in every other journey fixture. */
let currentLogs: string[] = [];
test.afterEach(async ({}, info) => {
  if (info.status === 'passed') return;
  const nl = String.fromCharCode(10);
  mkdirSync(new URL('../../../.test-build/continue-away-logs/', import.meta.url), { recursive: true });
  writeFileSync(new URL(`../../../.test-build/continue-away-logs/${info.title.replace(/[^a-z0-9]+/gi, '_')}.txt`, import.meta.url),
    currentLogs.join(nl).replaceAll(String.fromCharCode(92) + 'n', nl));
});

type Xr = { frame(n: number): void; setTagsVisible(v: boolean | number[]): void; setCameraBias(m: number): void;
  setTagTamper(ids: number[] | null, by: [number, number, number] | [number, number, number][]): void; resetReference(): void; tamperedDetections(): { posted: number; delivered: number }; holdDetector(): void; releaseDetector(): void; setTracking(s: string): void };
const xr = <T>(page: Page, fn: (x: Xr) => T) => page.evaluate(`(${fn.toString()})(window.__journeyXr)`) as Promise<T>;

async function drive(page: Page, from: number, count: number, wallMs: number, bias?: (i: number) => number) {
  for (let i = 0; i < count; i += 1) {
    const b = bias?.(i);
    if (b !== undefined) await page.evaluate(m => (window as unknown as { __journeyXr: Xr }).__journeyXr.setCameraBias(m), b);
    await page.evaluate(n => (window as unknown as { __journeyXr: Xr }).__journeyXr.frame(n), from + i);
    await page.waitForTimeout(wallMs);
  }
  return from + count;
}

/** The detector is sampled on the adaptive tag cadence (330-1000 ms), so N XR frames do not mean N detections. Drives one frame at a time until exactly `count` detector results built under the tamper were delivered to the app. */
async function driveUntilTampered(page: Page, from: number, count: number, wallMs: number, maxFrames = 16) {
  let frame = from;
  for (let i = 0; i < maxFrames; i += 1) {
    if ((await xr(page, x => x.tamperedDetections())).delivered >= count) break;
    frame = await drive(page, frame, 1, wallMs);
  }
  const { delivered } = await xr(page, x => x.tamperedDetections());
  expect(delivered, 'tampered detections delivered').toBe(count);
  return frame;
}

const stablePoints = async (page: Page) => Number(((await page.getByText(catalog.en['xr.detail.stable_points'], { exact: true }).locator('..').locator('dd').textContent()) ?? '').replace(/\D/g, ''));

async function startContinue(page: Page, api: Parameters<typeof installContinueServer>[0]) {
  const snapA = makeScanASnapshot();
  const server = installContinueServer(api, snapA);
  await page.route('https://cdn.jsdelivr.net/npm/@huggingface/transformers@3.8.1/+esm', route => route.fulfill({ contentType: 'text/javascript', body: 'export {};' }));
  await installJourneyXr(page, 'alpha-blend', true, undefined, TAG_POSITIONS.map((position, id) => ({ position, size: tagSizeMmForId(id) / 1000 })), (_u, v) => 1.5 + v * 0.6);
  await page.goto('/');
  await expect(page.locator('.device-dot')).toHaveClass(/online/);
  await openSavedSessionScan(page, 'en');
  await page.waitForTimeout(800);
  await page.getByRole('button', { name: catalog.en['xr.continue_scan'], exact: true }).click();
  await expect.poll(() => journeyXrState(page)).toEqual({ requests: 1, active: true });
  return { server, snapA };
}

for (const awaySeconds of [5, 15, 30, 60]) {
  test(`CONTINUE-AWAY-02: ${awaySeconds} s without tags keeps the lock, accumulates geometry, and survives Finish + reload`, async ({ page, api }) => {
    test.setTimeout(240_000);
    const logs: string[] = []; currentLogs = logs;
    api.overrides.set('POST /api/client-log', async route => { logs.push(route.request().postData() ?? ''); await route.fulfill({ status: 204 }); });
    const { server, snapA } = await startContinue(page, api);

    // lock and refine on all tags, then let the observations age
    let frame = await drive(page, 0, 48, 120);
    await expect.poll(() => stablePoints(page), { timeout: 15_000 }).toBeGreaterThan(0);
    const beforeAway = await stablePoints(page);
    await xr(page, x => x.setTagsVisible(false));
    const awayFrames = awaySeconds * 4;
    frame = await drive(page, frame, awayFrames, 250, i => Math.min(i * 0.005, 1.2));
    const afterAway = await stablePoints(page);
    expect(afterAway).toBeGreaterThanOrEqual(beforeAway);
    if (awaySeconds >= 15) expect(afterAway).toBeGreaterThan(beforeAway);
    // nothing in the page told the user the scan broke just because the tags left the view
    await expect(page.getByText(/Tracking jumped|AR restarted/)).toHaveCount(0);
    expect(logs.join('\n')).not.toContain('XR_SPATIAL_ADMISSION_CLOSED');
    expect(logs.join('\n')).not.toContain('XR_SPATIAL_SHIFT_SUSPECTED');

    // return to the tags, then Finish
    await xr(page, x => x.setTagsVisible(true));
    frame = await drive(page, frame, 20, 120, i => Math.max(Math.min((awayFrames - 1) * 0.005, 1.2) - i * 0.07, 0));
    await xr(page, x => x.setCameraBias(0));
    frame = await drive(page, frame, 24, 120);
    await expect(page.locator('.xr-finish-button')).toBeEnabled();
    await page.locator('.xr-finish-button').click();
    await expect.poll(() => server.saveCalls, { timeout: 30_000 }).toBe(1);
    expect(server.serverFrameId).not.toBe(server.frameIdA);

    const merged = decodeScanArtifact(server.serverScanBytes);
    expect(merged.pointCount).toBeGreaterThan(snapA.pointCount);
    expect(countPointsInRegion(merged.positions, merged.pointCount, x => x < -2.0)).toBeGreaterThan(0);
    // geometry gathered while no tag was visible is in the saved scan (the drift only reaches x > 2.5 late in the long runs)
    if (awaySeconds === 60) expect(countPointsInRegion(merged.positions, merged.pointCount, x => x > 2.5)).toBeGreaterThan(0);
    const tags = decodeTagPositions(server.tagsText);
    expect(tags.nodes.map(n => n.tag_id)).toEqual([0, 1, 2, 3, 4]);

    // reload: the merged scan loads back and Continue is offered again
    server.loadCalls = 0;
    await page.reload();
    await expect(page.locator('.device-dot')).toHaveClass(/online/);
    await openSavedSessionScan(page, 'en');
    await expect.poll(() => server.loadCalls, { timeout: 10_000 }).toBeGreaterThanOrEqual(1);
    await expect(page.getByRole('button', { name: catalog.en['xr.continue_scan'], exact: true })).toBeEnabled();
  });
}


const DRIFT_LOG = {
  /* shifts recorded in the 152829 XR_SPATIAL_SHIFT_SUSPECTED event: G2 aged 13.4 s, G4 and G1 fresh */
  g2: [-0.0019, -0.0066, -0.014] as [number, number, number],
  g4: [-0.0019, -0.0345, -0.0128] as [number, number, number],
  g1: [-0.0046, -0.0102, -0.0048] as [number, number, number],
};

test('CONTINUE-AWAY-04: the drift pattern of run 152829 (aged G2, fresh G4 and G1) does not stop a Continue', async ({ page, api }) => {
  test.setTimeout(180_000);
  const logs: string[] = []; currentLogs = logs;
  api.overrides.set('POST /api/client-log', async route => { logs.push(route.request().postData() ?? ''); await route.fulfill({ status: 204 }); });
  const { server } = await startContinue(page, api);
  let frame = await drive(page, 0, 48, 120);
  await expect.poll(() => stablePoints(page), { timeout: 15_000 }).toBeGreaterThan(0);
  await xr(page, x => x.setTagTamper([2], [-0.0019, -0.0066, -0.014]));
  frame = await drive(page, frame, 16, 250);                      // G2 is seen displaced, then ages
  await xr(page, x => x.setTagsVisible(false));
  frame = await drive(page, frame, 52, 250, i => i * 0.004);      // ~13 s with no tag
  const before = await stablePoints(page);
  await xr(page, x => { x.setTagTamper([1, 4], [[-0.0046, -0.0102, -0.0048], [-0.0019, -0.0345, -0.0128]]); x.setTagsVisible([1, 4]); });
  frame = await drive(page, frame, 60, 250, i => 0.2 - i * 0.003);   // ~15 s with only G1 and G4 back, drifted
  const text = logs.join('\n');
  expect(text).not.toContain('XR_SPATIAL_ADMISSION_CLOSED');
  await expect(page.getByText(/Tracking jumped/)).toHaveCount(0);
  expect(await stablePoints(page)).toBeGreaterThanOrEqual(before);
  await xr(page, x => { x.setTagTamper(null, [0, 0, 0]); x.setTagsVisible(true); x.setCameraBias(0); });
  frame = await drive(page, frame, 24, 120);
  await page.locator('.xr-finish-button').click();
  await expect.poll(() => server.saveCalls, { timeout: 30_000 }).toBe(1);
  void DRIFT_LOG;
});

test('CONTINUE-UI-01: tags out of view is shown as a normal state, never as tracking loss', async ({ page, api }) => {
  test.setTimeout(120_000);
  const logs: string[] = []; currentLogs = logs;
  api.overrides.set('POST /api/client-log', async route => { logs.push(route.request().postData() ?? ''); await route.fulfill({ status: 204 }); });
  await startContinue(page, api);
  let frame = await drive(page, 0, 48, 120);
  await expect(page.locator('[data-spatial-state="tracking"]')).toBeVisible();
  await xr(page, x => x.setTagsVisible(false));
  frame = await drive(page, frame, 20, 250);
  const calm = page.locator('[data-spatial-state="tags-out-of-view"]');
  await expect(calm).toBeVisible();
  await expect(calm).toContainText('tracking is working');
  await expect(page.locator('[data-spatial-state="tracking-lost"], [data-spatial-state="confirmed"], [data-spatial-state="suspected"]')).toHaveCount(0);
  await xr(page, x => x.setTagsVisible(true));
  frame = await drive(page, frame, 10, 120);
  await expect(page.locator('[data-spatial-state="tracking"]')).toBeVisible();
  await expect(calm).toHaveCount(0);
  await expect.poll(() => logs.join('\n'), { timeout: 20_000 }).toContain('XR_TAGS_RETURNED');
  expect(logs.join('\n')).toContain('XR_TAGS_OUT_OF_VIEW');
});

/* A scenario shared by the genuine-corruption tests: lock, drift the camera slowly, inject, give the tags a moment in view, then drift far. */
async function corruptionRun(page: Page, api: Parameters<typeof installContinueServer>[0], inject: (page: Page) => Promise<void>, settleFrames: number, driftFrames: number) {
  const logs: string[] = []; currentLogs = logs;
  (api as unknown as { overrides: Map<string, unknown> }).overrides.set('POST /api/client-log', async (route: import('@playwright/test').Route) => { logs.push(route.request().postData() ?? ''); await route.fulfill({ status: 204 }); });
  const { server, snapA } = await startContinue(page, api);
  let frame = await drive(page, 0, 48, 120);
  await expect.poll(() => stablePoints(page), { timeout: 15_000 }).toBeGreaterThan(0);
  frame = await drive(page, frame, 20, 200, i => i * 0.005);
  await inject(page);
  frame = await drive(page, frame, settleFrames, 200, () => 0.1);
  frame = await drive(page, frame, driftFrames, 200, i => 0.1 + i * 0.03);
  return { logs, server, snapA, frame };
}

for (const kind of ['tracking loss', 'emulated position'] as const) {
  test(`CONTINUE-AWAY-03: genuine corruption (${kind}) closes admission, shows the right state and saves only the certified prefix`, async ({ page, api }) => {
    test.setTimeout(180_000);
    const run = await corruptionRun(page, api, async p => {
      if (kind === 'tracking loss') await xr(p, x => x.setTracking('lost'));
      else if (kind === 'emulated position') await xr(p, x => x.setTracking('emulated'));
    }, 6, 40);
    await expect.poll(() => run.logs.join('\n'), { timeout: 20_000 }).toContain('XR_SPATIAL_ADMISSION_CLOSED');
    await expect(page.locator('[data-spatial-state="tags-out-of-view"]')).toHaveCount(0);
    if (kind === 'tracking loss') await expect(page.locator('[data-spatial-state="tracking-lost"]')).toBeVisible();
    // growth stopped: nothing after the boundary was admitted
    let frozen = -1;
    await expect.poll(async () => { const now = await stablePoints(page); const same = now === frozen; frozen = now; return same; }, { intervals: [1500], timeout: 20_000 }).toBe(true);
    await drive(page, run.frame, 10, 200, i => 1.5 + i * 0.03);
    await page.waitForTimeout(1500);
    expect(await stablePoints(page)).toBe(frozen);
    await page.locator('.xr-finish-button').click();
    await expect.poll(() => run.server.saveCalls, { timeout: 30_000 }).toBe(1);
    const merged = decodeScanArtifact(run.server.serverScanBytes);
    expect(merged.pointCount).toBeGreaterThan(run.snapA.pointCount);
    // the corrupted extension (camera drifted far along x) is not in the saved scan
    expect(countPointsInRegion(merged.positions, merged.pointCount, x => x > 2.5)).toBe(0);
    await expect.poll(() => run.logs.join('\n'), { timeout: 20_000 }).toContain('XR_CERTIFIED_PREFIX_SAVED');
  });
}

test('CONTINUE-AWAY-03: a reference reset closes admission and, with the known tags in view, is verified and resumed', async ({ page, api }) => {
  test.setTimeout(180_000);
  const run = await corruptionRun(page, api, p => xr(p, x => x.resetReference()), 30, 0);
  const text = () => run.logs.join('\n');
  await expect.poll(text, { timeout: 20_000 }).toContain('XR_SPATIAL_ADMISSION_CLOSED');
  await expect.poll(text, { timeout: 20_000 }).toContain('XR_SPATIAL_ADMISSION_RESUMED');
  expect(text().indexOf('XR_SPATIAL_ADMISSION_CLOSED')).toBeLessThan(text().indexOf('XR_SPATIAL_ADMISSION_RESUMED'));
  await expect(page.locator('[data-spatial-state="recovered"]')).toBeVisible();
  await expect(page.locator('[data-spatial-state="tracking-lost"], [data-spatial-state="tags-out-of-view"]')).toHaveCount(0);
  await page.locator('.xr-finish-button').click();
  await expect.poll(() => run.server.saveCalls, { timeout: 30_000 }).toBe(1);
});


test('CONTINUE-AWAY-03: a tag result from before a reference reset is ignored and cannot resume or extend the scan', async ({ page, api }) => {
  test.setTimeout(180_000);
  const run = await corruptionRun(page, api, async p => {
    await xr(p, x => x.holdDetector());
    await p.waitForTimeout(800);
    await xr(p, x => { x.setTagsVisible(false); x.resetReference(); });
  }, 8, 0);
  await xr(page, x => x.releaseDetector());                  // the obsolete result arrives after the epoch changed
  const frame = await drive(page, run.frame, 24, 200, i => 0.1 + i * 0.05);
  await expect.poll(() => run.logs.join('\n'), { timeout: 20_000 }).toContain('XR_SPATIAL_ADMISSION_CLOSED');
  await page.waitForTimeout(3000);
  expect(run.logs.join('\n')).not.toContain('XR_SPATIAL_ADMISSION_RESUMED');
  await expect(page.locator('[data-spatial-state="recovered"]')).toHaveCount(0);
  await drive(page, frame, 4, 200);
  await page.locator('.xr-finish-button').click();
  await expect.poll(() => run.server.saveCalls, { timeout: 30_000 }).toBe(1);
  const merged = decodeScanArtifact(run.server.serverScanBytes);
  expect(countPointsInRegion(merged.positions, merged.pointCount, x => x > 2.5)).toBe(0);
});

test('CONTINUE-AWAY-03: one moved tag drops the relock (frame_jump), never merges, and leaves the saved scan untouched', async ({ page, api }) => {
  test.setTimeout(180_000);
  const run = await corruptionRun(page, api, p => xr(p, x => x.setTagTamper([3], [0.2, 0, 0])), 24, 0);
  await expect.poll(() => run.logs.join('\n'), { timeout: 20_000 }).toContain('XR_RELOCK_LOST');
  expect(run.logs.join('\n')).toContain('frame_jump');
  await page.locator('.xr-finish-button').click();
  await expect.poll(() => run.logs.join('\n'), { timeout: 20_000 }).toContain('SCAN_CONTINUATION_REJECTED');
  expect(run.server.saveCalls).toBe(0);
  expect(run.server.serverFrameId).toBe(run.server.frameIdA);
});

test('CONTINUE-UI-02: tracking loss, verified recovery and the end of the warning are told apart', async ({ page, api }) => {
  test.setTimeout(150_000);
  const logs: string[] = []; currentLogs = logs;
  api.overrides.set('POST /api/client-log', async route => { logs.push(route.request().postData() ?? ''); await route.fulfill({ status: 204 }); });
  await startContinue(page, api);
  let frame = await drive(page, 0, 48, 120);
  await xr(page, x => x.setTracking('lost'));
  frame = await drive(page, frame, 6, 200);
  const lost = page.locator('[data-spatial-state="tracking-lost"]');
  await expect(lost).toBeVisible();
  await expect(lost).toContainText('tracking was lost');
  await expect(page.locator('[data-spatial-state="tags-out-of-view"]')).toHaveCount(0);
  await xr(page, x => x.setTracking('tracked'));
  frame = await drive(page, frame, 40, 200);
  await expect(page.locator('[data-spatial-state="recovered"]')).toBeVisible();
  await expect(lost).toHaveCount(0);                                   // no stale warning after recovery
  await expect(page.locator('[data-spatial-state="confirmed"], [data-spatial-state="suspected"]')).toHaveCount(0);
  await expect.poll(() => logs.join('\n'), { timeout: 20_000 }).toContain('XR_SPATIAL_ADMISSION_RESUMED');
});

test('CONTINUE-RECOVER-01: Save A -> Continue -> certified B -> tracking loss -> incompatible C -> checkpoint -> page destroyed -> reopened: A+B are restored, C is not', async ({ page, context, api }) => {
  test.setTimeout(240_000);
  const logs: string[] = []; currentLogs = logs;
  api.overrides.set('POST /api/client-log', async route => { logs.push(route.request().postData() ?? ''); await route.fulfill({ status: 204 }); });
  const { server, snapA } = await startContinue(page, api);
  const initialTags = decodeTagPositions(server.tagsText);
  let frame = await drive(page, 0, 48, 120);
  await expect.poll(() => stablePoints(page), { timeout: 15_000 }).toBeGreaterThan(0);
  frame = await drive(page, frame, 20, 200, i => i * 0.005);          // certified B
  const certified = await stablePoints(page);
  const record = () => page.evaluate(async () => {
    const db = await new Promise<IDBDatabase>((resolve, reject) => { const r = indexedDB.open('geolocator-scan-checkpoints', 1); r.onsuccess = () => resolve(r.result); r.onerror = () => reject(r.error); });
    const value = await new Promise<Record<string, unknown> | null>(resolve => { const g = db.transaction('checkpoints', 'readonly').objectStore('checkpoints').get('OBJ_0001:S000001'); g.onsuccess = () => resolve((g.result as Record<string, unknown> | undefined) ?? null); });
    db.close();
    return value === null ? null : { intent: value.intent as string, spatial: (value.spatial ?? null) as { state: string; reason: string | null } | null, stablePoints: value.stablePoints as number, savedAtMs: value.savedAtMs as number };
  });
  // the safe checkpoint written under a valid reference, before any violation
  await expect.poll(async () => (await record())?.spatial?.state, { timeout: 30_000 }).toBe('valid');
  const safe = (await record())!;
  expect(safe.stablePoints).toBeGreaterThan(0);
  await xr(page, x => x.setTracking('lost'));
  frame = await drive(page, frame, 12, 200, i => 0.1 + i * 0.03);
  frame = await drive(page, frame, 40, 200, i => 1.5 + i * 0.05);      // C: far from anything verified, after the boundary (tracking stays lost)
  await expect.poll(() => logs.join('\n'), { timeout: 20_000 }).toContain('XR_SPATIAL_ADMISSION_CLOSED');
  expect(await stablePoints(page)).toBeLessThanOrEqual(certified + 50);       // nothing after the boundary was admitted
  // a NEW checkpoint was written after the boundary (state certified_prefix, newer than the safe one) and holds only what was admitted before it
  await expect.poll(async () => (await record())?.spatial?.state, { timeout: 30_000 }).toBe('certified_prefix');
  const stored = (await record())!;
  expect(stored.intent).toBe('continue');
  expect(stored.spatial!.reason).toBe('tracking-loss');
  expect(safe.spatial!.state).toBe('valid');                              // the earlier record was the safe one; this one replaced it after the boundary (the fixture clock is frozen, so state is the proof)
  expect(stored.stablePoints).toBeLessThanOrEqual(certified + 50);
  expect(server.saveCalls).toBe(0);
  await page.close();                                                  // the page is destroyed without Finish

  const page2 = await context.newPage();
  await page2.route('https://cdn.jsdelivr.net/npm/@huggingface/transformers@3.8.1/+esm', route => route.fulfill({ contentType: 'text/javascript', body: 'export {};' }));
  await installJourneyXr(page2, 'alpha-blend', true, undefined, TAG_POSITIONS.map((position, id) => ({ position, size: tagSizeMmForId(id) / 1000 })), (_u, v) => 1.5 + v * 0.6);
  await page2.goto('/');
  await expect(page2.locator('.device-dot')).toHaveClass(/online/);
  await openSavedSessionScan(page2, 'en');
  await expect.poll(() => server.saveCalls, { timeout: 30_000 }).toBe(1);
  const saved = decodeScanArtifact(server.serverScanBytes);
  expect(saved.pointCount).toBeGreaterThan(snapA.pointCount);                                           // A + B
  expect(countPointsInRegion(saved.positions, saved.pointCount, x => x < -2.0)).toBeGreaterThan(0);    // A is kept
  expect(countPointsInRegion(saved.positions, saved.pointCount, x => x > 2.0)).toBe(0);                // C is not
  // B's own region (the certified extension: beyond A's depth, still before the incompatible C) is in the restored scan
  const pointsOfB = (() => { let n = 0; for (let i = 0; i < saved.pointCount; i += 1) { const x = saved.positions[i * 3]!, y = saved.positions[i * 3 + 1]!; if (y > 1.9 && x > -2.0 && x < 2.0) n += 1; } return n; })();
  expect(pointsOfB).toBeGreaterThan(0);
  // all five devices keep their exact saved coordinates, and the tag file belongs to the artifact that was written with it
  /* The tag file is written after the scan file (two requests): wait for the pair to be complete instead of sampling between them. */
  await expect.poll(() => decodeTagPositions(server.tagsText).scan_frame_id, { timeout: 10_000 }).toBe(server.serverFrameId);
  const restoredTags = decodeTagPositions(server.tagsText);
  expect(restoredTags.nodes.map(n => n.tag_id)).toEqual([0, 1, 2, 3, 4]);
  for (const node of restoredTags.nodes) {
    const before = initialTags.nodes.find(n => n.tag_id === node.tag_id)!;
    expect([node.x_mm, node.y_mm, node.z_mm].map((v, i) => Math.abs(v - [before.x_mm, before.y_mm, before.z_mm][i]!)).every(d => d <= 1), `tag ${node.tag_id}`).toBe(true);
  }
  expect(restoredTags.scan_frame_id).toBe(server.serverFrameId);
  expect(server.serverFrameId).not.toBe(server.frameIdA);
  server.loadCalls = 0;
  await page2.reload();
  await expect(page2.locator('.device-dot')).toHaveClass(/online/);
  await openSavedSessionScan(page2, 'en');
  await expect.poll(() => server.loadCalls, { timeout: 10_000 }).toBeGreaterThanOrEqual(1);
  await expect(page2.getByRole('button', { name: catalog.en['xr.continue_scan'], exact: true })).toBeEnabled();
});

/* The five tags' world positions rotated 15 degrees about the camera axis (shifts computed around the tag centroid): a rotation shows no common
   translation, so it is only "suspected" until fresh witnesses corroborate it. Deterministic: exactly two tampered detections are delivered. */

test('CONTINUE-UNRESOLVED-01: suspected -> detector silence -> timeout -> no accumulation -> verified recovery -> new geometry -> Finish', async ({ page, api }) => {
  test.setTimeout(240_000);
  const logs: string[] = []; currentLogs = logs;
  api.overrides.set('POST /api/client-log', async route => { logs.push(route.request().postData() ?? ''); await route.fulfill({ status: 204 }); });
  const text = () => logs.join('\n');
  const { server, snapA } = await startContinue(page, api);
  let frame = await drive(page, 0, 48, 120);                                   // valid Continue: locked, geometry growing
  await expect.poll(() => stablePoints(page), { timeout: 15_000 }).toBeGreaterThan(0);
  frame = await drive(page, frame, 12, 200, i => i * 0.004);
  const certified = await stablePoints(page);

  await xr(page, x => x.setTagTamper([0, 1, 2, 3, 4], [[-0.02607, -0.01396, 0], [-0.02593, -0.13507, 0], [0.03222, 0.08323, 0], [0.08945, -0.05142, 0], [-0.06967, 0.11721, 0]]));
  frame = await driveUntilTampered(page, frame, 2, 300);                        // exactly two tampered detections handed to the app
  await expect.poll(text, { timeout: 15_000 }).toContain('XR_SPATIAL_SHIFT_SUSPECTED');
  expect(text()).not.toContain('XR_COMMON_SPATIAL_SHIFT');
  await expect(page.locator('[data-spatial-state="suspected"]')).toBeVisible();

  await xr(page, x => x.setTagsVisible(false));                                 // detector silence: no tag in any result
  frame = await drive(page, frame, 24, 250, i => 0.1 + i * 0.05);               // 6 s of XR time, camera walking away
  await expect.poll(text, { timeout: 15_000 }).toContain('XR_SPATIAL_SUSPICION_UNRESOLVED');
  await expect(page.locator('[data-spatial-state="suspected"]')).toBeVisible(); // the timeout neither clears nor confirms
  expect(text()).not.toContain('XR_SPATIAL_SHIFT_CLEARED');
  // accumulation attempt: nothing is admitted while the reference is unverified
  const frozen = await stablePoints(page);
  expect(frozen).toBeLessThanOrEqual(certified + 50);
  frame = await drive(page, frame, 12, 250, i => 1.4 + i * 0.1);
  expect(await stablePoints(page)).toBe(frozen);

  // verified recovery: the real tag positions are back and the camera returns to them
  await xr(page, x => { x.setTagTamper(null, [0, 0, 0]); x.setTagsVisible(true); x.setCameraBias(0); });
  frame = await drive(page, frame, 24, 250);
  await expect.poll(text, { timeout: 15_000 }).toContain('XR_SPATIAL_SHIFT_CLEARED');
  await expect(page.locator('[data-spatial-state="suspected"]')).toHaveCount(0);
  frame = await drive(page, frame, 40, 200, i => i * 0.004);                    // new geometry after the verified recovery
  await expect.poll(() => stablePoints(page), { timeout: 15_000 }).toBeGreaterThan(frozen);

  await page.locator('.xr-finish-button').click();
  await expect.poll(() => server.saveCalls, { timeout: 30_000 }).toBe(1);
  const merged = decodeScanArtifact(server.serverScanBytes);
  expect(merged.pointCount).toBeGreaterThan(snapA.pointCount);
  expect(countPointsInRegion(merged.positions, merged.pointCount, x => x < -2.0)).toBeGreaterThan(0);   // A is kept
  expect(countPointsInRegion(merged.positions, merged.pointCount, x => x > 2.0)).toBe(0);               // nothing from the unverified window
  expect(decodeTagPositions(server.tagsText).nodes.map(n => n.tag_id)).toEqual([0, 1, 2, 3, 4]);
  void frame;
});
