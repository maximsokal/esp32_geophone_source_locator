import { RELOCK_ADOPT_MAX_SHIFT_MM, RELOCK_MIN_OBSERVATIONS, RELOCK_TAG_RECENCY_MS } from './continuationRelocalization';
import { TAG_LAYOUT_PROVISIONAL_MAX_SPREAD_MM } from './tagLayout';
import type { TagObservation, TagObservationVector3 } from './tagObservationFusion';

const AGREEMENT_M = TAG_LAYOUT_PROVISIONAL_MAX_SPREAD_MM / 1000;
const distance = (a: TagObservationVector3, b: TagObservationVector3) => Math.hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);

interface TagTrack {
  lastMs: number;
  samples: TagObservationVector3[];
  baseline: TagObservationVector3 | null;
  displacement: TagObservationVector3 | null;
  displaced: boolean;
}

/** Each tag gets a fixed reference from separate, agreeing captures. Adjacent shifts cannot move that reference. */
export class TagSpatialIntegrity {
  private readonly tags = new Map<number, TagTrack>();

  observe(observation: TagObservation): TagObservationVector3 | undefined {
    const { tagId, capturedAtMs, positionScan } = observation;
    if (!Number.isInteger(tagId) || tagId < 0 || tagId > 4 || capturedAtMs === undefined ||
        !Number.isFinite(capturedAtMs) || !positionScan.every(Number.isFinite)) return;
    const track = this.tags.get(tagId) ?? { lastMs: -Infinity, samples: [], baseline: null, displacement: null, displaced: false };
    if (capturedAtMs <= track.lastMs) return;
    if (capturedAtMs - track.lastMs > RELOCK_TAG_RECENCY_MS) track.samples = [];
    track.lastMs = capturedAtMs;
    track.displacement = null;
    track.samples.push(positionScan);
    if (track.samples.length > RELOCK_MIN_OBSERVATIONS) track.samples.shift();
    this.tags.set(tagId, track);
    // Moving the baseline requires full initial support. A displacement needs two
    // distinct captures of each of three independently tracked tags.
    const samples = track.baseline === null ? track.samples : track.samples.slice(-2);
    if (samples.length < (track.baseline === null ? RELOCK_MIN_OBSERVATIONS : 2) ||
        !samples.every((a) => samples.every((b) => distance(a, b) <= AGREEMENT_M))) return;
    const centre = [0, 1, 2].map((axis) => samples.reduce((sum, point) => sum + point[axis], 0) /
      samples.length) as [number, number, number];
    track.baseline ??= centre;
    if (distance(centre, track.baseline) * 1000 <= RELOCK_ADOPT_MAX_SHIFT_MM) return;
    track.displacement = [centre[0] - track.baseline[0], centre[1] - track.baseline[1], centre[2] - track.baseline[2]];
    if (track.displaced) return;
    track.displaced = true;
    return track.displacement;
  }

  isDisplaced(tagId: number): boolean { return this.tags.get(tagId)?.displaced === true; }

  commonShift(atMs: number) {
    const candidates = [...this.tags].flatMap(([tagId, track]) => track.displacement === null ||
      atMs - track.lastMs > RELOCK_TAG_RECENCY_MS ? [] : [{ tagId, displacement: track.displacement }]);
    for (let i = 0; i < candidates.length; i++) for (let j = i + 1; j < candidates.length; j++) {
      for (let k = j + 1; k < candidates.length; k++) {
        const triple = [candidates[i], candidates[j], candidates[k]];
        if (triple.every((a) => triple.every((b) => distance(a.displacement, b.displacement) <= AGREEMENT_M))) return triple;
      }
    }
    return null;
  }
}
