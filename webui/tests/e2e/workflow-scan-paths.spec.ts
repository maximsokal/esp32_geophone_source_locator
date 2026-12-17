import type { Page } from '@playwright/test';
import { readFile } from 'node:fs/promises';
import { test, expect, catalog } from './fixtures/device';
import type { DeviceApi } from './fixtures/api';
import { workflowActions } from './fixtures/visual-states';
import { driveJourneyXr, installJourneyXr, journeyXrState } from './fixtures/xr-session';
import { decodeScanArtifact } from '../../src/xr/scanArtifact';
import { createScanIdentity } from '../../src/xr/scanIdentity';
import { decodeOccupancySolverArtifact } from '../../src/xr/occupancySolverArtifact';
import { decodeTagPositions } from '../../src/xr/fiducial/tagPositionsArtifact';
import { tagSizeMmForId } from '../../src/xr/fiducial/tagBindings.gen';
import type { WorkflowStep } from '../../src/domain/device';

function installScanLocalization(api: DeviceApi) {
  api.overrides.set('GET /api/localization/runs', route => {
    const job = new URL(route.request().url()).searchParams.get('job');
    return route.fulfill({ json: job === 'settings'
      ? { ok: true, settings: null, presets: [], standard_processing: {} }
      : { geometry: { available: false, pods: [] }, cs_pairs: { available: false, pairs: [] }, picks: [], runs: [] },
    });
  });
}

/*
 * The operator paths around the 3D scan of the measurement workflow that the primary journey does not take: leaving a
 * scan half way and starting over, scanning again over a saved scan, and Wi-Fi dropping while the occupancy (the FREE /
 * OCCUPIED voxels the source calculation is constrained by) is uploaded. In every path the device must end up with
 * exactly one occupancy, bound to the scan it last accepted, before the workflow leaves the scanner.
 */

type Upload = { kind: string; bytes: Uint8Array; scanId: string | null };
type JourneyXr = { frame: (index: number) => void };

async function driveFrames(page: Page, first: number, count: number) {
  for (let index = first; index < first + count; index++) {
    await page.evaluate(i => (window as unknown as { __journeyXr: JourneyXr }).__journeyXr.frame(i), index);
    await page.waitForTimeout(50);
  }
}

