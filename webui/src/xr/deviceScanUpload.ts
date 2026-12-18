import { decodeScanArtifact, encodeScanArtifactWithIdentity } from './scanArtifact';
import type { ScanIdentity } from './scanIdentity';
import type { ScanPointCloudSnapshot } from './webxrRuntime';

/*
 * The ESP32 needs the scan file only as a valid GXRSCAN1 identity (header, length, CRC): it never reads the points.
 * What it uses are the voxel artifacts (occupancy, preview) and the node positions (registration, tag positions),
 * which are bound to this file's CRC. So the device gets the scan's metadata and annotations with empty dense arrays,
 * and the dense point cloud stays on this phone, keyed by the uploaded file's identity.
 */

const DB_NAME = 'geolocator-dense-scans';
const STORE_NAME = 'scans';
const EMPTY_FLOATS = new Float32Array(0);

export function deviceScanSnapshot(snapshot: ScanPointCloudSnapshot): ScanPointCloudSnapshot {
  const { normalConfidence: _dropped, ...rest } = snapshot;
  return {
    ...rest,
    positions: EMPTY_FLOATS, confidence: EMPTY_FLOATS, normals: EMPTY_FLOATS, pointCount: 0,
    tentativePositions: EMPTY_FLOATS, tentativeConfidence: EMPTY_FLOATS, tentativePointCount: 0,
    freeAirPositions: EMPTY_FLOATS, occupiedSurfacePositions: EMPTY_FLOATS, unknownCandidatePositions: EMPTY_FLOATS,
    knownFreeVoxelCount: 0, occupiedSurfaceVoxelCount: 0, unknownCandidateVoxelCount: 0, occupiedSurfaceHitViews: undefined,
    tsdfPositions: EMPTY_FLOATS, tsdfNormals: EMPTY_FLOATS, tsdfConfidence: EMPTY_FLOATS, tsdfResidualMeters: EMPTY_FLOATS,
    tsdfNormalConfidence: EMPTY_FLOATS, tsdfCoverageConfidence: EMPTY_FLOATS, tsdfCoverageReady: new Uint8Array(0), tsdfPointCount: 0,
  };
}

export interface DeviceScanUpload {
  /** Bytes sent to the ESP32 as scan-v1.bin, and the identity every derived artifact must be bound to. */
  upload: { bytes: Uint8Array; identity: ScanIdentity };
  /** The full scan, kept only on this phone. */
  localDense: { bytes: Uint8Array; identity: ScanIdentity };
}

export function prepareDeviceScanUpload(
  snapshot: ScanPointCloudSnapshot,
  fullEncoded: { bytes: Uint8Array; identity: ScanIdentity },
): DeviceScanUpload {
  return { upload: encodeScanArtifactWithIdentity(deviceScanSnapshot(snapshot)), localDense: fullEncoded };
}

function storeKey(identity: ScanIdentity): string {
  return identity.sha256 ?? identity.frameId + ':' + identity.byteLength;
}

function openDb(): Promise<IDBDatabase> {
  return new Promise((resolve, reject) => {
    const req = indexedDB.open(DB_NAME, 1);
    req.onupgradeneeded = () => {
      if (!req.result.objectStoreNames.contains(STORE_NAME)) req.result.createObjectStore(STORE_NAME);
    };
    req.onsuccess = () => resolve(req.result);
    req.onerror = () => reject(req.error ?? new Error('Failed to open the local dense scan store'));
  });
}

export async function rememberLocalDenseScan(deviceIdentity: ScanIdentity, denseBytes: Uint8Array): Promise<void> {
  const db = await openDb();
  try {
    await new Promise<void>((resolve, reject) => {
      const tx = db.transaction(STORE_NAME, 'readwrite');
      tx.objectStore(STORE_NAME).put({ savedAtMs: Date.now(), bytes: denseBytes }, storeKey(deviceIdentity));
      tx.oncomplete = () => resolve();
      tx.onerror = () => reject(tx.error ?? new Error('Failed to keep the dense scan on this phone'));
    });
  } finally {
    db.close();
  }
}

async function readLocalDenseScan(deviceIdentity: ScanIdentity): Promise<Uint8Array | null> {
  const db = await openDb();
  try {
    const raw = await new Promise<unknown>((resolve, reject) => {
      const req = db.transaction(STORE_NAME, 'readonly').objectStore(STORE_NAME).get(storeKey(deviceIdentity));
      req.onsuccess = () => resolve(req.result ?? null);
      req.onerror = () => reject(req.error ?? new Error('Failed to read the dense scan on this phone'));
    });
    const bytes = raw !== null && typeof raw === 'object' ? (raw as { bytes?: unknown }).bytes : null;
    return bytes instanceof Uint8Array ? bytes : null;
  } finally {
    db.close();
  }
}

/**
 * Turns the scan read back from the ESP32 into the scan the phone works with. `identity` stays the device file's identity,
 * because the voxel artifacts and node positions on the device are bound to it. `dense` is false when the device holds
 * only the identity file and this phone has no dense copy of it (another phone, cleared browser storage).
 */
export async function resolveDeviceScan(
  decoded: { snapshot: ScanPointCloudSnapshot; identity: ScanIdentity },
): Promise<{ snapshot: ScanPointCloudSnapshot; identity: ScanIdentity; dense: boolean }> {
  if (decoded.snapshot.pointCount > 0) return { ...decoded, dense: true };
  let bytes: Uint8Array | null = null;
  try { bytes = await readLocalDenseScan(decoded.identity); }
  catch { bytes = null; }
  if (bytes === null) return { ...decoded, dense: false };
  return { snapshot: decodeScanArtifact(bytes), identity: decoded.identity, dense: true };
}
