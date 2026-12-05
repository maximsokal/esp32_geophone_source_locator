import { RELOCK_ADOPT_MAX_SHIFT_MM, RELOCK_ADOPT_MAX_TURN_RAD, RELOCK_MIN_DISTANCE_TOLERANCE_MM, RELOCK_MIN_OBSERVATIONS, RELOCK_MIN_TRIANGLE_HEIGHT_MM, RELOCK_TAG_RECENCY_MS } from './continuationRelocalization';
import { TAG_LAYOUT_PROVISIONAL_MAX_SPREAD_MM, triangleHeightMm } from './tagLayout';
import { TAG_OBSERVATION_MIN_BASELINE_METERS, type TagObservation, type TagObservationFusion, type TagObservationVector3 } from './tagObservationFusion';

const AGREEMENT_M = TAG_LAYOUT_PROVISIONAL_MAX_SPREAD_MM / 1000;
// A repeated pose can carry the same bias. Its measured spread is not a
// calibration, so allow at least the 3 mm perturbation in the review fixture.
const POSITION_UNCERTAINTY_FLOOR_M = 0.003;
/** Maximum age / pairwise skew (ms) for witness centres to be treated as synchronous. */
export const WITNESS_SYNCHRONY_MS = 1000;
/** Maximum duration (ms) a spatial-shift suspicion may remain unresolved if tags disappear. */
export const SUSPICION_TIMEOUT_MS = 4000;
const CORROBORATION_MIN_ROUNDS = 2;
/** Shorter vectors turn by more than the jitter alone allows on a thin triangle (Issue #45, run 114311: 7-8 cm vectors, 6-19 mm jitter). */
export const ROTATION_MIN_VECTOR_LENGTH_M = 0.10;
/** Rotation is not confirmed when the camera path is provably continuous and every tag moved less than this. */
export const ROTATION_CONTINUOUS_POSE_MAX_DISPLACEMENT_M = 0.025;
/** A camera pose step faster than this between two close samples is a pose jump, not hand motion. */
export const CAMERA_PATH_MAX_SPEED_MPS = 4;
/** Samples further apart than this say nothing about speed (tags go out of view between looks): the runtime's own tracking record decides there. */
export const CAMERA_PATH_MAX_STEP_MS = 1500;
const CAMERA_PATH_MAX_ENTRIES = 600;
/** A baseline that agreed with every later reading for this long is established even when seen from one place. */
const BASELINE_HELD_MS = 3000;
/** How long a provisional baseline may be left before it is replaced. */
const BASELINE_GRACE_MS = 1000;
const distance = (a: TagObservationVector3, b: TagObservationVector3) => Math.hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
type Vec3 = TagObservationVector3;
const subtract = (a: Vec3, b: Vec3): Vec3 => [a[0] - b[0], a[1] - b[1], a[2] - b[2]];
const dot = (a: Vec3, b: Vec3) => a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
interface Centre {
  /** Coordinates and uncertainty in metres, in the captured scan frame. */
  position: Vec3;
  uncertainty: number;
  sampleRadiusM: number;
  sampleCount: number;
  firstCaptureMs: number;
  lastCaptureMs: number;
}

interface RotationWitness {
  feature: 'edge' | 'altitude';
  weights: readonly number[];
  angleRad: number;
  lowerBoundRad: number;
  lengthsM: readonly [number, number];
  uncertaintyM: readonly [number, number];
}

export interface SpatialVetoEvidence {
  kind: 'translation' | 'rotation';
  witnesses: readonly { tagId: number; ageMs: number; baseline: Centre; centre: Centre }[];
  triangleHeightsM: readonly [number, number];
  sides: readonly { tagIds: readonly [number, number]; beforeM: number; afterM: number }[];
  rotation?: RotationWitness;
}

export type SpatialShiftStatus = 'none' | 'suspected' | 'confirmed' | 'cleared';

export interface SpatialShiftEvaluation {
  status: SpatialShiftStatus;
  shift: { tagId: number; displacement: Vec3 }[] | null;
  evidence: SpatialVetoEvidence | null;
}

/** The turn of any corresponding vector is a lower bound on the rigid turn.
 * Zero-sum weights cancel translation. Length and coordinate uncertainty give
 * the direction-error cone, including on a thin triangle's short altitude. */
