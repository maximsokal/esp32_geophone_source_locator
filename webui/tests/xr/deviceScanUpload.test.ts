import { readFileSync } from 'node:fs';
import { beforeEach, describe, expect, it } from 'vitest';

import { decodeScanArtifact, decodeScanArtifactWithIdentity, encodeScanArtifactWithIdentity } from '../../src/xr/scanArtifact';
import { buildSessionOccupancyArtifact, decodeOccupancySolverArtifact } from '../../src/xr/occupancySolverArtifact';
import { buildVoxelPreviewArtifact } from '../../src/xr/voxelPreview';
import { prepareDeviceScanUpload, rememberLocalDenseScan, resolveDeviceScan } from '../../src/xr/deviceScanUpload';

const FIXTURE = new URL('./fixtures/phone-lab-230028-base.bin', import.meta.url);

function installMemoryIndexedDb(): void {
  const stores = new Map<string, Map<string, unknown>>();
  const fakeIndexedDb = {
    open(name: string) {
      if (!stores.has(name)) stores.set(name, new Map());
      const req: Record<string, unknown> = { result: null, error: null };
      queueMicrotask(() => {
        const store = stores.get(name)!;
        req.result = {
          objectStoreNames: { contains: () => true },
          createObjectStore: () => ({}),
          close: () => undefined,
          transaction: () => {
            const tx: Record<string, unknown> = { oncomplete: null, onerror: null };
            return Object.assign(tx, {
              objectStore: () => ({
                put: (value: unknown, key: string) => { store.set(key, value); queueMicrotask(() => (tx.oncomplete as (() => void) | null)?.()); },
                get: (key: string) => {
                  const getReq: Record<string, unknown> = { result: undefined, onsuccess: null, onerror: null };
                  queueMicrotask(() => { getReq.result = store.get(key); (getReq.onsuccess as (() => void) | null)?.(); });
                  return getReq;
                },
              }),
            });
          },
        };
        (req.onupgradeneeded as (() => void) | null)?.();
        (req.onsuccess as (() => void) | null)?.();
      });
      return req;
    },
  };
  Object.defineProperty(globalThis, 'indexedDB', { configurable: true, value: fakeIndexedDb });
}

describe('phone -> ESP32 scan upload carries voxels and node positions, not the dense point cloud', () => {
  beforeEach(() => installMemoryIndexedDb());

  it('uploads a valid GXRSCAN1 identity file with no dense arrays, and binds the voxel artifacts to it', () => {
    const full = decodeScanArtifact(new Uint8Array(readFileSync(FIXTURE)));
    const fullEncoded = encodeScanArtifactWithIdentity(full);
    const prepared = prepareDeviceScanUpload(full, fullEncoded);

    const uploaded = decodeScanArtifactWithIdentity(prepared.upload.bytes);
    expect(uploaded.identity.crc32).toBe(prepared.upload.identity.crc32);
    expect(uploaded.snapshot.pointCount).toBe(0);
    expect(uploaded.snapshot.positions.length).toBe(0);
    expect(uploaded.snapshot.tentativePositions.length).toBe(0);
    expect(uploaded.snapshot.tsdfPositions.length).toBe(0);
    expect(uploaded.snapshot.freeAirPositions.length).toBe(0);
    expect(uploaded.snapshot.occupiedSurfacePositions.length).toBe(0);
    expect(uploaded.snapshot.unknownCandidatePositions.length).toBe(0);
    expect(uploaded.snapshot.bounds).toEqual(full.bounds);
    expect(uploaded.snapshot.manualControlPoints).toEqual(full.manualControlPoints);
    expect(prepared.upload.bytes.byteLength * 10).toBeLessThan(fullEncoded.bytes.byteLength);
    expect(prepared.localDense.bytes).toBe(fullEncoded.bytes);

    // The voxel artifacts are still derived from the full phone-side scan, bound to the uploaded file's CRC.
    const occupancy = buildSessionOccupancyArtifact(full, prepared.upload.identity, 0, null);
    const decodedOccupancy = decodeOccupancySolverArtifact(occupancy);
    expect(decodedOccupancy.header.frame_id).toBe(prepared.upload.identity.frameId);
    expect(decodedOccupancy.header.occupied_count).toBeGreaterThan(0);
    const preview = buildVoxelPreviewArtifact(full, prepared.upload.identity, { occupancyArtifact: occupancy, decodedOccupancy, identity: prepared.upload.identity });
    expect(new DataView(preview.buffer, preview.byteOffset).getUint32(12, true)).toBe(prepared.upload.identity.crc32);
  });

  it('restores the dense scan from this phone for the device identity, and reports when only voxels exist', async () => {
    const full = decodeScanArtifact(new Uint8Array(readFileSync(FIXTURE)));
    const fullEncoded = encodeScanArtifactWithIdentity(full);
    const prepared = prepareDeviceScanUpload(full, fullEncoded);
    const fromDevice = decodeScanArtifactWithIdentity(prepared.upload.bytes);

    const missing = await resolveDeviceScan(fromDevice);
    expect(missing.dense).toBe(false);
    expect(missing.snapshot.pointCount).toBe(0);

    await rememberLocalDenseScan(prepared.upload.identity, prepared.localDense.bytes);
    const restored = await resolveDeviceScan(fromDevice);
    expect(restored.dense).toBe(true);
    expect(restored.snapshot.pointCount).toBe(full.pointCount);
    expect(Array.from(restored.snapshot.positions)).toEqual(Array.from(full.positions));
    expect(restored.identity).toBe(fromDevice.identity);

    // A legacy device scan that still holds the points is used as is.
    const legacy = decodeScanArtifactWithIdentity(fullEncoded.bytes);
    const legacyResolved = await resolveDeviceScan(legacy);
    expect(legacyResolved.dense).toBe(true);
    expect(legacyResolved.snapshot).toBe(legacy.snapshot);
  });
});
