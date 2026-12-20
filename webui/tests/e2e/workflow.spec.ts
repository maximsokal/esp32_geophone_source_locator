import { test, expect, catalog } from './fixtures/device';
import { gate, savedSnapshot, scenarioScreenshot, seismicResponses } from './fixtures/scenarios';
import { prepareVisualState, workflowActions } from './fixtures/visual-states';
import { installJourneyXr, journeyXrState } from './fixtures/xr-session';
import type { DeviceApi } from './fixtures/api';

function emptyScannerRestores(api: DeviceApi, sessionId = 'staging') {
  const objectId = api.status.workflow!.object_id;
  api.expectedHttpErrors.add('/api/control');
  api.overrides.set(`GET /api/localization/runs?object_id=${objectId}&session_id=${sessionId}`, async (route) => {
    await route.fulfill({ json: { object_id: objectId, session_id: sessionId, geometry: { available: false, pods: [] }, runs: [] } });
  });
}

for (const delay of [0, 1000, 3000, 6000, 10000]) {
  test(`first tap owns one XR session before SCAN_START acknowledgement (${delay} ms)`, async ({ page, api }) => {
    await installJourneyXr(page, 'opaque', true);
    emptyScannerRestores(api);
    const workflow = api.status.workflow!;
    Object.assign(workflow, { step: 'SCAN_CHOICE', has_scan: false, allowed_actions: ['SCAN_START', 'SCAN_SKIP', 'BACK'] });
    let commands = 0;
    api.overrides.set('POST /api/control', async (route) => {
      if (new URL(route.request().url()).searchParams.has('scan')) {
        await route.fulfill({ status: 404, json: { ok: false, error: 'ESP_ERR_NOT_FOUND' } });
        return;
      }
      expect(route.request().postDataJSON().command).toBe('SCAN_START');
      commands++;
      expect(await journeyXrState(page)).toEqual({ requests: 1, active: true });
      expect(await page.evaluate(() => (window as any).__journeyXr.hasCapture())).toBe(false);
      if (delay > 0) expect(await page.evaluate(() => navigator.userActivation.isActive)).toBe(false);
      if (delay > 0) await new Promise<void>((resolve) => setTimeout(resolve, delay));
      expect(await page.evaluate(() => (window as any).__journeyXr.hasCapture())).toBe(false);
      Object.assign(workflow, { step: 'SCANNING', generation: workflow.generation + 1, allowed_actions: ['BACK'] });
      await route.fulfill({ json: { ok: true, workflow } });
    });
    await page.goto('/');
    const launch = page.locator('[data-command="SCAN_START"]');
    if (delay === 1000) await launch.dblclick();
    else await launch.click();
    await expect.poll(() => journeyXrState(page)).toEqual({ requests: 1, active: true });
    await expect.poll(() => page.evaluate(() => (window as any).__journeyXr.hasCapture()), { timeout: 15000 }).toBe(true);
    expect(commands).toBe(1);
    await expect(page.getByRole('button', { name: catalog.en['xr.start_scan'], exact: true })).toHaveCount(0);
    expect(await journeyXrState(page)).toEqual({ requests: 1, active: true });
  });
}

test('exiting AR before the server acknowledges returns Workflow to scan choice', async ({ page, api }) => {
  await installJourneyXr(page, 'opaque', true);
  const workflow = api.status.workflow!;
  Object.assign(workflow, { step: 'SCAN_CHOICE', has_scan: false, allowed_actions: ['SCAN_START'] });
  const hold = gate();
  const seen: string[] = [];
  const originalGeneration = workflow.generation;
  api.overrides.set('POST /api/control', async (route) => {
    const command = route.request().postDataJSON();
    seen.push(command.command);
    if (command.command === 'SCAN_START') {
      await hold.promise;
      Object.assign(workflow, { step: 'SCANNING', generation: originalGeneration + 1, allowed_actions: ['BACK'] });
    } else {
      expect(command).toMatchObject({ command: 'BACK', generation: originalGeneration + 1 });
      Object.assign(workflow, { step: 'SCAN_CHOICE', generation: originalGeneration + 2, allowed_actions: ['SCAN_START'] });
    }
    await route.fulfill({ json: { ok: true, workflow } });
  });
  await page.goto('/');
  const launch = page.locator('[data-command="SCAN_START"]');
  await launch.click();
  await expect.poll(() => seen).toEqual(['SCAN_START']);
  await page.evaluate(() => (window as any).__journeyXr.end());
  hold.release();
  await expect.poll(() => seen).toEqual(['SCAN_START', 'BACK']);
  await expect(launch).toBeEnabled();
  expect(await journeyXrState(page)).toEqual({ requests: 1, active: false });
  expect(await page.evaluate(() => (window as any).__journeyXr.hasCapture())).toBe(false);
});

for (const failure of ['server', 'camera', 'webxr'] as const) {
  test(`first tap reports ${failure} failure and owns no lasting XR session`, async ({ page, api }) => {
    await installJourneyXr(page, 'opaque', true, failure === 'server' ? undefined : failure);
    Object.assign(api.status.workflow!, { step: 'SCAN_CHOICE', has_scan: false, allowed_actions: ['SCAN_START'] });
    api.expectedHttpErrors.add('/api/control');
    api.overrides.set('POST /api/control', async (route) => {
      expect(failure).toBe('server');
      expect(await journeyXrState(page)).toEqual({ requests: 1, active: true });
      await route.fulfill({ status: 500, json: { error: 'scan storage unavailable' } });
    });
    await page.goto('/');
    await page.locator('[data-command="SCAN_START"]').click();
    await expect(page.getByRole('alert')).toContainText(failure === 'server' ? '500' : failure === 'camera' ? 'Camera permission denied' : 'Immersive AR is unavailable');
    await expect.poll(() => journeyXrState(page)).toEqual({ requests: failure === 'webxr' ? 0 : 1, active: false });
    expect(api.controls).toHaveLength(failure === 'server' ? 1 : 0);
  });
}

for (const authoritative of ['same', 'other_object', 'other_generation'] as const) {
  test(`missing SCAN_START acknowledgement checks object and generation (${authoritative})`, async ({ page, api }) => {
    await installJourneyXr(page, 'opaque', true);
    emptyScannerRestores(api);
    const workflow = api.status.workflow!;
    Object.assign(workflow, { step: 'SCAN_CHOICE', has_scan: false, allowed_actions: ['SCAN_START'] });
    let commands = 0;
    api.overrides.set('POST /api/control', async (route) => {
      if (new URL(route.request().url()).searchParams.has('scan')) {
        await route.fulfill({ status: 404, json: { ok: false, error: 'ESP_ERR_NOT_FOUND' } });
        return;
      }
      expect(route.request().postDataJSON().command).toBe('SCAN_START');
      commands++;
      Object.assign(workflow, {
        step: 'SCANNING', generation: workflow.generation + (authoritative === 'other_generation' ? 2 : 1),
        object_id: authoritative === 'other_object' ? 'OBJ_OTHER' : workflow.object_id, allowed_actions: ['BACK'],
      });
      await route.abort('connectionreset');
    });
    await page.goto('/');
    await page.locator('[data-command="SCAN_START"]').click();
    if (authoritative === 'same') {
      await expect.poll(() => page.evaluate(() => (window as any).__journeyXr.hasCapture())).toBe(true);
    } else {
      await expect(page.getByRole('alert')).toContainText(catalog.en['api.error_control_outcome_unknown']);
    }
    expect(commands).toBe(1);
    await expect.poll(() => journeyXrState(page)).toEqual({ requests: 1, active: authoritative === 'same' });
  });
}

