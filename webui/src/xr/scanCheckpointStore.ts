import { decodeScanArtifact, encodeScanArtifact } from './scanArtifact';
import type { ScanFinishMeta } from '../components/XrRuntimePanel';
import type { ScanPointCloudSnapshot } from './webxrRuntime';
import { tagNodeForId } from './fiducial/tagBindings.gen';
import type { TagSensorAnchor } from './fiducial/liveTagTracker';

export type DurableCheckpointMeta = Omit<ScanFinishMeta, 'resolveTags'>;

/**
 * Fresh-scan AprilTag evidence taken from the same capture generation as the checkpoint geometry. These are the anchors the normal Finish
 * would deliver (tagSensorAnchorsFromFusion / freshRelockAnchors), so recovery feeds them to the unchanged tag-layout pipeline.
 */
export interface DurableFreshTagEvidence {
  anchors: TagSensorAnchor[];
  /** Tag ids spatially excluded or rejected: never restored as markers. */
  excluded: number[];
  /** Capture lifecycle generation the anchors were fused in (must equal the checkpoint generation). */
  generation: number;
  spatialEpoch: number | null;
  capturedAtMs: number;
  source: 'periodic' | 'finish';
}

export type FreshTagEvidenceRejection =
  | 'absent' | 'malformed' | 'generation_mismatch' | 'no_anchors' | 'stale' | 'frame_mismatch';

/** Longest age (ms) of tag evidence relative to its checkpoint for it to count as the same capture generation. */
export const FRESH_TAG_EVIDENCE_MAX_SKEW_MS = 30_000;

function isTriple(value: unknown): value is [number, number, number] {
  return Array.isArray(value) && value.length === 3 && value.every((item) => typeof item === 'number' && Number.isFinite(item));
}

/** Validates evidence read from IndexedDB. Never repairs: anything unsafe is rejected with an explicit reason. */
export function validateFreshTagEvidence(
  raw: unknown,
  checkpoint: { generation: number; savedAtMs: number },
): { ok: true; evidence: DurableFreshTagEvidence } | { ok: false; reason: FreshTagEvidenceRejection } {
  if (raw === undefined || raw === null) return { ok: false, reason: 'absent' };
  if (typeof raw !== 'object') return { ok: false, reason: 'malformed' };
  const value = raw as Partial<DurableFreshTagEvidence>;
  if (!Array.isArray(value.anchors) || !Array.isArray(value.excluded) || !Number.isSafeInteger(value.generation) ||
      !Number.isFinite(value.capturedAtMs) || (value.source !== 'periodic' && value.source !== 'finish') ||
      !value.excluded.every((id) => Number.isSafeInteger(id)) ||
      (value.spatialEpoch !== null && !Number.isSafeInteger(value.spatialEpoch))) {
    return { ok: false, reason: 'malformed' };
  }
  const seen = new Set<number>();
  for (const anchor of value.anchors as unknown[]) {
    const item = anchor as Partial<TagSensorAnchor> | null;
    if (item === null || typeof item !== 'object' || !Number.isSafeInteger(item.tagId) || (item.tagId as number) < 0 ||
        seen.has(item.tagId as number) || !isTriple(item.positionScan) || typeof item.confirmed !== 'boolean' ||
        !Number.isFinite(item.spreadM) || !Number.isSafeInteger(item.observationCount) ||
        !Number.isSafeInteger(item.independentViewCount)) {
      return { ok: false, reason: 'malformed' };
    }
    if (item.node !== tagNodeForId(item.tagId as number)) return { ok: false, reason: 'frame_mismatch' };
    seen.add(item.tagId as number);
  }
  if (value.generation !== checkpoint.generation) return { ok: false, reason: 'generation_mismatch' };
  if (Math.abs(checkpoint.savedAtMs - (value.capturedAtMs as number)) > FRESH_TAG_EVIDENCE_MAX_SKEW_MS) return { ok: false, reason: 'stale' };
  const excluded = new Set(value.excluded as number[]);
  const anchors = (value.anchors as TagSensorAnchor[]).filter((anchor) => !excluded.has(anchor.tagId));
  if (anchors.length === 0) return { ok: false, reason: 'no_anchors' };
  return { ok: true, evidence: { ...(value as DurableFreshTagEvidence), anchors } };
}

export interface DurableSpatialValidity {
  /** certified_prefix: admission closed at an interruption; everything stored was admitted before it. */
  state: 'valid' | 'certified_prefix' | 'quarantined';
  /** Runtime interruption reason when interrupted or quarantined, else null. */
  reason: string | null;
  epoch: number | null;
  /** Quarantined geometry may be shown but never merged into a base scan automatically. */
  autoMergeEligible: boolean;
}

/** One admission rule for every recovery path: a relockTransform never makes quarantined geometry mergeable. */
export function checkpointMergeAdmission(checkpoint: Pick<DurableScanCheckpoint, 'spatial'>):
  { admitted: true } | { admitted: false; reason: 'spatial_quarantine'; quarantineReason: string | null; epoch: number | null } {
  const spatial = checkpoint.spatial;
  if (spatial === undefined || spatial.autoMergeEligible) return { admitted: true };
  return { admitted: false, reason: 'spatial_quarantine', quarantineReason: spatial.reason, epoch: spatial.epoch };
}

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
  /** Issue #45: whether the geometry was admitted under a valid spatial reference when this record was written. */
  spatial?: DurableSpatialValidity;
  /** Fresh intent: the tag anchors of the same capture generation (periodic writer or the Finish transaction). */
  freshTags?: DurableFreshTagEvidence;
  /** Written by the Finish transaction before XR teardown: the geometry is the accepted final snapshot. */
  finalization?: { transactionId: string; committedAtMs: number };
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
