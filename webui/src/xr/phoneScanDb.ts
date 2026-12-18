const store = 'clouds';

// Key by object and content, never by mutable staging/session names.
// A recording can acquire the staging scan without copying the cloud.
export async function access(object: string, sha: string, bytes?: Uint8Array): Promise<Uint8Array | undefined> {
  const db = await new Promise<IDBDatabase>((resolve, reject) => {
    const open = indexedDB.open('geolocator-phone-scans', 1);
    open.onupgradeneeded = () => open.result.createObjectStore(store);
    open.onsuccess = () => resolve(open.result);
    open.onerror = () => reject(open.error);
  });
  try {
    return await new Promise<Uint8Array | undefined>((resolve, reject) => {
      const transaction = db.transaction(store, bytes ? 'readwrite' : 'readonly');
      const table = transaction.objectStore(store);
      const key = [object, sha];
      const read = bytes ? undefined : table.get(key);
      if (bytes) table.put(bytes, key);
      transaction.oncomplete = () => resolve(read?.result as Uint8Array | undefined);
      transaction.onabort = () => reject(transaction.error);
    });
  } finally {
    db.close();
  }
}