test('registered Search Volume is visible at recording start, in the scanner, and after reload', async ({ page, api }) => {
  const objectId = api.status.workflow!.object_id!;
  const sessionId = 'S000042';
  Object.assign(api.status.workflow!, { step: 'RECORD_READY', has_scan: false, allowed_actions: ['START_RECORDING'] });
  api.once('POST /api/control', async (route) => {
    expect(route.request().postDataJSON().command).toBe('START_RECORDING');
    Object.assign(api.status.workflow!, {
      step: 'RECORDING', session_id: sessionId, has_scan: true, allowed_actions: ['STOP_RECORDING'],
    });
    Object.assign(api.status.recording!, { object_id: objectId, session_id: sessionId, state: 'RECORDING', running: true });
    if (api.status.measurement !== undefined) api.status.measurement.state = 'RECORDING';
    await route.fulfill({ json: { ok: true, workflow: api.status.workflow } });
  });
  const volumeRequest = `GET /api/localization/runs?object_id=${objectId}&session_id=${sessionId}&search_volume=1`;
  api.overrides.set(volumeRequest, async (route) => {
    await route.fulfill({ json: {
      ok: true, object_id: objectId, session_id: sessionId, available: true, reference: 'scan_envelope',
      horizontal_m: 20, below_m: 20, planar: false, box_min: [-21, -22, -20], box_max: [21, 22, 0],
      sensor_to_frame: [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1],
    } });
  });

  await page.goto('/');
  await page.locator('[data-command="START_RECORDING"]').click();
  const projection = page.locator('svg[data-search-volume-projection]');
  await expect(projection).toBeVisible();
  await expect(page.getByRole('button', { name: catalog.en['workflow.open_3d'] })).toHaveCount(0);
  expect(api.requests.filter(request => request.includes('/api/control?scan='))).toEqual([]);
  api.once('POST /api/control', async route => {
    expect(route.request().postDataJSON().command).toBe('STOP_RECORDING');
    Object.assign(api.status.workflow!, { step: 'STOPPED', allowed_actions: ['RECORD_AGAIN', 'BACK'] });
    Object.assign(api.status.recording!, { state: 'IDLE', running: false, stop_stage: 'complete' });
    if (api.status.measurement) api.status.measurement.state = 'IDLE';
    await route.fulfill({ json: { ok: true, workflow: api.status.workflow } });
  });
  await page.locator('[data-command="STOP_RECORDING"]').click();
  await page.getByRole('button', { name: catalog.en['workflow.open_3d'] }).click();
  await expect(page.locator('.scanner-feature-shell h1')).toBeVisible();
  // Another operator starts acquisition while this client is already in the scanner.
  Object.assign(api.status.workflow!, { step: 'RECORDING', allowed_actions: ['STOP_RECORDING'] });
  Object.assign(api.status.recording!, { state: 'RECORDING', running: true });
  if (api.status.measurement) api.status.measurement.state = 'RECORDING';
  await expect(page.locator('.scanner-feature-shell').locator(projection)).toBeVisible();
  const recordingRequests = api.requests.length;
  const requestsBeforeReload = api.requests.filter((request) => request === volumeRequest).length;
  await page.reload();
  await expect(projection).toBeVisible();
  expect(api.requests.filter((request) => request === volumeRequest)).toHaveLength(requestsBeforeReload + 1);
  expect(api.requests.slice(recordingRequests).filter((request) => request.includes('/api/control?scan=') ||
    (request.startsWith('GET /api/localization/runs') && request !== volumeRequest))).toEqual([]);
});

for (const locale of ['en', 'uk'] as const) {
  test.describe(`uncertain geometry locale ${locale}`, () => {
    test.use({ appLocale: locale });
    test(`uncertain full geometry blocks confirmation and retains manual recovery in ${locale}`, async ({ page, api }) => {
    await prepareVisualState(page, api, { id: 'uncertain-full', locale, tier: 'critical',
      section: 'workflow', width: 393, height: 852, step: 'RANGING_RESULT', variant: 'partial-usable' });
    const progress = api.status.ranging!.progress!;
    progress.success = false;
    progress.failure_reason = 'geometry_uncertain:1';
    for (const pair of progress.pairs!) {
      Object.assign(pair, { state: 'valid', distance_mm: 1000 * Math.abs(pair.node_a - pair.node_b),
        confidence: 900, valid_samples: 18 });
    }
    for (const node of progress.geometry!.nodes!) {
      Object.assign(node, { x_mm: 1000 * node.node_id, y_mm: 0, node_residual_mm: 0 });
    }
    progress.geometry!.nodes![1].uncertainty_mm = 3137475;
    api.status.workflow!.allowed_actions = ['RETRY', 'SET_DISTANCE', 'BACK'];
    api.status.workflow!.reason = 'geometry_uncertain:1';
    await page.reload();
    await expect(page.getByRole('alert')).toContainText(catalog[locale]['workflow.ranging.reason.geometry_unsolved'].replace('{node}', '1'));
    await expect(page.locator('[data-command="CONFIRM"]')).toHaveCount(0);
    await expect(page.getByRole('button', { name: `${catalog[locale]['workflow.distance.edit']}:`, exact: false }).first()).toBeEnabled();
    await expect(page.locator('.workflow-ranging')).toContainText(catalog[locale]['workflow.ranging.partial']);
    await scenarioScreenshot(page, `uncertain-full-geometry-${locale}`);
    });
  });
}

test('usable partial geometry keeps the failed pair visible and permits confirmation', async ({ page, api }) => {
  await prepareVisualState(page, api, { id: 'partial-geometry', locale: 'en', tier: 'critical',
    section: 'workflow', width: 393, height: 852, step: 'RANGING_RESULT', variant: 'partial-usable' });
  await expect(page.getByText(catalog.en['workflow.ranging.partial'], { exact: true })).toBeVisible();
  await expect(page.locator('[data-valid-pairs="9"][data-total-pairs="10"]')).toBeVisible();
  await expect(page.locator('[data-command="CONFIRM"]')).toBeEnabled();
  await scenarioScreenshot(page, 'partial-geometry-ready');
  api.once('POST /api/control', async route => {
    const body = route.request().postDataJSON();
    expect(body.command).toBe('CONFIRM');
    Object.assign(api.status.workflow!, { step: 'SCAN_CHOICE', generation: api.status.workflow!.generation + 1,
      allowed_actions: ['SCAN_START', 'SKIP_SCAN', 'BACK'] });
    await route.fulfill({ json: { ok: true, workflow: api.status.workflow } });
  });
  await page.locator('[data-command="CONFIRM"]').click();
  await expect(page.getByRole('heading', { name: catalog.en['workflow.title.scan_choice'], exact: true })).toBeVisible();
  await scenarioScreenshot(page, 'partial-geometry-confirmed');
});

