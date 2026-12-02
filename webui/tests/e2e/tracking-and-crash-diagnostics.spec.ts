import { test, expect } from './fixtures/device';
import { installJourneyXr, journeyXrState } from './fixtures/xr-session';
import { decodeScanArtifact } from '../../src/xr/scanArtifact';
import { tagSizeMmForId } from '../../src/xr/fiducial/tagBindings.gen';

test('TRACKING-RECOVERY-01 & CRASH-LOG-01/03: automatic recovery preserves scan, and diagnostics correlate page boot across page close', async ({ page, context, api }) => {
  test.setTimeout(90_000);
  const clientLogs: string[] = [];
  let savedScanBytes: Uint8Array | null = null;

  const positions = [[0.08, 0.12, -1.5], [-0.38, 0.18, -1.55], [0.42, -0.15, -1.45]] as const;
  await page.route('https://cdn.jsdelivr.net/npm/@huggingface/transformers@3.8.1/+esm',
    (route) => route.fulfill({ contentType: 'text/javascript', body: 'export {};' }));
  await installJourneyXr(page, 'alpha-blend', true, undefined, positions.map((position, id) => ({ position, size: tagSizeMmForId(id) / 1000 })));

  api.expectedHttpErrors.add('/api/control');
  api.overrides.set('POST /api/client-log', async (route) => {
    const body = route.request().postData() ?? '';
    if (body.length > 0) clientLogs.push(body);
    await route.fulfill({ status: 204 });
  });
  api.overrides.set('GET /api/localization/runs', (route) => route.fulfill({
    json: { geometry: { available: false, pods: [] }, cs_pairs: { available: false, pairs: [] }, picks: [], runs: [] },
  }));
  api.overrides.set('POST /api/control', async (route) => {
    const query = new URL(route.request().url()).searchParams;
    if (query.has('scan')) {
      const action = query.get('scan');
      const kind = query.get('kind') ?? 'scan';
      if (action === 'info' || action === 'load') {
        if (action === 'load') api.expectedHttpErrors.add('/api/control');
        if (action === 'info' && kind === 'scan' && savedScanBytes !== null) {
          await route.fulfill({ json: { ok: true, bytes: savedScanBytes.length } });
        } else {
          await route.fulfill({ status: action === 'load' ? 404 : 200, json: { ok: false, error: 'ESP_ERR_NOT_FOUND' } });
        }
        return;
      }
      if (action === 'save') {
        const body = route.request().postDataBuffer();
        if (kind === 'scan' && body !== null && body.length > 0) savedScanBytes = new Uint8Array(body);
        await route.fulfill({ json: { ok: true, action: kind, bytes: body?.length ?? 0 } });
        return;
      }
      await route.fulfill({ json: { ok: true, action, kind } });
      return;
    }
    const body = route.request().postDataJSON() as Record<string, unknown>;
    const workflow = api.status.workflow!;
    if (body.action === 'workflow_command' && body.generation === workflow.generation) {
      if (body.command === 'SCAN_START' && workflow.step === 'SCAN_CHOICE') {
        workflow.step = 'SCANNING';
        workflow.allowed_actions = ['BACK'];
        workflow.generation += 1;
        await route.fulfill({ json: { ok: true, workflow } });
        return;
      }
    }
    await route.fulfill({ json: { ok: true } });
  });

  await page.goto('/');
  await page.locator('[data-command="SCAN_START"]').click();
  await expect.poll(() => journeyXrState(page)).toEqual({ requests: 1, active: true });
  await expect(page.locator('.xr-finish-button')).toBeEnabled();

  // Accumulate geometry A
  for (let i = 0; i < 36; i += 1) {
    await page.evaluate((idx) => (window as unknown as { __journeyXr: { frame(n: number): void } }).__journeyXr.frame(idx), i);
    await page.waitForTimeout(50);
  }

  // Trigger tracking loss, then restore tracking and verify automatic recovery + Finish
  await page.evaluate(() => {
    const bridge = (window as unknown as { __journeyXr: { setTracking(s: string): void; frame(n: number): void } }).__journeyXr;
    bridge.setTracking('lost');
    bridge.frame(36);
  });
  await page.waitForTimeout(100);
  await page.evaluate(() => {
    const bridge = (window as unknown as { __journeyXr: { setTracking(s: string): void } }).__journeyXr;
    bridge.setTracking('tracked');
  });
  for (let i = 37; i < 65; i += 1) {
    await page.evaluate((idx) => (window as unknown as { __journeyXr: { frame(n: number): void } }).__journeyXr.frame(idx), i);
    await page.waitForTimeout(50);
  }

  await page.locator('.xr-finish-button').click();
  await expect.poll(() => savedScanBytes !== null, { timeout: 15_000 }).toBe(true);
  const decoded = decodeScanArtifact(savedScanBytes!);
  expect(decoded.pointCount).toBeGreaterThan(50);

  // CRASH-LOG-03: Close page abruptly without graceful teardown, open page2, verify previousPageInstanceId correlation on WEBUI_BOOT
  await page.close();
  const page2 = await context.newPage();
  await page2.goto('/');
  await expect.poll(() => clientLogs.join('\n').split('WEBUI_BOOT').length - 1, { timeout: 10_000 }).toBeGreaterThanOrEqual(2);
  const bootLines = clientLogs.join('\n').split('\n').filter((line) => line.includes('WEBUI_BOOT'));
  expect(bootLines.length).toBeGreaterThanOrEqual(2);
  expect(bootLines[1]).toContain('"previousPageInstanceId":"');
});
