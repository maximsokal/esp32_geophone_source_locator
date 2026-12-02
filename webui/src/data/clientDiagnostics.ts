import { deviceApiHasPendingRequest } from '../api/deviceApi';

type ClientLogLevel = 'INFO' | 'WARN' | 'ERROR';

interface ClientLogEntry {
  level: ClientLogLevel;
  timeMs: number;
  message: string;
  /** the lines of one record share it: they are kept or dropped together */
  record: number;
}

const ENDPOINT = '/api/client-log';
const FLUSH_INTERVAL_MS = 5000;
const ERROR_FLUSH_DELAY_MS = 250;
const HEARTBEAT_INTERVAL_MS = 30000;
const REQUEST_TIMEOUT_MS = 2500;
const MAX_RETRY_BACKOFF_MS = 60000;
/* While much is waiting: still one request at a time, only sooner. One batch per 5 s is about 700 bytes/s, less than a live scan writes. */
const BACKLOG_FLUSH_MS = 1500;
const MAX_BATCH_ENTRIES = 24;
const MAX_ENTRY_CHARS = 420;
/** a longer record is sent in parts ("NAME ~7.2/4~ ..."), joined again by scripts/phone-lab/client-log.mjs */
const MAX_RECORD_PARTS = 8;
/** bytes, not characters: the firmware refuses a body over 4096 bytes, and Cyrillic takes two bytes per character */
const MAX_BATCH_BYTES = 3600;
const MAX_QUEUED_ENTRIES = MAX_BATCH_ENTRIES * 10;

let installed = false;
let queue: ClientLogEntry[] = [];
let flushTimer: number | null = null;
let heartbeatTimer: number | null = null;
let flushing = false;
let deliveredBatches = 0;
let failedBatches = 0;
let consecutiveFailures = 0;
let nextAllowedFlushMs = 0;
let nextRecord = 1;
let droppedRecords = 0;
let reportedDroppedRecords = 0;

const pageInstanceId = (() => {
  try { return crypto.randomUUID(); } catch { return `${Date.now().toString(36)}-${Math.random().toString(36).slice(2, 8)}`; }
})();
const activeOperations = new Map<string, number>();
let lastOperation: { op: string; state: string; atMs: number; durationMs?: number } | null = null;

function dispatchOp(op: string, state: string, atMs: number, durationMs?: number): void {
  lastOperation = { op, state, atMs, durationMs };
  if (typeof window !== 'undefined' && typeof window.dispatchEvent === 'function' && typeof CustomEvent === 'function') {
    window.dispatchEvent(new CustomEvent('geolocator:operation', { detail: { op, state, atMs, durationMs, lastOperation, activeOps: [...activeOperations.keys()] } }));
  }
}

function safeString(value: unknown): string {
  if (value instanceof Error) return `${value.name}: ${value.message}`;
  if (typeof value === 'string') return value;
  try { return JSON.stringify(value); } catch { return String(value); }
}

function sanitize(value: string): string {
  return value.replace(/[\r\n\t]+/g, ' ').replace(/\s{2,}/g, ' ');
}

/** The line or lines of one record. A record too long even for all its parts says how much of it is missing. */
function linesOf(name: string, text: string, record: number): string[] {
  if (text.length <= MAX_ENTRY_CHARS) return [text];
  const named = text.startsWith(`${name} | `);
  const label = (named ? name : 'LONG_RECORD').slice(0, 60).replace(/ /g, '_');
  const room = MAX_ENTRY_CHARS - `${label} ~${record}.${MAX_RECORD_PARTS}/${MAX_RECORD_PARTS}~ `.length;
  let whole = named ? `${label} | ${text.slice(name.length + 3)}` : `${label} | ${text}`;
  if (whole.length > room * MAX_RECORD_PARTS) {
    const keep = room * MAX_RECORD_PARTS - 40;
    whole = `${whole.slice(0, keep)}...[cut ${whole.length - keep} chars]`;
  }
  const total = Math.ceil(whole.length / room);
  return Array.from({ length: total }, (_, index) => `${label} ~${record}.${index + 1}/${total}~ ${whole.slice(index * room, (index + 1) * room)}`);
}

/** Keeps the queue within its bound by dropping whole records, and counts them. `from`: which end gives way. */
function trimQueue(from: 'oldest' | 'newest'): void {
  while (queue.length > MAX_QUEUED_ENTRIES) {
    const record = queue[from === 'oldest' ? 0 : queue.length - 1].record;
    queue = queue.filter((entry) => entry.record !== record);
    droppedRecords += 1;
  }
}

