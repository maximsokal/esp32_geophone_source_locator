import { test, expect } from './fixtures/device';
import { installJourneyXr, journeyXrState } from './fixtures/xr-session';
import { tagSizeMmForId } from '../../src/xr/fiducial/tagBindings.gen';

test('HUD-ROLL-01/03/04: renders continuous AprilTag HUD roll past 180 and 360 degrees without wrap or freeze', async ({ page, api }) => {
  test.setTimeout(60_000);
  const positions = [[0.08, 0.12, -1.5], [-0.38, 0.18, -1.55], [0.42, -0.15, -1.45]] as const;
  await page.route('https://cdn.jsdelivr.net/npm/@huggingface/transformers@3.8.1/+esm',
    (route) => route.fulfill({ contentType: 'text/javascript', body: 'export {};' }));
  await installJourneyXr(page, 'alpha-blend', true, undefined, positions.map((position, id) => ({ position, size: tagSizeMmForId(id) / 1000 })));
  api.expectedHttpErrors.add('/api/control');
  api.overrides.set('GET /api/localization/runs', (route) => route.fulfill({
    json: { geometry: { available: false, pods: [] }, cs_pairs: { available: false, pairs: [] }, picks: [], runs: [] },
  }));

  await page.goto('/');
  await page.locator('[data-command="SCAN_START"]').click();
  await expect.poll(() => journeyXrState(page)).toEqual({ requests: 1, active: true });
  await expect(page.locator('.xr-finish-button')).toBeEnabled();

  // Establish initial 3D tag anchors at 0 deg
  for (let i = 0; i < 6; i += 1) {
    await page.evaluate((idx) => (window as unknown as { __journeyXr: { frame(n: number): void } }).__journeyXr.frame(idx), i);
    await page.waitForTimeout(50);
  }
  const label = page.locator('[data-tag-label="MAIN"]');
  await expect(label).toBeVisible();
  await expect(page.locator('polygon[data-tag-id="0"]')).toBeVisible();

  // Continuously rotate camera roll from 0 deg through 180 deg and 360 deg up to 420 deg
  const observedRolls: number[] = [];
  let frameIdx = 6;
  for (let deg = 30; deg <= 420; deg += 30) {
    await page.evaluate(({ rad, idx }) => {
      const bridge = (window as unknown as { __journeyXr: { setRollRadians(r: number): void; frame(n: number): void } }).__journeyXr;
      bridge.setRollRadians(rad);
      bridge.frame(idx);
    }, { rad: (deg * Math.PI) / 180, idx: frameIdx++ });
    await page.waitForTimeout(60);
    const attr = await label.getAttribute('data-roll-deg');
    expect(attr).not.toBeNull();
    observedRolls.push(Number(attr));
  }

  // Every step must increase monotonically past 180 and 360 deg (never wrap to -180 or reset to 0)
  for (let i = 1; i < observedRolls.length; i += 1) {
    expect(observedRolls[i]).toBeGreaterThan(observedRolls[i - 1]!);
  }
  expect(observedRolls[observedRolls.length - 1]).toBeGreaterThan(400);
});
