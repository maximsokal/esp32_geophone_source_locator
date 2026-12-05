import { openCheckpointDb, STORE_NAME, type DurableCheckpointIdentity, type DurableScanCheckpoint } from './scanCheckpointStore';
import { clientDiagnostics } from '../data/clientDiagnostics';

/** Lazy: loaded only when a checkpoint is refused, so it stays out of the initial static JS budget. */
export const SHELVED_SUFFIX = '#shelved';

/**
 * A checkpoint that must not be restored automatically (quarantined geometry) is moved aside in one transaction:
 * the data stays available for inspection, but a reload no longer finds it under the recoverable key.
 */
export async function shelveDurableScanCheckpointIfMatch(
  key: string,
  expected: DurableCheckpointIdentity,
  reason: string,
): Promise<boolean> {
  const db = await openCheckpointDb();
  try {
    return await new Promise<boolean>((resolve, reject) => {
      const tx = db.transaction(STORE_NAME, 'readwrite');
      const store = tx.objectStore(STORE_NAME);
      const getReq = store.get(key);
      let shelved = false;
      getReq.onsuccess = () => {
        const raw = getReq.result as Partial<DurableScanCheckpoint> | undefined;
        if (raw !== undefined && raw !== null && raw.scanId === expected.scanId && raw.generation === expected.generation &&
            raw.savedAtMs === expected.savedAtMs) {
          store.put({ ...raw, shelved: { reason, atMs: Date.now() } }, key + SHELVED_SUFFIX);
          store.delete(key);
          shelved = true;
        }
      };
      tx.oncomplete = () => resolve(shelved);
      tx.onerror = () => reject(tx.error ?? new Error('Failed to shelve scan checkpoint'));
    });
  } finally {
    db.close();
  }
}

export function reportRefusedCheckpoint(
  key: string,
  checkpoint: { scanId: string; generation: number; savedAtMs: number; intent: string; baseId: string | null },
  admission: { reason: string; quarantineReason: string | null; epoch: number | null },
  stablePoints: number,
): void {
  clientDiagnostics.warn('SCAN_CHECKPOINT_MERGE_ADMISSION', { key, decision: 'refused', reason: admission.reason, quarantineReason: admission.quarantineReason,
    epoch: admission.epoch, generation: checkpoint.generation, intent: checkpoint.intent, baseId: checkpoint.baseId, stablePoints });
  // Keep the data, but out of the automatically recovered state: a reload must not re-evaluate it forever.
  void shelveDurableScanCheckpointIfMatch(key, { scanId: checkpoint.scanId, generation: checkpoint.generation, savedAtMs: checkpoint.savedAtMs }, admission.reason)
    .then(shelved => clientDiagnostics.info('SCAN_CHECKPOINT_SHELVED', { key, shelved, reason: admission.reason }))
    .catch(error => clientDiagnostics.warn('SCAN_CHECKPOINT_SHELVE_FAILED', { key, error: error instanceof Error ? error.message : String(error) }));
}