function scanDevice(api: DeviceApi) {
  const workflow = api.status.workflow!;
  const enter = (step: WorkflowStep, actions = workflowActions[step]) => {
    Object.assign(workflow, { step, generation: workflow.generation + 1, allowed_actions: [...actions] });
  };
  const uploads: Upload[] = [];
  const commands: string[] = [];
  const device = { workflow, uploads, commands, wifiDownForOccupancy: false, occupancyAttempts: 0, tagDeletes: 0 };
  let lastScan: Uint8Array | null = null;
  let lastOccupancy: Upload | null = null;
  let lastTags: Uint8Array | null = null;
  enter('SCAN_CHOICE');
  api.overrides.set('POST /api/control', async route => {
    const query = new URL(route.request().url()).searchParams;
    if (query.has('scan')) {
      const kind = query.get('kind') ?? 'scan';
      if (query.get('scan') === 'info') {
        const json = kind === 'scan' && lastScan !== null
          ? { ok: true, bytes: lastScan.length, id: createScanIdentity(lastScan).frameId }
          : kind === 'occupancy' && lastOccupancy !== null
            ? { ok: true, bytes: lastOccupancy.bytes.length, source_id: lastOccupancy.scanId }
            : kind === 'tags' && lastTags !== null ? { ok: true, bytes: lastTags.length }
            : { ok: false, error: 'ESP_ERR_NOT_FOUND' };
        await route.fulfill({ json });
        return;
      }
      if (query.get('scan') === 'load') {
        /* Reopening the scanner reads the scan the device holds back (the "continue / scan again" choice). */
        const stored = kind === 'scan' ? lastScan : kind === 'tags' ? lastTags : null;
        if (stored !== null) {
          const nodeBuffer = (globalThis as unknown as { Buffer: { from(bytes: Uint8Array): never } }).Buffer;
          await route.fulfill({ status: 200, contentType: 'application/octet-stream', body: nodeBuffer.from(stored) });
        } else {
          api.expectedHttpErrors.add('/api/control');
          await route.fulfill({ status: 404, json: { ok: false, error: 'ESP_ERR_NOT_FOUND' } });
        }
        return;
      }
      if (query.get('scan') === 'delete' && kind === 'tags') {
        device.tagDeletes++;
        lastTags = null;
        await route.fulfill({ json: { ok: true } });
        return;
      }
      expect(query.get('scan')).toBe('save');
      if (kind === 'occupancy') {
        device.occupancyAttempts++;
        if (device.wifiDownForOccupancy) {
          await route.abort('internetdisconnected');
          return;
        }
      }
      const bytes = new Uint8Array(route.request().postDataBuffer()!);
      uploads.push({ kind, bytes, scanId: query.get('scan_id') });
      if (kind === 'occupancy') lastOccupancy = uploads[uploads.length - 1];
      if (kind === 'tags') lastTags = bytes;
      if (kind === 'scan') {
        lastScan = bytes;
        lastOccupancy = null;
        Object.assign(workflow, { has_scan: true, scan_upload_status: 'verified' });
      }
      await route.fulfill({ json: { ok: true } });
      return;
    }
    const body = route.request().postDataJSON();
    expect(body.action).toBe('workflow_command');
    expect(body.generation).toBe(workflow.generation);
    if (body.command !== 'SCAN_COMPLETE') expect(workflow.allowed_actions).toContain(body.command);
    commands.push(body.command);
    switch (body.command) {
      case 'SCAN_START': enter('SCANNING'); break;
      case 'SCAN_COMPLETE':
        expect(workflow.step).toBe('SCANNING');
        expect(lastScan).not.toBeNull();
        workflow.layout = { nodes: [1,2,3,4].map(id=>({id,cable:6000,baro:0})),
          confirmed:false, tags:false, revision_ms:1, saved:false, saved_revision:0 };
        enter('SCAN_REVIEW', ['SAVE_LAYOUT','CONFIRM_LAYOUT','SCAN_START','SCAN_SKIP','BACK']); break;
      case 'BACK': enter(workflow.step === 'SCANNING' || workflow.step === 'SCAN_REVIEW' ? 'SCAN_CHOICE' : 'LAYOUT_READY'); break;
      default: throw new Error(`Unexpected command ${body.command}`);
    }
    await route.fulfill({ json: { ok: true, workflow } });
  });
  return device;
}

/* The occupancy last uploaded is bound to the scan last uploaded and carries both voxel classes. */
function expectOccupancyOfLastScan(uploads: Upload[]) {
  const scans = uploads.filter(upload => upload.kind === 'scan');
  const occupancies = uploads.filter(upload => upload.kind === 'occupancy');
  expect(scans.length).toBeGreaterThan(0);
  expect(occupancies.length).toBeGreaterThan(0);
  const scan = scans[scans.length - 1].bytes;
  const captured=decodeScanArtifact(scan);
  expect(captured.pointCount).toBeGreaterThan(0);
  const frameId = createScanIdentity(scan).frameId;
  const last = occupancies[occupancies.length - 1];
  const decoded = decodeOccupancySolverArtifact(last.bytes);
  expect(decoded.header.frame_id, 'occupancy bound to the scan last saved').toBe(frameId);
  expect(last.scanId).toBe(frameId);
  expect(decoded.free.length / 3).toBeGreaterThan(0);
  expect(decoded.occupied.length / 3).toBeGreaterThan(0);
  expect(decoded.header.voxel_size_m, 'ESP32 occupancy preserves the native fine grid').toBeCloseTo(
    captured.occupancyFineVoxelSizeMeters??captured.occupancyVoxelSizeMeters,6);
  return frameId;
}

