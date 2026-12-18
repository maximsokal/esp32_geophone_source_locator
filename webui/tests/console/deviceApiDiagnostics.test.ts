/* Field log 2026-12-17: the phone lost the ESP32 API several times (after ranging, after calibration, during the 3D scan), yet the log it sent
 * holds only heartbeats: a failed or slow API request and a scan transfer leave no line. The log must say which request failed, after how
 * long and how long it waited in the queue, without flooding a link that is already struggling. */
import { describe, expect, it, vi } from 'vitest';

describe('API outcomes reach the phone log', () => {
  async function boot(respond: (url: string) => Promise<{ ok: boolean; status: number; text: () => Promise<string> }>) {
    vi.resetModules();
    const sent: string[] = [];
    Object.defineProperty(globalThis, 'window', { configurable: true, value: {
      isSecureContext: true, location: { href: 'https://192.168.4.1/' }, addEventListener: () => undefined, dispatchEvent: () => true,
      setTimeout: globalThis.setTimeout.bind(globalThis), clearTimeout: globalThis.clearTimeout.bind(globalThis), setInterval: () => 1, clearInterval: () => undefined,
    } });
    Object.defineProperty(globalThis, 'document', { configurable: true, value: { visibilityState: 'visible', querySelector: () => null, addEventListener: () => undefined } });
    Object.defineProperty(globalThis, 'navigator', { configurable: true, value: { userAgent: 'UA' } });
    Object.defineProperty(globalThis, 'localStorage', { configurable: true, value: { getItem: () => null, setItem: () => undefined, removeItem: () => undefined } });
    Object.defineProperty(globalThis, 'fetch', { configurable: true, value: async (url: string, init?: { body?: unknown }) => {
      if (url === '/api/client-log') { sent.push(String(init?.body ?? '')); return { ok: true, status: 204, text: async () => '' }; }
      return respond(url);
    } });
    const diagnostics = await import('../../src/data/clientDiagnostics');
    const api = await import('../../src/api/deviceApi');
    diagnostics.installClientDiagnostics();
    return { diagnostics, api, sent };
  }

  it('logs a failed request once per interval, with its path, duration and queue wait', async () => {
    const { diagnostics, api, sent } = await boot(async () => { throw new TypeError('Failed to fetch'); });
    for (let attempt = 0; attempt < 21; attempt += 1) await api.getCalcSettings('OBJ_0001').catch(() => undefined);
    await diagnostics.clientDiagnostics.flush();
    const lines = sent.join('').split('\n').filter((line) => line.includes('API_FAILED'));
    expect(lines.length).toBe(1);
    expect(lines[0]).toContain('GET /api/');
    expect(lines[0]).toContain('"durationMs"');
    expect(lines[0]).toContain('"waitMs"');
    expect(lines[0]).toContain('Failed to fetch');
    expect(lines[0]).not.toContain('OBJ_0001');            /* no object or session ids in the log line */
  });

  it('logs at 3000 ms and reopens the same log window at 10000 ms', async () => {
    let now = 100000;
    let delay = 2999;
    const { diagnostics, api, sent } = await boot(async () => {
      now += delay;
      return { ok: true, status: 200, text: async () => '{"ok":true}' };
    });
    const wall = vi.spyOn(Date, 'now').mockImplementation(() => now);
    const clock = vi.spyOn(performance, 'now').mockImplementation(() => now);
    try {
      const get = () => api.getCalcSettings('OBJ_0001').catch(() => undefined);
      await get();
      delay = 3000;
      await get();
      now += 3999;
      await get();
      now += 1;
      await get();
      await diagnostics.clientDiagnostics.flush();
      const lines = sent.join('').split('\n').filter(line => line.includes('API_SLOW'));
      expect(lines).toHaveLength(2);
      expect(lines[0]).toContain('"durationMs":3000');
      expect(lines[1]).toContain('"suppressed":1');
    } finally {
      wall.mockRestore();
      clock.mockRestore();
    }
  });

  it('reports a rejected workflow command without logging its payload', async () => {
    const { diagnostics, api, sent } = await boot(async () => ({
      ok: true, status: 200, text: async () => '{"ok":false,"reason":"stale"}',
    }));
    await api.sendWorkflowCommand('START_RECORDING', 783421);
    await diagnostics.clientDiagnostics.flush();
    const entry = sent.join('').split('\n').find(line => line.includes('WORKFLOW_COMMAND'));
    expect(entry).toContain('START_RECORDING');
    expect(entry).toContain('stale');
    expect(entry).not.toContain('783421');
  });

  it('logs every scan transfer with its size and time, so the upload rate can be read', async () => {
    const { diagnostics, api, sent } = await boot(async () => ({ ok: true, status: 200, text: async () => '{"ok":true}' }));
    await api.saveSessionOccupancyArtifact('OBJ_0001', 'S1', new Uint8Array(141000));
    await diagnostics.clientDiagnostics.flush();
    const line = sent.join('').split('\n').find((entry) => entry.includes('API_TRANSFER'));
    expect(line).toBeDefined();
    expect(line!).toContain('"bytes":141000');
    expect(line!).toContain('scan=save');
  });
});
