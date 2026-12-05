import { clientDiagnostics } from '../data/clientDiagnostics';
import { workerCounters } from './workerTelemetry';

/*
 * Issue #45 P0.4: bounded resource telemetry. MEASURED values come from the browser; ESTIMATED ones are labelled as such and never mixed in.
 * One record per interval plus long-task / event-loop-stall records; nothing per frame.
 */
export interface ResourceEstimate { name: string; bytes: number }

const typedArrayLedger = new Map<string, number>();
const glLedger = { textures: 0, buffers: 0, pbos: 0, contextsLive: 0, contextsLost: 0, contextsReleased: 0 };

/** Resource owners register what they hold (live typed-array bytes by owner; GL object counts). */
export function ledgerTypedArray(owner: string, bytes: number): void { if (bytes <= 0) typedArrayLedger.delete(owner); else typedArrayLedger.set(owner, bytes); }
export function ledgerGl(kind: keyof typeof glLedger, delta: number): void { glLedger[kind] = Math.max(0, glLedger[kind] + delta); }

interface PerfMemory { usedJSHeapSize: number; totalJSHeapSize: number; jsHeapSizeLimit: number }

export function startResourceSampler(context: () => Record<string, unknown>, intervalMs = 5000): () => void {
  if (typeof window === 'undefined') return () => undefined;
  let longTasks = 0;
  let longTaskMaxMs = 0;
  let observer: PerformanceObserver | null = null;
  try {
    observer = new PerformanceObserver((list) => {
      for (const entry of list.getEntries()) {
        longTasks += 1;
        longTaskMaxMs = Math.max(longTaskMaxMs, entry.duration);
        if (entry.duration >= 250) clientDiagnostics.warn('XR_LONG_TASK', { durationMs: Math.round(entry.duration), startMs: Math.round(entry.startTime), ...context() });
      }
    });
    observer.observe({ entryTypes: ['longtask'] });
  } catch { observer = null; /* longtask unsupported: the stall detector below still runs */ }
  let expected = performance.now() + intervalMs;
  let maxLagMs = 0;
  const timer = window.setInterval(() => {
    const now = performance.now();
    const lag = Math.max(0, now - expected);
    maxLagMs = Math.max(maxLagMs, lag);
    expected = now + intervalMs;
    const memory = (performance as unknown as { memory?: PerfMemory }).memory;
    clientDiagnostics.info('XR_RESOURCE_SAMPLE', {
      measured: {
        jsHeap: memory === undefined ? null : { used: memory.usedJSHeapSize, total: memory.totalJSHeapSize, limit: memory.jsHeapSizeLimit },
        eventLoopLagMs: Math.round(lag), eventLoopLagMaxMs: Math.round(maxLagMs), longTasks, longTaskMaxMs: Math.round(longTaskMaxMs),
        workers: workerCounters(), visibility: document.visibilityState,
      },
      /* Owner-declared live buffers and GL objects: counted by us, NOT read from the GPU or the native heap. */
      estimated: { typedArrayBytesByOwner: Object.fromEntries(typedArrayLedger), typedArrayBytesTotal: [...typedArrayLedger.values()].reduce((a, b) => a + b, 0), gl: { ...glLedger } },
      ...context(),
    });
    longTasks = 0; longTaskMaxMs = 0; maxLagMs = 0;
  }, intervalMs);
  return () => { window.clearInterval(timer); observer?.disconnect(); };
}