test('manual pair correction sends the current revision and displays its source', async ({ page, api }) => {
  await prepareVisualState(page, api, { id: 'partial-manual', locale: 'en', tier: 'critical',
    section: 'workflow', width: 393, height: 852, step: 'RANGING_RESULT', variant: 'partial-usable' });
  const progress = api.status.ranging!.progress!;
  const generation = api.status.workflow!.generation;
  api.once('POST /api/control', async route => {
    expect(route.request().postDataJSON()).toEqual({ action: 'workflow_command', command: 'SET_DISTANCE', generation,
      node_a: 3, node_b: 4, distance_mm: 2500, ranging_started_at_ms: progress.started_at_ms,
      ranging_updated_at_ms: progress.updated_at_ms });
    Object.assign(progress.pairs![9], { state: 'valid', distance_mm: 2500, automatic_distance_mm: 0, manual: true });
    progress.partial = false;
    progress.updated_at_ms! += 1;
    api.status.workflow!.generation += 1;
    await route.fulfill({ json: { ok: true, workflow: api.status.workflow } });
  });
  await page.getByRole('button', { name: 'Enter distance manually: G3–G4', exact: true }).click();
  await page.locator('.workflow-ranging input[inputmode=decimal]').fill('2.5');
  await page.getByRole('button', { name: catalog.en['workflow.distance.save'], exact: true }).click();
  await expect(page.getByText('G3–G4: 250 cm (manual)', { exact: true })).toBeVisible();
  await expect(page.getByText(catalog.en['workflow.ranging.success'], { exact: true })).toBeVisible();
  await expect(page.locator('[data-command="CONFIRM"]')).toBeEnabled();
  expect(api.controls).toHaveLength(1);
  await scenarioScreenshot(page, 'partial-geometry-manual-correction');
});

test('one attached remote can enter the permitted initialization stage', async ({ page, api }) => {
  api.status.pods = [api.status.pods[0]];
  api.status.system.ready_pods = 1;
  Object.assign(api.status.workflow!, { step: 'SENSOR_CHECK', assigned_remotes: 1, allowed_actions: ['GO_CALIBRATION', 'BACK'] });
  api.once('POST /api/control', async route => {
    expect(route.request().postDataJSON()).toEqual({ action: 'workflow_command', command: 'GO_CALIBRATION', generation: 1 });
    Object.assign(api.status.workflow!, { step: 'CALIB_PREP', generation: 2, allowed_actions: ['SENSORS_PLACED', 'BACK'] });
    await route.fulfill({ json: { ok: true, workflow: api.status.workflow } });
  });
  await page.goto('/');
  await page.locator('[data-command="GO_CALIBRATION"]').click();
  await expect(page.getByRole('heading', { name: catalog.en['workflow.title.calib_prep'], exact: true })).toBeVisible();
  expect(api.controls).toHaveLength(1);
  await scenarioScreenshot(page, 'one-remote-init');
});

for (const reason of ['stale', 'not_allowed'] as const) {
  test(`409 ${reason} refreshes the authoritative stage without replay`, async ({ page, api }) => {
    api.expectedHttpErrors.add('/api/control');
    Object.assign(api.status.workflow!, { step: 'SENSOR_CHECK', allowed_actions: ['GO_CALIBRATION', 'BACK'] });
    api.once('POST /api/control', async route => {
      Object.assign(api.status.workflow!, { step: 'OBJECT', generation: 9, allowed_actions: ['START_MEASUREMENT', 'BACK'] });
      await route.fulfill({ status: 409, json: { ok: false, reason } });
    });
    await page.goto('/');
    await page.locator('[data-command="GO_CALIBRATION"]').click();
    await expect(page.getByRole('heading', { name: catalog.en['workflow.title.object'], exact: true })).toBeVisible();
    await expect(page.getByRole('status')).toContainText(catalog.en['workflow.state_changed']);
    expect(api.controls).toHaveLength(1);
    await scenarioScreenshot(page, `workflow-${reason}`);
  });
}

test('HTTP command failure leaves the stage intact and a manual retry can recover', async ({ page, api }) => {
  api.expectedHttpErrors.add('/api/control');
  Object.assign(api.status.workflow!, { step: 'SENSOR_CHECK', allowed_actions: ['GO_CALIBRATION', 'BACK'] });
  api.once('POST /api/control', async route => { await route.fulfill({ status: 500, json: { error: 'init_failed' } }); });
  await page.goto('/');
  await page.locator('[data-command="GO_CALIBRATION"]').click();
  await expect(page.getByRole('alert')).toContainText('500');
  await expect(page.getByRole('heading', { name: catalog.en['workflow.title.sensor_check'], exact: true })).toBeVisible();
  expect(api.controls).toHaveLength(1);
  api.once('POST /api/control', async route => {
    Object.assign(api.status.workflow!, { step: 'CALIB_PREP', generation: 2, allowed_actions: ['SENSORS_PLACED', 'BACK'] });
    await route.fulfill({ json: { ok: true, workflow: api.status.workflow } });
  });
  await page.locator('[data-command="GO_CALIBRATION"]').click();
  await expect(page.getByRole('heading', { name: catalog.en['workflow.title.calib_prep'], exact: true })).toBeVisible();
  expect(api.controls).toHaveLength(2);
});

for (const locale of ['en', 'uk'] as const) {
  test.describe(locale, () => {
    test.use({ appLocale: locale });
    test('record, stop, record again and arm/confirm deletion with current generations', async ({ page, api }) => {
      const t = catalog[locale];
      const responses = [
        ['START_RECORDING', 'RECORDING', ['STOP_RECORDING']],
        ['STOP_RECORDING', 'STOPPED', ['RECORD_AGAIN', 'DELETE_RECORDING', 'BACK']],
        ['RECORD_AGAIN', 'RECORD_READY', ['START_RECORDING', 'BACK']],
        ['START_RECORDING', 'RECORDING', ['STOP_RECORDING']],
        ['STOP_RECORDING', 'STOPPED', ['DELETE_RECORDING', 'BACK']],
        ['DELETE_RECORDING', 'RECORD_READY', ['START_RECORDING', 'BACK']],
      ] as const;
      let index = 0;
      Object.assign(api.status.workflow!, { step: 'RECORD_READY', allowed_actions: ['START_RECORDING', 'BACK'] });
      api.overrides.set('POST /api/control', async route => {
        const body = route.request().postDataJSON();
        const [command, step, allowed] = responses[index];
        expect(body).toEqual({ action: 'workflow_command', command, generation: index + 1 });
        index += 1;
        Object.assign(api.status.workflow!, { step, allowed_actions: [...allowed], generation: index + 1 });
        await route.fulfill({ json: { ok: true, workflow: api.status.workflow } });
      });
      await page.goto('/');
      for (const [command, step] of responses) {
        const button = page.locator(`[data-command="${command}"]`);
        if (command === 'DELETE_RECORDING') {
          const before = api.controls.length;
          await button.click();
          await expect(page.getByText(t['workflow.delete_confirm.prompt'], { exact: true })).toBeVisible();
          expect(api.controls).toHaveLength(before);
          await scenarioScreenshot(page, `${locale}-armed-delete`);
        }
        await button.click();
        await expect(page.getByRole('heading', { name: t[`workflow.title.${step.toLowerCase()}` as keyof typeof t], exact: true })).toBeVisible();
      }
      expect(api.controls).toHaveLength(6);
    });
  });
}

test('pending command disables its actions and navigating away does not duplicate it', async ({ page, api }) => {
  const pending = gate();
  Object.assign(api.status.workflow!, { step: 'SENSOR_CHECK', allowed_actions: ['GO_CALIBRATION', 'BACK'] });
  api.once('POST /api/control', async route => {
    await pending.promise;
    Object.assign(api.status.workflow!, { step: 'CALIB_PREP', generation: 2, allowed_actions: ['SENSORS_PLACED', 'BACK'] });
    await route.fulfill({ json: { ok: true, workflow: api.status.workflow } });
  });
  try {
    await page.goto('/');
    await page.locator('[data-command="GO_CALIBRATION"]').click();
    await expect(page.locator('[data-command="GO_CALIBRATION"]')).toBeDisabled();
    await page.getByRole('navigation').getByRole('button', { name: catalog.en['nav.home'], exact: true }).click();
    pending.release();
    await expect(page.getByRole('heading', { name: catalog.en['dashboard.title'], exact: true })).toBeVisible();
    await expect.poll(() => api.controls.length).toBe(1);
    await page.getByRole('navigation').getByRole('button', { name: catalog.en['workflow.nav'], exact: true }).click();
    await expect(page.getByRole('heading', { name: catalog.en['workflow.title.calib_prep'], exact: true })).toBeVisible();
    expect(api.controls).toHaveLength(1);
  } finally { pending.release(); }
});

