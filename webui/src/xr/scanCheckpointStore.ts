import { decodeScanArtifact, encodeScanArtifact } from './scanArtifact';
import type { ScanFinishMeta } from '../components/XrRuntimePanel';
import type { ScanPointCloudSnapshot } from './webxrRuntime';

export type DurableCheckpointMeta = Omit<ScanFinishMeta, 'resolveTags'>;

export interface DurableScanCheckpoint {
  schema: 1;
  scanId: string;
  generation: number;
  intent: 'fresh' | 'continue';
  baseId: string | null;
  acceptedFrames: number;
  stablePoints: number;
  savedAtMs: number;
  relockTransform?: DurableCheckpointMeta['relockTransform'];
  relock?: DurableCheckpointMeta['relock'];
  firstDepthLock?: DurableCheckpointMeta['firstDepthLock'];
  tagCorrespondences?: DurableCheckpointMeta['tagCorrespondences'];
  tagEvidence?: DurableCheckpointMeta['tagEvidence'];
  artifactBytes: Uint8Array;
}

const DB_NAME = 'geolocator-scan-checkpoints';
const STORE_NAME = 'checkpoints';
const DB_VERSION = 1;

function openCheckpointDb(): Promise<IDBDatabase> {
  return new Promise((resolve, reject) => {
    const req = indexedDB.open(DB_NAME, DB_VERSION);
    req.onupgradeneeded = () => {
      const db = req.result;
      if (!db.objectStoreNames.contains(STORE_NAME)) db.createObjectStore(STORE_NAME);
    };
    req.onsuccess = () => resolve(req.result);
    req.onerror = () => reject(req.error ?? new Error('Failed to open scan checkpoint DB'));
  });
}

export async function saveDurableScanCheckpoint(
  key: string,
  meta: Omit<DurableScanCheckpoint, 'schema' | 'artifactBytes'>,
  snapshot: ScanPointCloudSnapshot,
): Promise<void> {
  const artifactBytes = encodeScanArtifact(snapshot);
  const record: DurableScanCheckpoint = {
    schema: 1,
    ...meta,
    artifactBytes,
  };
  const db = await openCheckpointDb();
  try {
    await new Promise<void>((resolve, reject) => {
      const tx = db.transaction(STORE_NAME, 'readwrite');
      tx.objectStore(STORE_NAME).put(record, key);
      tx.oncomplete = () => resolve();
      tx.onerror = () => reject(tx.error ?? new Error('Failed to write scan checkpoint'));
    });
  } finally {
    db.close();
  }
}

export async function readDurableScanCheckpoint(
  key: string,
  expectedScanId?: string,
): Promise<{ checkpoint: DurableScanCheckpoint; snapshot: ScanPointCloudSnapshot } | null> {
  const db = await openCheckpointDb();
  try {
    const raw = await new Promise<unknown>((resolve, reject) => {
      const tx = db.transaction(STORE_NAME, 'readonly');
      const req = tx.objectStore(STORE_NAME).get(key);
      req.onsuccess = () => resolve(req.result ?? null);
      req.onerror = () => reject(req.error ?? new Error('Failed to read scan checkpoint'));
    });
    if (raw === null || typeof raw !== 'object') return null;
    const record = raw as Partial<DurableScanCheckpoint>;
    if (
      record.schema !== 1 ||
      typeof record.scanId !== 'string' ||
      !Number.isSafeInteger(record.generation) ||
      !(record.artifactBytes instanceof Uint8Array)
    ) {
      return null;
    }
    if (expectedScanId !== undefined && record.scanId !== expectedScanId) return null;
    const snapshot = decodeScanArtifact(record.artifactBytes);
    return { checkpoint: record as DurableScanCheckpoint, snapshot };
  } finally {
    db.close();
  }
}

export interface DurableCheckpointIdentity {
  scanId: string;
  generation: number;
  savedAtMs: number;
}

export async function removeDurableScanCheckpoint(key: string): Promise<void> {
  const db = await openCheckpointDb();
  try {
    await new Promise<void>((resolve, reject) => {
      const tx = db.transaction(STORE_NAME, 'readwrite');
      tx.objectStore(STORE_NAME).delete(key);
      tx.oncomplete = () => resolve();
      tx.onerror = () => reject(tx.error ?? new Error('Failed to remove scan checkpoint'));
    });
  } finally {
    db.close();
  }
}

export async function removeDurableScanCheckpointIfMatch(
  key: string,
  expected: DurableCheckpointIdentity,
): Promise<boolean> {
  const db = await openCheckpointDb();
  try {
    return await new Promise<boolean>((resolve, reject) => {
      const tx = db.transaction(STORE_NAME, 'readwrite');
      const store = tx.objectStore(STORE_NAME);
      const getReq = store.get(key);
      let removed = false;
      getReq.onsuccess = () => {
        const raw = getReq.result as Partial<DurableScanCheckpoint> | undefined;
        if (
          raw !== undefined &&
          raw !== null &&
          raw.scanId === expected.scanId &&
          raw.generation === expected.generation &&
          raw.savedAtMs === expected.savedAtMs
        ) {
          store.delete(key);
          removed = true;
        }
      };
      tx.oncomplete = () => resolve(removed);
      tx.onerror = () => reject(tx.error ?? new Error('Failed to remove matching scan checkpoint'));
    });
  } finally {
    db.close();
  }
}
