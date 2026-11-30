import { describe, expect, it } from 'vitest';
import { TagSpatialIntegrity } from '../../src/xr/fiducial/tagSpatialIntegrity';
import posesFromPhone from './fixtures/phone-lab-092846-tag-poses.json';

const anchors = [[0.2, 0.9, -1], [-0.5, 0.9, -1.5], [0.6, 0.9, -2]] as const;

function scan() {
  const evidence = new TagSpatialIntegrity();
  let time = 0;
  const frame = (dy = 0, ids = [0, 1, 2]) => {
    time += 150;
    for (const tagId of ids) {
      const [x, y, z] = anchors[tagId];
      evidence.observe({ tagId, capturedAtMs: time, positionScan: [x, y + dy, z], cameraPosition: [time / 1000, 1.5, 0] });
    }
    return evidence.commonShift(time);
  };
  for (let index = 0; index < 4; index++) frame();
  return { evidence, frame };
}

describe('capture spatial integrity', () => {
  it('keeps the original baseline through two 22 cm tracking steps', () => {
    const { frame } = scan();
    expect(frame(0.22)).toBeNull();
    expect(frame(0.44)).toBeNull();
    expect(frame(0.44)).toEqual(anchors.map((_, tagId) => ({ tagId, displacement: [expect.closeTo(0, 9), expect.closeTo(0.44, 9), 0] })));
  });

  it('aborts on the first 22 cm step when enough tags already corroborate it', () => {
    const { frame } = scan();
    expect(frame(0.22)).toBeNull();
    expect(frame(0.22)).toHaveLength(3);
  });

  it('detects a single common 48 cm step and accumulating gradual drift', () => {
    const stepped = scan();
    expect(stepped.frame(0.48)).toBeNull();
    expect(stepped.frame(0.48)).toHaveLength(3);
    const gradual = scan();
    for (let index = 1; index <= 7; index++) expect(gradual.frame(index * 0.014)).toBeNull();
    expect(gradual.frame(0.112)).toHaveLength(3);
  });

  it('allows normal camera motion and rejects neither an isolated pose nor a single moved sensor', () => {
    const { evidence, frame } = scan();
    for (let index = 0; index < 50; index++) expect(frame()).toBeNull();
    expect(frame(0.46, [0])).toBeNull();
    expect(evidence.isDisplaced(0)).toBe(false);
    expect(frame()).toBeNull();
    expect(frame(0.46, [0])).toBeNull();
    expect(frame(0.46, [0])).toBeNull();
    expect(evidence.isDisplaced(0)).toBe(true);
    expect(evidence.isDisplaced(1)).toBe(false);
    expect(evidence.isDisplaced(2)).toBe(false);
  });

  it.each(['yaw', 'tilt', 'sequential'] as const)('detects a common tracking shift with %s evidence', mode => {
    const { evidence } = scan();
    for (const [tagId, [x, y, z]] of anchors.entries()) {
      const angle = 0.07;
      const [pivotX, pivotY, pivotZ] = anchors[0];
      const positionScan: [number, number, number] = mode === 'yaw'
        ? [pivotX + (x-pivotX)*Math.cos(angle) - (z-pivotZ)*Math.sin(angle), y, pivotZ + (x-pivotX)*Math.sin(angle) + (z-pivotZ)*Math.cos(angle)]
        : mode === 'tilt' ? [x, pivotY - (z-pivotZ)*Math.sin(angle), pivotZ + (z-pivotZ)*Math.cos(angle)] : [x, y + 0.46, z];
      const timestamp = 1000 + (mode === 'sequential' ? tagId * 16000 : 0);
      for (let i = 0; i < 2; i++) evidence.observe({ tagId, capturedAtMs: timestamp + i, positionScan });
    }
    expect(evidence.commonShift(mode === 'sequential' ? 33001 : 1001)).toHaveLength(3);
  });

  it('replays the logged capture times and world positions from the physical scan', () => {
    const evidence = new TagSpatialIntegrity();
    let shifted = null as ReturnType<TagSpatialIntegrity['commonShift']>;
    const firstStep: number[] = [];
    for (const [id, time, position, camera] of posesFromPhone.poses) {
      const capturedAtMs = time as number;
      evidence.observe({ tagId: id as number, capturedAtMs, positionScan: position as [number, number, number],
        cameraPosition: camera as [number, number, number] });
      const shift = evidence.commonShift(capturedAtMs);
      if (capturedAtMs < 140272) {
        expect(shift).toBeNull(); // The sampled poses do not yet confirm a common transform.
        if (evidence.isDisplaced(id as number)) firstStep.push(id as number);
        continue;
      }
      if (shift === null) continue;
      shifted = shift;
      expect(capturedAtMs).toBe(150539);
      break;
    }
    expect([...new Set(firstStep)].sort()).toEqual([0, 3, 4]);
    expect(shifted!.map(({ tagId }) => tagId)).toEqual([0, 4, 3]);
    for (const { displacement } of shifted!) {
      expect(Math.hypot(...displacement)).toBeGreaterThan(0.44);
      expect(Math.hypot(...displacement)).toBeLessThan(0.50);
    }
  });
});
