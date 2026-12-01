import type { ScanFinishMeta } from '../components/XrRuntimePanel';
import type { SpatialInterruption } from './xrPoseTrace';
import type { SpatialBaseTag } from './fiducial/spatialRelocalization';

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
  id?: string;
  segmentId?: string;
  epoch?: number;
  bytes: Uint8Array;
  capturedAtMs: number;
  reason: SpatialInterruption | 'independent' | 'compatible-merge' | 'recovery-checkpoint';
  tags?: SpatialBaseTag[];
  members?: { sourceId: string; rootFromSource: number[] }[];
  surfaceOnly?: true;
  alignment?: { matrix:number[]; rmsMm:number; support:number[]; mode:'gravity-yaw'|'se3'; against?:string; from?:string };
}

export type StoredSpatialFragment = Omit<UnverifiedSpatialFragment, 'bytes'> & { bytes: Blob | Uint8Array };

export function spatialFragmentBlob(bytes: StoredSpatialFragment['bytes']): Blob {
  return bytes instanceof Blob ? bytes : new Blob([bytes as Uint8Array<ArrayBuffer>], {type:'application/octet-stream'});
}

// A separate key namespace, never read by Continue retry or scan persistence.
export async function readUnverifiedSpatialFragments(key: string): Promise<StoredSpatialFragment[]> {
  const prefix=`unverified-spatial:${key}`;
  const fragments=await accessDraft<StoredSpatialFragment[]>('readonly',store=>store.getAll(
    IDBKeyRange.bound(prefix,`${prefix}/\uffff`),
  ));
  return fragments.filter(fragment => (fragment?.bytes instanceof Uint8Array || fragment?.bytes instanceof Blob) && Number.isFinite(fragment.capturedAtMs))
    .sort((a,b)=>b.capturedAtMs-a.capturedAtMs)
    .map(fragment=>({...fragment,bytes:spatialFragmentBlob(fragment.bytes)}));
}

export async function saveUnverifiedSpatialFragment(key: string, fragment: StoredSpatialFragment): Promise<void> {
  const stored={...fragment,bytes:spatialFragmentBlob(fragment.bytes)};
  await accessDraft('readwrite', store => store.add(stored, `unverified-spatial:${key}/${fragment.id??crypto.randomUUID()}`));
}