for (const rate of [5000, 100000, 200000]) {
  test(`PB2 archive at ${rate} Hz uses the device without downloading samples`, async ({page, api}) => {
    const workflow = api.status.workflow!;
    Object.assign(workflow, {step:'STOPPED', generation:7, session_id:'S000004', calc_settings_ready:true,
      session_sample_rate_hz:rate, esp32_analysis_max_rate_hz:64198, pb2_archive_required:true,
      pb2_archive_available:true, allowed_actions:['CALCULATE_SOURCES','BACK']});
    api.once('POST /api/control',async route => {
      expect(route.request().postDataJSON()).toEqual({action:'workflow_command',command:'CALCULATE_SOURCES',generation:7});
      Object.assign(workflow,{step:'CALCULATING', generation:8, allowed_actions:[]});
      await route.fulfill({json:{ok:true,workflow}});
    });
    await page.goto('/');
    const primary = page.getByRole('button',{name:catalog.en['workflow.pb2.calculate']});
    await expect(primary).toBeEnabled();
    await expect(page.getByRole('button',{name:catalog.en['workflow.phone.action']})).toBeEnabled();
    await expect(page.getByText(/64198/)).toHaveCount(0);
    await primary.click();
    await expect(page.getByRole('heading',{name:catalog.en['workflow.title.calculating'],exact:true})).toBeVisible();
    expect(api.controls).toHaveLength(1);
    expect(api.requests.filter(request=>request.includes('export='))).toEqual([]);
  });
}

test('Objects submits a 200 kHz PB2 archive and polls the same session', async ({page,api}) => {
  seismicResponses(api);
  const sessions = api.status.recording_sessions!;
  const recording = sessions.sessions[0];
  const identity = {object_id:sessions.object_id, session_id:recording.session_id};
  const capability = {pb2_archive_required:true, pb2_archive_available:true, esp32_analysis_max_rate_hz:64198};
  Object.assign(recording,capability,{sample_rate_hz:200000});
  Object.assign(api.status.workflow!,identity,capability,{step:'STOPPED', allowed_actions:['BACK'],session_sample_rate_hz:200000});
  const processing = {timing_uncertainty_us:2,noise_window_samples:100,sta_window_samples:20,lta_window_samples:200,
    sta_lta_trigger_ratio:3,refine_lookback_samples:20,refine_lookahead_samples:20,refine_amplitude_fraction:0.5,
    snr_signal_window_samples:40,minimum_snr:2,semblance_window_half_span_samples:8,s_pick_enabled:false,time_budget_s:60};
  api.overrides.set('GET /api/localization/runs',async route => {
    const query = new URL(route.request().url()).searchParams;
    if (query.get('job') === 'settings') {
      await route.fulfill({json:{ok:true,settings:{...processing,material:'concrete',propagation_speed_mps:4000,
        propagation_speed_uncertainty_mps:500},presets:[],standard_processing:processing}});
    } else if (query.get('job') === 'status') {
      await route.fulfill({json:{...identity,job_id:1,state:'succeeded',computed_at_ms:1000,current_method:'',
        elapsed_ms:300,budget_ms:60000,summary:{participating_channel_count:4,methods_attempted:1,
        methods_solved:0,methods_persisted:1,methods_skipped_for_time:0,timings:[]},
        stack:{size_bytes:16384,free_min_bytes:8192,margin_bytes:1024,margin_ok:true}}});
    } else {
      await route.fulfill({json:{...identity,...capability,geometry:{available:false,pods:[]},
        cs_pairs:{available:false,pairs:[]},picks:[],runs:[]}});
    }
  });
  await page.goto('/');
  await page.locator('[data-command="OPEN_RECORDINGS"]').click();
  await page.getByRole('button',{name:catalog.en['objects.localization_open']}).click();
  const start = page.getByRole('button',{name:catalog.en['workflow.pb2.calculate']});
  await expect(start).toBeEnabled();
  await expect(page.getByRole('button',{name:catalog.en['workflow.phone.action']})).toBeEnabled();
  api.once('POST /api/control',async route => {
    expect(route.request().postDataJSON()).toMatchObject({...identity,action:'calculate_source'});
    await route.fulfill({json:{ok:true,action:'calculate_source'}});
  });
  await start.click();
  await expect(page.locator('[data-job-state="succeeded"]')).toBeVisible();
  expect(api.controls).toHaveLength(1);
  expect(api.requests.filter(request=>request.includes('export='))).toEqual([]);
});

test('lost STOP response recovers the same recording after a failed status read', async ({page, api}) => {
  const workflow = api.status.workflow!;
  Object.assign(workflow, {step:'RECORDING',session_id:'S000004',generation:7,allowed_actions:['STOP_RECORDING']});
  api.once('POST /api/control', async route => {
    expect(route.request().postDataJSON().command).toBe('STOP_RECORDING');
    Object.assign(workflow,{step:'STOPPING',generation:8,allowed_actions:[]});
    api.once('GET /api/status',async read => {
      api.expectedHttpErrors.add('/api/status');
      await read.fulfill({status:503,json:{error:'busy'}});
      Object.assign(workflow,{step:'STOPPED',generation:9,allowed_actions:['BACK']});
    });
    // Truncated reply after the device has accepted the command.
    await route.fulfill({contentType:'application/json',body:'{"ok":true,'});
  });
  await page.goto('/');
  await page.locator('[data-command="STOP_RECORDING"]').click();
  await expect(page.getByRole('heading',{name:catalog.en['workflow.title.stopped'],exact:true})).toBeVisible();
  await expect(page.locator('.device-dot.online')).toBeVisible();
  await expect(page.getByText(catalog.en['api.error_control_outcome_unknown'],{exact:false})).toHaveCount(0);
  expect(api.controls.map(c=>c.command)).toEqual(['STOP_RECORDING']);
});

for (const permission of ['granted', 'denied'] as const) {
  test(`phone GPS ${permission} produces one generation-scoped completion`, async ({ page, api, context }) => {
    Object.assign(api.status.workflow!, { step: 'GPS_CHOICE', allowed_actions: ['REQUEST_GPS', 'SKIP_GPS'] });
    if (permission === 'granted') {
      await context.grantPermissions(['geolocation']);
      await context.setGeolocation({ latitude: 50.45, longitude: 30.52, accuracy: 4 });
    } else await page.addInitScript(() => {
      Object.defineProperty(navigator, 'geolocation', { value: {
        getCurrentPosition: (_ok: unknown, fail: (e: { code: number; message: string }) => void) => fail({ code: 1, message: 'Permission denied by test' }),
      } });
    });
    api.overrides.set('POST /api/control', async route => {
      const body = route.request().postDataJSON();
      if (body.command === 'REQUEST_GPS') {
        expect(body.generation).toBe(1);
        Object.assign(api.status.workflow!, { step: 'GPS_PENDING', gps_status: 'pending', generation: 2, allowed_actions: ['BACK'] });
      } else {
        expect(body.command).toBe(permission === 'granted' ? 'GPS_ACCEPT' : 'GPS_CAPTURE_FAILED');
        expect(body.generation).toBe(2);
        if (permission === 'granted') expect(body).toMatchObject({ latitude: 50.45, longitude: 30.52, accuracy_m: 4 });
        Object.assign(api.status.workflow!, { step: 'LAYOUT_READY', gps_status: permission === 'granted' ? 'accepted' : 'failed', generation: 3, allowed_actions: ['BACK'] });
      }
      await route.fulfill({ json: { ok: true, workflow: api.status.workflow } });
    });
    await page.goto('/');
    await page.locator('[data-command="REQUEST_GPS"]').click();
    await expect(page.getByRole('heading', { name: catalog.en['workflow.title.layout_ready'], exact: true })).toBeVisible();
    expect(api.controls.map(c => c.command)).toEqual(['REQUEST_GPS', permission === 'granted' ? 'GPS_ACCEPT' : 'GPS_CAPTURE_FAILED']);
    await scenarioScreenshot(page, `gps-${permission}`);
  });
}


