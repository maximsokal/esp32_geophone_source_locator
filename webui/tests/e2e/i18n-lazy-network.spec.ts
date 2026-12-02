import { test, expect, catalog } from './fixtures/device';
import { gate } from './fixtures/scenarios';

const hasLeakedKey = (text: string): boolean =>
  /\b(?:nrf_log|xr|scan|calc|report|overlay|objects|sensors|workflow)\.[a-z0-9_.]+\b/.test(text);

test('cold load fetches neither lazy EN catalog nor any UK catalog until requested', async ({ page, api }) => {
  Object.assign(api.status.workflow!, { step: 'IDLE', allowed_actions: [] });
  await page.goto('/');
  await expect(page.locator('.device-dot')).toHaveClass(/online/);
  await page.getByRole('navigation').getByRole('button', { name: catalog.en['nav.home'], exact: true }).click();
  await expect(page.getByRole('heading', { name: catalog.en['dashboard.title'], exact: true })).toBeVisible();

  const coldAssetRequests = api.requests.filter((req) => req.includes('/assets/'));
  expect(coldAssetRequests.some((req) => req.includes('catalog.en.lazy.gen-'))).toBe(false);
  expect(coldAssetRequests.some((req) => req.includes('catalog.uk.gen-'))).toBe(false);
  expect(coldAssetRequests.some((req) => req.includes('catalog.uk.lazy.gen-'))).toBe(false);

  // Navigating to Objects warms up XR/scanner lazy EN catalog on demand without fetching any UK catalog.
  await page.getByRole('navigation').getByRole('button', { name: catalog.en['nav.objects'], exact: true }).click();
  await expect(page.getByRole('heading', { name: 'Quarry', exact: true })).toBeVisible();
  await expect.poll(() => api.requests.some((req) => req.includes('catalog.en.lazy.gen-'))).toBe(true);
  expect(api.requests.some((req) => req.includes('catalog.uk.gen-'))).toBe(false);
  expect(api.requests.some((req) => req.includes('catalog.uk.lazy.gen-'))).toBe(false);
});

test('delayed lazy EN catalog holds NrfLogPanel in fallback without leaking raw translation keys', async ({ page, api }) => {
  Object.assign(api.status.workflow!, { step: 'IDLE', allowed_actions: [] });
  const holdEnLazy = gate();
  let intercepted = false;
  await page.route('**/assets/catalog.en.lazy.gen-*.js', async (route) => {
    intercepted = true;
    await holdEnLazy.promise;
    await route.continue();
  });

  try {
    await page.goto('/');
    await expect(page.locator('.device-dot')).toHaveClass(/online/);
    await page.getByRole('navigation').getByRole('button', { name: catalog.en['nav.sensors'], exact: true }).click();

    await expect.poll(() => intercepted).toBe(true);
    const bodyWhileDelayed = await page.locator('body').innerText();
    expect(hasLeakedKey(bodyWhileDelayed)).toBe(false);
    expect(bodyWhileDelayed).not.toContain('nrf_log.');

    holdEnLazy.release();
    await expect(page.getByRole('cell', { name: catalog.en['nrf_log.panel.no_records'], exact: true })).toBeVisible();
    expect(hasLeakedKey(await page.locator('body').innerText())).toBe(false);
  } finally {
    holdEnLazy.release();
  }
});