function buildId(): string {
  return document.querySelector<HTMLMetaElement>('meta[name="geolocator-webui-build"]')?.content ?? 'unknown';
}

function retryBackoffMs(): number {
  if (consecutiveFailures <= 0) return 0;
  return Math.min(MAX_RETRY_BACKOFF_MS, 5000 * (2 ** Math.min(consecutiveFailures - 1, 4)));
}

function enqueue(level: ClientLogLevel, message: string, details?: unknown): void {
  const suffix = details === undefined ? '' : ` | ${safeString(details)}`;
  const record = nextRecord++;
  const timeMs = Math.round(performance.now());
  for (const line of linesOf(message, sanitize(`${message}${suffix}`), record)) queue.push({ level, timeMs, message: line, record });
  trimQueue('oldest');
  scheduleFlush(level === 'ERROR' ? ERROR_FLUSH_DELAY_MS : FLUSH_INTERVAL_MS);
}

function scheduleFlush(delayMs: number): void {
  /* XR/domain modules also use diagnostics in Node-based unit tests. */
  if (typeof window === 'undefined') return;
  if (flushTimer !== null) return;
  const backoffRemaining = Math.max(0, nextAllowedFlushMs - performance.now());
  const delay = Math.max(delayMs, backoffRemaining);
  flushTimer = window.setTimeout(() => {
    flushTimer = null;
    void flush();
  }, delay);
}

const utf8 = new TextEncoder();

function takeBatch(): { entries: ClientLogEntry[]; body: string; dropNotice: number } {
  const entries: ClientLogEntry[] = [];
  let body = '';
  let bytes = 0;
  let lines = 0;
  const add = (line: string): boolean => {
    const size = utf8.encode(line).length;
    if (lines >= MAX_BATCH_ENTRIES || (lines > 0 && bytes + size > MAX_BATCH_BYTES)) return false;
    body += line;
    bytes += size;
    lines += 1;
    return true;
  };
  /* a log with holes says so: how many whole records were dropped since the last notice that was delivered */
  const dropNotice = droppedRecords;
  if (dropNotice > reportedDroppedRecords) {
    add(`WARN|${Math.round(performance.now())}|CLIENT_LOG_DROPPED | {"messages":${dropNotice - reportedDroppedRecords},"total":${dropNotice}}\n`);
  }
  for (const entry of queue) {
    if (!add(`${entry.level}|${entry.timeMs}|${entry.message}\n`)) break;
    entries.push(entry);
  }
  if (entries.length > 0) queue.splice(0, entries.length);
  return { entries, body, dropNotice };
}

function restoreBatch(entries: ClientLogEntry[]): void {
  if (entries.length === 0) return;
  queue = [...entries, ...queue];
  trimQueue('newest');
}

async function flush(): Promise<void> {
  /*
   * XR/domain modules call diagnostics from Node-based unit tests. In that
   * environment there is deliberately no browser origin to POST to. Treat an
   * explicit flush exactly like scheduleFlush(): a no-op until a real browser
   * runtime exists. This guard must happen before taking a batch so test-only
   * calls cannot consume or mutate the browser delivery queue.
   */
  if (typeof window === 'undefined') return;

  if (flushing || queue.length === 0) return;
  if (performance.now() < nextAllowedFlushMs) {
    scheduleFlush(0);
    return;
  }

  /*
   * Diagnostics are best-effort and must never compete with a control/status
   * transaction. The ESP HTTPS server is intentionally low-concurrency and a
   * FATFS mutation can occupy its handler for seconds.
   */
  if (deviceApiHasPendingRequest()) {
    scheduleFlush(1000);
    return;
  }

  const batch = takeBatch();
  if (batch.entries.length === 0 || batch.body.length === 0) return;

  const controller = new AbortController();
  const timeout = window.setTimeout(() => controller.abort(), REQUEST_TIMEOUT_MS);
  flushing = true;
  try {
    const response = await fetch(ENDPOINT, {
      method: 'POST',
      headers: { 'Content-Type': 'text/plain; charset=utf-8' },
      cache: 'no-store',
      credentials: 'same-origin',
      keepalive: true,
      signal: controller.signal,
      body: batch.body,
    });
    if (!response.ok) throw new Error(`client log HTTP ${response.status}`);
    reportedDroppedRecords = batch.dropNotice;
    deliveredBatches += 1;
    consecutiveFailures = 0;
    nextAllowedFlushMs = 0;
  }
  catch {
    failedBatches += 1;
    consecutiveFailures += 1;
    nextAllowedFlushMs = performance.now() + retryBackoffMs();
    restoreBatch(batch.entries);
  }
  finally {
    window.clearTimeout(timeout);
    flushing = false;
    if (queue.length > 0) scheduleFlush(consecutiveFailures > 0 ? retryBackoffMs() : queue.length >= MAX_BATCH_ENTRIES / 2 ? BACKLOG_FLUSH_MS : FLUSH_INTERVAL_MS);
  }
}

