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
  buildId: string,
): void {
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
