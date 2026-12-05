import { RELOCK_MAX_RMS_MM, type HeldRelock } from './continuationRelocalization';
import { assessFreshRelock, freshRelockAnchors } from './freshRelockEvidence';
import type { RelockObservations } from './relockObservations';
import { spatialBaseFromFusion, type SpatialBaseTag } from './spatialRelocalization';
import { frameJumpTagIds } from './tagModeState';
import type { TagObservationFusion } from './tagObservationFusion';
import { spatiallyAllowedFusion, type TagSpatialIntegrity } from './tagSpatialIntegrity';

/** Every mechanism that can take a tag out of the spatial evidence. They must agree: one tag, one verdict. */
export interface SpatialEvidenceSources {
  integrity: TagSpatialIntegrity | null;
  /** Tags whose temporal fusion split into two corroborated clusters (fresh scan). Mutated by `spatialTagEvidence`. */
  corroboratedFreshJumps: Set<number>;
  /** Tags excluded before the Continue lock existed. */
  preLockExclusions: ReadonlySet<number>;
  fresh: RelockObservations | null;
}

export const excludedTagIdSet = (sources: SpatialEvidenceSources, ...fusions: (TagObservationFusion | null)[]): Set<number> => new Set([
  ...sources.integrity?.excludedTagIds() ?? [],
  ...sources.corroboratedFreshJumps,
  ...sources.preLockExclusions,
  ...fusions.flatMap(fusion => fusion === null ? [] : frameJumpTagIds(fusion)),
]);

export function spatialTagEvidence(sources: SpatialEvidenceSources, diverse: TagObservationFusion, relock: TagObservationFusion | null) {
  const temporal = sources.fresh?.fuse() ?? null;
  if (sources.fresh !== null && temporal !== null) for (const id of sources.fresh.corroboratedJumpIds(temporal)) sources.corroboratedFreshJumps.add(id);
  const excluded = excludedTagIdSet(sources, diverse, relock);
  return { fusion: spatiallyAllowedFusion(diverse, excluded), excluded, temporal };
}

/** The tags a spatial recovery may use: the held relock's, or the fresh scan's confirmed anchors that its recent sightings still agree with. */
export function spatialRecoveryBase(sources: SpatialEvidenceSources, diverse: TagObservationFusion, held: HeldRelock | null): SpatialBaseTag[] {
  const evidence = spatialTagEvidence(sources, diverse, held?.fusion ?? null);
  if (held !== null) return spatialBaseFromFusion(spatiallyAllowedFusion(held.fusion, evidence.excluded)).filter(tag => held.usedTagIds.includes(tag.tagId));
  if (evidence.temporal === null) return spatialBaseFromFusion(evidence.fusion);
  const temporal = spatiallyAllowedFusion(evidence.temporal, evidence.excluded);
  const anchors = freshRelockAnchors(evidence.fusion, temporal);
  return assessFreshRelock(anchors).tags.map(tag => {
    const id = tag.tagId as keyof TagObservationFusion['byTagId'];
    const tagEvidence = evidence.fusion.byTagId[id];
    const anchor = anchors.find(value => value.tagId === tag.tagId)!;
    const recent = temporal.byTagId[id];
    const consistent = recent !== undefined && Math.hypot(...recent.positionScan.map((value, i) => value - anchor.positionScan[i])) * 1000 <= RELOCK_MAX_RMS_MM;
    return { ...tag, rotationScan: tagEvidence?.rotationScan ?? (consistent ? recent?.rotationScan : undefined),
      inlierCount: anchor.observationCount, independentViewCount: anchor.independentViewCount };
  });
}
