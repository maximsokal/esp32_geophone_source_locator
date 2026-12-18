export function readPreviousPageId(pageInstanceId: string): string | null {
  try {
    const prev = localStorage.getItem('geolocator.pageInstanceId');
    localStorage.setItem('geolocator.pageInstanceId', pageInstanceId);
    return prev;
  } catch {
    return null;
  }
}

export function sampleMemory(): Record<string, unknown> {
  const mem = (performance as unknown as { memory?: { usedJSHeapSize: number; totalJSHeapSize: number; jsHeapSizeLimit: number } }).memory;
  const deviceMemoryGb = (navigator as unknown as { deviceMemory?: number }).deviceMemory ?? null;
  return mem
    ? { measured: true, used: mem.usedJSHeapSize, total: mem.totalJSHeapSize, limit: mem.jsHeapSizeLimit, deviceMemoryGb }
    : { measured: false, deviceMemoryGb };
}

export function installCrashListeners(
  pageInstanceId: string,
  enqueue: (level: 'INFO' | 'WARN' | 'ERROR', message: string, details?: unknown) => void,
  flushWithBeacon: () => void,
  getLastOperation: () => unknown,
  safeString: (v: unknown) => string,
): void {
  const buildId = document.querySelector<HTMLMetaElement>('meta[name="geolocator-webui-build"]')?.content ?? 'unknown';
  const previousPageInstanceId = readPreviousPageId(pageInstanceId);
  const navEntry = performance.getEntriesByType?.('navigation')[0] as { type?: string } | undefined;
  enqueue('INFO', 'WEBUI_BOOT', {
    buildId,
    pageInstanceId,
    previousPageInstanceId,
    navigationType: navEntry?.type ?? null,
    wasDiscarded: (document as unknown as { wasDiscarded?: boolean }).wasDiscarded ?? false,
    href: window.location.href,
    userAgent: navigator.userAgent,
    secure: window.isSecureContext,
    memory: sampleMemory(),
  });

  window.addEventListener('error', (event) => {
    enqueue('ERROR', 'WINDOW_ERROR', {
      pageInstanceId,
      message: event.message,
      file: event.filename,
      line: event.lineno,
      column: event.colno,
      stack: event.error instanceof Error && event.error.stack ? event.error.stack.slice(0, 800) : null,
      lastOperation: getLastOperation(),
    });
  });
  window.addEventListener('unhandledrejection', (event) => {
    const r = event.reason;
    enqueue('ERROR', 'UNHANDLED_REJECTION', {
      pageInstanceId,
      message: safeString(r),
      stack: r instanceof Error && r.stack ? r.stack.slice(0, 800) : null,
      lastOperation: getLastOperation(),
    });
  });
  document.addEventListener?.('visibilitychange', () => {
    enqueue('INFO', 'VISIBILITY_CHANGE', { pageInstanceId, state: document.visibilityState, lastOperation: getLastOperation() });
    if (document.visibilityState === 'hidden') flushWithBeacon();
  });
  window.addEventListener('pagehide', (event) => {
    enqueue('INFO', 'PAGEHIDE', { pageInstanceId, persisted: event.persisted, lastOperation: getLastOperation() });
    flushWithBeacon();
  });
  window.addEventListener('pageshow', (event) => enqueue('INFO', 'PAGESHOW', { pageInstanceId, persisted: event.persisted }));
  document.addEventListener?.('freeze', () => {
    enqueue('WARN', 'PAGE_FREEZE', { pageInstanceId, lastOperation: getLastOperation() });
    flushWithBeacon();
  });
  document.addEventListener?.('resume', () => enqueue('INFO', 'PAGE_RESUME', { pageInstanceId }));
}

