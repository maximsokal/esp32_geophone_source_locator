import { test, expect } from './fixtures/device';
import { installJourneyXr, journeyXrState } from './fixtures/xr-session';
import { tagSizeMmForId } from '../../src/xr/fiducial/tagBindings.gen';
import { projectProjectPointToNormalized } from '../../src/xr/projectionMath';

test.use({ viewport: { width: 393, height: 852 } });

function parseCssRotateDeg(transform: string): number {
  const m = /rotate\((-?\d+(?:\.\d+)?)deg\)/.exec(transform);
  if (m === null) throw new Error(`Expected rotate(...) in transform: ${transform}`);
  return Number(m[1]);
}

test('HUD-ROLL-01/02/03/04: renders continuous AprilTag HUD roll (+1080 to -1080 deg), SVG corners, and vertical singularity', async ({ page, api }) => {
  test.setTimeout(90_000);
  const positions = [[0.08, 0.12, -1.5], [-0.38, 0.18, -1.55], [0.42, -0.15, -1.45], [0.05, 1.5, -0.05]] as const;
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

  for (let i = 0; i < 6; i += 1) {
    await page.evaluate((idx) => (window as unknown as { __journeyXr: { frame(n: number): void } }).__journeyXr.frame(idx), i);
    await page.waitForTimeout(50);
  }
  const label = page.locator('[data-tag-label="MAIN"]');
  const poly0 = page.locator('polygon[data-tag-id="0"]');
  await expect(label).toBeVisible();
  await expect(poly0).toBeVisible();

  // Verify rendered SVG corners against independent projection oracle at 90 deg roll
  let frameIdx = 6;
  await page.evaluate(({ rad, idx }) => {
    const bridge = (window as unknown as { __journeyXr: { setRollRadians(r: number): void; frame(n: number): void } }).__journeyXr;
    bridge.setRollRadians(rad);
    bridge.frame(idx);
  }, { rad: Math.PI / 2, idx: frameIdx++ });
  await page.waitForTimeout(60);
  const pointsAttr = await poly0.getAttribute('points');
  expect(pointsAttr).not.toBeNull();
  const parsedSvgCorners = pointsAttr!.trim().split(/\s+/).map((pair) => pair.split(',').map(Number) as [number, number]);
  expect(parsedSvgCorners).toHaveLength(4);
  const proj = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, -1.002, -1, 0, 0, -0.2002, 0];
  const worldFromView90 = [0, 1, 0, 0, -1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1];
  const expectedCenter = projectProjectPointToNormalized([0.08, 1.5, 0.12], proj, worldFromView90);
  expect(expectedCenter).not.toBeNull();
  const avgU = parsedSvgCorners.reduce((s, [u]) => s + u, 0) / (4 * 100);
  const avgV = parsedSvgCorners.reduce((s, [, v]) => s + v, 0) / (4 * 100);
  expect(Math.hypot(avgU - expectedCenter!.u, avgV - expectedCenter!.v)).toBeLessThan(0.15);

  // Continuous roll from 0 -> +1080 -> 0 -> -1080 deg in 60 deg steps, verifying actual CSS transform rotate()
  const upRolls: number[] = [];
  for (let deg = 60; deg <= 1080; deg += 60) {
    await page.evaluate(({ rad, idx }) => {
      const bridge = (window as unknown as { __journeyXr: { setRollRadians(r: number): void; frame(n: number): void } }).__journeyXr;
      bridge.setRollRadians(rad);
      bridge.frame(idx);
    }, { rad: (deg * Math.PI) / 180, idx: frameIdx++ });
    await page.waitForTimeout(45);
    const styleAttr = await label.getAttribute('style');
    expect(styleAttr).not.toBeNull();
    upRolls.push(parseCssRotateDeg(styleAttr!));
  }
  for (let i = 1; i < upRolls.length; i += 1) {
    expect(upRolls[i]).toBeGreaterThan(upRolls[i - 1]!);
  }
  expect(upRolls[upRolls.length - 1]).toBeGreaterThan(1050);

  let prev = upRolls[upRolls.length - 1]!;
  for (let deg = 1020; deg >= -1080; deg -= 60) {
    await page.evaluate(({ rad, idx }) => {
      const bridge = (window as unknown as { __journeyXr: { setRollRadians(r: number): void; frame(n: number): void } }).__journeyXr;
      bridge.setRollRadians(rad);
      bridge.frame(idx);
    }, { rad: (deg * Math.PI) / 180, idx: frameIdx++ });
    await page.waitForTimeout(45);
    const cur = parseCssRotateDeg((await label.getAttribute('style'))!);
    expect(cur).toBeLessThan(prev);
    prev = cur;
  }
  expect(prev).toBeLessThan(-1050);

  // Passage through vertical gravity singularity (pitch 0 -> 90 -> 105 deg at roll = 45 deg) without jumping to 0
  const ceilingLabel = page.locator('[data-tag-label="G3"]');
  await page.evaluate(({ r, p, idx }) => {
    const bridge = (window as unknown as { __journeyXr: { setRollRadians(r: number): void; setPitchRadians(p: number): void; frame(n: number): void } }).__journeyXr;
    bridge.setRollRadians(r);
    bridge.setPitchRadians(p);
    bridge.frame(idx);
  }, { r: Math.PI / 4, p: (80 * Math.PI) / 180, idx: frameIdx++ });
  await expect(ceilingLabel).toBeVisible();
  const beforePitch = parseCssRotateDeg((await ceilingLabel.getAttribute('style'))!);
  for (const pitchDeg of [85, 90, 95]) {
    await page.evaluate(({ p, idx }) => {
      const bridge = (window as unknown as { __journeyXr: { setPitchRadians(p: number): void; frame(n: number): void } }).__journeyXr;
      bridge.setPitchRadians(p);
      bridge.frame(idx);
    }, { p: (pitchDeg * Math.PI) / 180, idx: frameIdx++ });
    await page.waitForTimeout(45);
    const duringPitch = parseCssRotateDeg((await ceilingLabel.getAttribute('style'))!);
    expect(Math.abs(duringPitch - beforePitch)).toBeLessThan(5);
  }
});