test('calibration, placement and radio ranging show the current stage and received progress', async ({ page, api }) => {
  const stages = [
    ['CALIB_PREP', 'workflow.title.calib_prep'],
    ['CALIBRATING', 'workflow.title.calibrating'],
    ['PLACEMENT', 'workflow.title.placement'],
    ['LAYOUT_READY', 'workflow.title.layout_ready'],
    ['RANGING', 'workflow.title.ranging'],
    ['RANGING_RESULT', 'workflow.title.ranging_result'],
  ] as const;
  for (const [step, title] of stages) {
    Object.assign(api.status.workflow!, { step, allowed_actions: ['BACK'] });
    Object.assign(api.status.ranging!.progress!, {
      active: step === 'RANGING', complete: step === 'RANGING_RESULT',
      success: step === 'RANGING_RESULT', pairs_done: 2, pairs_total: 3,
      pairs: [
        { node_a: 1, node_b: 2, state: 'valid', distance_mm: 1234, spread_mm: 0, confidence: 900, valid_samples: 3, attempts: 3, single_direction: false, direction_disagreement_mm: 0 },
        { node_a: 1, node_b: 3, state: 'missing', distance_mm: 0, spread_mm: 0, confidence: 0, valid_samples: 0, attempts: 3, single_direction: false, direction_disagreement_mm: 0 },
      ],
    });
    await page.goto('/');
    await expect(page.getByRole('heading', { name: catalog.en[title], exact: true })).toBeVisible();
    if (step === 'RANGING') {
      await expect(page.getByText(catalog.en['workflow.ranging.wait'])).toBeVisible();
      await expect(page.getByRole('progressbar', { name: catalog.en['workflow.ranging.pairs'] })).toHaveAttribute('value', '66.66666666666666');
    }
    if (step === 'RANGING_RESULT') {
      await expect(page.getByText(catalog.en['workflow.ranging.wait'])).toHaveCount(0);
      await expect(page.getByRole('progressbar', { name: 'Valid pairs: 1 of 2.' })).toHaveAttribute('value', '50');
      await expect(page.getByText('G1\u2013G2: 123 cm')).toBeVisible();
      await expect(page.getByText('G1\u2013G3: Not measured')).toBeVisible();
    }
  }
});


test.describe('Ukrainian ranging text', () => {
  test.use({ appLocale: 'uk' });
  test('shows a missing pair, then keeps the valid distance while retrying the reverse direction', async ({ page, api }) => {
    Object.assign(api.status.workflow!, { step: 'RANGING', allowed_actions: ['BACK'] });
    Object.assign(api.status.ranging!.progress!, {
      active: true, complete: false, pairs_done: 1, pairs_total: 2,
      pairs: [{ node_a: 0, node_b: 1, state: 'missing', distance_mm: 0, spread_mm: 0,
        confidence: 0, valid_samples: 0, attempts: 3, single_direction: false, direction_disagreement_mm: 0 }],
    });
    await page.goto('/');
    await expect(page.getByText(catalog.uk['workflow.ranging.wait'])).toBeVisible();
    const panel = page.locator('.workflow-ranging');
    const missing = panel.getByRole('row').filter({ hasText: 'MAIN–G1' });
    await expect(missing).toContainText(catalog.uk['workflow.ranging.unresolved']);
    await expect(missing).not.toContainText(catalog.uk['workflow.ranging.pair_unavailable']);
    const workflow = api.status.workflow!;
    const progress = api.status.ranging!.progress!;
    const kept = { ...progress.pairs![0]!, node_b: 2, state: 'valid', distance_mm: 3732, confidence: 400, valid_samples: 3 };
    Object.assign(progress, { active: false, complete: true, success: false, partial: true,
      retry_available: true, pairs: [progress.pairs![0], kept], started_at_ms: 100, updated_at_ms: 150 });
    Object.assign(workflow, { step: 'RANGING_RESULT', allowed_actions: ['RETRY', 'BACK'] });
    await expect(panel.getByText('MAIN–G2: 373 см')).toBeVisible();
    api.overrides.set('POST /api/control', async route => {
      expect(route.request().postDataJSON()).toMatchObject({ action: 'workflow_command', command: 'RETRY' });
      Object.assign(workflow, { step: 'RANGING', generation: workflow.generation + 1, allowed_actions: ['BACK'] });
      Object.assign(progress, { active: true, complete: false, partial: false, retry_available: false,
        started_at_ms: 200, updated_at_ms: 210, pairs_done: 0, pairs_total: 1,
        direction_ids: [256], direction_live: 1, direction_done: 0, direction_attempted: 0, direction_lost: 0,
        pairs: [{ ...progress.pairs![0], state: 'pending' }, kept] });
      await route.fulfill({ json: { ok: true, workflow } });
    });
    await page.getByRole('button', { name: catalog.uk['workflow.action.retry_missing'] }).click();
    await expect(missing).toContainText('G1 → MAIN');
    const retained = panel.getByRole('row').filter({ hasText: 'MAIN–G2' });
    await expect(retained).toContainText('373 см');
    await expect(retained).toContainText(catalog.uk['workflow.ranging.weak']);
    await expect(panel.locator('progress')).toHaveAttribute('value', '0');
    await expect(page.locator('[data-command="CONFIRM"]')).toHaveCount(0);
  });
});


for (const outcome of ['success', 'partial', 'failed'] as const) {
  test(`ranging result displays ${outcome} and cable violation`, async ({ page, api }) => {
    Object.assign(api.status.workflow!, { step: 'RANGING_RESULT', allowed_actions: ['BACK', 'RETRY'] });
    Object.assign(api.status.ranging!.progress!, {
      active: false, complete: true, success: outcome === 'success', partial: outcome === 'partial',
      pairs_done: 2, pairs_total: 3,
      pairs: [
        { node_a: 0, node_b: 1, state: 'valid', distance_mm: 950, spread_mm: 0, confidence: 900, valid_samples: 3, attempts: 3, single_direction: false, direction_disagreement_mm: 0 },
        { node_a: 0, node_b: 2, state: 'cable_exceeded', distance_mm: 6001, spread_mm: 0, confidence: 900, valid_samples: 3, attempts: 3, single_direction: false, direction_disagreement_mm: 0 },
      ],
    });
    await page.goto('/');
    await expect(page.getByText(catalog.en[`workflow.ranging.${outcome}`], { exact: true })).toBeVisible();
    await expect(page.getByText('600 cm', { exact: false })).toContainText(catalog.en['workflow.ranging.cable_exceeded']);
    await expect(page.getByText('95 cm', { exact: false })).toBeVisible();
  });
}

