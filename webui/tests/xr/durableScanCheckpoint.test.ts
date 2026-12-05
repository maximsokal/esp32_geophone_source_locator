import { beforeEach, describe, expect, it } from 'vitest';

import {
  readDurableScanCheckpoint,
  removeDurableScanCheckpoint,
  removeDurableScanCheckpointIfMatch,
  saveDurableScanCheckpoint,
  checkpointMergeAdmission,
  validateFreshTagEvidence,
  type DurableFreshTagEvidence,
} from '../../src/xr/scanCheckpointStore';
import { shelveDurableScanCheckpointIfMatch } from '../../src/xr/scanCheckpointRefusal';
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

  describe('issue #45 — fresh tag evidence rides with the checkpoint', () => {
    const anchor = (tagId: number, confirmed = true) => ({
      tagId, node: tagId === 0 ? 'MAIN' : `G${tagId}`, positionScan: [0.1 * tagId, 1.0, 0.5] as [number, number, number],
      spreadM: 0.004, observationCount: 12, independentViewCount: 4, confirmed,
    });
    const evidence = (over: Partial<DurableFreshTagEvidence> = {}): DurableFreshTagEvidence => ({
      anchors: [0, 1, 2, 3, 4].map((id) => anchor(id)), excluded: [], generation: 7, spatialEpoch: 2, capturedAtMs: 1_000_000, source: 'periodic', ...over,
    });
    const checkpoint = { generation: 7, savedAtMs: 1_000_500 };

    it('round-trips the tag anchors through IndexedDB with the same geometry generation', async () => {
      const snap = makeValidScanSnapshot();
      await saveDurableScanCheckpoint('OBJ_0001:staging', {
        scanId: 'OBJ_0001:staging', generation: 7, intent: 'fresh', baseId: null, acceptedFrames: snap.sampledDepthFrames,
        stablePoints: snap.pointCount, savedAtMs: 1_000_500, freshTags: evidence(),
        finalization: { transactionId: 'fin-1', committedAtMs: 1_000_500 },
      }, snap);
      const recovered = await readDurableScanCheckpoint('OBJ_0001:staging');
      const checked = validateFreshTagEvidence(recovered!.checkpoint.freshTags, recovered!.checkpoint);
      expect(checked.ok).toBe(true);
      if (checked.ok) expect(checked.evidence.anchors.map((a) => a.tagId)).toEqual([0, 1, 2, 3, 4]);
      expect(recovered!.checkpoint.finalization?.transactionId).toBe('fin-1');
    });

    it('never restores excluded ids and does not promote provisional anchors', () => {
      const raw = evidence({ excluded: [3], anchors: [anchor(0), anchor(1), anchor(2, false), anchor(3)] });
      const checked = validateFreshTagEvidence(raw, checkpoint);
      expect(checked.ok).toBe(true);
      if (!checked.ok) return;
      expect(checked.evidence.anchors.map((a) => a.tagId)).toEqual([0, 1, 2]);
      expect(checked.evidence.anchors.find((a) => a.tagId === 2)!.confirmed).toBe(false);
    });

    it.each([
      ['absent', undefined],
      ['malformed', { ...evidence(), anchors: [{ tagId: 1 }] }],
      ['malformed', { ...evidence(), anchors: [{ ...anchor(1), positionScan: [Number.NaN, 0, 0] }] }],
      ['malformed', { ...evidence(), source: 'other' }],
      ['frame_mismatch', { ...evidence(), anchors: [{ ...anchor(1), node: 'G4' }] }],
      ['generation_mismatch', evidence({ generation: 6 })],
      ['stale', evidence({ capturedAtMs: 1_000_500 - 120_000 })],
      ['no_anchors', evidence({ anchors: [anchor(1)], excluded: [1] })],
    ])('rejects %s evidence explicitly', (reason, raw) => {
      const checked = validateFreshTagEvidence(raw, checkpoint);
      expect(checked.ok).toBe(false);
      if (!checked.ok) expect(checked.reason).toBe(reason);
    });
  });
});

