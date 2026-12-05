/*
 * Issue #45, run 2026-12-05_212551: a Continue refused by the registration left its draft in the checkpoint store, and the recovery effect merged that draft
 * again at once - the same saved scan, the same cloud, the same seed - and was refused identically. The refusal of identical inputs by an unchanged
 * algorithm is deterministic, so repeating it is noise. This remembers it (per checkpoint key) so the recovery can leave the draft alone until something
 * that can change the answer changes: the registration algorithm (version below), the saved scan, the seed or the draft itself. A technical failure
 * (error, cancel) is never remembered: it stays retryable.
 */
export const CONTINUATION_REGISTRATION_VERSION = 3;

const STORAGE_KEY = 'geolocator-continuation-rejections';
const MAX_ENTRIES = 8;

export interface ContinuationInputs {
  baseId: string | null;
  seed: { yaw: number; tx: number; ty: number; tz: number } | null | undefined;
  pointCount: number;
  acceptedFrames: number;
  /** The draft's content. Counts alone cannot tell two different clouds apart, so the geometry and the registration evidence are hashed. */
  content?: {
    positions?: Float32Array; normals?: Float32Array; tentativePositions?: Float32Array;
    tagCorrespondences?: unknown; relock?: unknown; firstDepthLock?: unknown;
  };
}

export interface RememberedRejection { fingerprint: string; version: number; code: string; reason: string; atMs: number }

/** Two independent 32-bit FNV-1a lanes over raw bytes: 64 bits are ample against accidental collisions between two drafts of one scan. */
function hashBytes(bytes: Uint8Array): string {
  let a = 0x811c9dc5, b = 0x01000193 ^ bytes.length;
  for (let i = 0; i < bytes.length; i++) {
    a = Math.imul(a ^ bytes[i], 0x01000193);
    b = Math.imul(b ^ bytes[i], 0x85ebca6b) + i | 0;
  }
  return `${(a >>> 0).toString(16)}${(b >>> 0).toString(16)}`;
}
const hashFloats = (values: Float32Array | undefined): string =>
  values === undefined ? '-' : `${values.length}:${hashBytes(new Uint8Array(values.buffer, values.byteOffset, values.byteLength))}`;
const hashJson = (value: unknown): string =>
  value === undefined ? '-' : hashBytes(new TextEncoder().encode(JSON.stringify(value, (_k, v) => typeof v === 'number' ? Math.round(v * 1e6) / 1e6 : v)));

export function continuationInputsFingerprint(inputs: ContinuationInputs): string {
  const seed = inputs.seed;
  const round = (value: number) => Math.round(value * 1e6) / 1e6;
  const content = inputs.content;
  return JSON.stringify([inputs.baseId, seed == null ? null : [round(seed.yaw), round(seed.tx), round(seed.ty), round(seed.tz)], inputs.pointCount, inputs.acceptedFrames,
    hashFloats(content?.positions), hashFloats(content?.normals), hashFloats(content?.tentativePositions),
    hashJson(content?.tagCorrespondences), hashJson(content?.relock), hashJson(content?.firstDepthLock)]);
}

function readAll(): Record<string, RememberedRejection> {
  try {
    const parsed = JSON.parse(globalThis.localStorage?.getItem(STORAGE_KEY) ?? '{}') as unknown;
    return typeof parsed === 'object' && parsed !== null && !Array.isArray(parsed) ? parsed as Record<string, RememberedRejection> : {};
  } catch { return {}; }
}

export function rememberContinuationRejection(key: string, inputs: ContinuationInputs, code: string, reason: string): void {
  try {
    const all = readAll();
    all[key] = { fingerprint: continuationInputsFingerprint(inputs), version: CONTINUATION_REGISTRATION_VERSION, code, reason: reason.slice(0, 300), atMs: Date.now() };
    const kept = Object.entries(all).sort((a, b) => b[1].atMs - a[1].atMs).slice(0, MAX_ENTRIES);
    globalThis.localStorage?.setItem(STORAGE_KEY, JSON.stringify(Object.fromEntries(kept)));
  } catch { /* the memory only saves a repeat: failing to write it must never block a scan */ }
}

/** The remembered refusal when `inputs` are exactly the refused ones and the algorithm is unchanged; otherwise null (the draft may be tried again). */
export function rememberedContinuationRejection(key: string, inputs: ContinuationInputs): RememberedRejection | null {
  const found = readAll()[key];
  if (found === undefined || found.version !== CONTINUATION_REGISTRATION_VERSION) return null;
  return found.fingerprint === continuationInputsFingerprint(inputs) ? found : null;
}

export function forgetContinuationRejection(key: string): void {
  try {
    const all = readAll();
    if (!(key in all)) return;
    delete all[key];
    globalThis.localStorage?.setItem(STORAGE_KEY, JSON.stringify(all));
  } catch { /* see above */ }
}
