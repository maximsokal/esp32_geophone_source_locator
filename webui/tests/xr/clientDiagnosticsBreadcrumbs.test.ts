import { describe, expect, it, vi } from 'vitest';

/* Issue #45: the page that died after XR_SESSION_ENDED delivered nothing. A crumb is stored synchronously, so the NEXT page can report it. */
describe('breadcrumbs survive a vanished page', () => {
  const beacons: Blob[] = [];

  async function boot(store: Map<string, string>, sent: string[]) {
    vi.resetModules();
    Object.defineProperty(globalThis, 'window', { configurable: true, value: {
      isSecureContext: true, location: { href: 'https://127.0.0.1:4179/' }, addEventListener: () => undefined,
      setTimeout: globalThis.setTimeout.bind(globalThis), clearTimeout: globalThis.clearTimeout.bind(globalThis), setInterval: () => 1, clearInterval: () => undefined,
    } });
    Object.defineProperty(globalThis, 'document', { configurable: true, value: { visibilityState: 'visible', querySelector: () => null, addEventListener: () => undefined } });
    Object.defineProperty(globalThis, 'navigator', { configurable: true, value: { userAgent: 'UA', sendBeacon: (_u: string, blob: Blob) => { beacons.push(blob); return true; } } });
    Object.defineProperty(globalThis, 'localStorage', { configurable: true, value: {
      getItem: (k: string) => store.get(k) ?? null, setItem: (k: string, v: string) => { store.set(k, v); }, removeItem: (k: string) => { store.delete(k); },
    } });
    Object.defineProperty(globalThis, 'fetch', { configurable: true, value: async (_u: string, init?: { body?: string }) => { if (init?.body) sent.push(init.body); return { ok: true, status: 204 }; } });
    return import('../../src/data/clientDiagnostics');
  }

  it('writes the crumb to storage before returning, and the next page reports it', async () => {
    const store = new Map<string, string>();
    const first = await boot(store, []);
    first.installClientDiagnostics();
    first.clientDiagnostics.crumb('XR_CLEANUP_RESOURCE', { resource: 'coverage_renderer', phase: 'start' });
    const stored = JSON.parse(store.get('geolocator.breadcrumbs')!) as Array<{ n: string; d: string }>;
    expect(stored.at(-1)!.n).toBe('XR_CLEANUP_RESOURCE');
    expect(stored.at(-1)!.d).toContain('coverage_renderer');
    // the page dies here: no 'done' crumb, no flush

    const sent: string[] = [];
    const second = await boot(store, sent);
    second.installClientDiagnostics();
    // the previous-page report is a lazily loaded boot step: wait for it, then flush
    await vi.waitFor(() => expect(store.get('geolocator.breadcrumbs') ?? '[]').toBe('[]'));
    await second.clientDiagnostics.flush();
    const body = sent.join('\n');
    expect(body).toContain('PREVIOUS_PAGE_BREADCRUMBS');
    expect(body).toContain('coverage_renderer');
    expect(body).toContain('"last":"XR_CLEANUP_RESOURCE"');
    expect(JSON.parse(store.get('geolocator.breadcrumbs') ?? '[]')).toEqual([]);   // reported once
  });

  it('pushes the queue with a beacon immediately', async () => {
    const sent: string[] = [];
    const mod = await boot(new Map(), sent);
    mod.installClientDiagnostics();
    mod.clientDiagnostics.crumb('APP_HANDLE_SCAN_READY', { step: 'enter' });
    expect(beacons.length).toBeGreaterThan(0);
    const text = (await Promise.all(beacons.map((blob) => blob.text()))).join('\n');
    expect(text).toContain('APP_HANDLE_SCAN_READY');
  });
});
