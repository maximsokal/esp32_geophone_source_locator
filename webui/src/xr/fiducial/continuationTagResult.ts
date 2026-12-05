import type { LocalizationSessionGeometry } from '../../api/deviceApi';
import { continuationTagFusion, type RelockTransform, type SavedRelockPosition } from './continuationRelocalization';
import { geophonePositionsFromTags, geophonePositionsRegistrationBlock } from './geophonePositions';
import { tagSensorAnchorsFromFusion } from './liveTagTracker';
import { defaultRegistrationTagSizes } from './registrationArtifact';
import { registerSensorToScan } from './rigidRegistration';
import { registrationArtifactFromResult } from './tagModeState';
import type { TagObservationFusion } from './tagObservationFusion';

export interface ContinuationTagEvidence {
  fusion: TagObservationFusion;
  geometryGeneration: number | null;
}

export function makeTagRegistration(fusion: TagObservationFusion, geometry: LocalizationSessionGeometry, generation: number) {
  const result = registerSensorToScan({tags:fusion.byTagId,geometry,geometryComputedAtMs:generation});
  const geophones = geometry.provenance?.topology_mode === 'remote_only'
    ? geophonePositionsRegistrationBlock(geophonePositionsFromTags({tags:fusion.byTagId})) : null;
  const artifact = registrationArtifactFromResult(result,fusion,defaultRegistrationTagSizes(),generation,Date.now(),null,undefined,geophones);
  return { artifact, label: geophones === null ? result : {...result,geophone_positions:geophones} };
}

export function resolveContinuationTags(evidence: ContinuationTagEvidence, geometry: LocalizationSessionGeometry | null,
  transform: RelockTransform, saved: readonly SavedRelockPosition[], expectedGeneration?: number | null) {
  const fusion = continuationTagFusion(evidence.fusion,saved,transform);
  return {
    anchors:tagSensorAnchorsFromFusion(fusion),
    // Visual tag evidence is always kept; only the localization registration needs a matching geometry generation.
    registration:geometry === null || evidence.geometryGeneration === null ||
      (expectedGeneration !== undefined && expectedGeneration !== evidence.geometryGeneration) ? null :
      makeTagRegistration(fusion,geometry,evidence.geometryGeneration).artifact,
    remoteOnly:geometry?.provenance?.topology_mode === 'remote_only',
  };
}
