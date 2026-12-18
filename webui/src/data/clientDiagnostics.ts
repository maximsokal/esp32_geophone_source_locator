import { deviceApiHasPendingRequest, setDeviceApiOutcomeObserver, type DeviceApiOutcome } from '../api/deviceApi';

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
let flushDue = 0;
let nextCrumbBeacon = 0;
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
let nextOpSeq = 1;
let lastOperation: { opId: string; op: string; state: string; atMs: number; durationMs?: number } | null = null;

const nowMs = (): number => Math.round(performance.now());

function opEvent(opId: string, state: string, durationMs?: number, details?: unknown): void {
  const atMs = nowMs();
  const op = opId.split('#')[0];
  lastOperation = { opId, op, state, atMs, durationMs };
  if (typeof window !== 'undefined') window.dispatchEvent?.(new CustomEvent('geolocator:operation', { detail: { opId, op, state, durationMs, lastOperation, activeOps: [...activeOperations.keys()] } }));
  enqueue(state === 'FAILED' ? 'ERROR' : 'INFO', `OP_${state}`, Object.assign({ opId, op, pageInstanceId, durationMs }, details && typeof details === 'object' ? details : undefined));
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
    // Preserve errors and warnings (especially failed saves) over high-rate frame samples.
    const ordered = from === 'oldest' ? queue : [...queue].reverse();
    const record = (ordered.find(entry => entry.level === 'INFO') ??
      ordered.find(entry => entry.level === 'WARN') ?? ordered[0]).record;
    queue = queue.filter((entry) => entry.record !== record);
    droppedRecords += 1;
  }
}

function retryBackoffMs(): number {
  if (consecutiveFailures <= 0) return 0;
  return Math.min(MAX_RETRY_BACKOFF_MS, 5000 * (2 ** Math.min(consecutiveFailures - 1, 4)));
}

function enqueue(level: ClientLogLevel, message: string, details?: unknown): void {
  const suffix = details === undefined ? '' : ` | ${safeString(details)}`;
  const record = nextRecord++;
  const timeMs = nowMs();
  for (const line of linesOf(message, sanitize(`${message}${suffix}`), record)) queue.push({ level, timeMs, message: line, record });
  trimQueue('oldest');
  /* Lifecycle boundaries that precede a possible renderer loss are delivered at once, not at the next periodic flush (issue #45). */
  scheduleFlush(level === 'ERROR' || CRITICAL_EVENT.test(message) ? ERROR_FLUSH_DELAY_MS : FLUSH_INTERVAL_MS);
}

const CRITICAL_EVENT = /^(XR_FINISH_|XR_FINAL_|XR_END_|XR_CLEANUP_|XR_RESULT_HANDOFF_|XR_TAG_FINALIZATION_|SCAN_CHECKPOINT_WRITE_|XR_WORKER_|XR_WEBGL_|OP_(START|FAILED))/;

