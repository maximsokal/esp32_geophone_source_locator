// Run with node tests/phone-scan-storage.mjs from webui. Real Chromium IndexedDB, simulated ESP HTTP.
import assert from 'node:assert/strict';
import { chromium } from 'playwright';
import { createServer } from 'vite';

const server = await createServer({configFile: false, server: {host: '127.0.0.1', port: 0, hmr: false}});
let browser;
try {
  await server.listen();
  browser = await chromium.launch();
  const page = await browser.newPage();
  const writes = [];
  let stored;
  await page.route('**/api/control?**', async route => {
    const req = route.request();
    const url = new URL(req.url());
    if (url.searchParams.get('scan') === 'save') {
      stored = req.postDataBuffer();
      writes.push(stored.length);
      return route.fulfill({json:{ok:true,action:'scan_save',id:'scan-crc32:' + stored.readUInt32LE(12).toString(16).padStart(8,'0')}});
    }
    return route.fulfill({body:stored,contentType:'application/octet-stream'});
  });
  await page.route('**/probe.html', route => route.fulfill({body:'<html></html>',contentType:'text/html'}));
  await page.goto(server.resolvedUrls.local[0] + 'probe.html');
  const save = () => page.evaluate(async () => {
    const {saveObjectScanArtifact} = await import('/src/api/deviceApi.ts');
    const {encodeScanArtifact} = await import('/src/xr/scanArtifact.ts');
    const {makeValidScanSnapshot} = await import('/tests/xr/support/validScanSnapshot.ts');
    const snapshot = makeValidScanSnapshot();
    for (const field of ['positions','confidence','normals','normalConfidence']) {
      const src = snapshot[field];
      snapshot[field] = Float32Array.from({length: 2013 * src.length}, (_,i) => src[i % src.length]);
    }
    snapshot.pointCount = snapshot.rawPointCount = snapshot.promotedPointCount = snapshot.candidateSampleCount = 2013;
    const bytes = encodeScanArtifact(snapshot);
    const reply = await saveObjectScanArtifact('OBJ_0001','staging',bytes);
    return {id: reply.id, size: bytes.length, bytes:Array.from(bytes)};
  });
  const original = await save();
  assert.deepEqual(writes,[52]);
  assert.equal(stored.toString('ascii',0,8),'GXRREF01');
  assert.equal(stored.readUInt32LE(8),original.size);
  await page.reload();
  const load = obj => page.evaluate(async object => {
    const {loadObjectScanArtifact} = await import('/src/api/deviceApi.ts');
    const {decodeScanArtifact} = await import('/src/xr/scanArtifact.ts');
    const bytes = await loadObjectScanArtifact(object,'S000001');
    if (!bytes) return null;
    const scan = decodeScanArtifact(bytes);
    if (scan.pointCount !== 2013) throw Error('wrong cloud');
    const {buildRecordingReport} = await import('/src/domain/reportModel.ts');
    const report = buildRecordingReport(
      {id:object, name:'Bridge', active:true, location:{valid:false}, cable_lengths_m:[5,5,5,5]},
      {session_id:'S000001', complete:true, source:'AD7606', sample_rate_hz:500, channel_count:4,
        samples_written:12000, dropped_frames:0, recording_ms:24000},
      null, scan.positions, null, Date.now());
    if (report.scanPoints.length !== 2013 || report.scanPoints[0].z !== Math.fround(0.3)) throw Error('report lost scan');
    return Array.from(bytes);
  },obj);
  assert.deepEqual(await load('OBJ_0001'),original.bytes);
  await assert.rejects(load('OBJ_0002'), /phone_cloud_missing/);
  stored[17] ^= 1;
  await assert.rejects(load('OBJ_0001'), /invalid_phone_reference/);
  stored = Buffer.from(original.bytes);
  assert.deepEqual(await load('OBJ_0001'),original.bytes);
  await page.evaluate(() => Object.defineProperty(window,'indexedDB',{value:undefined}));
  await assert.rejects(save(), /phone_storage/);
  assert.deepEqual(writes,[52]);
  console.log('Chromium PASS', original.size, 'cloud bytes, 52 uploaded, report model, reload, session promotion, isolation, corruption, legacy, unavailable storage');
} finally {
  await browser?.close();
  await server.close();
}
