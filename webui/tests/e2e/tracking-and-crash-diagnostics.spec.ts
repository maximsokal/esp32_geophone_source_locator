import { test, expect, catalog } from './fixtures/device';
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

  // Accumulate geometry A at depth 1.5 m (y_scan ~ 1.5)
  for (let i = 0; i < 36; i += 1) {
    await page.evaluate((idx) => (window as unknown as { __journeyXr: { frame(n: number): void } }).__journeyXr.frame(idx), i);
    await page.waitForTimeout(50);
  }

  // Trigger tracking loss, then restore tracking with distinguishable geometry B at depth 2.2 m (y_scan ~ 2.2)
  await page.evaluate(() => {
    const bridge = (window as unknown as { __journeyXr: { setTracking(s: string): void; setDepthMeters(m: number): void; frame(n: number): void } }).__journeyXr;
    bridge.setTracking('lost');
    bridge.frame(36);
    bridge.setDepthMeters(2.2);
  });
  await page.waitForTimeout(100);
  await page.evaluate(() => {
    const bridge = (window as unknown as { __journeyXr: { setTracking(s: string): void } }).__journeyXr;
    bridge.setTracking('tracked');
  });
  let idx = 37;
  for (let i = 0; i < 40; i += 1) {
    await page.evaluate((n) => (window as unknown as { __journeyXr: { frame(n: number): void } }).__journeyXr.frame(n), idx++);
    await page.waitForTimeout(50);
  }
  await expect(page.getByText(catalog.en['xr.capture.recovered'], { exact: true })).toBeVisible();

  // Accumulate distinguishable post-recovery geometry B at depth 2.2 m
  for (let i = 0; i < 36; i += 1) {
    await page.evaluate((n) => (window as unknown as { __journeyXr: { frame(n: number): void } }).__journeyXr.frame(n), idx++);
    await page.waitForTimeout(50);
  }

  await page.locator('.xr-finish-button').click();
  await expect.poll(() => savedScanBytes !== null, { timeout: 15_000 }).toBe(true);
  const decoded = decodeScanArtifact(savedScanBytes!);
  let nearCount = 0;
  let farCount = 0;
  for (let i = 0; i < decoded.pointCount; i += 1) {
    const y = decoded.positions[i * 3 + 1]!;
    if (y >= 1.4 && y <= 1.6) nearCount += 1;
    if (y >= 2.1 && y <= 2.3) farCount += 1;
  }
  expect(nearCount).toBeGreaterThan(20);
  expect(farCount).toBeGreaterThan(20);

  // CRASH-LOG-03: Close page abruptly without graceful teardown, open page2, verify previousPageInstanceId correlation on WEBUI_BOOT
  await page.close();
  const page2 = await context.newPage();
  await page2.goto('/');
  await expect.poll(() => clientLogs.join('\n').split('WEBUI_BOOT').length - 1, { timeout: 10_000 }).toBeGreaterThanOrEqual(2);
  const bootLines = clientLogs.join('\n').split('\n').filter((line) => line.includes('WEBUI_BOOT'));
  expect(bootLines.length).toBeGreaterThanOrEqual(2);
  expect(bootLines[1]).toContain('"previousPageInstanceId":"');
});