function observedTurn(before: readonly Centre[], after: readonly Centre[], weights: readonly number[], feature: RotationWitness['feature']): RotationWitness | null {
  const vector = (points: readonly Centre[]) => [0, 1, 2].map(axis =>
    points.reduce((sum, point, index) => sum + point.position[axis] * weights[index], 0)) as [number, number, number];
  const radius = (points: readonly Centre[]) => points.reduce((sum, point, index) =>
    sum + point.uncertainty * Math.abs(weights[index]), 0);
  const a = vector(before), b = vector(after);
  const lengthA = Math.hypot(...a), lengthB = Math.hypot(...b);
  const errorA = radius(before), errorB = radius(after);
  if (lengthA <= errorA || lengthB <= errorB) return null;
  if (Math.min(lengthA, lengthB) < ROTATION_MIN_VECTOR_LENGTH_M) return null;
  const angleRad = Math.acos(Math.max(-1, Math.min(1, dot(a, b) / (lengthA * lengthB))));
  const lowerBoundRad = angleRad - Math.asin(errorA / lengthA) - Math.asin(errorB / lengthB);
  return lowerBoundRad > RELOCK_ADOPT_MAX_TURN_RAD
    ? { feature, weights, angleRad, lowerBoundRad, lengthsM: [lengthA, lengthB], uncertaintyM: [errorA, errorB] }
    : null;
}

function observableRotation(before: readonly Centre[], after: readonly Centre[]): RotationWitness | null {
  const sides = [
    { start: 0, end: 1, opposite: 2 },
    { start: 1, end: 2, opposite: 0 },
    { start: 2, end: 0, opposite: 1 },
  ];
  for (const { start, end, opposite } of sides) {
    const edge = subtract(before[end].position, before[start].position);
    const weights = [0, 0, 0];
    weights[start] = -1;
    weights[end] = 1;
    const turnOnEdge = observedTurn(before, after, weights, 'edge');
    if (turnOnEdge !== null) return turnOnEdge;
    // Use the same affine combination in both captures so the altitude
    // vector rotates with the triangle and preserves the uncertainty bound.
    const t = dot(subtract(before[opposite].position, before[start].position), edge) / dot(edge, edge);
    weights[start] = t - 1;
    weights[end] = -t;
    weights[opposite] = 1;
    const turnOnAltitude = observedTurn(before, after, weights, 'altitude');
    if (turnOnAltitude !== null) return turnOnAltitude;
  }
  return null;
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
  samples: { position: Vec3; camera?: Vec3; capturedAtMs: number }[];
  baseline: Centre | null;
  /** Run 181458: a baseline seen from one short look is provisional and is replaced, not defended. These record what it has been seen from. */
  departedSinceMs?: number;
  baselineSupport?: { position: Vec3; camera?: Vec3; capturedAtMs: number }[];
  centre: Centre | null;
  displaced: boolean;
}

/** Each tag gets a fixed reference from separate, agreeing captures. Adjacent shifts cannot move that reference. */
export class TagSpatialIntegrity {
  private readonly tags = new Map<number, TagTrack>();
  private cameraPath: { ms: number; position: Vec3 }[] = [];
  private lastDiscontinuityMs = -Infinity;
  private suspicion: {
    startedAtMs: number;
    lastWitnessMs: Map<number, number>;
    corroborations: number;
    /** The timeout elapsed once and was reported. The suspicion itself stays: elapsed time neither proves nor clears a shift. */
    unresolvedReported?: boolean;
  } | null = null;

  /** Reset all witness state and baselines (e.g. after verified spatial recovery). */
  rebase(): void {
    this.tags.clear();
    this.cameraPath = [];
    this.lastDiscontinuityMs = -Infinity;
    this.suspicion = null;
  }

  /** The runtime reports lost tracking, a reset origin or an interrupted epoch at this time (same clock as capturedAtMs). */
  noteDiscontinuity(atMs: number): void {
    if (Number.isFinite(atMs)) this.lastDiscontinuityMs = Math.max(this.lastDiscontinuityMs, atMs);
  }