test.describe('Ukrainian lazy/core ordering and network fault recovery', () => {
  test.use({ appLocale: 'uk' });

  test('UK lazy catalog finishing before UK core catalog renders without missing core strings or errors', async ({ page }) => {
    const holdUkCore = gate();
    let ukCoreHeld = false;
    let ukLazyServed = false;

    await page.route('**/assets/catalog.uk.gen-*.js', async (route) => {
      ukCoreHeld = true;
      await holdUkCore.promise;
      await route.continue();
    });
    await page.route('**/assets/catalog.uk.lazy.gen-*.js', async (route) => {
      await route.continue();
      ukLazyServed = true;
    });

    try {
      await page.goto('/');
      await expect.poll(() => ukCoreHeld).toBe(true);
      await expect(page.locator('.device-dot')).toHaveClass(/online/);

      // Navigate to Sensors while UK core is still held; UK lazy finishes first!
      await page.getByRole('navigation').getByRole('button', { name: catalog.en['nav.sensors'], exact: true }).click();
      await expect.poll(() => ukLazyServed).toBe(true);

      // Core UI remains readable in English fallback with zero leaked keys while UK core is held
      await expect(page.getByRole('heading', { name: catalog.en['sensors.acquisition_four_remotes'], exact: true })).toBeVisible();
      expect(hasLeakedKey(await page.locator('body').innerText())).toBe(false);

      // Release UK core: both core and lazy strings must now switch cleanly to Ukrainian!
      holdUkCore.release();
      await expect(page.getByRole('heading', { name: catalog.uk['sensors.acquisition_four_remotes'], exact: true })).toBeVisible();
      await expect(page.getByRole('cell', { name: catalog.uk['nrf_log.panel.no_records'], exact: true })).toBeVisible();
      expect(hasLeakedKey(await page.locator('body').innerText())).toBe(false);
    } finally {
      holdUkCore.release();
    }
  });

  test('failed UK lazy catalog request produces no unhandled rejections, keeps UK core active, and recovers on reload', async ({ page, api }) => {
    let failUkLazy = true;
    await page.route('**/assets/catalog.uk.lazy.gen-*.js', async (route) => {
      if (failUkLazy) {
        api.expectedHttpErrors.add(new URL(route.request().url()).pathname);
        await route.fulfill({ status: 500, contentType: 'text/plain', body: 'injected_lazy_catalog_500' });
        return;
      }
      await route.continue();
    });

    await page.goto('/');
    await expect(page.locator('.device-dot')).toHaveClass(/online/);
    await expect(page.locator('.locale-picker select')).toHaveAttribute('aria-busy', 'false');

    await page.getByRole('navigation').getByRole('button', { name: catalog.uk['nav.sensors'], exact: true }).click();
    // Core UI stays in Ukrainian while NrfLogPanel falls back to English without crashing or leaking raw keys
    await expect(page.getByRole('heading', { name: catalog.uk['sensors.acquisition_four_remotes'], exact: true })).toBeVisible();
    await expect(page.getByRole('cell', { name: catalog.en['nrf_log.panel.no_records'], exact: true })).toBeVisible();
    expect(hasLeakedKey(await page.locator('body').innerText())).toBe(false);

    // Restore network and reload: full Ukrainian lazy catalog loads cleanly
    failUkLazy = false;
    await page.reload();
    await expect(page.locator('.device-dot')).toHaveClass(/online/);
    await page.getByRole('navigation').getByRole('button', { name: catalog.uk['nav.sensors'], exact: true }).click();
    await expect(page.getByRole('cell', { name: catalog.uk['nrf_log.panel.no_records'], exact: true })).toBeVisible();
  });
});

test('rapid EN/UK switching while UK catalog is delayed settles cleanly without leaked keys', async ({ page }) => {
  const holdUkCore = gate();
  await page.route('**/assets/catalog.uk.gen-*.js', async (route) => {
    await holdUkCore.promise;
    await route.continue();
  });

  try {
    await page.goto('/');
    await expect(page.locator('.device-dot')).toHaveClass(/online/);
    const select = page.locator('.locale-picker select');

    await select.selectOption('uk');
    await select.selectOption('en');
    await select.selectOption('uk');
    await select.selectOption('en');

    holdUkCore.release();
    await expect(select).toHaveValue('en');
    await expect(select).toHaveAttribute('aria-busy', 'false');
    await expect(page.getByRole('navigation').getByRole('button', { name: catalog.en['nav.objects'], exact: true })).toBeVisible();
    expect(hasLeakedKey(await page.locator('body').innerText())).toBe(false);
  } finally {
    holdUkCore.release();
  }
});

test('failed EN lazy catalog request produces no unhandled rejections, keeps core EN UI functional, and recovers on reload', async ({ page, api }) => {
  Object.assign(api.status.workflow!, { step: 'IDLE', allowed_actions: [] });
  let failEnLazy = true;
  await page.route('**/assets/catalog.en.lazy.gen-*.js', async (route) => {
    if (failEnLazy) {
      api.expectedHttpErrors.add(new URL(route.request().url()).pathname);
      await route.fulfill({ status: 500, contentType: 'text/plain', body: 'injected_en_lazy_catalog_500' });
      return;
    }
    await route.continue();
  });

  await page.goto('/');
  await expect(page.locator('.device-dot')).toHaveClass(/online/);
  await page.getByRole('navigation').getByRole('button', { name: catalog.en['nav.sensors'], exact: true }).click();
  await expect(page.getByRole('heading', { name: catalog.en['sensors.acquisition_four_remotes'], exact: true })).toBeVisible();
  expect(hasLeakedKey(await page.locator('body').innerText())).toBe(false);

  failEnLazy = false;
  await page.reload();
  await expect(page.locator('.device-dot')).toHaveClass(/online/);
  await page.getByRole('navigation').getByRole('button', { name: catalog.en['nav.sensors'], exact: true }).click();
  await expect(page.getByRole('cell', { name: catalog.en['nrf_log.panel.no_records'], exact: true })).toBeVisible();
  expect(hasLeakedKey(await page.locator('body').innerText())).toBe(false);
});
