// What reaches the log is what counts: long records must arrive whole, losses must be said out loud, and a backlog must drain.
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { joinClientLogParts } from '../../scripts/phone-lab/client-log.mjs';

/* the limits of POST /api/client-log in components/web_server/web_client_log.c */
const FIRMWARE_MAX_BODY_BYTES = 4096;
const FIRMWARE_MAX_LINES = 32;

let bodies: string[] = [];
let failing = false;
let diagnostics: typeof import('../../src/data/clientDiagnostics').clientDiagnostics;

beforeEach(async () => {
  vi.useFakeTimers();
  vi.resetModules();                                                     /* the queue is module state */
  bodies = []; failing = false;
  vi.stubGlobal('window', { setTimeout: (run: () => void, ms: number) => setTimeout(run, ms) as unknown as number, clearTimeout: (id: number) => clearTimeout(id) });
  vi.stubGlobal('fetch', vi.fn(async (_url: string, init: { body: string }) => {
    if (failing) throw new Error('offline');
    bodies.push(init.body);
    return { ok: true, status: 204 };
  }));
  diagnostics = (await import('../../src/data/clientDiagnostics')).clientDiagnostics;
});
afterEach(() => { vi.useRealTimers(); vi.unstubAllGlobals(); });

const lines = (): string[] => bodies.flatMap((body) => body.split('\n').filter(Boolean));
const records = () => joinClientLogParts(lines());

it('advances a pending timer for a scan error and protects it from a telemetry burst', async () => {
  diagnostics.info('FRAME');
  diagnostics.error('OP_FAILED', { op: 'scan_upload' });
  for (let i = 0; i < 300; i++) diagnostics.info('FRAME', { i });
  await vi.advanceTimersByTimeAsync(300);
  expect(lines().some(line => line.includes('OP_FAILED'))).toBe(true);
});

it('coalesces synchronous cleanup beacons and defers them during a device request', async () => {
  const api = await import('../../src/api/deviceApi');
  const pending = vi.spyOn(api, 'deviceApiHasPendingRequest').mockReturnValue(true);
  const sendBeacon = vi.fn(() => true);
  vi.stubGlobal('navigator', { sendBeacon });
  try {
    diagnostics.crumb('XR_CLEANUP_RESOURCE', { phase: 'start' });
    expect(sendBeacon).not.toHaveBeenCalled();
    pending.mockReturnValue(false);
    for (let i = 0; i < 20; i++) diagnostics.crumb('XR_CLEANUP_RESOURCE', { i });
    expect(sendBeacon).toHaveBeenCalledTimes(1);
    await vi.advanceTimersByTimeAsync(5000);
    expect(records()).toHaveLength(19);
  } finally { pending.mockRestore(); }
});

describe('client diagnostics delivery', () => {
  it('a record longer than one log line arrives whole, in lines the firmware accepts', async () => {
    const details = { why: 'high_residual', numbers: Array.from({ length: 90 }, (_, i) => i * 1.001), nearbyAttempt: { planes: { wallB: { pairs: 61, p75Meters: 0.0191 } } } };
    diagnostics.warn('SCAN_CONTINUATION_REJECTED', details);
    await vi.advanceTimersByTimeAsync(30_000);
    expect(lines().length).toBeGreaterThan(1);
    for (const line of lines()) expect(line.length).toBeLessThanOrEqual(420 + 'ERROR|1234567890|'.length);
    for (const body of bodies) {
      expect(new TextEncoder().encode(body).length).toBeLessThanOrEqual(FIRMWARE_MAX_BODY_BYTES);
      expect(body.split('\n').filter(Boolean).length).toBeLessThanOrEqual(FIRMWARE_MAX_LINES);
    }
    const [record] = records();
    expect(record).toMatchObject({ level: 'WARN', name: 'SCAN_CONTINUATION_REJECTED', complete: true });
    expect(record.data).toEqual(details);
  });

  it('keeps short records as the single plain line they were, and non-ASCII text intact across a split', async () => {
    diagnostics.info('XR_TAG_STATS', { frames: 3 });
    const text = { error: 'Ошибка декодера метки: '.repeat(40) };
    /* enough two-byte text in one flush that a batch measured in characters would be refused by the firmware */
    for (let i = 0; i < 6; i += 1) diagnostics.info('XR_TAG_DECODE_FAILED', text);
    await vi.advanceTimersByTimeAsync(60_000);
    expect(lines()[0]).toMatch(/^INFO\|\d+\|XR_TAG_STATS \| \{"frames":3\}$/);
    for (const body of bodies) expect(new TextEncoder().encode(body).length).toBeLessThanOrEqual(FIRMWARE_MAX_BODY_BYTES);
    expect(records().slice(1).map((record) => record.data)).toEqual(Array.from({ length: 6 }, () => text));
  });

  it('says how much it lost when the queue overflows, and never delivers half a record', async () => {
    failing = true;
    for (let i = 0; i < 400; i += 1) diagnostics.info('XR_KEYFRAME', { n: i, pad: 'x'.repeat(i % 5 === 0 ? 900 : 20) });
    await vi.advanceTimersByTimeAsync(200_000);
    failing = false;
    await vi.advanceTimersByTimeAsync(600_000);
    const all = records();
    expect(all.every((record) => record.complete)).toBe(true);
    const delivered = all.filter((record) => record.name === 'XR_KEYFRAME');
    const lost = all.filter((record) => record.name === 'CLIENT_LOG_DROPPED').reduce((sum, record) => sum + (record.data as { messages: number }).messages, 0);
    expect(lost).toBeGreaterThan(0);
    expect(delivered.length + lost, 'every record is either delivered or counted as dropped').toBe(400);
  });

  it('drains a backlog quickly instead of one batch every five seconds', async () => {
    for (let i = 0; i < 150; i += 1) diagnostics.info('XR_STATE_CHANGE', { frame: i, changed: 'tracking:false>true motion:null>keyframe' });
    await vi.advanceTimersByTimeAsync(20_000);
    expect(records().filter((record) => record.name === 'XR_STATE_CHANGE')).toHaveLength(150);
  });
});