test('TRACKING-RECOVERY-02: Continue A -> accumulate B -> tracking loss & reference reset -> recover -> accumulate C -> Finish -> readback has A+B+C', async ({ page, api }) => {
  test.setTimeout(90_000);
  const { openSavedSessionScan } = await import('./fixtures/saved-scan');
  const { encodeScanArtifact } = await import('../../src/xr/scanArtifact');
  const { createScanIdentity } = await import('../../src/xr/scanIdentity');
  const { encodeTagPositions } = await import('../../src/xr/fiducial/tagPositionsArtifact');
  const { makeValidScanSnapshot } = await import('../xr/support/validScanSnapshot');

  const PODS = [
    { id: 'MAIN', role: 'anchor', x_mm: 0, y_mm: 0, z_mm: 0, dist_m: 0, valid: true },
    { id: 'G1', role: 'anchor', x_mm: -460, y_mm: 50, z_mm: 60, dist_m: 0.47, valid: true },
    { id: 'G2', role: 'anchor', x_mm: 340, y_mm: -50, z_mm: -270, dist_m: 0.44, valid: true },
  ];
  const TAG_POSITIONS = [
    [0.08, 0.12, -1.5],
    [-0.38, 0.18, -1.55],
    [0.42, -0.15, -1.45],
  ] as const;

  const base = makeValidScanSnapshot();
  const pts: Array<{ x: number; y: number; z: number; nx: number; ny: number; nz: number }> = [];
  for (let iv = 0; iv < 36; iv += 1) {
    const v = 0.05 + (iv / 35) * 0.55;
    const d = 1.5 + v * 0.6;
    const tz = -2 * d + (1 - 2 * v) * 0.6;
    const ty = 0.6;
    const invN = 1 / Math.hypot(ty, tz);
    for (let iu = 0; iu < 32; iu += 1) {
      const u = 0.15 + (iu / 31) * 0.70;
      pts.push({ x: 0.25 + (2 * u - 1) * d, y: d, z: (1 - 2 * v) * d, nx: 0, ny: tz * invN, nz: -ty * invN });
    }
  }
  // Unique U_A at x < -2.0
  for (let ix = 0; ix < 8; ix += 1) {
    for (let iz = 0; iz < 5; iz += 1) {
      pts.push({ x: -3.2 + ix * 0.11, y: 0.4, z: -0.3 + iz * 0.15, nx: 0, ny: -1, nz: 0 });
    }
  }
  const positions = new Float32Array(pts.length * 3);
  const confidence = new Float32Array(pts.length);
  const normals = new Float32Array(pts.length * 3);
  const normalConfidence = new Float32Array(pts.length);
  for (let i = 0; i < pts.length; i += 1) {
    positions[i * 3] = pts[i]!.x; positions[i * 3 + 1] = pts[i]!.y; positions[i * 3 + 2] = pts[i]!.z;
    confidence[i] = 0.92;
    normals[i * 3] = pts[i]!.nx; normals[i * 3 + 1] = pts[i]!.ny; normals[i * 3 + 2] = pts[i]!.nz;
    normalConfidence[i] = 0.88;
  }
  const snapA = {
    ...base,
    positions, confidence, normals, normalConfidence,
    pointCount: pts.length, rawPointCount: pts.length, promotedPointCount: pts.length,
    depthFrameCount: 60, sampledDepthFrames: 30,
    occupancyVoxelSizeMeters: 0.18, occupancyFineVoxelSizeMeters: 0.18,
    bounds: { min: [-3.2, 0.4, -1.0] as const, max: [0.65, 1.86, 1.0] as const },
    fullBounds: { min: [-3.2, 0.4, -1.0] as const, max: [0.65, 1.86, 1.0] as const },
  };
  let serverScanBytes = encodeScanArtifact(snapA);
  let serverFrameId = createScanIdentity(serverScanBytes).frameId;
  const frameIdA = serverFrameId;
  let serverTagsText = encodeTagPositions({
    schema: 1, kind: 'tag_positions', frame: 'sensor_main_origin_z_up_mm', scan_frame_id: frameIdA,
    created_at_ms: 600, main_scan_position_mm: [80, 1500, 120], weakest_main_triangle_height_mm: 400,
    nodes: PODS.map((pod, id) => ({
      node_id: id, tag_id: id, x_mm: pod.x_mm, y_mm: pod.y_mm, z_mm: pod.z_mm,
      uncertainty_mm: id === 0 ? 0 : 10, confirmed: true, observations: 6, views: 1,
    })),
  });
  let saveCalls = 0;

  await page.route('https://cdn.jsdelivr.net/npm/@huggingface/transformers@3.8.1/+esm',
    (route) => route.fulfill({ contentType: 'text/javascript', body: 'export {};' }));
  await installJourneyXr(
    page, 'alpha-blend', true, undefined,
    TAG_POSITIONS.map((position, id) => ({ position, size: tagSizeMmForId(id) / 1000 })),
    (_u, v) => ((window as unknown as { __cDepthBoost?: number }).__cDepthBoost ?? 0) + 1.5 + v * 0.6,
  );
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
      if (kind === 'scan') await route.fulfill({ json: { ok: true, bytes: serverScanBytes.length, id: serverFrameId } });
      else if (kind === 'tags') await route.fulfill({ json: { ok: true, bytes: Buffer.byteLength(serverTagsText, 'utf8'), id: null } });
      else { api.expectedHttpErrors.add('/api/control'); await route.fulfill({ status: 404, json: { ok: false, error: 'ESP_ERR_NOT_FOUND' } }); }
      return;
    }
    if (action === 'load') {
      if (kind === 'scan') await route.fulfill({ status: 200, contentType: 'application/octet-stream', body: Buffer.from(serverScanBytes) });
      else if (kind === 'tags') await route.fulfill({ status: 200, contentType: 'application/json', body: serverTagsText });
      else { api.expectedHttpErrors.add('/api/control'); await route.fulfill({ status: 404, json: { ok: false, error: 'ESP_ERR_NOT_FOUND' } }); }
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

  await page.goto('/');
  await expect(page.locator('.device-dot')).toHaveClass(/online/);
  await openSavedSessionScan(page, 'en');
  await page.getByRole('button', { name: catalog.en['xr.continue_scan'], exact: true }).click();
  await expect.poll(() => journeyXrState(page)).toEqual({ requests: 1, active: true });
  await expect(page.locator('.xr-finish-button')).toBeEnabled();

  // Accumulate B (y in [1.5..2.1], including unique U_B in [1.92..2.15])
  let idx = 0;
  for (let i = 0; i < 42; i += 1) {
    await page.evaluate((n) => (window as unknown as { __journeyXr: { frame(k: number): void } }).__journeyXr.frame(n), idx++);
    await page.waitForTimeout(50);
  }
  await expect(page.locator('[data-relock="aligned"]')).toBeVisible();

  // Tracking loss + reference-frame reset -> recover -> accumulate C (boosted +0.9m -> unique U_C at y > 2.45)
  await page.evaluate(() => {
    const bridge = (window as unknown as { __journeyXr: { resetReference(): void; setTrackingOffset(m: number): void; setTracking(s: string): void; frame(n: number): void } }).__journeyXr;
    bridge.resetReference();
    bridge.setTrackingOffset(0.35);
    bridge.setTracking('tracked');
    (window as unknown as { __cDepthBoost?: number }).__cDepthBoost = 0.9;
  });
  for (let i = 0; i < 42; i += 1) {
    await page.evaluate((n) => (window as unknown as { __journeyXr: { frame(k: number): void } }).__journeyXr.frame(n), idx++);
    await page.waitForTimeout(50);
  }
  await expect(page.getByText(catalog.en['xr.capture.recovered'], { exact: true })).toBeVisible();
  for (let i = 0; i < 64; i += 1) {
    await page.evaluate((n) => (window as unknown as { __journeyXr: { frame(k: number): void } }).__journeyXr.frame(n), idx++);
    await page.waitForTimeout(50);
  }

  await page.locator('.xr-finish-button').click();
  await expect.poll(() => saveCalls, { timeout: 20_000 }).toBe(1);
  expect(serverFrameId).not.toBe(frameIdA);

  const merged = decodeScanArtifact(serverScanBytes);
  let countA = 0, countB = 0, countC = 0;
  let minY = Infinity, maxY = -Infinity;
  for (let i = 0; i < merged.pointCount; i += 1) {
    const x = merged.positions[i * 3]!;
    const y = merged.positions[i * 3 + 1]!;
    if (y < minY) minY = y;
    if (y > maxY) maxY = y;
    if (x < -2.0) countA += 1;
    if (y >= 1.92 && y <= 2.15) countB += 1;
    if (y > 2.45) countC += 1;
  }
  expect(countA).toBeGreaterThan(0);
  expect(countB).toBeGreaterThan(0);
  expect(countC, `pointCount=${merged.pointCount} y=[${minY.toFixed(3)}, ${maxY.toFixed(3)}]`).toBeGreaterThan(0);
});

