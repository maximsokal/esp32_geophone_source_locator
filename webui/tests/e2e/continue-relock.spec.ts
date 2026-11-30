import { test, expect, catalog } from './fixtures/device';
import { readFileSync } from 'node:fs';
import { installSavedScan } from './fixtures/saved-scan';
import { installJourneyXr, journeyXrState } from './fixtures/xr-session';

for (const locale of ['en', 'uk'] as const) {
  test.describe(`Continue relock ${locale}`, () => {
    test.use({ appLocale: locale });
    const t = catalog[locale];

    test('blocks Continue from the captured collinear base before opening XR', async ({ page, api }) => {
      await installJourneyXr(page, 'alpha-blend');
      const scan = readFileSync(new URL('../xr/fixtures/phone-lab-230028-base.bin', import.meta.url));
      const tags = readFileSync(new URL('../xr/fixtures/phone-lab-230028-tags.json', import.meta.url), 'utf8');
      const saved = installSavedScan(api, false, { scan, tags });
      api.expectedHttpErrors.add('/api/control');
      Object.assign(api.status.workflow!, { step: 'SCAN_CHOICE', has_scan: true, allowed_actions: ['SCAN_START'] });
      await page.goto('/');
      await page.locator('[data-command="SCAN_START"]').click();
      await expect(page.getByRole('button', { name: t['xr.continue_scan'], exact: true })).toBeDisabled();
      await expect(page.getByText(t['xr.relock.base_collinear'], { exact: true })).toBeVisible();
      await expect(page.getByRole('button', { name: t['xr.scan_again'], exact: true })).toBeEnabled();
      expect(await journeyXrState(page)).toEqual({ requests: 0, active: false });
      expect(saved.writes).toEqual([]);
    });

    test('keeps the live merge warning after thousands of stable points and preserves saved A', async ({ page, api }) => {
      await installJourneyXr(page, 'alpha-blend', true);
      const saved = installSavedScan(api, false, { usable: 3 });
      api.expectedHttpErrors.add('/api/control');
      Object.assign(api.status.workflow!, { step: 'SCAN_CHOICE', has_scan: true, allowed_actions: ['SCAN_START'] });
      await page.goto('/');
      await page.locator('[data-command="SCAN_START"]').click();
      const start = page.getByRole('button', { name: t['xr.continue_scan'], exact: true });
      await start.click();
      await expect.poll(async () => (await journeyXrState(page)).active).toBe(true);

      const pointCount = page.getByText(t['xr.detail.stable_points'], { exact: true }).locator('..').locator('dd');
      const stable = async () => Number((await pointCount.textContent() ?? '').replace(/\D/g, ''));
      for (let index = 0; index < 100; index++) {
        await page.evaluate(i => (window as unknown as { __journeyXr: { frame: (index: number) => void } }).__journeyXr.frame(i), index);
        await page.waitForTimeout(55);
        if (index % 8 === 7 && await stable() >= 2000) break;
      }
      await expect.poll(stable).toBeGreaterThanOrEqual(2000);
      const hud = page.locator('[data-relock="searching"]');
      await expect(hud).toBeVisible();
      await expect(hud).toContainText('0/3');
      await expect(hud).toContainText('MAIN, G1, G2');
      const finish = page.getByRole('button', { name: t['xr.relock.finish_without_merge'], exact: true });
      await expect(finish).toHaveAttribute('data-finish', 'without-merge');
      await expect(finish).toHaveCSS('background-color', 'rgb(104, 58, 13)');
      expect(saved.writes).toEqual([]);
      await finish.click();
      await expect(page.getByText(new RegExp(t['scan.continuation.tags.not_found'].split('{')[0].trim()))).toBeVisible();
      expect(saved.writes).toEqual([]);

      await page.reload();
      const scanLoad = page.waitForResponse(response => {
        const query = new URL(response.url()).searchParams;
        return query.get('scan') === 'load' && (query.get('kind') ?? 'scan') === 'scan';
      });
      await page.locator('[data-command="SCAN_START"]').click();
      expect(new Uint8Array(await (await scanLoad).body())).toEqual(saved.scan);
      await expect(start).toBeEnabled();
      expect(saved.writes).toEqual([]);
    });

    test('distinguishes pending tags from confirmed shortfall and keeps Scan again available', async ({ page, api }) => {
      await installJourneyXr(page, 'alpha-blend');
      let release!: () => void;
      const hold = new Promise<void>(resolve => { release = resolve; });
      let loadingTags = false;
      const saved = installSavedScan(api, false, { usable: 2, beforeLoad: () => { loadingTags = true; return hold; } });
      api.expectedHttpErrors.add('/api/control');
      Object.assign(api.status.workflow!, { step: 'SCAN_CHOICE', has_scan: true, allowed_actions: ['SCAN_START'] });
      await page.goto('/');
      await page.locator('[data-command="SCAN_START"]').click();
      const start = page.getByRole('button', { name: t['xr.continue_scan'], exact: true });
      await expect.poll(() => loadingTags).toBe(true);
      await expect(start.and(page.locator(':enabled'))).toHaveCount(0);
      await expect(page.locator('[data-relock-base="ready"]')).toHaveCount(0);
      release();
      await expect(page.locator('[data-relock-base="ready"]')).toContainText('2/3');
      await expect(start).toBeDisabled();
      const scanAgain = page.getByRole('button', { name: t['xr.scan_again'], exact: true });
      await expect(scanAgain).toBeEnabled();
      expect(await journeyXrState(page)).toEqual({ requests: 0, active: false });
      await scanAgain.click();
      await expect.poll(async () => (await journeyXrState(page)).active).toBe(true);
      await page.evaluate(() => (window as unknown as { __journeyXr: { end: () => void } }).__journeyXr.end());
      await expect(scanAgain).toBeEnabled();
      expect(saved.writes).toEqual([]);
    });
  });
}
