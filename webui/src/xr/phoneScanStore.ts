import { crc32 } from './crc32';
import { createScanIdentity, type ScanIdentity } from './scanIdentity';

import { access } from './phoneScanDb';
const magic = new TextEncoder().encode('GXRREF01');
const cloud = new TextEncoder().encode('GXRSCAN1');

export function isCloud(bytes: Uint8Array): boolean {
  return cloud.every((value, i) => bytes[i] === value);
}

export async function retainCloud(object: string, bytes: Uint8Array, identity?: ScanIdentity): Promise<Uint8Array> {
  if (!isCloud(bytes) || bytes.length < 20 || bytes.length > 8388608) throw Error('invalid_cloud');
  const id = identity?.sha256 ? identity : createScanIdentity(bytes);
  if (id.byteLength !== bytes.length || !id.sha256 || !/^[a-f0-9]{64}$/.test(id.sha256)) throw Error('invalid_cloud');
  const ref = new Uint8Array(52);
  ref.set(magic);
  const view = new DataView(ref.buffer);
  view.setUint32(8, bytes.length, true);
  view.setUint32(12, id.crc32, true);
  for (let i = 0; i < 32; ++i) ref[16+i] = Number.parseInt(id.sha256.slice(i*2, i*2+2), 16);
  view.setUint32(48, crc32(ref.subarray(0,48)), true);
  await access(object, id.sha256, bytes);
  return ref;
}

export async function resolveCloud(object: string, ref: Uint8Array | null): Promise<Uint8Array | null> {
  if (!ref || !magic.every((value, i) => ref[i] === value)) return ref; // Legacy SD scan
  const view = new DataView(ref.buffer, ref.byteOffset, ref.byteLength);
  if (ref.length !== 52 || view.getUint32(48,true) !== crc32(ref.subarray(0,48))) throw Error('invalid_phone_reference');
  const sha = Array.from(ref.subarray(16,48), x => x.toString(16).padStart(2,'0')).join('');
  const bytes = await access(object, sha).catch(() => { throw Error('phone_storage'); });
  if (!bytes) {
    const scanId = 'scan-crc32:' + view.getUint32(12, true).toString(16).padStart(8, '0');
    throw Object.assign(Error('phone_cloud_missing'), { scanId });
  }
  const id = createScanIdentity(bytes);
  if (!isCloud(bytes) || bytes.length !== view.getUint32(8,true) ||
      id.crc32 !== view.getUint32(12,true) || id.sha256 !== sha)
    throw Error('invalid_phone_reference');
  return bytes;
}