test('RECOVERY-SPARSE-04: reference reset with only two tags back -> sparse recovery -> worker fusion continues -> new geometry saved with old and new', async ({ page, api }) => {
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
        await route.fulfill({ status: action === 'load' ? 404 : 200, json: { ok: false, error: 'ESP_ERR_NOT_FOUND' } });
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
    if (body.action === 'workflow_command' && body.generation === workflow.generation && body.command === 'SCAN_START' && workflow.step === 'SCAN_CHOICE') {
      workflow.step = 'SCANNING';
      workflow.allowed_actions = ['BACK'];
      workflow.generation += 1;
      await route.fulfill({ json: { ok: true, workflow } });
      return;
    }
    await route.fulfill({ json: { ok: true } });
  });
  type Bridge = { frame(n: number): void; setDepthMeters(m: number): void; resetReference(): void; setTrackingOffset(m: number): void; setTracking(s: string): void; setTagsVisible(v: number[]): void };
  const bridge = <T,>(fn: (b: Bridge, arg: T) => void, arg: T) => page.evaluate(([source, value]) => (new Function('b', 'a', `(${source})(b, a)`))((window as unknown as { __journeyXr: Bridge }).__journeyXr, value), [fn.toString(), arg] as const);
  let idx = 0;
  const frames = async (count: number) => { for (let i = 0; i < count; i += 1) { await bridge((b, n) => b.frame(n), idx++); await page.waitForTimeout(50); } };

  await page.goto('/');
  await page.locator('[data-command="SCAN_START"]').click();
  await expect.poll(() => journeyXrState(page)).toEqual({ requests: 1, active: true });
  await expect(page.locator('.xr-finish-button')).toBeEnabled();
  await frames(48);   // three tags in view: confirmed, geometry A at 1.5 m

  await bridge(b => { b.resetReference(); b.setTrackingOffset(0.35); b.setTracking('tracked'); b.setDepthMeters(2.2); b.setTagsVisible([0, 1]); }, 0);
  await frames(48);   // only tags 0 and 1 return: the three-tag fit cannot run
  await expect(page.getByText(catalog.en['xr.capture.recovered'], { exact: true }), clientLogs.join('\n').match(/XR_SPATIAL_RECOVERY_WAITING.{0,200}/g)?.join(' ## ')).toBeVisible();
  await frames(96);   // worker fusion continues after the recovery: geometry B at 2.2 m

  await page.locator('.xr-finish-button').click();
  await expect.poll(() => savedScanBytes !== null, { timeout: 15_000 }).toBe(true);
  const decoded = decodeScanArtifact(savedScanBytes!);
  let near = 0, far = 0;
  for (let i = 0; i < decoded.pointCount; i += 1) {
    const y = decoded.positions[i * 3 + 1]!;
    if (y >= 1.4 && y <= 1.6) near += 1;
    if (y >= 2.1 && y <= 2.3) far += 1;
  }
  expect(near).toBeGreaterThan(20);
  expect(far).toBeGreaterThan(20);
  const fits = clientLogs.join('\n').match(/XR_SPATIAL_RECOVERY_FIT.{0,300}/g) ?? [];
  expect(fits.some(line => line.includes('two-tags+orientation')), fits.join(' ## ')).toBe(true);
  expect(fits.some(line => line.includes('"tag-fit"'))).toBe(false);
});