for (const locale of ['en', 'uk'] as const) {
  test.describe(`manual distances ${locale}`, () => {
    test.use({ appLocale: locale });
    test('corrects an over-cable pair, preserves partial data and completes a missing pair', async ({ page, api }) => {
      const t = catalog[locale];
      Object.assign(api.status.workflow!, { step: 'RANGING_RESULT', generation: 12,
        layout_result: false, allowed_actions: ['RETRY', 'SET_DISTANCE', 'BACK'] });
      const pairs = [
        { node_a: 0, node_b: 1, state: 'valid', distance_mm: 900, spread_mm: 0, confidence: 900,
          valid_samples: 3, attempts: 3, single_direction: false, direction_disagreement_mm: 0, manual: false },
        { node_a: 0, node_b: 2, state: 'cable_exceeded', distance_mm: 6001, spread_mm: 0, confidence: 900,
          valid_samples: 3, attempts: 3, single_direction: false, direction_disagreement_mm: 0, manual: false },
        { node_a: 1, node_b: 2, state: 'missing', distance_mm: 0, spread_mm: 0, confidence: 0,
          valid_samples: 0, attempts: 3, single_direction: false, direction_disagreement_mm: 0, manual: false },
      ];
      Object.assign(api.status.ranging!.progress!, { active: false, complete: true, success: false,
        partial: true, started_at_ms: 100, updated_at_ms: 200, pairs, failure_reason: 'cable_exceeded:0-2' });
      api.overrides.set('POST /api/control', async route => {
        const body = route.request().postDataJSON();
        expect(body.command).toBe('SET_DISTANCE');
        expect(body.generation).toBe(api.status.workflow!.generation);
        expect(body.ranging_started_at_ms).toBe(100);
        expect(body.ranging_updated_at_ms).toBe(api.status.ranging!.progress!.updated_at_ms);
        if (body.distance_mm === 6001) {
          api.expectedHttpErrors.add('/api/control');
          await route.fulfill({ status: 400, json: { ok: false, error: 'ESP_ERR_INVALID_ARG' } });
          return;
        }
        const last = body.node_a === 1;
        expect(body).toMatchObject(last ? { node_a: 1, node_b: 2, distance_mm: 1000 }
          : { node_a: 0, node_b: 2, distance_mm: 1500 });
        Object.assign(pairs[last ? 2 : 1], { state: 'valid', distance_mm: body.distance_mm,
          manual: true, automatic_distance_mm: last ? 0 : 6001 });
        api.status.workflow!.generation += 1;
        Object.assign(api.status.workflow!, { layout_result: last,
          allowed_actions: [last ? 'CONFIRM' : 'RETRY', 'SET_DISTANCE', 'BACK'] });
        Object.assign(api.status.ranging!.progress!, { success: last, partial: !last,
          updated_at_ms: api.status.ranging!.progress!.updated_at_ms! + 1,
          failure_reason: last ? '' : 'pair_failed:1-2' });
        await route.fulfill({ json: { ok: true, workflow: api.status.workflow } });
      });
      await page.goto('/');
      await page.getByRole('button', { name: t['workflow.distance.edit'] + ': MAIN–G2', exact: true }).click();
      const distance = page.locator('.workflow-ranging input[inputmode=decimal]');
      await expect(distance).toHaveValue(locale === 'uk' ? '6,001' : '6.001');
      await scenarioScreenshot(page, `${locale}-manual-distance-entry`);
      await page.getByRole('button', { name: t['workflow.distance.save'], exact: true }).click();
      await expect(page.getByText(t['workflow.distance.rejected'], { exact: true })).toBeVisible();
      await scenarioScreenshot(page, `${locale}-manual-distance-rejected`);
      await distance.fill('2,55');
      await page.getByRole('button', { name: t['workflow.distance.save'], exact: true }).click();
      await expect(page.getByText(t['workflow.distance.invalid'], { exact: true })).toBeVisible();
      expect(api.controls).toHaveLength(1);
      await distance.fill('1,5');
      await page.getByRole('button', { name: t['workflow.distance.save'], exact: true }).click();
      await expect(distance).toHaveCount(0);
      await expect(page.getByText(t['workflow.ranging.partial'], { exact: true })).toBeVisible();
      await expect(page.locator('[data-command="CONFIRM"]')).toHaveCount(0);
      await scenarioScreenshot(page, `${locale}-manual-distance-still-partial`);
      const editMissing = page.getByRole('button', { name: t['workflow.distance.edit'] + ': G1–G2', exact: true });
      await editMissing.click();
      await expect(distance).toHaveValue('');
      await page.getByRole('button', { name: t['workflow.distance.cancel'], exact: true }).click();
      expect(api.controls).toHaveLength(2);
      await editMissing.click();
      await distance.fill('1');
      await page.getByRole('button', { name: t['workflow.distance.save'], exact: true }).click();
      await expect(page.getByText(t['workflow.ranging.success'], { exact: true })).toBeVisible();
      await expect(page.locator('[data-command="CONFIRM"]')).toBeVisible();
      await page.reload();
      await expect(page.getByText(t['workflow.ranging.success'], { exact: true })).toBeVisible();
      await expect(page.locator('.workflow-ranging')).toContainText(`(${t['workflow.distance.manual']})`);
      await scenarioScreenshot(page, `${locale}-manual-distance-complete`);
      expect(api.controls).toHaveLength(3);
    });
  });
}


// ESP32 exposes MAIN's execution counters; completed executions do not imply a successful result.
/*
 * The Wi-Fi radio is switched off while the nodes range and comes back by itself: the page says so before it goes off, keeps
 * saying so while it is off, loses the link when the radio stops and reconnects on its own, without a single command from the user.
 */
for (const locale of ['en', 'uk'] as const) {
  test.describe(`${locale} Wi-Fi pause around the distance measurement`, () => {
    test.use({ appLocale: locale });
    test('announces the pause, survives the dropped link and reconnects by itself', async ({ page, api }, testInfo) => {
      const t = catalog[locale];
      Object.assign(api.status.workflow!, { step: 'RANGING', allowed_actions: ['BACK'] });
      Object.assign(api.status.ranging!.progress!, { active: true, complete: false, success: false, pairs_done: 0, pairs_total: 12, pairs: [] });
      api.status.ranging!.radio = 'idle';
      await page.goto('/');
      await expect(page.getByText(t['workflow.ranging.wait'])).toBeVisible();
      await expect(page.locator('.workflow-ranging-wifi')).toHaveCount(0);        /* radio on: nothing about it */

      api.status.ranging!.radio = 'pending';                                       /* the notice, before the radio stops */
      await expect(page.locator('.workflow-ranging-wifi')).toHaveText(t['workflow.ranging.wifi_pending'], { timeout: 15_000 });
      await testInfo.attach(`wifi-pending-${locale}`, { body: await page.screenshot({ fullPage: true }), contentType: 'image/png' });

      api.status.ranging!.radio = 'off';
      await expect(page.locator('.workflow-ranging-wifi')).toHaveText(t['workflow.ranging.wifi_off'], { timeout: 15_000 });

      api.statusFailure = 'http';                                                  /* the radio is off: the phone loses the device */
      await expect(page.locator('.device-dot')).toHaveClass(/offline/, { timeout: 20_000 });

      api.statusFailure = null;                                                    /* the radio is back, the page reconnects */
      api.status.ranging!.radio = 'idle';
      Object.assign(api.status.workflow!, { step: 'RANGING_RESULT', allowed_actions: ['RETRY', 'BACK'] });
      Object.assign(api.status.ranging!.progress!, { active: false, complete: true, success: true, pairs_done: 12 });
      await expect(page.locator('.device-dot')).toHaveClass(/online/, { timeout: 20_000 });
      await expect(page.getByText(t['workflow.ranging.success'], { exact: true })).toBeVisible();
      await expect(page.locator('.workflow-ranging-wifi')).toHaveCount(0);
      expect(api.controls).toHaveLength(0);                                        /* nothing was commanded by the page */
    });

    test('says that the radio is coming back on the result page', async ({ page, api }) => {
      const t = catalog[locale];
      Object.assign(api.status.workflow!, { step: 'RANGING_RESULT', allowed_actions: ['RETRY', 'BACK'] });
      Object.assign(api.status.ranging!.progress!, { active: false, complete: true, success: true, pairs_done: 12, pairs_total: 12 });
      api.status.ranging!.radio = 'resuming';
      await page.goto('/');
      await expect(page.locator('.workflow-ranging-wifi')).toHaveText(t['workflow.ranging.wifi_back']);
    });
  });
}

