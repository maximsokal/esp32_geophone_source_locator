import { RELOCK_ADOPT_MAX_SHIFT_MM, RELOCK_ADOPT_MAX_TURN_RAD, RELOCK_MAX_RMS_MM, RELOCK_MIN_DISTANCE_TOLERANCE_MM, RELOCK_MIN_OBSERVATIONS, RELOCK_MIN_TRIANGLE_HEIGHT_MM, RELOCK_TAG_RECENCY_MS } from './continuationRelocalization';
import { TAG_LAYOUT_PROVISIONAL_MAX_SPREAD_MM, triangleHeightMm } from './tagLayout';
import { TAG_OBSERVATION_MIN_BASELINE_METERS, type TagObservation, type TagObservationFusion, type TagObservationVector3 } from './tagObservationFusion';

const AGREEMENT_M = TAG_LAYOUT_PROVISIONAL_MAX_SPREAD_MM / 1000;
const distance = (a: TagObservationVector3, b: TagObservationVector3) => Math.hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
type Vec3 = TagObservationVector3;
const subtract = (a: Vec3, b: Vec3): Vec3 => [a[0] - b[0], a[1] - b[1], a[2] - b[2]];
const dot = (a: Vec3, b: Vec3) => a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
const cross = (a: Vec3, b: Vec3): Vec3 => [a[1]*b[2]-a[2]*b[1], a[2]*b[0]-a[0]*b[2], a[0]*b[1]-a[1]*b[0]];
const unit = (v: Vec3): Vec3 => { const length = Math.hypot(...v); return [v[0]/length, v[1]/length, v[2]/length]; };

function triangleBasis([a, b, c]: readonly Vec3[]): readonly Vec3[] {
  const x = unit(subtract(b, a));
  const z = unit(cross(x, subtract(c, a)));
  return [x, cross(z, x), z];
}

export function spatiallyAllowedFusion(fusion: TagObservationFusion, excluded: ReadonlySet<number>): TagObservationFusion {
  const byTagId: TagObservationFusion['byTagId'] = {};
  for (const tag of Object.values(fusion.byTagId)) {
    if (tag !== undefined && !excluded.has(tag.tagId)) byTagId[tag.tagId as keyof typeof byTagId] = tag;
  }
  return { ...fusion, byTagId };
}

interface TagTrack {
  lastMs: number;
  samples: { position: Vec3; camera?: Vec3 }[];
  baseline: TagObservationVector3 | null;
  centre: Vec3 | null;
  displaced: boolean;
}

/** Each tag gets a fixed reference from separate, agreeing captures. Adjacent shifts cannot move that reference. */
export class TagSpatialIntegrity {
  private readonly tags = new Map<number, TagTrack>();

  observe(observation: TagObservation): TagObservationVector3 | undefined {
    const { tagId, capturedAtMs, positionScan } = observation;
    if (!Number.isInteger(tagId) || tagId < 0 || tagId > 4 || capturedAtMs === undefined ||
        !Number.isFinite(capturedAtMs) || !positionScan.every(Number.isFinite)) return;
    const track = this.tags.get(tagId) ?? { lastMs: -Infinity, samples: [], baseline: null, centre: null, displaced: false };
    if (capturedAtMs <= track.lastMs) return;
    if (capturedAtMs - track.lastMs > RELOCK_TAG_RECENCY_MS) track.samples = [];
    track.lastMs = capturedAtMs;
    track.centre = null;
    track.samples.push({ position: positionScan, camera: observation.cameraPosition });
    if (track.samples.length > RELOCK_MIN_OBSERVATIONS) track.samples.shift();
    this.tags.set(tagId, track);
    // Moving the baseline requires full initial support. A displacement needs two
    // distinct captures of each of three independently tracked tags.
    const samples = track.baseline === null ? track.samples : track.samples.slice(-2);
    if (samples.length < (track.baseline === null ? RELOCK_MIN_OBSERVATIONS : 2) ||
        !samples.every((a) => samples.every((b) => distance(a.position, b.position) <= AGREEMENT_M))) return;
    const centre = [0, 1, 2].map((axis) => samples.reduce((sum, point) => sum + point.position[axis], 0) /
      samples.length) as [number, number, number];
    const baseline = track.baseline ?? centre;
    track.baseline = baseline;
    track.centre = centre;
    if (track.displaced && track.samples.length >= RELOCK_MIN_OBSERVATIONS &&
        track.samples.every(sample => distance(sample.position, baseline) <= AGREEMENT_M)) track.displaced = false;
    if (distance(centre, baseline) * 1000 <= RELOCK_ADOPT_MAX_SHIFT_MM) return;
    if (track.displaced) return;
    // Repeating a bad pose from one view can veto with other tags, but
    // cannot by itself establish that this sensor moved.
    const cameras = track.samples.flatMap(sample => sample.camera !== undefined && distance(sample.position, centre) <= AGREEMENT_M
      ? [sample.camera] : []);
    if (!cameras.some(a => cameras.some(b => distance(a, b) >= TAG_OBSERVATION_MIN_BASELINE_METERS))) return;
    track.displaced = true;
    return subtract(centre, baseline);
  }

  isDisplaced(tagId: number): boolean { return this.tags.get(tagId)?.displaced === true; }

  excludedTagIds(): number[] { return [...this.tags.keys()].filter(id => this.isDisplaced(id)).sort(); }

  commonShift(atMs: number) {
    // Old witnesses can veto a scan, never seed registration. Their last
    // locally corroborated centres must pass the same rigid triangle check.
    const candidates = [...this.tags].flatMap(([tagId, track]) => track.centre === null || track.baseline === null ||
      track.lastMs > atMs ? [] : [{ tagId, baseline: track.baseline, centre: track.centre, time: track.lastMs,
        displacement: subtract(track.centre, track.baseline) }]);
    for (let i = 0; i < candidates.length; i++) for (let j = i + 1; j < candidates.length; j++) {
      for (let k = j + 1; k < candidates.length; k++) {
        const triple = [candidates[i], candidates[j], candidates[k]];
        const shiftsMm = triple.map(({ displacement }) => Math.hypot(...displacement) * 1000);
        if (shiftsMm.filter(shift => shift > RELOCK_MAX_RMS_MM).length < 2) continue;
        const [a, b, c] = triple;
        const result = triple.map(({ tagId, displacement }) => ({ tagId, displacement }));
        const translates = shiftsMm.every(shift => shift > RELOCK_ADOPT_MAX_SHIFT_MM) &&
          triple.every(x => triple.every(y => distance(x.displacement, y.displacement) <= AGREEMENT_M));
        if (translates && triple.every(x => atMs - x.time <= RELOCK_TAG_RECENCY_MS)) return result;
        if (![[a,b], [b,c], [c,a]].every(([x, y]) =>
          Math.abs(distance(x.baseline, y.baseline) - distance(x.centre, y.centre)) * 1000 <= RELOCK_MIN_DISTANCE_TOLERANCE_MM)) continue;
        if (translates) return result;
        const before = triple.map(x => x.baseline);
        const after = triple.map(x => x.centre);
        if (Math.min(triangleHeightMm(before[0], before[1], before[2]), triangleHeightMm(after[0], after[1], after[2])) * 1000 < RELOCK_MIN_TRIANGLE_HEIGHT_MM) continue;
        const from = triangleBasis(before), to = triangleBasis(after);
        const angle = Math.acos(Math.max(-1, Math.min(1, (from.reduce((trace, axis, index) => trace + dot(axis, to[index]), 0) - 1) / 2)));
        if (angle > RELOCK_ADOPT_MAX_TURN_RAD) return result;
      }
    }
    return null;
  }
}
