import { describe, expect, it } from 'vitest';
import { evaluateRelock, RELOCK_MIN_OBSERVATIONS, RELOCK_MIN_VIEWS } from '../../src/xr/fiducial/continuationRelocalization';
import { RelockObservations } from '../../src/xr/fiducial/relockObservations';
import { fuseTagObservations, type TagObservation } from '../../src/xr/fiducial/tagObservationFusion';
import { TagObservationStore } from '../../src/xr/fiducial/tagObservationStore';

const base = [
  { tagId: 1, positionMm: [0, 0, 0] as const, uncertaintyMm: 10 },
  { tagId: 2, positionMm: [300, 0, 0] as const, uncertaintyMm: 10 },
  { tagId: 3, positionMm: [0, 300, 0] as const, uncertaintyMm: 10 },
];

const sighting = (tag: typeof base[number], capturedAtMs: number): TagObservation => ({
  tagId: tag.tagId, capturedAtMs,
  positionScan: [tag.positionMm[0] / 1000, 0, -tag.positionMm[1] / 1000],
  cameraPosition: [0.08, 1.16, -0.1], cameraForward: [0, -0.8, -0.6],
});

describe('Continue evidence from distinct camera frames', () => {
  it('requires novel evidence and a shared recent time window during recovery', () => {
    const observations=new RelockObservations(base);
    for(const tag of base)for(const time of [100,200,300]){
      const sample=sighting(tag,time);
      expect(observations.record(tag.tagId,sample)).toBe(true);
      expect(observations.record(tag.tagId,sample)).toBe(false);
    }
    expect(observations.record(1,null)).toBe(false);
    expect(observations.record(4,{...sighting(base[1],18000),tagId:4})).toBe(false);
    expect(evaluateRelock(base,observations.fuse(300)).phase).toBe('locked');
    observations.record(1,sighting(base[0],18000));
    expect(evaluateRelock(base,observations.fuse(18000)).found).toBe(0);
    expect(observations.replayObservations(18000)).toEqual([sighting(base[0],18000)]);
  });
  it('separates repeated frames from independent views and preserves same-view corroboration', () => {
    const registration = new TagObservationStore();
    const observations = new RelockObservations(base);
    for (const tag of base) {
      for (const timestamp of [100, 430, 760]) {
        const sample = sighting(tag, timestamp);
        registration.insert(sample);
        observations.record(tag.tagId, sample);
        observations.record(tag.tagId, sample);
      }
    }
    const legacy = fuseTagObservations(registration.getObservations(), { minObservations: RELOCK_MIN_OBSERVATIONS, minIndependentViews: RELOCK_MIN_VIEWS });
    expect(evaluateRelock(base, legacy).found).toBe(0);
    const fusion = observations.fuse();
    const result = evaluateRelock(base, fusion);
    expect(result.phase).toBe('locked');
    expect(fusion.byTagId[1]).toMatchObject({ inlierCount: 3, independentViewCount: 1 });
    expect(observations.report(fusion, result.foundTagIds)[0]).toMatchObject({ received: 6, retained: 3, discarded: 3, accepted: 3, views: 1 });
  });

  it('rejects one repeated frame and expires stale samples without requiring simultaneous sightings', () => {
    const observations = new RelockObservations(base);
    for (let i = 0; i < 10; i++) observations.record(1, sighting(base[0], 100));
    expect(evaluateRelock(base, observations.fuse()).found).toBe(0);
    observations.record(1, sighting(base[0], 20000));
    expect(observations.fuse().byTagId[1]?.inlierCount).toBe(1);
    expect(observations.report(observations.fuse(), [])[0]).toMatchObject({ retained: 1, discarded: 10, accepted: 0 });
  });
});