function flushWithBeacon(): void {
  if (queue.length === 0 || typeof navigator.sendBeacon !== 'function') return;
  const batch = takeBatch();
  if (batch.entries.length === 0 || batch.body.length === 0) return;
  const payload = new Blob([batch.body], { type: 'text/plain; charset=utf-8' });
  if (navigator.sendBeacon(ENDPOINT, payload)) reportedDroppedRecords = batch.dropNotice;
  else restoreBatch(batch.entries);
}

async function clearOriginCachesBestEffort(): Promise<void> {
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

export const clientDiagnostics = {
  info(message: string, details?: unknown): void { enqueue('INFO', message, details); },
  warn(message: string, details?: unknown): void { enqueue('WARN', message, details); },
  error(message: string, details?: unknown): void { enqueue('ERROR', message, details); },
  pageInstanceId(): string { return pageInstanceId; },
  beginOperation(op: string, details?: unknown): void {
    const atMs = Math.round(performance.now());
    activeOperations.set(op, atMs);
    dispatchOp(op, 'START', atMs);
    enqueue('INFO', 'OP_START', { op, pageInstanceId, ...(details && typeof details === 'object' ? details : details !== undefined ? { detail: details } : {}) });
  },
  endOperation(op: string, state: 'COMPLETE' | 'FAILED' | 'CANCELLED', details?: unknown): void {
    const atMs = Math.round(performance.now());
    const started = activeOperations.get(op);
    activeOperations.delete(op);
    const durationMs = started === undefined ? undefined : Math.max(0, atMs - started);
    dispatchOp(op, state, atMs, durationMs);
    enqueue(state === 'FAILED' ? 'ERROR' : 'INFO', `OP_${state}`, {
      op, pageInstanceId, durationMs,
      ...(details && typeof details === 'object' ? details : details !== undefined ? { detail: details } : {}),
    });
  },
  flush,
};

export function installClientDiagnostics(): void {
  if (installed) return;
  installed = true;

  const nativeWarn = console.warn.bind(console);
  const nativeError = console.error.bind(console);
  console.warn = (...args: unknown[]): void => {
    enqueue('WARN', 'CONSOLE_WARN', args.map(safeString).join(' '));
    nativeWarn(...args);
  };
  console.error = (...args: unknown[]): void => {
    enqueue('ERROR', 'CONSOLE_ERROR', args.map(safeString).join(' '));
    nativeError(...args);
  };

  window.addEventListener('online', () => {
    enqueue('INFO', 'BROWSER_ONLINE');
    nextAllowedFlushMs = 0;
    void flush();
  });

  void import('./clientDiagnosticsCrash').then((m) => {
    m.installCrashListeners(pageInstanceId, enqueue, flushWithBeacon, () => lastOperation, safeString, buildId());
  });

  /*
   * Diagnostics are secondary to the control plane. Do not open a competing
   * HTTPS POST during the page's initial status/assets burst. Failed delivery
   * backs off exponentially instead of retrying every 1.5 s forever.
   */
  void clearOriginCachesBestEffort();

  heartbeatTimer = window.setInterval(() => {
    if (document.visibilityState !== 'visible') return;
    enqueue('INFO', 'WEBUI_HEARTBEAT', {
      pageInstanceId,
      visibility: document.visibilityState,
      deliveredBatches,
      failedBatches,
      queued: queue.length,
      droppedRecords,
      consecutiveFailures,
      lastOperation,
      activeOps: [...activeOperations.keys()],
    });
  }, HEARTBEAT_INTERVAL_MS);

  window.addEventListener('beforeunload', () => {
    if (heartbeatTimer !== null) window.clearInterval(heartbeatTimer);
    heartbeatTimer = null;
  }, { once: true });
}