/** Reports (once) the crumbs left by earlier pages and removes them; the current page's own crumbs stay. Lazy: boot-time only. */
export function reportPreviousCrumbs(
  pageInstanceId: string,
  enqueue: (level: 'INFO' | 'WARN' | 'ERROR', message: string, details?: unknown) => void,
): void {
  let all: Array<{ p: string; t: number; w: number; n: string; d?: string }> = [];
  try {
    const parsed = JSON.parse(localStorage.getItem('geolocator.breadcrumbs') ?? '[]') as unknown;
    if (Array.isArray(parsed)) {
      // A damaged record must not prevent the remaining boot listeners from being installed.
      all = parsed.filter((entry) =>
        entry !== null && typeof entry === 'object' &&
        typeof entry.p === 'string' && typeof entry.n === 'string' &&
        Number.isFinite(entry.t) && Number.isFinite(entry.w) &&
        (entry.d === undefined || typeof entry.d === 'string'));
    }
  } catch { /* unreadable */ }
  const previous = all.filter((entry) => entry.p !== pageInstanceId);
  if (previous.length === 0) return;
  try { localStorage.setItem('geolocator.breadcrumbs', JSON.stringify(all.filter((entry) => entry.p === pageInstanceId))); } catch { /* ignore */ }
  const reported = previous.slice(-40);
  enqueue('WARN', 'PREVIOUS_PAGE_BREADCRUMBS', {
    previousPageInstanceId: previous[previous.length - 1].p, count: previous.length,
    last: previous[previous.length - 1].n, reported: reported.length,
  });
  /* one record per crumb: a single record of 40 crumbs is longer than a record may be, and its cut tail held the newest crumbs */
  for (const entry of reported) {
    enqueue('WARN', 'PREVIOUS_PAGE_CRUMB', `${entry.w}|${entry.t}|${entry.n}${entry.d === undefined ? '' : `|${entry.d.slice(0, 160)}`}`);
  }
}

/** Lazy: boot-time cache/service-worker cleanup, kept out of the initial static JS budget. */
export async function clearOriginCachesBestEffort(
  enqueue: (level: 'INFO' | 'WARN' | 'ERROR', message: string, details?: unknown) => void,
): Promise<void> {
  let cacheCount = 0;
  try {
    if ('caches' in window) {
      const keys = await caches.keys();
      cacheCount = keys.length;
      await Promise.all(keys.map((key) => caches.delete(key)));
    }
  }
  catch (error) {
    enqueue('WARN', 'CACHE_STORAGE_CLEAR_FAILED', error);
  }

  let workerCount = 0;
  try {
    if ('serviceWorker' in navigator) {
      const registrations = await navigator.serviceWorker.getRegistrations();
      workerCount = registrations.length;
      await Promise.all(registrations.map((registration) => registration.unregister()));
    }
  }
  catch (error) {
    enqueue('WARN', 'SERVICE_WORKER_CLEAR_FAILED', error);
  }
  enqueue('INFO', 'CACHE_CLEANUP', { cacheCount, workerCount });
}

/** Lazy: network-recovery and unload hooks, kept out of the initial static JS budget. */
export function installLifecycleListeners(
  enqueue: (level: 'INFO' | 'WARN' | 'ERROR', message: string, details?: unknown) => void,
  onOnline: () => void,
): void {
  window.addEventListener('online', () => {
    enqueue('INFO', 'BROWSER_ONLINE');
    onOnline();
  });
}

/** Lazy: periodic WEBUI_HEARTBEAT, kept out of the initial static JS budget. */
export function startHeartbeat(
  enqueue: (level: 'INFO' | 'WARN' | 'ERROR', message: string, details?: unknown) => void,
  intervalMs: number,
  snapshot: () => Record<string, unknown>,
): void {
  const timer = window.setInterval(() => {
    if (document.visibilityState !== 'visible') return;
    enqueue('INFO', 'WEBUI_HEARTBEAT', { ...snapshot(), visibility: document.visibilityState });
  }, intervalMs);
  window.addEventListener('beforeunload', () => window.clearInterval(timer), { once: true });
}