test('prepared Workflow Fresh saves measured sensors on one tap and quarantines a shifted replacement', async ({ page, api }) => {
  test.setTimeout(90_000);
  const t = catalog.en;
  const positions = [[0.08, 0.12, -1.5], [-0.38, 0.18, -1.55], [0.42, -0.15, -1.45]] as const;
  await page.route('https://cdn.jsdelivr.net/npm/@huggingface/transformers@3.8.1/+esm',
    route => route.fulfill({ contentType: 'text/javascript', body: 'export {};' }));
  await installJourneyXr(page, 'alpha-blend', true, undefined, positions.map((position, id) => ({ position, size: tagSizeMmForId(id) / 1000 })));
  await page.addInitScript(() => {
    type Node = { isGroup?: boolean; renderOrder?: number; position: { toArray(): number[] } };
    type Scene = { traverse: (visit: (node: Node) => void) => void };
    type Renderer = { render: (scene: Scene, camera: unknown) => void };
    const instrument = new EventTarget();
    Object.assign(window, { __THREE_DEVTOOLS__: instrument, __sensorTestMarkers: [] });
    instrument.addEventListener('observe', event => {
      const renderer = (event as CustomEvent<Renderer>).detail;
      if (typeof renderer.render !== 'function') return;
      const render = renderer.render.bind(renderer);
      renderer.render = (scene, camera) => {
        const markers: number[][] = [];
        scene.traverse(node => {
          if (node.isGroup && node.renderOrder === 60) markers.push(node.position.toArray());
        });
        Object.assign(window, { __sensorTestMarkers: markers.sort((a, b) => a[0] - b[0]) });
        render(scene, camera);
      };
    });
  });
  const device = scanDevice(api);
  api.expectedHttpErrors.add('/api/control');
  installScanLocalization(api);
  await page.goto('/');
  await page.locator('[data-command="SCAN_START"]').click();
  await expect.poll(() => journeyXrState(page)).toEqual({ requests: 1, active: true });
  await expect(page.locator('.xr-finish-button')).toBeEnabled();
  await driveFrames(page, 0, 42);
  await expect(page.locator('[data-fresh-relock="ready"]')).toBeVisible();
  await page.locator('.xr-finish-button').click();
  await expect.poll(() => device.uploads.filter(upload => upload.kind === 'tags')).toHaveLength(1);
  const scan = device.uploads.find(upload => upload.kind === 'scan')!.bytes;
  const tags = decodeTagPositions(new TextDecoder().decode(device.uploads.find(upload => upload.kind === 'tags')!.bytes));
  expect(tags.scan_frame_id).toBe(createScanIdentity(scan).frameId);
  expect(tags.main_scan_position_mm).toEqual([80, 1500, 120].map(mm => expect.closeTo(mm, 2)));
  expect(tags.nodes.find(node => node.node_id === 1)).toMatchObject({
    x_mm: expect.closeTo(-460, 2), y_mm: expect.closeTo(50, 2), z_mm: expect.closeTo(60, 2),
  });
  const points = decodeScanArtifact(scan);
  expect(points.pointCount).toBeGreaterThan(100);
  expect(points.positions[1]).toBeCloseTo(1.5, 2);
  await expect(page.locator('.console-floating-back')).toHaveText(t['workflow.action.back']);
      await expect(page.locator('.xr-runtime-controls .scan-transfer button')).toHaveText(t['scan.transfer.done']);

  delete device.workflow.layout;
  Object.assign(device.workflow, { step: 'SCAN_CHOICE', allowed_actions: ['SCAN_START'] });
  await page.reload();
  await page.locator('[data-command="SCAN_START"]').click();
  await expect(page.locator('.scan-viewport canvas')).toBeVisible();
  const sceneMarkers = () => page.evaluate(() => (window as unknown as { __sensorTestMarkers: number[][] }).__sensorTestMarkers);
  await expect.poll(sceneMarkers).toHaveLength(3);
  const [g1, main, g2] = await sceneMarkers();
  expect(g1.map((value, axis) => value - main[axis])).toEqual([-0.46, 0.06, -0.05].map(m => expect.closeTo(m, 4)));
  expect(g2.map((value, axis) => value - main[axis])).toEqual([0.34, -0.27, 0.05].map(m => expect.closeTo(m, 4)));

  const originalUploads = [...device.uploads];
  expect(originalUploads.map(upload => upload.kind)).toContain('occupancy');
  const setOffset = (offset: number) => page.evaluate(m =>
    (window as unknown as { __journeyXr: { setPoseDrift: (m: number) => void } }).__journeyXr.setPoseDrift(m), offset);
  async function rejectShiftedPass(expectedFragments: number) {
    await expect(page.locator('.xr-finish-button')).toBeEnabled();
    await driveFrames(page, 0, 28);
    await setOffset(0.22);
    await driveFrames(page, 28, 1);
    await expect.poll(async () => (await journeyXrState(page)).active).toBe(true);
    await setOffset(0.44);
    // Three known tags in view would let the runtime re-align automatically (see the recovery tests); this test is
    // about a shift nobody can verify, so the tags leave the view right after the jump.
    await driveFrames(page, 29, 6);
    await page.evaluate(() => (window as unknown as { __journeyXr: { setTagsVisible: (v: boolean) => void } }).__journeyXr.setTagsVisible(false));
    await driveFrames(page, 35, 10);
    await expect(page.getByRole('alert').filter({ hasText: t['xr.capture.spatial_shift'] })).toBeVisible();
    await page.getByRole('button',{name:t['xr.capture.fragment_finish'],exact:true}).click();
    await expect.poll(() => journeyXrState(page)).toEqual({ requests: 1, active: false });
    // the fragment is debug evidence for the log folder; the operator is offered no fragment list or download
    await expect(page.getByText(t['xr.capture.fragment_saved'], { exact: true })).toHaveCount(0);
    void expectedFragments;
  }
  await page.getByRole('button', { name: t['xr.scan_again'], exact: true }).click();
  await rejectShiftedPass(1);
  expect(device.uploads).toEqual(originalUploads);
  expect(device.tagDeletes).toBe(0);
  await expect.poll(sceneMarkers).toEqual([g1, main, g2]);

  const emptyDevice = scanDevice(api);
  Object.assign(emptyDevice.workflow, { has_scan: false, scan_upload_status: 'none' });
  await page.reload();
  await page.locator('[data-command="SCAN_START"]').click();
  await rejectShiftedPass(2);
  // Issue #45: with no saved scan to protect, what was scanned before the jump is the operator's result and is kept
  // ("Stop and save what was scanned"); the data after the jump is not part of it.
  await expect.poll(() => emptyDevice.uploads.filter(upload => upload.kind === 'scan')).toHaveLength(1);
  const keptPrefix = decodeScanArtifact(emptyDevice.uploads.find(upload => upload.kind === 'scan')!.bytes);
  expect(keptPrefix.pointCount).toBeGreaterThan(0);
  expect(emptyDevice.tagDeletes).toBe(0);
  await expect.poll(() => emptyDevice.commands).toContain('SCAN_COMPLETE');
});

