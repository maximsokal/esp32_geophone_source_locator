// Bundle with the repository's rolldown so the real TypeScript selectors run in Node.
import assert from 'node:assert/strict';
import { readFileSync, writeFileSync } from 'node:fs';
import { createHash } from 'node:crypto';
import { decodeLocalizationRunListing } from '../../webui/src/api/deviceApi';
import { currentAttempt, primaryResult, hasTargetCube } from '../../webui/src/domain/currentLocalization';
import { classifyRunCurrency } from '../../webui/src/domain/localizationOverlay';

const base = '.test-build/geo-location/';
const load = file => JSON.parse(readFileSync(base + file, 'utf8'));
const rows = [], methods = [];
const recorded = load('cases.json');
const cases = [...recorded, ...load('timing.json')];
const coefficients = load('calibration.json');
function checkRecording(bytes, truth, mode) {
  const scales = coefficients.map(c => mode === 'on' ? Math.fround(c.scale) : 5000000/32768);
  const offsets = coefficients.map(c => mode === 'on' ? Math.fround(c.offset) : 0);
  for (const [i, expected] of [...scales, ...offsets].entries()) {
    assert.equal(bytes.readFloatLE(24 + 4*i), expected, 'incorrect correction field ' + i);
  }
  let frames = 0;
  const hash = createHash('sha256');
  for (let i = 68; i < bytes.length;) {
    const count = bytes.readUInt16LE(i + 16);
    assert.equal(Number(bytes.readBigUInt64LE(i)), frames);
    assert.ok(count > 0 && count <= 256);
    hash.update(bytes.subarray(i + 20, i + 20 + 8*count));
    frames += count;
    i += 20 + 8*count;
  }
  assert.equal(frames, truth.rate);
  assert.equal(hash.digest('hex'), truth.sha256);
}
const xy = (p, s) => p && s ? Math.hypot(p.x_m - s[0], p.y_m - s[1]) : null;
const csv = (file, data) => {
  const keys = Object.keys(data[0]);
  const quote = v => '"' + String(v ?? '').replaceAll('"', '""') + '"';
  writeFileSync(base + file, [keys.join(','), ...data.map(r => keys.map(k => quote(r[k])).join(','))].join('\n') + '\n');
};
for (const name of cases) {
  const truth = load(name + '/truth.json');
  const timing = load(name + '/settings.json').timing_uncertainty_us;
  const geom = load(name + '/geometry.json');
  for (const mode of ['off', 'on']) {
    const prefix = name + '/' + mode;
    if (recorded.includes(name)) {
      const bytes = readFileSync(base + prefix + '.bin');
      checkRecording(bytes, truth, mode);
      if (name === 'center' && mode === 'on') {
        // Negative control on an isolated in-memory copy. No change to the source file.
        const damaged = Buffer.from(bytes);
        damaged.writeFloatLE(bytes.readFloatLE(28), 24);
        assert.throws(() => checkRecording(damaged, truth, mode), /incorrect correction field 0/);
        checkRecording(bytes, truth, mode);
      }
    }
    const { picks, summary } = load(prefix + '.json');
    const { tft, runs } = load(prefix + '.display.json');
    const listing = decodeLocalizationRunListing({ ...geom, runs, picks: [picks] });
    const attempt = currentAttempt(listing, 'OBJ_0001', 'S000001');
    const current = attempt.runs.filter(r => classifyRunCurrency(r, null) === 'unconstrained');
    assert.equal(current.length, 13);
    const web = primaryResult(current);
    const screen = current.find(r => r.method_name === tft);
    assert.equal(screen?.method_name ?? 'none', tft);
    const times = picks.channels.filter(c => c.status === 'accepted');
    const residuals = truth.arrivals && times.map(c => c.arrival_time_s - truth.arrivals[c.channel - 1]);
    const maxUs = residuals?.length === 4 ? 1e6 * (Math.max(...residuals) - Math.min(...residuals)) : null;
    const webXY = xy(web?.source_position, truth.source);
    const tftXY = xy(screen?.source_position, truth.source);
    const row = {
      name, mode, timing_us: timing, web: web?.method_name ?? 'none', tft, success: summary.successful,
      web_xy_m: webXY, tft_xy_m: tftXY, depth: web?.search?.depth, range: web?.search?.range,
      ambiguous: web?.search?.ambiguous, cube: !!web && hasTargetCube(web),
      tft_abs_z_error_m: screen?.search?.depth === 'determined' && truth.source
        ? Math.abs(screen.source_position.z_m - truth.source[2]) : null,
      picks: times.length, max_tdoa_error_us: maxUs, methods_solved: summary.methods_solved,
      clipped: truth.clips.reduce((a,b) => a + b), rmse_mv: truth.rmse_mv[Number(mode === 'on')],
      reason: summary.reason_summary
    };
    rows.push(row);
    for (const r of current) {
      const p = r.source_position;
      methods.push({ name, mode, method: r.method_name, solved: r.solved, xy_m: r.solved ? xy(p, truth.source) : null,
        x: p?.x_m, y: p?.y_m, z: p?.z_m, depth: r.search?.depth, range: r.search?.range,
        abs_z_error_m: r.search?.depth === 'determined' && truth.source && r.solved
          ? Math.abs(p.z_m - truth.source[2]) : null, ambiguous: r.search?.ambiguous,
        confidence: r.confidence_score, status: r.terminal_status, failure: r.failure_class });
    }
  }
}
csv('paired.csv', rows);
csv('methods.csv', methods);
writeFileSync(base + 'results.json', JSON.stringify({rows,methods}, null, 2));
const get = (name, mode) => rows.find(r => r.name === name && r.mode === mode);
for (const name of cases) {
  const off = get(name,'off'), on = get(name,'on');
  const fmt = x => x == null ? '-' : x.toFixed(5);
  console.log(name, fmt(off.web_xy_m), fmt(on.web_xy_m), on.web, on.tft,
    on.success, on.depth, on.picks, fmt(on.max_tdoa_error_us), on.clipped);
}
for (const mode of ['off', 'on']) {
  assert.deepEqual({...get('repeat', mode), name:'center'}, get('center', mode));
  for (const name of ['noise_only', 'silent']) {
    const r = get(name, mode);
    assert.ok(!r.success && r.web === 'none' && r.tft === 'none');
  }
}
assert.equal(load('center/truth.json').sha256, load('wrong_speed/truth.json').sha256);
assert.equal(load('center/truth.json').sha256, load('repeat/truth.json').sha256);
assert.ok(get('center','on').rmse_mv < get('center','off').rmse_mv);
assert.ok(get('center','on').picks === 4 && get('center','on').tft_xy_m !== null);
assert.deepEqual(rows.filter(r => r.web !== r.tft).map(r => r.name + '/' + r.mode), [],
  'Web / TFT primary mismatch');
for (const mode of ['off','on']) {
  const rejected = get('wrong_speed', mode);
  assert.ok(!rejected.success && rejected.web === 'none' && rejected.tft === 'none');
}
console.log('Web / TFT agreement:', rows.length);
const scenes = cases.map(name => {
  const a = get(name, 'off'), b = get(name, 'on');
  const { pods } = load(name + '/geometry.json').geometry;
  const points = [a,b].map(r => methods.find(m =>
    m.name === name && m.mode === r.mode && m.method === r.web));
  return {a, b, truth: load(name + '/truth.json'), pods, points};
});
const template = readFileSync('tests/geo_location/report.html', 'utf8');
const payload = JSON.stringify(scenes).replaceAll('<', '\\u003c');
writeFileSync(base + 'index.html', template.replace('/* BENCH_DATA */ null', () => payload));
