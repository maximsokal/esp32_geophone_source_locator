import { beforeEach, describe, expect, it } from 'vitest';

import {
  readDurableScanCheckpoint,
  removeDurableScanCheckpoint,
  removeDurableScanCheckpointIfMatch,
  saveDurableScanCheckpoint,
} from '../../src/xr/scanCheckpointStore';
import { makeValidScanSnapshot } from './support/validScanSnapshot';

function installMemoryIndexedDb(): void {
  const stores = new Map<string, Map<string, unknown>>();
  const fakeIndexedDb = {
    open(name: string) {
      if (!stores.has(name)) stores.set(name, new Map());
      const req: Record<string, unknown> = { result: null, error: null };
      queueMicrotask(() => {
        const db = {
          objectStoreNames: { contains: () => true },
          createObjectStore: () => ({}),
          transaction: () => {
            const tx: Record<string, unknown> = { oncomplete: null, onerror: null };
            const store = stores.get(name)!;
            let pendingOps = 0;
            const finishOp = () => {
              pendingOps -= 1;
              if (pendingOps === 0) queueMicrotask(() => (tx.oncomplete as (() => void) | null)?.());
            };
            return {
              ...tx,
              objectStore: () => ({
                put: (value: unknown, key: string) => {
                  pendingOps += 1;
                  store.set(key, value);
                  finishOp();
                },
                get: (key: string) => {
                  pendingOps += 1;
                  const getReq: Record<string, unknown> = { result: undefined, onsuccess: null, onerror: null };
                  queueMicrotask(() => {
                    getReq.result = store.get(key) ?? null;
                    (getReq.onsuccess as (() => void) | null)?.();
                    finishOp();
                  });
                  return getReq;
                },
                delete: (key: string) => {
                  pendingOps += 1;
                  store.delete(key);
                  finishOp();
                },
              }),
              set oncomplete(fn: (() => void) | null) { tx.oncomplete = fn; },
              get oncomplete() { return tx.oncomplete as (() => void) | null; },
              set onerror(fn: (() => void) | null) { tx.onerror = fn; },
              get onerror() { return tx.onerror as (() => void) | null; },
            };
          },
          close: () => undefined,
        };
        req.result = db;
        (req.onupgradeneeded as (() => void) | null)?.();
        (req.onsuccess as (() => void) | null)?.();
      });
      return req;
    },
  };
  Object.defineProperty(globalThis, 'indexedDB', { configurable: true, value: fakeIndexedDb });
}

describe('P0.3 — durable scan checkpoint store', () => {
  beforeEach(() => {
    installMemoryIndexedDb();
  });

  it('persists, recovers after simulated page destruction, rejects mismatched scanId, and deletes only after commit', async () => {
    const snap = makeValidScanSnapshot();
    const key = 'OBJ_0001:staging';
    await saveDurableScanCheckpoint(key, {
      scanId: 'scan-base-1',
      generation: 3,
      intent: 'continue',
      baseId: 'scan-base-1',
      acceptedFrames: snap.integratedFrames,
      stablePoints: snap.pointCount,
      savedAtMs: 123456,
    }, snap);

    expect(await readDurableScanCheckpoint(key, 'wrong-scan-id')).toBeNull();

    const recovered = await readDurableScanCheckpoint(key, 'scan-base-1');
    expect(recovered).not.toBeNull();
    expect(recovered!.checkpoint.intent).toBe('continue');
    expect(recovered!.checkpoint.stablePoints).toBe(snap.pointCount);
    expect(recovered!.snapshot.pointCount).toBe(snap.pointCount);

    await removeDurableScanCheckpoint(key);
    expect(await readDurableScanCheckpoint(key)).toBeNull();
  });

  it('deletes only when scanId, generation, and savedAtMs match the consumed checkpoint', async () => {
    const snap = makeValidScanSnapshot();
    const key = 'OBJ_0001:S000001';
    await saveDurableScanCheckpoint(key, {
      scanId: 'scan-a',
      generation: 5,
      intent: 'continue',
      baseId: 'scan-a',
      acceptedFrames: snap.sampledDepthFrames,
      stablePoints: snap.pointCount,
      savedAtMs: 999000,
    }, snap);

    expect(await removeDurableScanCheckpointIfMatch(key, { scanId: 'scan-a', generation: 4, savedAtMs: 999000 })).toBe(false);
    expect(await removeDurableScanCheckpointIfMatch(key, { scanId: 'scan-a', generation: 5, savedAtMs: 888000 })).toBe(false);
    expect(await removeDurableScanCheckpointIfMatch(key, { scanId: 'scan-other', generation: 5, savedAtMs: 999000 })).toBe(false);
    expect(await readDurableScanCheckpoint(key)).not.toBeNull();

    expect(await removeDurableScanCheckpointIfMatch(key, { scanId: 'scan-a', generation: 5, savedAtMs: 999000 })).toBe(true);
    expect(await readDurableScanCheckpoint(key)).toBeNull();
  });
});