/* Issue #45: an interrupted scan's unverified fragment is debug evidence. The operator gets no fragment buttons; the bytes go to the Phone Lab log folder. */
test('tracking loss seals depth, offers no separate-fragment flow and hands the fragment to the log folder', async ({ page, api }) => {
  const t=catalog.en;
  await page.addInitScript(() => {
    const captured: { name: string; bytes: number }[] = [];
    Object.assign(window, { __phoneLabCaptured: captured, __phoneLab: { capture: (name: string, bytes: Uint8Array) => { captured.push({ name, bytes: bytes.byteLength }); } } });
  });
  await installJourneyXr(page,'alpha-blend',true,undefined,[]);
  const device=scanDevice(api);
  api.expectedHttpErrors.add('/api/control');
  installScanLocalization(api);
  type Controls = { setTracking(state:string):void; depthCounters():{depthReads:number;depthSubmissions:number} };
  const state = (tracking:string) => page.evaluate(value=>
    (window as unknown as {__journeyXr:Controls}).__journeyXr.setTracking(value),tracking);
  const counters = () => page.evaluate(() => (window as unknown as {__journeyXr:Controls}).__journeyXr.depthCounters());
  await page.goto('/');
  await page.locator('[data-command="SCAN_START"]').click();
  await expect(page.locator('.xr-finish-button')).toBeEnabled();
  await state('emulated');
  await driveFrames(page,0,4);
  expect(await counters()).toEqual({depthReads:0,depthSubmissions:0});
  await state('tracked');
  await driveFrames(page,4,30);
  const before=await counters();
  expect(before.depthSubmissions).toBeGreaterThan(0);
  await state('lost');
  await driveFrames(page,34,1);
  await expect(page.getByText(t['xr.capture.tracking_lost'],{exact:true})).toBeVisible();
  await state('tracked');
  await driveFrames(page,35,10);
  expect(await counters()).toEqual(before);                                   // depth stays sealed after the loss
  await expect(page.locator('[data-recovery-guide="no-base"]')).toBeVisible();
  await expect(page.getByRole('button',{name:t['xr.capture.fragment_start'],exact:true})).toHaveCount(0);
  await expect(page.getByRole('button',{name:t['xr.capture.fragment_finish'],exact:true})).toBeVisible();
  await page.getByRole('button',{name:t['xr.capture.fragment_finish'],exact:true}).click();
  await expect.poll(() => page.evaluate(() => (window as unknown as { __phoneLabCaptured: { name: string; bytes: number }[] }).__phoneLabCaptured))
    .toEqual([expect.objectContaining({ name: 'unverified_fragment', bytes: expect.any(Number) })]);
  await expect(page.getByRole('button',{name:t['xr.capture.fragment_download'],exact:true})).toHaveCount(0);
  await expect(page.getByText(t['xr.capture.fragment_saved'],{exact:true})).toHaveCount(0);
  // What was scanned before the loss is saved (the message says so); only the data after the loss is not added.
  await expect.poll(()=>device.uploads.filter(upload=>upload.kind==='scan')).toHaveLength(1);
  await expect.poll(()=>device.commands).toContain('SCAN_COMPLETE');
  await expect(page.locator('[data-scan-placement="manual"]')).toBeVisible();
});