describe('CONTINUE-QUARANTINE: Issue #45 spatial admission of recovered checkpoints', () => {
  beforeEach(() => { installMemoryIndexedDb(); });

  it('CONTINUE-QUARANTINE-01: quarantine state survives the store and refuses auto-merge even with a relockTransform', async () => {
    const snap = makeValidScanSnapshot();
    const lock = { rotation: [0, 0, 0, 1], translation: [0, 0, 0] } as never;
    await saveDurableScanCheckpoint('OBJ_0001:staging', {
      scanId: 'a', generation: 3, intent: 'continue', baseId: 'a', acceptedFrames: snap.integratedFrames, stablePoints: snap.pointCount, savedAtMs: 1,
      relockTransform: lock, spatial: { state: 'quarantined', reason: 'spatial-veto', epoch: 4, autoMergeEligible: false },
    }, snap);
    const { checkpoint } = (await readDurableScanCheckpoint('OBJ_0001:staging'))!;
    expect(checkpoint.relockTransform).toBeDefined();
    expect(checkpointMergeAdmission(checkpoint)).toEqual({ admitted: false, reason: 'spatial_quarantine', quarantineReason: 'spatial-veto', epoch: 4 });
  });

  it('CONTINUE-QUARANTINE-02: certified records are admitted; a legacy continue+relock record cannot prove its geometry and is not auto-merged', () => {
    const lock = { rotation: [0, 0, 0, 1], translation: [0, 0, 0] } as never;
    expect(checkpointMergeAdmission({ intent: 'continue', relockTransform: lock, spatial: { state: 'valid', reason: null, epoch: 1, autoMergeEligible: true } })).toEqual({ admitted: true });
    expect(checkpointMergeAdmission({ intent: 'continue', relockTransform: lock, spatial: { state: 'certified_prefix', reason: 'tracking-loss', epoch: 2, autoMergeEligible: true } })).toEqual({ admitted: true });
    // a quarantined state is never admitted, whatever the eligibility flag says
    expect(checkpointMergeAdmission({ intent: 'continue', relockTransform: lock, spatial: { state: 'quarantined', reason: 'spatial-veto', epoch: 3, autoMergeEligible: true } }))
      .toMatchObject({ admitted: false, reason: 'spatial_quarantine' });
    // legacy: no spatial metadata
    expect(checkpointMergeAdmission({ intent: 'continue', relockTransform: lock })).toEqual({ admitted: false, reason: 'spatial_unqualified', quarantineReason: null, epoch: null });
    expect(checkpointMergeAdmission({ intent: 'fresh' })).toEqual({ admitted: true });
    expect(checkpointMergeAdmission({ intent: 'continue' })).toEqual({ admitted: true });
  });

  it('CONTINUE-QUARANTINE-03: a refused checkpoint is shelved once, not found again by the next reload', async () => {
    const snap = makeValidScanSnapshot();
    await saveDurableScanCheckpoint('OBJ_0001:S000001', { scanId: 'a', generation: 3, intent: 'continue', baseId: 'a',
      acceptedFrames: snap.integratedFrames, stablePoints: snap.pointCount, savedAtMs: 7,
      spatial: { state: 'quarantined', reason: 'independent_fragment', epoch: 2, autoMergeEligible: false } }, snap);
    expect(await shelveDurableScanCheckpointIfMatch('OBJ_0001:S000001', { scanId: 'other', generation: 3, savedAtMs: 7 }, 'x')).toBe(false);
    expect(await shelveDurableScanCheckpointIfMatch('OBJ_0001:S000001', { scanId: 'a', generation: 3, savedAtMs: 7 }, 'spatial_quarantine')).toBe(true);
    expect(await readDurableScanCheckpoint('OBJ_0001:S000001')).toBeNull();                      // reload finds nothing to retry
    const kept = await readDurableScanCheckpoint('OBJ_0001:S000001#shelved');                    // the data is still there
    expect(kept?.snapshot.pointCount).toBe(snap.pointCount);
    expect((kept?.checkpoint as unknown as { shelved: { reason: string } }).shelved.reason).toBe('spatial_quarantine');
  });
});
