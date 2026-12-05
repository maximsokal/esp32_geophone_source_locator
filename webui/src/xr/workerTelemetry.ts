import { clientDiagnostics } from '../data/clientDiagnostics';

/*
 * Issue #45 P0.4: workers are the one resource whose death can be silent. This adds (never replaces) listeners, so the production handlers
 * run exactly as before and the same real `error` / `messageerror` events are what the log reports.
 */
const live = new Map<string, number>();
let created = 0;
let terminated = 0;

export interface WorkerCounters { live: Record<string, number>; created: number; terminated: number }

export function workerCounters(): WorkerCounters {
  return { live: Object.fromEntries(live), created, terminated };
}

interface InstrumentableWorker {
  addEventListener(type: 'error' | 'messageerror', listener: (event: Event) => void): void;
  terminate(): void;
}

export function instrumentWorker<T extends InstrumentableWorker>(name: string, worker: T): T {
  created += 1;
  live.set(name, (live.get(name) ?? 0) + 1);
  clientDiagnostics.info('XR_WORKER_CREATED', { worker: name, ...workerCounters() });
  let released = false;
  const release = (reason: string): void => {
    if (released) return;
    released = true;
    terminated += 1;
    live.set(name, Math.max(0, (live.get(name) ?? 1) - 1));
    clientDiagnostics.info('XR_WORKER_TERMINATED', { worker: name, reason, ...workerCounters() });
  };
  worker.addEventListener('error', (event) => {
    const e = event as ErrorEvent;
    clientDiagnostics.error('XR_WORKER_ERROR', { worker: name, message: e.message ?? null, file: e.filename ?? null, line: e.lineno ?? null, ...workerCounters() });
  });
  worker.addEventListener('messageerror', () => {
    clientDiagnostics.error('XR_WORKER_MESSAGEERROR', { worker: name, ...workerCounters() });
  });
  const terminate = worker.terminate.bind(worker);
  worker.terminate = (): void => { release('terminate'); terminate(); };
  return worker;
}