test('tracking recovers twice in the same map after changed raw coordinates and saves one scan',async({page,api})=>{
  test.setTimeout(90000);
  const t=catalog.en;
  const positions=[[0.08,0.12,-1.5],[-0.38,0.18,-1.55],[0.42,-0.15,-1.45]] as const;
  await page.route('https://cdn.jsdelivr.net/npm/@huggingface/transformers@3.8.1/+esm',
    route=>route.fulfill({contentType:'text/javascript',body:'export {};'}));
  await installJourneyXr(page,'alpha-blend',true,undefined,positions.map((position,id)=>({position,size:tagSizeMmForId(id)/1000})));
  const device=scanDevice(api);
  api.expectedHttpErrors.add('/api/control');
  installScanLocalization(api);
  type Controls={setTracking(value:string):void;setTrackingOffset(value:number):void;resetReference():void;depthCounters():{depthReads:number;depthSubmissions:number}};
  const control=<K extends keyof Controls>(action:K,...args:Parameters<Controls[K]>)=>page.evaluate(({action,args})=>{
    const bridge=(window as unknown as {__journeyXr:Record<string,(...args:unknown[])=>unknown>}).__journeyXr;
    return bridge[action](...args) as ReturnType<Controls[K]>;
  },{action,args});
  await page.goto('/');
  await page.locator('[data-command="SCAN_START"]').click();
  await expect(page.locator('.xr-finish-button')).toBeEnabled();
  await driveFrames(page,0,42);
  await expect(page.locator('[data-fresh-relock="ready"]')).toBeVisible();
  let index=42;
  for(const displacement of [0.44,0.72]){
    const before=await control('depthCounters');
    if(displacement===0.44){
      await control('setTracking','lost');
      await driveFrames(page,index++,1);
    }else await control('resetReference');
    await control('setTrackingOffset',displacement);
    await control('setTracking','tracked');
    await driveFrames(page,index++,1);
    expect(await control('depthCounters')).toEqual(before);
    await expect(page.getByText(t['xr.capture.recovering'],{exact:true})).toBeVisible();
    await driveFrames(page,index,37);
    index+=37;
    await expect(page.getByText(t['xr.capture.recovered'],{exact:true})).toBeVisible();
    expect((await control('depthCounters')).depthSubmissions).toBeGreaterThan(before.depthSubmissions);
  }
  await page.locator('.xr-finish-button').click();
  await expect.poll(()=>device.uploads.filter(upload=>upload.kind==='scan')).toHaveLength(1);
  const snapshot=decodeScanArtifact(device.uploads.find(upload=>upload.kind==='scan')!.bytes);
  expect(snapshot.sampledDepthFrames).toBe((await control('depthCounters')).depthSubmissions);
  expect(snapshot.positions[1]).toBeCloseTo(1.5,2);
  await page.reload();
  // No fragment buttons exist any more: the earlier parts were handed to the log folder, the operator sees the one saved scan.
  await expect(page.getByRole('button', { name: t['xr.capture.fragment_download'], exact: true })).toHaveCount(0);
});

