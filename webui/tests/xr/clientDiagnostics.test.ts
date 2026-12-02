import { describe, expect, it, vi } from 'vitest';

describe('P0.4 — Chrome crash diagnostics & bounded telemetry', () => {
  it('CRASH-LOG-01 & 04: captures uncaught errors, rejections, operation boundaries, and bounds queue size', async () => {
    vi.resetModules();
    const listeners = new Map<string, Array<(ev: unknown) => void>>();
    const docListeners = new Map<string, Array<(ev: unknown) => void>>();
    const sentBodies: string[] = [];

    Object.defineProperty(globalThis, 'window', {
      configurable: true,
      value: {
        isSecureContext: true,
        location: { href: 'https://127.0.0.1:4179/' },
        addEventListener: (type: string, cb: (ev: unknown) => void) => {
          const list = listeners.get(type) ?? [];
          list.push(cb);
          listeners.set(type, list);
        },
        setTimeout: globalThis.setTimeout.bind(globalThis),
        clearTimeout: globalThis.clearTimeout.bind(globalThis),
        setInterval: () => 1,
        clearInterval: () => undefined,
      },
    });
    Object.defineProperty(globalThis, 'document', {
      configurable: true,
      value: {
        visibilityState: 'visible',
        wasDiscarded: false,
        querySelector: () => null,
        addEventListener: (type: string, cb: (ev: unknown) => void) => {
          const list = docListeners.get(type) ?? [];
          list.push(cb);
          docListeners.set(type, list);
        },
      },
    });
    Object.defineProperty(globalThis, 'navigator', {
      configurable: true,
      value: {
        userAgent: 'Vitest-UA',
        deviceMemory: 8,
        sendBeacon: (_url: string, blob: { text?: () => Promise<string> }) => {
          sentBodies.push(String(blob));
          return true;
        },
      },
    });
    Object.defineProperty(globalThis, 'fetch', {
      configurable: true,
      value: async (_url: string, init?: { body?: string }) => {
        if (init?.body) sentBodies.push(init.body);
        return { ok: true, status: 204 };
      },
    });

    const { clientDiagnostics, installClientDiagnostics } = await import('../../src/data/clientDiagnostics');
    installClientDiagnostics();
    await new Promise((r) => setTimeout(r, 20));

    expect(clientDiagnostics.pageInstanceId()).toMatch(/^[a-z0-9-]+$/i);

    clientDiagnostics.beginOperation('xr_checkpoint_write', { intent: 'continue' });
    for (const cb of listeners.get('error') ?? []) {
      cb({ message: 'BoomError', filename: 'app.js', lineno: 42, colno: 7, error: new Error('BoomError') });
    }
    for (const cb of listeners.get('unhandledrejection') ?? []) {
      cb({ reason: new Error('RejectedPromise') });
    }
    clientDiagnostics.endOperation('xr_checkpoint_write', 'FAILED', { reason: 'boom' });

    await clientDiagnostics.flush();
    const combined = sentBodies.join('\n');
    expect(combined).toContain('WEBUI_BOOT');
    expect(combined).toContain('OP_START');
    expect(combined).toContain('WINDOW_ERROR');
    expect(combined).toContain('BoomError');
    expect(combined).toContain('UNHANDLED_REJECTION');
    expect(combined).toContain('RejectedPromise');
    expect(combined).toContain('OP_FAILED');

    // Defect #4: every operation emits at most ONE terminal event (e.g. CANCELLED after COMPLETE is ignored)
    sentBodies.length = 0;
    const opId = clientDiagnostics.beginOperation('tsdf_reconstruct', { scan: 'scan-1' });
    clientDiagnostics.endOperation(opId, 'COMPLETE', { triangles: 120 });
    clientDiagnostics.endOperation(opId, 'CANCELLED', { reason: 'unmount' });
    clientDiagnostics.error('WEBGL_CONTEXT_LOST', { surface: 'tsdf' });
    clientDiagnostics.error('WORKER_ERROR', { worker: 'tsdf' });
    await clientDiagnostics.flush();
    const opLog = sentBodies.join('\n');
    expect(opLog).toContain('OP_COMPLETE');
    expect(opLog).not.toContain('OP_CANCELLED');
    expect(opLog).toContain('WEBGL_CONTEXT_LOST');
    expect(opLog).toContain('WORKER_ERROR');

    // CRASH-LOG-04: sustained high-volume logging stays bounded and reports dropped records
    sentBodies.length = 0;
    for (let i = 0; i < 400; i += 1) {
      clientDiagnostics.info(`BURST_${i}`, { index: i });
    }
    await clientDiagnostics.flush();
    expect(sentBodies.join('\n')).toContain('CLIENT_LOG_DROPPED');
  });
});
