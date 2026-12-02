import { EventEmitter } from 'node:events';
import { mkdtempSync, readFileSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { Readable } from 'node:stream';
import { afterEach, describe, expect, it } from 'vitest';

import { createPhoneLab } from '../../scripts/phone-lab/plugin.mjs';

function makePostRequest(pathname: string, payload: unknown) {
  const body = Buffer.from(JSON.stringify(payload), 'utf8');
  const req = Readable.from([body]) as Readable & { method: string; url: string; socket: { remoteAddress: string } };
  req.method = 'POST';
  req.url = pathname;
  req.socket = { remoteAddress: '127.0.0.1' };
  let status = 0;
  let rawBody = '';
  const res = Object.assign(new EventEmitter(), {
    writeHead(code: number) { status = code; },
    end(chunk?: string | Buffer) {
      if (chunk !== undefined) rawBody += chunk.toString();
      res.emit('finish');
    },
  });
  return { req, res, result: () => ({ status, body: rawBody ? JSON.parse(rawBody) : null }) };
}

describe('P0.4 — real Phone Lab telemetry server heartbeat & boot correlation', () => {
  const dirs: string[] = [];
  afterEach(() => {
    while (dirs.length > 0) rmSync(dirs.pop()!, { recursive: true, force: true });
  });

  it('CRASH-LOG-03: persists HEARTBEAT to heartbeats.json and correlates unfinished op on next DEVICE_INFO boot', async () => {
    const dir = mkdtempSync(join(tmpdir(), 'phone-lab-telemetry-'));
    dirs.push(dir);
    const lab = createPhoneLab({
      runDir: join(dir, 'run'),
      runId: '2026-12-02_test',
      storeDir: join(dir, 'store'),
      loadModule: async () => ({}),
    });

    // Session 1 sends HEARTBEAT during an unfinished heavy operation, then disappears without PAGEHIDE
    const hb = makePostRequest('/lab/events', {
      events: [
        { type: 'HEARTBEAT', session: 'tab1', seq: 4, data: { visibility: 'visible', lastOperation: { opId: 'tsdf_reconstruct#1', op: 'tsdf_reconstruct', state: 'START' }, activeOperations: ['tsdf_reconstruct#1'] } },
      ],
    });
    await new Promise<void>((resolve) => {
      hb.res.once('finish', resolve);
      void lab.middleware(hb.req as never, hb.res as never, () => resolve());
    });
    expect(hb.result().status).toBe(200);

    const heartbeatsJson = JSON.parse(readFileSync(join(dir, 'run', 'heartbeats.json'), 'utf8')) as Record<string, { lastEvent: string; data: { lastOperation: { opId: string } } }>;
    expect(heartbeatsJson['tab1']?.lastEvent).toBe('HEARTBEAT');
    expect(heartbeatsJson['tab1']?.data.lastOperation.opId).toBe('tsdf_reconstruct#1');

    // Session 2 boots and reports previousSessionId: 'tab1' -> server logs BOOT_CORRELATION with last unfinished op
    const boot = makePostRequest('/lab/events', {
      events: [
        { type: 'DEVICE_INFO', session: 'tab2', seq: 0, data: { previousSessionId: 'tab1' } },
      ],
    });
    await new Promise<void>((resolve) => {
      boot.res.once('finish', resolve);
      void lab.middleware(boot.req as never, boot.res as never, () => resolve());
    });
    expect(boot.result().status).toBe(200);

    const eventsLines = readFileSync(join(dir, 'run', 'events.jsonl'), 'utf8')
      .trim()
      .split('\n')
      .map((line) => JSON.parse(line) as { type: string; data: { previousSessionId?: string; previousHeartbeat?: { data: { lastOperation: { opId: string } } } } });
    const corr = eventsLines.find((e) => e.type === 'BOOT_CORRELATION');
    expect(corr).toBeDefined();
    expect(corr?.data.previousSessionId).toBe('tab1');
    expect(corr?.data.previousHeartbeat?.data.lastOperation.opId).toBe('tsdf_reconstruct#1');
  });
});