  /**
   * True only with affirmative evidence: camera samples exist inside [fromMs,toMs], the runtime reported no tracking loss since fromMs, and
   * no close pair of samples shows a pose jump. Long gaps are not a break by themselves: tags leave the view between looks.
   */
  private cameraPathContinuous(fromMs: number, toMs: number): boolean {
    if (this.lastDiscontinuityMs >= fromMs) return false;
    const path = this.cameraPath.filter(entry => entry.ms >= fromMs && entry.ms <= toMs);
    if (path.length < 2) return false;
    for (let i = 1; i < path.length; i++) {
      const dt = path[i].ms - path[i - 1].ms;
      if (dt <= CAMERA_PATH_MAX_STEP_MS && distance(path[i].position, path[i - 1].position) / Math.max(dt, 1) * 1000 > CAMERA_PATH_MAX_SPEED_MPS) return false;
    }
    return true;
  }

  /** Clear active suspicion without discarding valid baselines. */
  clearSuspicion(): void {
    this.suspicion = null;
  }

  isSuspected(): boolean {
    return this.suspicion !== null;
  }

  /**
   * True once, when an active suspicion has been open longer than SUSPICION_TIMEOUT_MS without fresh, mutually consistent clearance
   * (e.g. the tags left the view). The suspicion is NOT cleared: with geometry still unproven, the capture stays paused until the known
   * tags are seen together again (clearance) or confirm the shift. The caller only reports it.
   */
  checkSuspicionTimeout(atMs: number): boolean {
    if (this.suspicion === null || this.suspicion.unresolvedReported === true) return false;
    if (atMs - this.suspicion.startedAtMs <= SUSPICION_TIMEOUT_MS) return false;
    this.suspicion.unresolvedReported = true;
    return true;
  }