test('Finish freezes depth before waiting for the last detector frame', async ({ page, api }) => {
  const positions = [[0.08, 0.12, -1.5], [-0.38, 0.18, -1.55], [0.42, -0.15, -1.45]] as const;
  await page.route('https://cdn.jsdelivr.net/npm/@huggingface/transformers@3.8.1/+esm',
    route => route.fulfill({ contentType: 'text/javascript', body: 'export {};' }));
  await installJourneyXr(page, 'alpha-blend', true, undefined, positions.map((position, id) => ({ position, size: tagSizeMmForId(id) / 1000 })));
  const device = scanDevice(api);
  api.expectedHttpErrors.add('/api/control');
  installScanLocalization(api);
  type Controls = {
    holdDetector(): void; detectorIsHeld(): boolean; releaseDetector(): void;
    depthCounters(): {depthReads: number; depthSubmissions: number};
  };
  const control = <K extends keyof Controls>(action: K) => page.evaluate(name =>
    (window as unknown as {__journeyXr: Controls}).__journeyXr[name]() as ReturnType<Controls[K]>, action);
  await page.goto('/');
  await page.locator('[data-command="SCAN_START"]').click();
  await expect(page.locator('.xr-finish-button')).toBeEnabled();
  await driveFrames(page, 0, 36);
  await control('holdDetector');
  await driveFrames(page, 36, 10);
  expect(await control('detectorIsHeld')).toBe(true);
  const before = await control('depthCounters');
  expect(before.depthSubmissions).toBeGreaterThan(0);
  await page.locator('.xr-finish-button').click();
  await driveFrames(page, 46, 10);
  const after = await control('depthCounters');
  expect(device.uploads.filter(upload => upload.kind === 'scan')).toHaveLength(0);
  await control('releaseDetector');
  await expect.poll(() => device.uploads.filter(upload => upload.kind === 'scan')).toHaveLength(1);
  const archived = decodeScanArtifact(device.uploads.find(upload => upload.kind === 'scan')!.bytes);
  expect({ after, depth: archived.depthFrameCount, integrated: archived.sampledDepthFrames }).toEqual({
    after: before, depth: before.depthReads, integrated: before.depthSubmissions,
  });
});

