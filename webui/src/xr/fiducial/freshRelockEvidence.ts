import { assessRelockBase, RELOCK_MIN_OBSERVATIONS, RELOCK_MIN_VIEWS } from './continuationRelocalization';
import { tagSensorAnchorsFromFusion, type TagSensorAnchor } from './liveTagTracker';
import { buildTagLayout, TAG_LAYOUT_PROVISIONAL_MAX_SPREAD_MM } from './tagLayout';
import type { TagObservationFusion } from './tagObservationFusion';
import { tagPositionsFromLayout } from './tagPositionsArtifact';

/** Credit agreeing captures to the same position estimate. Independent views and registration confirmation still come from diverse evidence. */
export function freshRelockAnchors(diverse: TagObservationFusion, temporal: TagObservationFusion): TagSensorAnchor[] {
  return tagSensorAnchorsFromFusion(diverse).flatMap((anchor) => {
    const id = anchor.tagId as keyof TagObservationFusion['byTagId'];
    const position = diverse.byTagId[id];
    const recent = temporal.byTagId[id];
    if (position === undefined || position.frameJump) return [];
    const agreement = recent === undefined ? Infinity : Math.hypot(...recent.positionScan.map((value, axis) => value - position.positionScan[axis]), recent.spreadM) * 1000;
    const corroborated = recent !== undefined && !recent.frameJump && recent.inlierCount >= RELOCK_MIN_OBSERVATIONS &&
      recent.independentViewCount >= RELOCK_MIN_VIEWS && position.independentViewCount >= RELOCK_MIN_VIEWS &&
      agreement <= TAG_LAYOUT_PROVISIONAL_MAX_SPREAD_MM;
    return [{
      ...anchor, observationCount: Math.max(position.inlierCount, corroborated ? recent.inlierCount : 0),
      spreadM: corroborated ? Math.max(position.spreadM, agreement / 1000) : position.spreadM,
    }];
  });
}

export function assessFreshRelock(anchors: readonly TagSensorAnchor[]) {
  const { layout } = buildTagLayout(anchors);
  const previewId = 'fresh-preview';
  return assessRelockBase(layout === null ? null : tagPositionsFromLayout(layout, previewId, 0), previewId);
}
