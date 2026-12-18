import { describe, expect, it, vi } from 'vitest';

/* Issue #45: the page that died after XR_SESSION_ENDED delivered nothing. A crumb is stored synchronously, so the NEXT page can report it. */
describe('breadcrumbs survive a vanished page', () => {
  const beacons: Blob[] = [];

  it('reports valid previous steps around corrupt entries and preserves this page', async () => {
    const key = 'geolocator.breadcrumbs';
    const row = { p: 'old', t: 2, w: 1, n: 'FIRST' };
    const current = { ...row, p: 'current' };
    const store = new Map([[key, JSON.stringify([
      row, null, { ...row, d: null }, { ...row, d: 123 }, {}, current, { ...row, n: 'LAST', d: 'ok' },
    ])]]);
    await boot(store, []);
    const { reportPreviousCrumbs } = await import('../../src/data/clientDiagnosticsCrash');
    const events: unknown[] = [];
    reportPreviousCrumbs('current', (_, event, details) => {
      if (event === 'PREVIOUS_PAGE_CRUMB') events.push(details);
    });
    expect(events).toEqual(['1|2|FIRST', '1|2|LAST|ok']);
    expect(JSON.parse(store.get(key)!)).toEqual([current]);
  });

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

  /* Field log 2026-12-17: 80 crumbs of the scan page that vanished arrived as one record cut to 8 parts, so only its OLDEST crumbs came through
   * (the handoff at 203553 ms) and every crumb after them, the ones that name the last steps, was cut. */
  it('delivers the newest crumbs of a long previous page, not only its oldest', async () => {
    const store = new Map<string, string>();
    const crumbs = Array.from({ length: 80 }, (_, index) => ({
      p: 'vanished-page', t: 200000 + index, w: 1797543193527 + index, n: index === 79 ? 'SCAN_VIEWPORT_UNMOUNTED' : `STEP_${index}`,
      d: JSON.stringify({ index, pad: 'x'.repeat(300) }),
    }));
    store.set('geolocator.breadcrumbs', JSON.stringify(crumbs));
    const sent: string[] = [];
    const mod = await boot(store, sent);
    mod.installClientDiagnostics();
    await vi.waitFor(() => expect(store.get('geolocator.breadcrumbs') ?? '[]').toBe('[]'));
    for (let round = 0; round < 10; round += 1) await mod.clientDiagnostics.flush();
    const body = sent.join('\n') + (await Promise.all(beacons.splice(0).map((blob) => blob.text()))).join('\n');
    expect(body).toContain('"last":"SCAN_VIEWPORT_UNMOUNTED"');
    expect(body).toContain('|200079|SCAN_VIEWPORT_UNMOUNTED');
    expect(body).toContain('|200050|STEP_50');
    expect(body).not.toContain('[cut ');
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
