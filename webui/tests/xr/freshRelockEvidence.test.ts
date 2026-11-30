import { describe, expect, it } from 'vitest';
import { freshRelockAnchors } from '../../src/xr/fiducial/freshRelockEvidence';
import { RelockObservations } from '../../src/xr/fiducial/relockObservations';
import { fuseTagObservations, type TagObservation } from '../../src/xr/fiducial/tagObservationFusion';
import { spatiallyAllowedFusion } from '../../src/xr/fiducial/tagSpatialIntegrity';
import { TagObservationStore } from '../../src/xr/fiducial/tagObservationStore';

const sighting = (capturedAtMs: number, x = 1): TagObservation => ({
  tagId: 2, capturedAtMs, positionScan: [x, 1, -1], cameraPosition: [0, 1, 0], cameraForward: [0, 0, -1],
});

describe('Fresh evidence for later Continue', () => {
  it('recovers corroboration without promoting registration confirmation or adding viewpoints', () => {
    const store = new TagObservationStore();
    const buffer = new RelockObservations();
    for (const time of [100, 430, 760, 1090, 1420]) {
      const sample = sighting(time);
      store.insert(sample);
      buffer.record(2, sample);
      buffer.record(2, sample);
    }
    const diverse = fuseTagObservations(store.getObservations(), {minObservations:5,minIndependentViews:3});
    expect(store.retainedCount).toBe(1);
    expect(freshRelockAnchors(diverse, buffer.fuse())[0]).toMatchObject({observationCount:5,independentViewCount:1,confirmed:false});
    expect(buffer.report(buffer.fuse(), [2])[0]).toMatchObject({received:10,duplicateFrames:5,inliers:5,views:1});
  });

  it('counts only corroborated inliers and does not credit a split temporal frame', () => {
    const diverse = fuseTagObservations([sighting(1)]);
    const agreeing = [sighting(1),sighting(2),sighting(3),sighting(4,1.08)];
    expect(freshRelockAnchors(diverse,fuseTagObservations(agreeing))[0].observationCount).toBe(3);
    const shifted = [sighting(1,1.08),sighting(2,1.08),sighting(3,1.08)];
    expect(freshRelockAnchors(diverse,fuseTagObservations(shifted))[0].observationCount).toBe(1);
    const split = [sighting(1),sighting(2),sighting(3,1.5),sighting(4,1.5)];
    expect(freshRelockAnchors(diverse,fuseTagObservations(split))[0].observationCount).toBe(1);
  });

  it.each([false,true])('only excludes a split temporal tag with independent witnesses in both clusters (%s)', independent => {
    const buffer = new RelockObservations();
    const store = new TagObservationStore();
    for (const [index, cameraX] of [0,0.2,4.96,independent ? 5.08 : 4.96].entries()) {
      const sample: TagObservation = {...sighting(100+index,index<2 ? 1 : 1.5),cameraPosition:[cameraX,1,0]};
      buffer.record(2,sample);
      store.insert(sample);
    }
    const raw = buffer.fuse();
    const diverse = fuseTagObservations(store.getObservations());
    expect(raw.byTagId[2]?.frameJump).toBe(true);
    expect(diverse.byTagId[2]?.frameJump).toBe(false);
    const excluded = new Set(buffer.corroboratedJumpIds(raw));
    expect([...excluded]).toEqual(independent ? [2] : []);
    expect(freshRelockAnchors(spatiallyAllowedFusion(diverse,excluded),spatiallyAllowedFusion(raw,excluded)).map(tag=>tag.tagId))
      .toEqual(independent ? [] : [2]);
  });
});
