import { describe, expect, it } from 'vitest';
import { resolveContinuationTags } from '../../src/xr/fiducial/continuationTagResult';
import { fuseTagObservations } from '../../src/xr/fiducial/tagObservationFusion';

/* Issue #45 (SCAN_CHECKPOINT_RECOVERY_REJECTED / geometry_generation_mismatch): visual tag evidence must survive a changed BLE geometry generation. */
describe('visual tag evidence vs localization geometry generation', () => {
  const fusion = fuseTagObservations([1, 2, 3, 4].flatMap(tagId => Array.from({ length: 6 }, (_, i) => ({
    tagId, positionScan: [tagId * 0.1, 0.8, -0.3] as const, cameraPosition: [i * 0.2, 0, 0] as const, capturedAtMs: i + 1,
  }))));
  const identity = { rotation: [0, 0, 0, 1], translation: [0, 0, 0] } as never;

  it('keeps the markers when the generation differs and when no localization geometry exists', () => {
    const changed = resolveContinuationTags({ fusion, geometryGeneration: 111 }, null, identity, [], 222);
    expect(changed.anchors.length).toBeGreaterThan(0);
    expect(changed.registration).toBeNull();
    const visualOnly = resolveContinuationTags({ fusion, geometryGeneration: null }, null, identity, [], 222);
    expect(visualOnly.anchors.map(a => a.tagId)).toEqual(changed.anchors.map(a => a.tagId));
  });
});
