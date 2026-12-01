import type { ScanFinishMeta } from '../components/XrRuntimePanel';
import type { SpatialInterruption } from './xrPoseTrace';

export interface ContinuationDraft {
  id?: string;
  geometryGeneration?: number | null;
  baseId: string;
  bytes: Uint8Array;
  meta: Omit<ScanFinishMeta, 'resolveTags'>;
}

async function accessDraft<T>(mode: IDBTransactionMode, request: (store: IDBObjectStore) => IDBRequest<T>): Promise<T> {
  const db = await new Promise<IDBDatabase>((resolve, reject) => {
    const opening = indexedDB.open('geolocator-continuation', 1);
    opening.onupgradeneeded = () => opening.result.createObjectStore('drafts');
    opening.onsuccess = () => resolve(opening.result);
    opening.onerror = () => reject(opening.error);
  });
  try {
    return await new Promise<T>((resolve, reject) => {
      const transaction = db.transaction('drafts', mode);
      const reading = request(transaction.objectStore('drafts'));
      transaction.oncomplete = () => resolve(reading.result);
      transaction.onabort = () => reject(transaction.error);
    });
  } finally { db.close(); }
}

export function readContinuationDraft(key: string): Promise<ContinuationDraft | undefined> {
  return accessDraft('readonly', store => store.get(key));
}

export async function saveContinuationDraft(key: string, draft: ContinuationDraft): Promise<void> {
  await accessDraft('readwrite', store => store.put(draft, key));
}

export async function removeContinuationDraft(key: string, used: ContinuationDraft): Promise<void> {
  await accessDraft('readwrite', store => {
    const read = store.get(key);
    read.onsuccess = () => {
      const current = read.result as ContinuationDraft | undefined;
      if (current?.baseId === used.baseId && current.id === used.id) store.delete(key);
    };
    return read;
  });
}

export interface UnverifiedSpatialFragment {
  bytes: Uint8Array;
  capturedAtMs: number;
  reason: SpatialInterruption;
}

// A separate key namespace, never read by Continue retry or scan persistence.
export function readUnverifiedSpatialFragment(key: string): Promise<UnverifiedSpatialFragment | undefined> {
  return accessDraft('readonly', store => store.get(`unverified-spatial:${key}`));
}

export async function saveUnverifiedSpatialFragment(key: string, fragment: UnverifiedSpatialFragment): Promise<void> {
  await accessDraft('readwrite', store => store.put(fragment, `unverified-spatial:${key}`));
}