for (const locale of ['en', 'uk'] as const) {
  test.describe(`scan paths ${locale}`, () => {
    test.use({ appLocale: locale });
    const t = catalog[locale];

    async function openScanChoice(page: Page) {
      await page.goto('/');
      await page.getByRole('navigation').getByRole('button', { name: t['workflow.nav'], exact: true }).click();
      await expect(page.locator('.workflow-page h2')).toHaveText(t['workflow.title.scan_choice']);
    }

    async function startScanner(page: Page) {
      await page.locator('[data-command="SCAN_START"]').click();
      await expect(page.locator('.xr-finish-button')).toBeEnabled();
    }

    test('leaving a scan half way uploads nothing; the next scan is the one the device keeps', async ({ page, api }) => {
      test.setTimeout(120_000);
      await installJourneyXr(page);
      const device = scanDevice(api);
      await openScanChoice(page);
      await startScanner(page);
      await expect.poll(() => journeyXrState(page)).toEqual({ requests: 1, active: true });
      await driveFrames(page, 0, 6);
      await page.locator('.console-floating-back').click();
      await expect(page.locator('.workflow-page h2')).toHaveText(t['workflow.title.scan_choice']);
      await expect.poll(async () => (await journeyXrState(page)).active, { message: 'the AR session ends with the scan' }).toBe(false);
      expect(device.commands).toEqual(['SCAN_START', 'BACK']);
      expect(device.uploads, 'a cancelled scan saves no scan and no voxels').toEqual([]);

      await startScanner(page);
      await expect.poll(() => journeyXrState(page)).toEqual({ requests: 2, active: true });
      await driveJourneyXr(page);
      await page.locator('.xr-finish-button').click();
      /* After Finish the operator stays on the result and continues with the button (they are not thrown to the recording page). */
      await expect(page.locator('.console-floating-back')).toHaveText(t['workflow.action.back']);
      await expect(page.locator('.xr-runtime-controls .scan-transfer button')).toHaveText(t['scan.transfer.done']);
      await expect(page.locator('.scan-viewport .scan-transfer')).toHaveCount(0);
      const transfer = page.locator('.xr-runtime-controls .scan-transfer');
      await expect(page.getByRole('button',{name:t['scan.transfer.done'],exact:true})).toHaveCount(1);
      await expect(page.locator('.xr-runtime-controls').getByRole('button',{name:t['xr.delete_saved_scan']})).toBeVisible();
      await expect(transfer.getByRole('status')).toHaveText(t['scan.transfer.verified']);
      const advance = transfer.getByRole('button',{name:t['scan.transfer.done']});
      await expect(advance).toBeEnabled();
      await advance.click();
      await expect(page.locator('.workflow-page h2')).toHaveText(t['workflow.title.scan_review']);
      await expect(page.locator('[data-command="START_RECORDING"]')).toHaveCount(0);
      await expect(page.locator('.geo-map')).toBeVisible();
      expect(device.commands).toEqual(['SCAN_START', 'BACK', 'SCAN_START', 'SCAN_COMPLETE']);
      expect(device.uploads.filter(upload => upload.kind === 'scan')).toHaveLength(1);
      expect(device.uploads.filter(upload => upload.kind === 'occupancy')).toHaveLength(1);
      expectOccupancyOfLastScan(device.uploads);
    });

    test('scanning again over a saved scan replaces it and its voxels', async ({ page, api }) => {
      test.setTimeout(150_000);
      await installJourneyXr(page);
      const device = scanDevice(api);
      await openScanChoice(page);
      await startScanner(page);
      await expect.poll(() => journeyXrState(page)).toEqual({ requests: 1, active: true });
      await driveJourneyXr(page);
      await page.locator('.xr-finish-button').click();
      /* After Finish the operator stays on the result and continues with the button (they are not thrown to the recording page). */
      await expect(page.locator('.console-floating-back')).toHaveText(t['workflow.action.back']);
      await expect(page.locator('.xr-runtime-controls .scan-transfer button')).toHaveText(t['scan.transfer.done']);
      await page.locator('.console-floating-back').click();
      await expect(page.locator('.workflow-page h2')).toHaveText(t['workflow.title.scan_review']);
      await expect(page.locator('[data-command="START_RECORDING"]')).toHaveCount(0);
      await expect(page.locator('.geo-map')).toBeVisible();
      const first = expectOccupancyOfLastScan(device.uploads);

      await page.locator('[data-command="SCAN_START"]').click();
      const again = page.getByRole('button', { name:t['xr.scan_again'], exact:true });
      await expect(again).toBeVisible();
      expect(await journeyXrState(page)).toEqual({ requests: 1, active: false });
      await again.click();
      await expect(page.locator('.xr-finish-button')).toBeEnabled();
      await expect.poll(() => journeyXrState(page)).toEqual({ requests: 2, active: true });
      await driveFrames(page, 8, 24); /* another path through the room: another scan */
      await page.locator('.xr-finish-button').click();
      await expect.poll(() => device.uploads.filter(upload=>upload.kind==='occupancy')).toHaveLength(2);
      /* After Finish the operator stays on the result and continues with the button (they are not thrown to the recording page). */
      await expect(page.locator('.console-floating-back')).toHaveText(t['workflow.action.back']);
      await expect(page.locator('.xr-runtime-controls .scan-transfer button')).toHaveText(t['scan.transfer.done']);
      await page.locator('.console-floating-back').click();
      await expect(page.locator('.workflow-page h2')).toHaveText(t['workflow.title.scan_review']);
      await expect(page.locator('[data-command="START_RECORDING"]')).toHaveCount(0);
      await expect(page.locator('.geo-map')).toBeVisible();
      const second = expectOccupancyOfLastScan(device.uploads);
      expect(second, 'the fresh scan is a new scan').not.toBe(first);
      expect(device.uploads.filter(upload => upload.kind === 'scan')).toHaveLength(2);
      expect(device.commands).toEqual(['SCAN_START', 'SCAN_COMPLETE', 'SCAN_START', 'SCAN_COMPLETE']);
    });

    test('Wi-Fi dropping during the voxel upload keeps the scanner open until the retry saves them', async ({ page, api }) => {
      test.setTimeout(120_000);
      await installJourneyXr(page);
      const device = scanDevice(api);
      device.wifiDownForOccupancy = true;
      /* The browser's own report of the simulated drop. */
      api.expectedConsoleErrors.push('Failed to load resource: net::ERR_INTERNET_DISCONNECTED');
      await openScanChoice(page);
      await startScanner(page);
      await expect.poll(() => journeyXrState(page)).toEqual({ requests: 1, active: true });
      await driveJourneyXr(page);
      await page.locator('.xr-finish-button').click();

      const retry = page.getByRole('button', { name: t['scan.retry.occupancy'], exact: true });
      await expect(retry).toHaveCount(1);
      await expect(page.locator('.xr-runtime-controls .scan-transfer button')).toHaveText(t['scan.retry.occupancy']);
      await expect(retry, 'the failed voxel upload offers a retry').toBeVisible();
      await expect(page.getByText(t['scan.volume.occupancy_not_ready'], { exact: true })).toBeVisible();
      expect(device.occupancyAttempts).toBeGreaterThan(0);
      expect(device.uploads.filter(upload => upload.kind === 'scan')).toHaveLength(1);
      expect(device.uploads.filter(upload => upload.kind === 'occupancy')).toHaveLength(0);
      expect(device.commands, 'the workflow must not leave the scanner without the voxels').toEqual(['SCAN_START']);
      expect(device.workflow.step).toBe('SCANNING');

      device.wifiDownForOccupancy = false;
      await retry.click();
      /* The device is told as soon as the voxels are saved; the operator stays on the result and continues with the button. */
      await expect(page.locator('.console-floating-back')).toHaveText(t['workflow.action.back']);
      await expect(page.locator('.xr-runtime-controls .scan-transfer button')).toHaveText(t['scan.transfer.done']);
      await page.locator('.console-floating-back').click();
      await expect(page.locator('.workflow-page h2')).toHaveText(t['workflow.title.scan_review']);
      await expect(page.locator('[data-command="START_RECORDING"]')).toHaveCount(0);
      await expect(page.locator('.geo-map')).toBeVisible();
      expect(device.commands).toEqual(['SCAN_START', 'SCAN_COMPLETE']);
      expect(device.uploads.filter(upload => upload.kind === 'scan'), 'the retry does not upload the scan again').toHaveLength(1);
      expect(device.uploads.filter(upload => upload.kind === 'occupancy')).toHaveLength(1);
      expectOccupancyOfLastScan(device.uploads);
    });
  });
}