  observe(observation: TagObservation): TagObservationVector3 | undefined {
    const { tagId, capturedAtMs, positionScan } = observation;
    if (!Number.isInteger(tagId) || tagId < 0 || tagId > 4 || capturedAtMs === undefined ||
        !Number.isFinite(capturedAtMs) || !positionScan.every(Number.isFinite)) return;
    const track = this.tags.get(tagId) ?? { lastMs: -Infinity, samples: [], baseline: null, centre: null, displaced: false };
    if (capturedAtMs <= track.lastMs) return;
    if (capturedAtMs - track.lastMs > RELOCK_TAG_RECENCY_MS) track.samples = [];
    track.lastMs = capturedAtMs;
    track.centre = null;
    if (observation.cameraPosition !== undefined && observation.cameraPosition.every(Number.isFinite) &&
        (this.cameraPath.length === 0 || capturedAtMs > this.cameraPath[this.cameraPath.length - 1].ms)) {
      this.cameraPath.push({ ms: capturedAtMs, position: observation.cameraPosition });
      if (this.cameraPath.length > CAMERA_PATH_MAX_ENTRIES) this.cameraPath.shift();
    }
    track.samples.push({ position: positionScan, camera: observation.cameraPosition, capturedAtMs });
    if (track.samples.length > RELOCK_MIN_OBSERVATIONS) track.samples.shift();
    this.tags.set(tagId, track);
    // Moving the baseline requires full initial support. A displacement needs two
    // distinct captures of each of three independently tracked tags.
    const newestSample = track.samples[track.samples.length - 1];
    const samples = track.baseline === null ? track.samples : track.samples.slice(-2);
    if (samples.length < (track.baseline === null ? RELOCK_MIN_OBSERVATIONS : 2) ||
        !samples.every((a) => samples.every((b) => distance(a.position, b.position) <= AGREEMENT_M))) return;
    const centre = [0, 1, 2].map((axis) => samples.reduce((sum, point) => sum + point.position[axis], 0) /
      samples.length) as [number, number, number];
    const sampleRadiusM = Math.max(...samples.map(sample => distance(sample.position, centre)));
    track.centre = {
      position: centre, uncertainty: Math.max(POSITION_UNCERTAINTY_FLOOR_M, sampleRadiusM),
      sampleRadiusM, sampleCount: samples.length, firstCaptureMs: samples[0].capturedAtMs, lastCaptureMs: capturedAtMs,
    };
    // A baseline defends itself only after it agreed with every later reading for a few seconds. Until then it is provisional:
    // three 330 ms samples of one short look agree with each other whatever the world is doing.
    const fresh = (sample: typeof newestSample) => ({ position: sample.position, camera: sample.camera, capturedAtMs: sample.capturedAtMs });
    if (track.baseline === null || track.baseline === track.centre) {
      track.baseline = track.centre;
      track.baselineSupport = samples.map(fresh);
    } else if (distance(newestSample.position, track.baseline.position) <= AGREEMENT_M) {
      track.baselineSupport = [...(track.baselineSupport ?? []), fresh(newestSample)].slice(-48);
    }
    const established = (): boolean => {
      const support = track.baselineSupport ?? [];
      // No camera positions: a look cannot be judged. That is not evidence of independent viewpoints either, so the baseline is defended
      // exactly as before this rule existed.
      if (support.some(entry => entry.camera === undefined)) return true;
      return support[support.length - 1].capturedAtMs - support[0].capturedAtMs >= BASELINE_HELD_MS;
    };
    // Other tags leaving their baselines at the same time is a tracking shift, not this tag settling: the baseline is then defended.
    const sharedShift = [...this.tags.entries()].some(([id, other]) => id !== tagId && other.baseline !== null && other.centre !== null &&
      distance(other.centre.position, other.baseline.position) * 1000 > RELOCK_ADOPT_MAX_SHIFT_MM &&
      capturedAtMs - other.centre.lastCaptureMs <= RELOCK_TAG_RECENCY_MS);
    const departed = distance(centre, track.baseline.position) * 1000 > RELOCK_ADOPT_MAX_SHIFT_MM;
    if (!departed) track.departedSinceMs = undefined;
    else if (!established() && !sharedShift && capturedAtMs - track.baseline.lastCaptureMs <= RELOCK_TAG_RECENCY_MS) {
      track.departedSinceMs ??= capturedAtMs;
      // A provisional baseline is not defended at once: the tag may still be settling (tag 0 moved 18 cm in the first 20 s of run 181458).
      // Only a departure that persists past the grace period moves the baseline to the newer agreeing look. An established baseline, or a
      // departure shared by other tags, is never moved. Limit: a sensor carried away right after one short first look cannot be told
      // from settling by tag data alone.
      if (capturedAtMs - track.departedSinceMs < BASELINE_GRACE_MS) return;
      track.baseline = track.centre; track.displaced = false; track.departedSinceMs = undefined;
      track.baselineSupport = samples.map(fresh);
    }
    const baseline = track.baseline.position;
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

  /** Candidate triples refused by the last commonShift call (bounded); for diagnostics only. */
  rejectedCandidates: { tagIds: number[]; reason: 'stale_witness'; ageMs: number[]; skewMs: number }[] = [];

  commonShift(atMs: number, onVeto?: (shift: { tagId: number; displacement: Vec3 }[], evidence: SpatialVetoEvidence) => void) {
    // Old witnesses can veto a scan, never seed registration. Their last
    // locally corroborated centres must pass the same rigid triangle check.
    this.rejectedCandidates = [];
    const candidates = [...this.tags].flatMap(([tagId, track]) => track.centre === null || track.baseline === null ||
      track.lastMs > atMs ? [] : [{ tagId, baseline: track.baseline, centre: track.centre, time: track.lastMs,
        displacement: subtract(track.centre.position, track.baseline.position) }]);
    for (let i = 0; i < candidates.length; i++) for (let j = i + 1; j < candidates.length; j++) {
      for (let k = j + 1; k < candidates.length; k++) {
        const triple = [candidates[i], candidates[j], candidates[k]];
        const [a, b, c] = triple;
        const result = triple.map(({ tagId, displacement }) => ({ tagId, displacement }));
        // One tracking jump happens once: every witness must have its baseline reading before any witness's new reading. Three agreeing
        // displacements that were each completed at a different time (A moved at 1-2 s, B at 20-21 s) are separate events, not one jump.
        const oneEvent = Math.max(...triple.map(x => x.baseline.lastCaptureMs)) <= Math.min(...triple.map(x => x.centre.lastCaptureMs));
        const translates = oneEvent && triple.every(({ displacement }) => Math.hypot(...displacement) * 1000 > RELOCK_ADOPT_MAX_SHIFT_MM) &&
          triple.every(x => triple.every(y => distance(x.displacement, y.displacement) <= AGREEMENT_M));
        // A single moved sensor is not evidence of a common rotation. Judge
        // movement against the two position estimates, not the relock RMS.
        const rotates = triple.filter(({ displacement, baseline, centre }) =>
          Math.hypot(...displacement) > baseline.uncertainty + centre.uncertainty).length >= 2;
        if (!translates && !rotates) continue;
        const pairs = [[a,b], [b,c], [c,a]];
        const triangleHeights = (): [number, number] => [
          triangleHeightMm(a.baseline.position, b.baseline.position, c.baseline.position),
          triangleHeightMm(a.centre.position, b.centre.position, c.centre.position),
        ];
        const report = (triangleHeightsM: readonly [number, number], rotation?: RotationWitness) => {
          onVeto?.(result, {
            kind: rotation === undefined ? 'translation' : 'rotation',
            witnesses: triple.map(({ tagId, time, baseline, centre }) => ({ tagId, ageMs: atMs - time, baseline, centre })),
            triangleHeightsM,
            sides: pairs.map(([x, y]) => ({
              tagIds: [x.tagId, y.tagId],
              beforeM: distance(x.baseline.position, y.baseline.position),
              afterM: distance(x.centre.position, y.centre.position),
            })),
            rotation,
          });
          return result;
        };
        if (translates && triple.every(x => atMs - x.time <= RELOCK_TAG_RECENCY_MS)) return report(triangleHeights());
        if (!pairs.every(([x, y]) =>
          Math.abs(distance(x.baseline.position, y.baseline.position) - distance(x.centre.position, y.centre.position)) * 1000 <= RELOCK_MIN_DISTANCE_TOLERANCE_MM)) continue;
        const heights = triangleHeights();
        if (translates) return report(heights);
        if (Math.min(...heights) * 1000 < RELOCK_MIN_TRIANGLE_HEIGHT_MM) continue;
        // Issue #45: a rotation is only credible when its witnesses were seen together. A tag last seen
        // long ago says nothing about where the scan is now, so it can neither prove nor disprove a shift.
        // (A translation needs no such rule: three displacement vectors that agree within 5 cm and exceed 10 cm corroborate each other,
        // and the physical 160448 replay is a real translation seen one tag after another.)
        const witnessTimes = triple.map(x => x.time);
        const staleWitness = triple.find(x => atMs - x.time > WITNESS_SYNCHRONY_MS);
        if (staleWitness !== undefined || Math.max(...witnessTimes) - Math.min(...witnessTimes) > WITNESS_SYNCHRONY_MS) {
          if (this.rejectedCandidates.length < 8) this.rejectedCandidates.push({
            tagIds: triple.map(x => x.tagId), reason: 'stale_witness', ageMs: triple.map(x => Math.round(atMs - x.time)),
            skewMs: Math.round(Math.max(...witnessTimes) - Math.min(...witnessTimes)),
          });
          continue;
        }
        const rotation = observableRotation(triple.map(x => x.baseline), triple.map(x => x.centre));
        if (rotation !== null) {
          // Tags that stayed within noise while the camera pose stayed continuous are jitter, not a moved scan.
          const maxDisplacement = Math.max(...triple.map(({ displacement }) => Math.hypot(...displacement)));
          const fromMs = Math.min(...triple.map(x => x.baseline.lastCaptureMs));
          const toMs = Math.max(...triple.map(x => x.centre.lastCaptureMs));
          if (maxDisplacement <= ROTATION_CONTINUOUS_POSE_MAX_DISPLACEMENT_M && this.cameraPathContinuous(fromMs, toMs)) continue;
          return report(heights, rotation);
        }
      }
    }
    return null;
  }

  /**
   * Evidence-based suspicion -> corroboration -> confirmation/clearance state machine.
   * An isolated noisy or asynchronous triangle triggers temporary 'suspected' isolation
   * rather than an immediate irreversible veto.
   */
  evaluateSpatialShift(
    atMs: number,
    onConfirmed?: (shift: { tagId: number; displacement: Vec3 }[], evidence: SpatialVetoEvidence) => void,
    onSuspected?: (shift: { tagId: number; displacement: Vec3 }[], evidence: SpatialVetoEvidence) => void,
  ): SpatialShiftEvaluation {
    let evidence: SpatialVetoEvidence | null = null;
    const shift = this.commonShift(atMs, (_s, ev) => { evidence = ev; });

    if (shift === null || evidence === null) {
      if (this.suspicion !== null) {
        // Clear suspicion ONLY when ALL suspected witnesses (at least 3) have fresh,
        // temporally synchronous observations after suspicion began that agree with their baselines.
        const witnessEntries = [...this.suspicion.lastWitnessMs.entries()];
        const freshWitnessTracks = witnessEntries.flatMap(([tagId]) => {
          const track = this.tags.get(tagId);
          if (
            track === undefined ||
            track.centre === null ||
            track.baseline === null ||
            track.displaced ||
            track.lastMs <= this.suspicion!.startedAtMs ||
            atMs - track.lastMs > WITNESS_SYNCHRONY_MS ||
            distance(track.centre.position, track.baseline.position) * 1000 > RELOCK_ADOPT_MAX_SHIFT_MM
          ) {
            return [];
          }
          return [track];
        });
        const allCleared = freshWitnessTracks.length >= 3 && freshWitnessTracks.length === witnessEntries.length;
        const times = freshWitnessTracks.map((t) => t.centre!.lastCaptureMs);
        const synchronousClearance = allCleared && (Math.max(...times) - Math.min(...times) <= WITNESS_SYNCHRONY_MS);
        if (synchronousClearance) {
          this.suspicion = null;
          return { status: 'cleared', shift: null, evidence: null };
        }
        // Silence is not proof of corruption and not proof of validity: stay suspected, never confirm.
        return { status: 'suspected', shift: null, evidence: null };
      }
      return { status: 'none', shift: null, evidence: null };
    }

    const ev = evidence as SpatialVetoEvidence;
    const maxAgeMs = Math.max(...ev.witnesses.map(w => w.ageMs));
    const captureTimes = ev.witnesses.map(w => w.centre.lastCaptureMs);
    const ageSpreadMs = Math.max(...captureTimes) - Math.min(...captureTimes);
    const isSynchronous = maxAgeMs <= WITNESS_SYNCHRONY_MS && ageSpreadMs <= WITNESS_SYNCHRONY_MS;

    if (this.suspicion === null) {
      // A synchronous rigid translation > RELOCK_ADOPT_MAX_SHIFT_MM across 3 fresh witnesses
      // is already corroborated by 2+ independent samples per tag; confirm immediately.
      if (isSynchronous && ev.kind === 'translation') {
        onConfirmed?.(shift, ev);
        return { status: 'confirmed', shift, evidence: ev };
      }
      this.suspicion = {
        startedAtMs: atMs,
        lastWitnessMs: new Map(ev.witnesses.map(w => [w.tagId, w.centre.lastCaptureMs])),
        corroborations: 0,
      };
      onSuspected?.(shift, ev);
      return { status: 'suspected', shift, evidence: ev };
    }

    // Count how many witness tags received fresh observations after suspicion began.
    let updatedWitnesses = 0;
    for (const w of ev.witnesses) {
      const prevMs = this.suspicion.lastWitnessMs.get(w.tagId) ?? -Infinity;
      if (w.centre.lastCaptureMs > prevMs) {
        updatedWitnesses += 1;
        this.suspicion.lastWitnessMs.set(w.tagId, w.centre.lastCaptureMs);
      }
    }

    if (updatedWitnesses >= 2 || (updatedWitnesses >= 1 && isSynchronous)) {
      this.suspicion.corroborations += 1;
    }

    // Asynchronous / stale witnesses must be refreshed into a synchronous or multi-round corroborated
    // observation before confirming a spatial veto.
    const requiredCorroborations = isSynchronous ? 1 : CORROBORATION_MIN_ROUNDS;
    if (this.suspicion.corroborations >= requiredCorroborations && (isSynchronous || updatedWitnesses >= 2)) {
      this.suspicion = null;
      onConfirmed?.(shift, ev);
      return { status: 'confirmed', shift, evidence: ev };
    }

    // Elapsed time alone is neither corroboration nor clearance: stay suspected until fresh independent witnesses decide.

    return { status: 'suspected', shift, evidence: ev };
  }
}