for (const locale of ['en', 'uk'] as const) {
  test.describe(`${locale} radio ranging percentage`, () => {
    test.use({ appLocale: locale });
    for (const [nodes, total, percent] of [[3, 6, '50'], [4, 12, '25'], [5, 20, '15']] as const) {
      test(`${nodes} nodes: 3 of ${total} windows is ${percent}%`, async ({ page, api }, testInfo) => {
        expect(total).toBe(nodes * (nodes - 1));
        Object.assign(api.status.workflow!, { step: 'RANGING', allowed_actions: ['BACK'] });
        Object.assign(api.status.ranging!.progress!, {
          active: true, complete: false, success: false, pairs_done: 3, pairs_total: total, pairs: [],
        });
        await page.goto('/');
        await expect(page.getByText(catalog[locale]['workflow.ranging.wait'])).toBeVisible();
        await expect(page.getByText(new RegExp(String.raw`3 / ${total} \(${percent}\s?%\)`))).toBeVisible();
        await expect(page.getByRole('progressbar', { name: catalog[locale]['workflow.ranging.pairs'] }))
          .toHaveAttribute('value', String((3 / total) * 100));
        await testInfo.attach(`ranging-${locale}-${nodes}-nodes`, {
          body: await page.screenshot({ fullPage: true }), contentType: 'image/png',
        });

        // Exercise the next /api/status poll without reloading the page.
        api.status.ranging!.progress!.pairs_done = total;
        const bar = page.getByRole('progressbar', { name: catalog[locale]['workflow.ranging.pairs'] });
        await expect(bar).toBeVisible();
        await expect(bar).not.toHaveAttribute('value');
        await expect(page.getByText(/100\s?%/)).toHaveCount(0);
        await expect(page.getByText(catalog[locale]['workflow.ranging.success'], { exact: true })).toHaveCount(0);

        Object.assign(api.status.workflow!, { step: 'RANGING_RESULT', allowed_actions: ['RETRY', 'BACK'] });
        const pairs = [];
        for (let a = 0; a < nodes; a++) for (let b = a + 1; b < nodes; b++) {
          pairs.push({ node_a: a, node_b: b, state: 'valid', distance_mm: 1200, spread_mm: 0, confidence: 900,
            valid_samples: 3, attempts: 3, single_direction: false, direction_disagreement_mm: 0 });
        }
        Object.assign(api.status.ranging!.progress!, { active: false, complete: true, success: true, pairs });
        await expect(page.getByText(catalog[locale]['workflow.ranging.success'], { exact: true })).toBeVisible();
        const count = String(total / 2);
        const name = catalog[locale]['workflow.ranging.pairs_valid'].replace('{valid}', count).replace('{total}', count);
        await expect(page.getByRole('progressbar', { name })).toHaveAttribute('value', '100');
        expect(api.controls).toHaveLength(0);
      });
    }
  });
}