function scheduleFlush(delayMs: number): void {
  /* XR/domain modules also use diagnostics in Node-based unit tests. */
  if (typeof window === 'undefined') return;
  const now = performance.now();
  const backoffRemaining = Math.max(0, nextAllowedFlushMs - now);
  const delay = Math.max(delayMs, backoffRemaining);
  if (flushTimer !== null) {
    if (now + delay >= flushDue) return;
    window.clearTimeout(flushTimer);
  }
  flushDue = now + delay;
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
    add(`WARN|${nowMs()}|CLIENT_LOG_DROPPED | {"messages":${dropNotice - reportedDroppedRecords},"total":${dropNotice}}\n`);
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

/*
 * Breadcrumbs: network logs cannot outlive a renderer that dies inside a synchronous stretch of code (issue #45: nothing after XR_SESSION_ENDED
 * ever arrived). A crumb is written to localStorage SYNCHRONOUSLY before the next step runs, and the queue is pushed with a beacon at once.
 * The next page that boots reports the crumbs of the page that vanished, so the last crumb names the step that was running.
 */
export const CRUMB_KEY = 'geolocator.breadcrumbs';
export interface Crumb { p: string; t: number; w: number; n: string; d?: string }

export function readCrumbs(): Crumb[] {
  try {
    const parsed = JSON.parse(localStorage.getItem(CRUMB_KEY) ?? '[]') as unknown;
    return Array.isArray(parsed) ? parsed as Crumb[] : [];
  } catch { return []; }
}

function crumb(name: string, details?: unknown): void {
  const entry: Crumb = { p: pageInstanceId, t: nowMs(), w: Date.now(), n: name,
    ...(details === undefined ? {} : { d: safeString(details).slice(0, 400) }) };
  try { localStorage.setItem(CRUMB_KEY, JSON.stringify([...readCrumbs(), entry].slice(-80))); } catch { /* storage full or blocked: the network log still has it */ }
  enqueue('INFO', name, details);
  // A single teardown emits dozens of synchronous crumbs. One immediate beacon is
  // enough: keep the rest in the acknowledged queue and the synchronous journal.
  const now = performance.now();
  if (!flushing && !deviceApiHasPendingRequest() && now >= nextAllowedFlushMs && now >= nextCrumbBeacon) {
    nextCrumbBeacon = now + BACKLOG_FLUSH_MS;
    flushWithBeacon();
  }
}

function flushWithBeacon(): void {
  if (queue.length === 0 || typeof navigator === 'undefined' || typeof navigator.sendBeacon !== 'function') return;
  const batch = takeBatch();
  if (batch.entries.length === 0 || batch.body.length === 0) return;
  const payload = new Blob([batch.body], { type: 'text/plain; charset=utf-8' });
  try {
    if (navigator.sendBeacon(ENDPOINT, payload)) {
      reportedDroppedRecords = batch.dropNotice;
      return;
    }
  } catch { /* browser refused the beacon; retry through the ordinary POST queue */ }
  restoreBatch(batch.entries);
}

export const clientDiagnostics = {
  info(message: string, details?: unknown): void { enqueue('INFO', message, details); },
  warn(message: string, details?: unknown): void { enqueue('WARN', message, details); },
  error(message: string, details?: unknown): void { enqueue('ERROR', message, details); },
  pageInstanceId(): string { return pageInstanceId; },
  crumb,
  beginOperation(op: string, details?: unknown): string {
    const opId = `${op}#${nextOpSeq++}`;
    activeOperations.set(opId, nowMs());
    opEvent(opId, 'START', undefined, details);
    return opId;
  },
  endOperation(opOrId: string, state: 'COMPLETE' | 'FAILED' | 'CANCELLED', details?: unknown): void {
    const opId = activeOperations.has(opOrId)
      ? opOrId
      : [...activeOperations.keys()].reverse().find((k) => k.startsWith(`${opOrId}#`));
    if (opId === undefined) return;
    const started = activeOperations.get(opId)!;
    activeOperations.delete(opId);
    opEvent(opId, state, Math.max(0, nowMs() - started), details);
  },
  flush,
};

/* A request this slow is worth a line even when it succeeded. */
const API_SLOW_MS = 3000;
/* While the link is down every poll fails: one line per request kind per interval, and the next line says how many were left out. */
const API_LOG_INTERVAL_MS = 10000;
const apiLogWindows = new Map<string, { atMs: number; suppressed: number }>();

function reportApiOutcome(outcome: DeviceApiOutcome): void {
  if (outcome.outcome === 'cancelled') return;
  if (outcome.command) enqueue('INFO', 'WORKFLOW_COMMAND', outcome);
  const total = outcome.durationMs + outcome.waitMs;
  const name = outcome.outcome !== 'ok' ? 'API_FAILED' : outcome.bytes !== undefined ? 'API_TRANSFER' : total >= API_SLOW_MS ? 'API_SLOW' : null;
  if (name === null) return;
  if (name !== 'API_TRANSFER') {
    const key = `${name} ${outcome.request}`;
    const now = performance.now();
    const slot = apiLogWindows.get(key);
    if (slot !== undefined && now - slot.atMs < API_LOG_INTERVAL_MS) { slot.suppressed += 1; return; }
    apiLogWindows.set(key, { atMs: now, suppressed: 0 });
    if (slot !== undefined && slot.suppressed > 0) Object.assign(outcome, { suppressed: slot.suppressed });
  }
  const details = outcome.bytes !== undefined && outcome.durationMs > 0
    ? { ...outcome, kBps: Math.round(outcome.bytes / outcome.durationMs) }
    : outcome;
  enqueue(name === 'API_TRANSFER' ? 'INFO' : 'WARN', name, details);
}

export function installClientDiagnostics(): void {
  if (installed) return;
  installed = true;
  setDeviceApiOutcomeObserver(reportApiOutcome);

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

  void import('./clientDiagnosticsCrash').then((m) => {
    m.reportPreviousCrumbs(pageInstanceId, enqueue);
    void m.clearOriginCachesBestEffort(enqueue);
    m.startHeartbeat(enqueue, HEARTBEAT_INTERVAL_MS, () => ({
      pageInstanceId, deliveredBatches, failedBatches, queued: queue.length, droppedRecords, consecutiveFailures, lastOperation,
      activeOps: [...activeOperations.keys()],
    }));
    m.installLifecycleListeners(enqueue, () => { nextAllowedFlushMs = 0; void flush(); });
    m.installCrashListeners(pageInstanceId, enqueue, flushWithBeacon, () => lastOperation, safeString);
  });
}
