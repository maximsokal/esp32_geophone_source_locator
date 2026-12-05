import { describe, expect, it, vi } from 'vitest';

const logged: Array<{ level: string; name: string; data: Record<string, unknown> }> = [];
vi.mock('../../src/data/clientDiagnostics', () => ({
  clientDiagnostics: {
    info: (name: string, data: Record<string, unknown>) => logged.push({ level: 'info', name, data }),
    warn: (name: string, data: Record<string, unknown>) => logged.push({ level: 'warn', name, data }),
    error: (name: string, data: Record<string, unknown>) => logged.push({ level: 'error', name, data }),
  },
}));

import { instrumentWorker, workerCounters } from '../../src/xr/workerTelemetry';

class FakeWorker extends EventTarget {
  terminated = false;
  terminate(): void { this.terminated = true; }
}

describe('issue #45 worker telemetry', () => {
  it('reports real error and messageerror events and keeps the production listeners', () => {
    const worker = new FakeWorker();
    const production = vi.fn();
    worker.addEventListener('error', production);
    instrumentWorker('depth-fusion', worker);
    const event = Object.assign(new Event('error'), { message: 'boom', filename: 'w.js', lineno: 7 });
    worker.dispatchEvent(event);
    worker.dispatchEvent(new Event('messageerror'));
    expect(production).toHaveBeenCalledOnce();
    expect(logged.find((r) => r.name === 'XR_WORKER_ERROR')?.data).toMatchObject({ worker: 'depth-fusion', message: 'boom', line: 7 });
    expect(logged.some((r) => r.name === 'XR_WORKER_MESSAGEERROR' && r.level === 'error')).toBe(true);
  });

  it('counts creation and termination once, even when terminate is called twice', () => {
    const before = workerCounters();
    const worker = new FakeWorker();
    instrumentWorker('tag-detector', worker);
    expect(workerCounters().live['tag-detector']).toBe((before.live['tag-detector'] ?? 0) + 1);
    worker.terminate();
    worker.terminate();
    expect(worker.terminated).toBe(true);
    expect(workerCounters().terminated).toBe(before.terminated + 1);
    expect(workerCounters().live['tag-detector']).toBe(before.live['tag-detector'] ?? 0);
  });
});
