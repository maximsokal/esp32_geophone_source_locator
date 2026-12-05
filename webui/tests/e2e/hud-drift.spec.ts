import { test, expect } from './fixtures/device';
import { installJourneyXr, journeyXrState } from './fixtures/xr-session';
import { tagSizeMmForId } from '../../src/xr/fiducial/tagBindings.gen';

/* HUD-DRIFT (issue #45, run 2026-12-05_212551): while the world position is unstable the AprilTag frame must stay on the tag the camera sees.
   The tracker, the pose estimation, the overlay and its SVG are production code; the fixture only reports a camera pose that jumps while the image does not. */
const VIEWPORT = { width: 393, height: 852 };
test.use({ viewport: VIEWPORT });
const positions = [[0.08, 0.12, -1.5], [-0.38, 0.18, -1.55], [0.42, -0.15, -1.45], [0.05, 1.5, -0.05]] as const;
type Bridge = { frame(n: number): void; setPoseDrift(m: number): void; setTracking(s: string): void };


/** The tag as the camera sees it from the fixture's true camera at x = 0 (frame 40), roll 0: the oracle of the image, independent of the reported pose. */
function expectedImagePx(tagId: number): [number, number][] {
  const [x, y, z] = positions[tagId]!;
  const h = tagSizeMmForId(tagId) / 1000 / 2;
  return ([[-1, -1], [1, -1], [1, 1], [-1, 1]] as const).map(([dx, dy]) => {
    const depth = -z;
    return [((1 + (x + dx * h) / depth) / 2) * VIEWPORT.width, ((1 - (y + dy * h) / depth) / 2) * VIEWPORT.height] as [number, number];
  });
}
const polygonPx = async (page: import('@playwright/test').Page, tagId: number) => {
  const attr = await page.locator(`polygon[data-tag-id="${tagId}"]`).getAttribute('points');
  return attr!.trim().split(/\s+/).map((pair) => { const [u, v] = pair.split(',').map(Number); return [(u! / 100) * VIEWPORT.width, (v! / 100) * VIEWPORT.height] as [number, number]; });
};

test('HUD-DRIFT-01/02/03: a drifting world position never moves the frame off the tag, and tracking loss withdraws the world square', async ({ page, api }) => {
  test.setTimeout(90_000);
  await page.route('https://cdn.jsdelivr.net/npm/@huggingface/transformers@3.8.1/+esm', (route) => route.fulfill({ contentType: 'text/javascript', body: 'export {};' }));
  await installJourneyXr(page, 'alpha-blend', true, undefined, positions.map((position, id) => ({ position, size: tagSizeMmForId(id) / 1000 })));
  api.expectedHttpErrors.add('/api/control');
  api.overrides.set('GET /api/localization/runs', (route) => route.fulfill({
    json: { geometry: { available: false, pods: [] }, cs_pairs: { available: false, pairs: [] }, picks: [], runs: [] },
  }));
  await page.goto('/');
  await page.locator('[data-command="SCAN_START"]').click();
  await expect.poll(() => journeyXrState(page)).toEqual({ requests: 1, active: true });
  await expect(page.locator('.xr-finish-button')).toBeEnabled();
  const frame = (index: number) => page.evaluate((i) => (window as unknown as { __journeyXr: Bridge }).__journeyXr.frame(i), index);

  // approach: the camera walks to x = 0 (frame 40); the frame is the world square through the current camera
  for (let i = 0; i <= 40; i += 1) { await frame(i); await page.waitForTimeout(40); }
  // hold still so that the newest recognition was captured at this very camera pose (a synchronous observation: the tolerance is 2 CSS px)
  for (let i = 0; i < 5; i += 1) { await frame(40); await page.waitForTimeout(400); }
  const poly = page.locator('polygon[data-tag-id="0"]');
  await expect(poly).toBeVisible();
  await expect(poly).not.toHaveAttribute('data-style', 'provisional');
  const stable = await polygonPx(page, 0);
  stable.forEach((p, c) => expect(Math.hypot(p[0] - expectedImagePx(0)[c]![0], p[1] - expectedImagePx(0)[c]![1])).toBeLessThanOrEqual(2));

  // the reported pose jumps 0.5 m while the camera image does not (G2 of run 212551): the frame stays on the tag as it is recognised, never drawn through the moved world
  await page.evaluate(() => (window as unknown as { __journeyXr: Bridge }).__journeyXr.setPoseDrift(0.5));
  /* Every sampled frame, not only the last: the frame must not fly away even for one frame, and it must not vanish for good either. */
  let drawn = 0;
  for (let i = 0; i < 14; i += 1) {
    await frame(40);
    await page.waitForTimeout(i < 3 ? 20 : 90);
    if (await poly.count() === 0) continue;
    drawn += 1;
    (await polygonPx(page, 0)).forEach((p, c) => expect(Math.hypot(p[0] - expectedImagePx(0)[c]![0], p[1] - expectedImagePx(0)[c]![1]), `frame ${i}, corner ${c} stays on the tag`).toBeLessThanOrEqual(2));
  }
  expect(drawn, 'the tag stays marked while it is in view').toBeGreaterThan(8);

  // viewer tracking lost: nothing is drawn from the world; a frozen recognition does not outlive its 500 ms either
  await page.evaluate(() => (window as unknown as { __journeyXr: Bridge }).__journeyXr.setTracking('lost'));
  await frame(40);
  await expect(page.locator('polygon[data-style="anchored"], polygon[data-style="confirmed"]')).toHaveCount(0);
  await page.waitForTimeout(2200);
  await expect(page.locator('polygon[data-style="anchored"], polygon[data-style="confirmed"]')).toHaveCount(0);
});
