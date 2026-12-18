import { recordScanHash } from './scanCopyMetrics';
export { getScanIdentityMetrics, resetScanIdentityMetrics, recordControllerOwnedScanCopy, recordApiBoundaryCopy } from './scanCopyMetrics';
import { crc32 } from './crc32';
import { sha256Hex } from './sha256';

export interface ScanIdentity {
  readonly byteLength: number;
  readonly crc32: number;
  readonly frameId: string;
  /**
   * Collision-resistant digest of the whole scan file (lowercase hex SHA-256). The CRC32 above only guards against accidental corruption: two
   * different valid scans can share it (issue #34). Absent for identities that were built without the bytes (older callers, tests).
   */
  readonly sha256?: string;
}

export function scanIdentityFromCrc(byteLength: number, checksum: number, sha256?: string): ScanIdentity {
  recordScanHash(byteLength);
  return Object.freeze({
    byteLength,
    crc32: checksum >>> 0,
    frameId: `scan-crc32:${(checksum >>> 0).toString(16).padStart(8, '0')}`,
    ...(sha256 === undefined ? {} : { sha256 }),
  });
}

export function createScanIdentity(bytes: Uint8Array): ScanIdentity {
  return scanIdentityFromCrc(bytes.byteLength, crc32(bytes), sha256Hex(bytes));
}
