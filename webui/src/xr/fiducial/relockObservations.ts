import { RELOCK_MIN_OBSERVATIONS, RELOCK_MIN_VIEWS, RELOCK_TAG_RECENCY_MS, type RelockBaseTag } from './continuationRelocalization';
import { clusterTagPositions, fuseTagObservations, TAG_OBSERVATION_MIN_BASELINE_METERS, type TagObservation, type TagObservationFusion } from './tagObservationFusion';

const MAX_SIGHTINGS_PER_TAG = 48;

interface TagSightings {
  received: number;
  validPoses: number;
  duplicateFrames: number;
  lastFrameMs: number;
  lastPoseRejection: string | null;
  samples: TagObservation[];
}

/** Temporal corroboration. The registration reservoir still owns diverse viewpoint evidence. */
export class RelockObservations {
  private readonly baseIds: ReadonlySet<number>;
  private readonly tags = new Map<number, TagSightings>();

  constructor(base?: readonly RelockBaseTag[]) {
    this.baseIds = new Set(base?.map((tag) => tag.tagId) ?? [0, 1, 2, 3, 4]);
  }

  record(tagId: number, observation: TagObservation | null, rejection: string | null = null): boolean {
    if (!Number.isInteger(tagId) || tagId < 0 || tagId > 4) return false;
    let tag = this.tags.get(tagId);
    if (tag === undefined) {
      tag = { received: 0, validPoses: 0, duplicateFrames: 0, lastFrameMs: -Infinity, lastPoseRejection: null, samples: [] };
      this.tags.set(tagId, tag);
    }
    tag.received++;
    if (observation === null) {
      tag.lastPoseRejection = rejection;
      return false;
    }
    tag.validPoses++;
    if (!this.baseIds.has(tagId)) return false;
    const time = observation.capturedAtMs;
    if (time === undefined || !Number.isFinite(time)) return false;
    if (time <= tag.lastFrameMs) {
      tag.duplicateFrames++;
      return false;
    }
    tag.lastFrameMs = time;
    tag.samples.push(observation);
    while (tag.samples.length > MAX_SIGHTINGS_PER_TAG || tag.samples[0].capturedAtMs! < time - RELOCK_TAG_RECENCY_MS) {
      tag.samples.shift();
    }
    return true;
  }

  discardEvidence(): void {
    for (const tag of this.tags.values()) tag.samples = [];
  }

  /** The bounded pose inputs retained by this epoch, for Phone Lab replay. */
  replayObservations(capturedAtMs?: number): TagObservation[] {
    return [...this.tags.values()].flatMap(tag => capturedAtMs === undefined ? tag.samples : tag.samples.filter(sample =>
      sample.capturedAtMs! >= capturedAtMs - RELOCK_TAG_RECENCY_MS && sample.capturedAtMs! <= capturedAtMs));
  }

  fuse(capturedAtMs?: number): TagObservationFusion {
    return fuseTagObservations(this.replayObservations(capturedAtMs), {
      minObservations: RELOCK_MIN_OBSERVATIONS, minIndependentViews: RELOCK_MIN_VIEWS,
    });
  }

  /** A repeated same-view pose alone cannot make the diverse estimate inadmissible. */
  corroboratedJumpIds(fusion: TagObservationFusion): number[] {
    const ids: number[] = [];
    for (const [id, { samples }] of this.tags) {
      if (!fusion.byTagId[id as keyof TagObservationFusion['byTagId']]?.frameJump) continue;
      const clusters = clusterTagPositions(samples.map(sample => sample.positionScan));
      const hasIndependentViews = (cluster: number[]) => cluster.some(first => cluster.some(second => {
        const a = samples[first].cameraPosition, b = samples[second].cameraPosition;
        return a !== undefined && b !== undefined && Math.hypot(a[0]-b[0], a[1]-b[1], a[2]-b[2]) >= TAG_OBSERVATION_MIN_BASELINE_METERS;
      }));
      if (clusters.filter(hasIndependentViews).length >= 2) ids.push(id);
    }
    return ids;
  }

  report(fusion: TagObservationFusion, acceptedIds: readonly number[], usedIds: readonly number[] = []) {
    return [...this.tags.entries()].sort(([a], [b]) => a - b).map(([id, tag]) => {
      const fused = fusion.byTagId[id as keyof TagObservationFusion['byTagId']];
      const inliers = fused?.inlierCount ?? 0;
      const accepted = acceptedIds.includes(id);
      const reason = accepted ? (usedIds.length > 0 && !usedIds.includes(id) ? 'geometry_outlier' : null) : !this.baseIds.has(id) ? 'not_in_base'
        : tag.validPoses === 0 ? 'pose_rejected' : fused?.frameJump ? 'frame_jump' : 'more_evidence';
      return {
        id, received: tag.received, validPoses: tag.validPoses, retained: tag.samples.length,
        discarded: tag.received - tag.samples.length, duplicateFrames: tag.duplicateFrames,
        outliers: tag.samples.length - inliers, inliers, views: fused?.independentViewCount ?? 0,
        accepted: accepted ? inliers : 0, reason, lastPoseRejection: tag.lastPoseRejection,
      };
    });
  }
}