for (const locale of ['en', 'uk'] as const) {
  test.describe(`placement stability and live signals (${locale})`, () => {
    test.use({ appLocale: locale });

    const unstablePlacement = {
      all_stable: false,
      max_range_mm: 100,
      min_samples: 8,
      per_node: [
        { node: 'MAIN', vertical: true, height_rel_main_mm: 0, altitude_asl_m: 10, stable: true, reason: 'stable', samples: 30, range_mm: 0 },
        { node: 'G2', vertical: true, height_rel_main_mm: 84, altitude_asl_m: 10.1, stable: false, reason: 'range_exceeded', samples: 9, range_mm: 134 },
      ],
    };

    test('Continue stays visible but disabled, naming the node and the reason', async ({ page, api }) => {
      const t = catalog[locale];
      Object.assign(api.status.workflow!, { step: 'PLACEMENT', allowed_actions: ['BACK'], placement: unstablePlacement });
      await page.goto('/');
      const proceed = page.locator('[data-command="PLACEMENT_CONFIRMED"]');
      await expect(proceed).toBeVisible();
      await expect(proceed).toBeDisabled();
      const blocked = page.getByTestId('placement-blocked');
      await expect(blocked).toContainText('G2');
      await expect(blocked).toContainText(t['workflow.placement.reason.range_exceeded']);
      await expect(blocked).toContainText(locale === 'uk' ? '14 см' : '14 cm');   // 134 mm of uncertainty, rounded up
      await expect(blocked).not.toContainText(/mm|мм/);
      await expect(page.locator('[data-reason="range_exceeded"]')).toBeVisible();
      await proceed.click({ force: true });
      expect(api.controls).toHaveLength(0);
      await scenarioScreenshot(page, `placement-blocked-${locale}`);

      // The firmware allows it once every node is stable: the same button works.
      Object.assign(api.status.workflow!, {
        allowed_actions: ['PLACEMENT_CONFIRMED', 'BACK'],
        placement: { ...unstablePlacement, all_stable: true, per_node: unstablePlacement.per_node.map(node => ({ ...node, stable: true, reason: 'stable', range_mm: 2 })) },
      });
      api.once('POST /api/control', async route => {
        expect(route.request().postDataJSON()).toEqual({ action: 'workflow_command', command: 'PLACEMENT_CONFIRMED', generation: 1 });
        Object.assign(api.status.workflow!, { step: 'GPS_CHOICE', generation: 2, allowed_actions: ['GPS_SKIP', 'BACK'] });
        await route.fulfill({ json: { ok: true, workflow: api.status.workflow } });
      });
      await expect(proceed).toBeEnabled();
      await proceed.click();
      await expect(page.getByTestId('placement-blocked')).toHaveCount(0);
      expect(api.controls).toHaveLength(1);
    });

    test('the geophone signals can be listened to after the positions are calculated, without recording', async ({ page, api }) => {
      Object.assign(api.status.workflow!, { step: 'RANGING_RESULT', allowed_actions: ['CONFIRM', 'SET_DISTANCE', 'BACK'] });
      api.status.acquisition.running = false;
      api.overrides.set('GET /api/seismic', async route => {
        await route.fulfill({ json: { source: 'AD7606', sample_rate_hz: 500, count: 2, frame_count: 100,
          requested_span_ms: 440, span_ms: 200, decimation_factor: 50, buffered_frames: 100, total_frames: 100,
          points: savedSnapshot().points } });
      });
      api.once('POST /api/control', async route => {
        expect(route.request().postDataJSON()).toEqual({ action: 'acquisition_start' });
        api.status.acquisition.running = true;
        await route.fulfill({ json: { ok: true } });
      });
      await page.goto('/');
      await page.locator('[data-command="LIVE_SIGNALS"]').click();
      await expect(page.locator('.seismic-live-card path').first()).not.toHaveAttribute('d', '');
      // Only the preview was started: no workflow command, no recording.
      expect(api.controls).toEqual([{ action: 'acquisition_start' }]);
      await scenarioScreenshot(page, `ranging-result-live-${locale}`);
    });

    test('after recording the operator reaches this recording in the object and can calculate it', async ({ page, api }) => {
      seismicResponses(api);
      // STOPPED also loads the material settings of the object; seismicResponses only models the session reads.
      api.overrides.set('GET /api/localization/runs', async route => {
        const q = new URL(route.request().url()).searchParams;
        await route.fulfill({ json: q.get('job') === 'settings'
          ? { ok: true, settings: null, presets: [], standard_processing: {} }
          : { geometry: { available: false, pods: [] }, cs_pairs: { available: false, pairs: [] }, picks: [], runs: [] } });
      });
      const workflow = api.status.workflow!;
      const sessions = api.status.recording_sessions!;
      // The object already holds an older recording; the new one is the one the workflow just made.
      sessions.sessions.push({ ...sessions.sessions[0], session_id: 'S000002' });
      Object.assign(workflow, { step: 'STOPPED', allowed_actions: ['CALCULATE_SOURCES', ...workflowActions.STOPPED],
        object_id: sessions.object_id, session_id: 'S000002', calc_settings_ready: true });
      await page.goto('/');
      await page.locator('[data-command="OPEN_RECORDINGS"]').click();
      // The recordings of the object are open with the new session selected, not the first one in the list.
      await expect(page.locator('.saved-seismic-viewer').getByRole('heading', { name: 'S000002', exact: true })).toBeVisible();
      await expect(page.locator('.saved-seismic-viewer svg')).toHaveCount(4);
      await scenarioScreenshot(page, `workflow-to-recordings-${locale}`);
      expect(api.controls).toHaveLength(0);
    });

    test('after calibration the geophones are placed first; the live signals come after the positions and never block recording', async ({ page, api }) => {
      const t = catalog[locale];
      const workflow = api.status.workflow!;
      const enter = (step: string, actions: string[]) =>
        Object.assign(workflow, { step, generation: workflow.generation + 1, allowed_actions: actions });
      enter('CALIB_RESULT', ['PLACE_SENSORS', 'BACK']);
      api.status.acquisition.running = false;
      api.overrides.set('GET /api/seismic', async route => {
        await route.fulfill({ json: { source: 'AD7606', sample_rate_hz: 500, count: 2, frame_count: 100,
          requested_span_ms: 440, span_ms: 200, decimation_factor: 50, buffered_frames: 100, total_frames: 100,
          points: savedSnapshot().points } });
      });
      const seen: string[] = [];
      api.overrides.set('POST /api/control', async route => {
        const body = route.request().postDataJSON();
        if (body.action === 'acquisition_start' || body.action === 'acquisition_stop') {
          seen.push(body.action);
          api.status.acquisition.running = body.action === 'acquisition_start';
          await route.fulfill({ json: { ok: true } });
          return;
        }
        expect(body.action).toBe('workflow_command');
        seen.push(body.command);
        expect(workflow.allowed_actions, `command must be allowed at ${workflow.step}`).toContain(body.command);
        if (body.command === 'PLACE_SENSORS') enter('PLACEMENT', ['BACK']);
        else if (body.command === 'CONFIRM') enter('SCAN_CHOICE', ['SCAN_START', 'SCAN_SKIP', 'BACK']);
        else if (body.command === 'START_RECORDING') enter('RECORDING', ['STOP_RECORDING']);
        else throw new Error(`Unexpected command ${body.command}`);
        await route.fulfill({ json: { ok: true, workflow } });
      });
      await page.goto('/');
      // After the calibration the operator is told to place the geophones; there is no way into the live view yet.
      await expect(page.getByText(t['workflow.calib_result.next'])).toBeVisible();
      await expect(page.locator('[data-command="LIVE_SIGNALS"]')).toHaveCount(0);
      await page.locator('[data-command="PLACE_SENSORS"]').click();
      await expect(page.locator('.workflow-page h2')).toHaveText(t['workflow.title.placement']);
      await expect(page.locator('[data-command="LIVE_SIGNALS"]')).toHaveCount(0);
      // The Channel Sounding positions are calculated before anything is shown live.
      enter('RANGING_RESULT', ['CONFIRM', 'SET_DISTANCE', 'BACK']);
      await page.locator('[data-command="LIVE_SIGNALS"]').click();
      await expect(page.locator('.seismic-live-card path').first()).not.toHaveAttribute('d', '');
      expect(seen).toEqual(['PLACE_SENSORS', 'acquisition_start']);
      // Confirming the positions releases the preview and does not start a recording.
      await page.locator('[data-command="CONFIRM"]').click();
      await expect.poll(() => seen).toEqual(['PLACE_SENSORS', 'acquisition_start', 'CONFIRM', 'acquisition_stop']);
      await expect(page.locator('[data-command="LIVE_SIGNALS"]')).toHaveCount(0);
      await expect(page.locator('.seismic-live-card')).toHaveCount(0);
      // Recording starts from its own step, regardless of the earlier preview.
      enter('RECORD_READY', ['START_RECORDING', 'BACK']);
      await expect(page.locator('[data-command="LIVE_SIGNALS"]')).toHaveCount(0);
      await expect(page.locator('[data-command="START_RECORDING"]')).toBeEnabled();
      await page.locator('[data-command="START_RECORDING"]').click();
      await expect.poll(() => seen.at(-1)).toBe('START_RECORDING');
      await expect(page.locator('[data-command="STOP_RECORDING"]')).toBeVisible();
      await scenarioScreenshot(page, `calibration-to-recording-${locale}`);
    });
  });
}

test('recovered directions advance the live progress without counting the schedule cursor', async ({ page, api }) => {
  await prepareVisualState(page, api, { id: 'relay-recovery', locale: 'en', tier: 'critical',
    section: 'workflow', width: 393, height: 852, step: 'RANGING' });
  const ids = Array.from({ length: 5 }, (_, a) =>
    Array.from({ length: 5 }, (_, b) => b).filter(b => b !== a).map(b => a * 256 + b)).flat();
  const progress = api.status.ranging!.progress!;
  Object.assign(progress, { active: true, complete: false, pairs_done: 17, pairs_total: 20,
    direction_ids: ids, direction_done: 3, direction_live: 4, direction_lost: 0xffffc, direction_attempted: 0 });
  await page.reload();
  const panel = page.locator('.workflow-ranging');
  await expect(panel).toContainText('Lost 18 directions');
  await expect(panel.locator('progress')).toHaveAttribute('value', '10');
  await expect(panel.locator('dt').filter({ hasText: 'Measuring' }).locator('..')).toContainText('MAIN → G3');
  Object.assign(progress, { direction_done: 7, direction_live: 8, direction_attempted: 4 });
  await expect(panel).toContainText('Recovered 1');
  await expect(panel.locator('progress')).toHaveAttribute('value', '15');
  await expect(panel.locator('dt').filter({ hasText: 'Measuring' }).locator('..')).toContainText('MAIN → G4');
  expect(await panel.evaluate(el => el.scrollWidth <= el.clientWidth + 1)).toBe(true);
});
