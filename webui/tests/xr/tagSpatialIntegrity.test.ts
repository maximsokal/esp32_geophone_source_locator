import { describe, expect, it } from 'vitest';
import { TagSpatialIntegrity } from '../../src/xr/fiducial/tagSpatialIntegrity';
import posesFromPhone from './fixtures/phone-lab-092846-tag-poses.json';
import physicalShift from './fixtures/phone-lab-160448-spatial-shift.json';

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
  it('reproduces the exact 160448 veto on the logged tag centres without a reference-space reset', () => {
    const integrity = new TagSpatialIntegrity();
    // The physical log retains centres and uncertainty, not every raw sample.
    const { tags } = integrity as unknown as {tags: Map<number, unknown>};
    for (const {tagId,baseline,centre} of physicalShift.evidence.witnesses) {
      tags.set(tagId,{baseline,centre,lastMs:centre.lastCaptureMs,samples:[],displaced:false});
    }
    let reported: unknown;
    expect(integrity.commonShift(physicalShift.capturedAtMs,(_,evidence)=>{reported=evidence;})).toEqual(physicalShift.shift);
    expect(reported).toEqual(physicalShift.evidence);
  });
  it('TRANSLATION-EVENT-01: three consistent displacements completed in different time intervals are not one jump', () => {
    const integrity = new TagSpatialIntegrity();
    const { tags } = integrity as unknown as { tags: Map<number, unknown> };
    const reading = (position: [number, number, number], at: number) => ({ position, uncertainty: 0.005, sampleRadiusM: 0.002, sampleCount: 2, firstCaptureMs: at - 300, lastCaptureMs: at });
    // every tag moved the same 30 cm, but tag 0 at 1-2 s, tag 1 at 6-7 s, tag 2 at 11-12 s; the latest reading is fresh for all
    [[0, 1000, 2000], [1, 6000, 7000], [2, 11000, 12000]].forEach(([tagId, from, to]) => {
      const [x, y, z] = anchors[tagId];
      tags.set(tagId, { baseline: reading([x, y, z], from), centre: reading([x, y + 0.3, z], to), lastMs: to, samples: [], displaced: false });
    });
    expect(integrity.commonShift(12500)).toBeNull();
  });

  it('TRANSLATION-EVENT-02: the same three displacements within one event interval are still a jump', () => {
    const integrity = new TagSpatialIntegrity();
    const { tags } = integrity as unknown as { tags: Map<number, unknown> };
    const reading = (position: [number, number, number], at: number) => ({ position, uncertainty: 0.005, sampleRadiusM: 0.002, sampleCount: 2, firstCaptureMs: at - 300, lastCaptureMs: at });
    [[0, 1000, 5000], [1, 1500, 5500], [2, 2000, 6000]].forEach(([tagId, from, to]) => {
      const [x, y, z] = anchors[tagId];
      tags.set(tagId, { baseline: reading([x, y, z], from), centre: reading([x, y + 0.3, z], to), lastMs: to, samples: [], displaced: false });
    });
    expect(integrity.commonShift(6200)).toHaveLength(3);
  });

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

it('does not mistake 3 mm error on a 31 mm altitude for a common rotation', () => {
  const evidence=new TagSpatialIntegrity();
  const before = [[0,0,0],[1,0,0],[0.5,0.031,0]] as const;
  const after = [[0.03,0,0],[1.03,0,0],[0.53,0.031,0.003]] as const;
  for (let t=1; t<=5; t++) for (let tagId=0; tagId<3; tagId++) {
    evidence.observe({tagId,capturedAtMs:t,positionScan:(t<=3 ? before : after)[tagId]});
  }
  expect(evidence.commonShift(5)).toBeNull();
});

it.each(['normal', 'thin', 'rotation', 'translation', 'combined'] as const)(
  'classifies %s across deterministic noise and bias', mode => {
    for (let seed = 1; seed <= 24; seed++) {
      const evidence = new TagSpatialIntegrity();
      const points = mode === 'thin' ? [[0,0,0],[1,0,0],[0.5,0.031,0]] : [[0,0,0],[1.2,0.24,0],[0.35,0.65,0.1]];
      const angle = mode === 'rotation' ? 0.14 : mode === 'combined' ? 0.18 : 0;
      const translation = mode === 'translation' ? 0.24 : mode === 'combined' ? 0.12 : mode === 'thin' ? 0.03 : 0;
      let random = seed;
      const noise = () => {
        random = (Math.imul(random, 1664525) + 1013904223) >>> 0;
        return (random / 2**32 - 0.5) * 0.002;
      };
      for (let frame = 1; frame <= 8; frame++) {
        for (const [tagId, [x,y,z]] of points.entries()) {
          const position: [number,number,number] = frame <= 4
            ? [x, y, z]
            : [x+translation, y*Math.cos(angle)-z*Math.sin(angle),
              y*Math.sin(angle)+z*Math.cos(angle)+(mode === 'thin' && tagId === 2 ? 0.003 : 0)];
          evidence.observe({tagId, capturedAtMs:frame*250,
            positionScan: [position[0]+noise(),position[1]+noise(),position[2]+noise()], cameraPosition: [frame*0.15, 0.1, 0]});
        }
        if (frame < 5 || mode === 'normal' || mode === 'thin') expect(evidence.commonShift(frame*250)).toBeNull();
      }
      expect(evidence.commonShift(2000) !== null).toBe(mode !== 'normal' && mode !== 'thin');
    }
  },
);

it('detects a compact 0.1 rad turn below 20 mm per marker', () => {
  const before = [[0.18, 0, 0], [-0.09, 0.15588457268119896, 0], [-0.09, -0.15588457268119896, 0]];
  const angle = 0.1;
  const evidence = new TagSpatialIntegrity();
  for (let frame = 1; frame <= 5; frame++) {
    for (const [tagId, [x, y, z]] of before.entries()) {
      const positionScan: [number, number, number] = frame <= 3 ? [x, y, z]
        : [x * Math.cos(angle) - y * Math.sin(angle), x * Math.sin(angle) + y * Math.cos(angle), z];
      evidence.observe({ tagId, capturedAtMs: frame, positionScan });
    }
    if (frame < 5) expect(evidence.commonShift(frame)).toBeNull();
  }
  const reports: unknown[] = [];
  expect(evidence.commonShift(5, (_shift, report) => reports.push(report))?.map(({tagId}) => tagId)).toEqual([0, 1, 2]);
  expect(reports).toEqual([expect.objectContaining({
    kind: 'rotation',
    triangleHeightsM: [expect.closeTo(0.27, 8), expect.closeTo(0.27, 8)],
    witnesses: [0, 1, 2].map(tagId => expect.objectContaining({
      tagId, ageMs: 0,
      baseline: expect.objectContaining({firstCaptureMs: 1, lastCaptureMs: 3, sampleCount: 3, uncertainty: 0.003}),
      centre: expect.objectContaining({firstCaptureMs: 4, lastCaptureMs: 5, sampleCount: 2, uncertainty: 0.003}),
    })),
    rotation: expect.objectContaining({
      feature: 'edge', weights: [-1, 1, 0], angleRad: expect.closeTo(0.1, 8),
      lowerBoundRad: expect.closeTo(0.0615076, 6), uncertaintyM: [0.006, 0.006],
    }),
  })]);
});

it('reproduces the exact 201951 spatial-veto on logged G4/G3/G1 witnesses', () => {
  const evidence = new TagSpatialIntegrity();
  // Baseline captures (t = 24572..25363 for G4/G3, t = 33115..38214 for G1)
  for (const [offset, t] of [[0, 24572.7], [0.001, 24950], [-0.001, 25363.1]] as const) {
    evidence.observe({ tagId: 4, capturedAtMs: t, positionScan: [-0.545189 + offset, 0.794968, -0.400253] });
    evidence.observe({ tagId: 3, capturedAtMs: t, positionScan: [-0.491413 + offset, 0.797394, -0.355094] });
  }
  for (const [offset, t] of [[0, 33115.3], [0.001, 35500], [-0.001, 38214.2]] as const) {
    evidence.observe({ tagId: 1, capturedAtMs: t, positionScan: [-0.494293 + offset, 0.803722, -0.504025] });
  }
  // Later asynchronous centres: G4/G3 at 90578..91964.3 ms, G1 at 94433.5..94774 ms (ageMs = 2809.7 ms)
  for (const [t, g4, g3] of [
    [90578.3, [-0.533, 0.8058, -0.4063], [-0.476, 0.8074, -0.3599]],
    [91964.3, [-0.532, 0.8058, -0.4063], [-0.475, 0.8074, -0.3599]],
  ] as const) {
    evidence.observe({ tagId: 4, capturedAtMs: t, positionScan: [...g4] });
    evidence.observe({ tagId: 3, capturedAtMs: t, positionScan: [...g3] });
  }
  evidence.observe({ tagId: 1, capturedAtMs: 94433.5, positionScan: [-0.507, 0.8110, -0.5073] });
  evidence.observe({ tagId: 1, capturedAtMs: 94774.0, positionScan: [-0.506, 0.8110, -0.5073] });

  // Issue #45: witnesses 2.8 s apart are not a simultaneous view of the scan, so they prove nothing.
  const reports: unknown[] = [];
  expect(evidence.commonShift(94774.0, (_shift, report) => reports.push(report))).toBeNull();
  expect(reports).toEqual([]);
  expect(evidence.rejectedCandidates).toEqual([expect.objectContaining({ reason: 'stale_witness' })]);
});

describe('P0.1 — suspicion, corroboration, and recovery without unjustified veto', () => {
  it('SPATIAL-ROTATION-01 (synchronous variant): synchronous witnesses trigger suspicion only and clear when consistent evidence arrives', () => {
    const evidence = new TagSpatialIntegrity();
    for (const [offset, t] of [[0, 24572.7], [0.001, 24950], [-0.001, 25363.1]] as const) {
      evidence.observe({ tagId: 4, capturedAtMs: t, positionScan: [-0.545189 + offset, 0.794968, -0.400253] });
      evidence.observe({ tagId: 3, capturedAtMs: t, positionScan: [-0.491413 + offset, 0.797394, -0.355094] });
    }
    for (const [offset, t] of [[0, 33115.3], [0.001, 35500], [-0.001, 38214.2]] as const) {
      evidence.observe({ tagId: 1, capturedAtMs: t, positionScan: [-0.494293 + offset, 0.803722, -0.504025] });
    }
    for (const [t, g4, g3] of [
      [93900.3, [-0.533, 0.8058, -0.4063], [-0.476, 0.8074, -0.3599]],
      [94400.3, [-0.532, 0.8058, -0.4063], [-0.475, 0.8074, -0.3599]],
    ] as const) {
      evidence.observe({ tagId: 4, capturedAtMs: t, positionScan: [...g4] });
      evidence.observe({ tagId: 3, capturedAtMs: t, positionScan: [...g3] });
    }
    evidence.observe({ tagId: 1, capturedAtMs: 94433.5, positionScan: [-0.507, 0.8110, -0.5073] });
    evidence.observe({ tagId: 1, capturedAtMs: 94774.0, positionScan: [-0.506, 0.8110, -0.5073] });

    // First evaluation on asynchronous 2809.7 ms stale witnesses must be 'suspected', NEVER 'confirmed'
    const first = evidence.evaluateSpatialShift(94774.0);
    expect(first.status).toBe('suspected');
    expect(evidence.isSuspected()).toBe(true);

    // Subsequent consistent observations confirming the original coordinate frame automatically clear suspicion
    for (const t of [94950, 95100, 95250]) {
      evidence.observe({ tagId: 4, capturedAtMs: t, positionScan: [-0.545189, 0.794968, -0.400253] });
      evidence.observe({ tagId: 3, capturedAtMs: t, positionScan: [-0.491413, 0.797394, -0.355094] });
      evidence.observe({ tagId: 1, capturedAtMs: t, positionScan: [-0.494293, 0.803722, -0.504025] });
    }
    const cleared = evidence.evaluateSpatialShift(95250);
    expect(cleared.status).toBe('cleared');
    expect(evidence.isSuspected()).toBe(false);
  });

  it('SPATIAL-ROTATION-02: ordinary 6DoF camera rotation/translation with stationary tags & async noise never confirms veto', () => {
    const evidence = new TagSpatialIntegrity();
    const worldTags = [[0.2, 0.9, -1.0], [-0.5, 0.9, -1.5], [0.6, 0.9, -2.0]] as const;
    // Simulate 60 frames with full roll/pitch/yaw camera motion and bounded optical PnP noise (±4 mm)
    for (let f = 0; f < 60; f += 1) {
      const t = 1000 + f * 100;
      const camPos: [number, number, number] = [Math.sin(f * 0.1) * 0.5, 1.4 + Math.cos(f * 0.08) * 0.2, Math.cos(f * 0.1) * 0.4];
      for (let id = 0; id < 3; id += 1) {
        // Stagger observations asynchronously
        if ((f + id) % 2 !== 0 && f >= 5) continue;
        const [wx, wy, wz] = worldTags[id]!;
        const noise = Math.sin(f * 1.7 + id * 2.3) * 0.004;
        evidence.observe({
          tagId: id,
          capturedAtMs: t + id * 12,
          positionScan: [wx + noise, wy - noise * 0.5, wz + noise * 0.5],
          cameraPosition: camPos,
        });
      }
      const res = evidence.evaluateSpatialShift(t + 30);
      expect(res.status).not.toBe('confirmed');
    }
  });

  it('SPATIAL-ROTATION-03 & 04: genuine corroborated shift confirms veto, and rebase prevents stale witness re-veto', () => {
    const evidence = new TagSpatialIntegrity();
    const base = [[0.18, 0, 0], [-0.09, 0.15588457, 0], [-0.09, -0.15588457, 0]] as const;
    for (let f = 1; f <= 3; f += 1) {
      for (const [tagId, [x, y, z]] of base.entries()) {
        evidence.observe({ tagId, capturedAtMs: f * 100, positionScan: [x, y, z] });
      }
    }
    const angle = 0.12;
    const rotated = (x: number, y: number, z: number): [number, number, number] => [
      x * Math.cos(angle) - y * Math.sin(angle),
      x * Math.sin(angle) + y * Math.cos(angle),
      z,
    ];
    for (let f = 4; f <= 5; f += 1) {
      for (const [tagId, [x, y, z]] of base.entries()) {
        evidence.observe({ tagId, capturedAtMs: f * 100, positionScan: rotated(x, y, z) });
      }
    }
    expect(evidence.evaluateSpatialShift(500).status).toBe('suspected');

    // Fresh corroborating observations confirm genuine spatial shift
    for (const [tagId, [x, y, z]] of base.entries()) {
      evidence.observe({ tagId, capturedAtMs: 600, positionScan: rotated(x, y, z) });
    }
    expect(evidence.evaluateSpatialShift(600).status).toBe('confirmed');

    // After verified recovery, rebase() clears old witnesses so normal observations never immediately re-veto
    evidence.rebase();
    expect(evidence.isSuspected()).toBe(false);
    for (let f = 7; f <= 10; f += 1) {
      for (const [tagId, [x, y, z]] of base.entries()) {
        evidence.observe({ tagId, capturedAtMs: f * 100, positionScan: rotated(x, y, z) });
      }
      expect(evidence.evaluateSpatialShift(f * 100).status).toBe('none');
    }
  });

  it('SPATIAL-ROTATION-05 (synchronous variant): rejects single-witness clearance, expires a silent suspicion without confirming it, and rejects conflicting observations', () => {
    // 1. Single-witness clearance must NOT clear suspicion (only G1 returns to baseline while G4/G3 have not updated)
    const evidence = new TagSpatialIntegrity();
    for (const [offset, t] of [[0, 24572.7], [0.001, 24950], [-0.001, 25363.1]] as const) {
      evidence.observe({ tagId: 4, capturedAtMs: t, positionScan: [-0.545189 + offset, 0.794968, -0.400253] });
      evidence.observe({ tagId: 3, capturedAtMs: t, positionScan: [-0.491413 + offset, 0.797394, -0.355094] });
    }
    for (const [offset, t] of [[0, 33115.3], [0.001, 35500], [-0.001, 38214.2]] as const) {
      evidence.observe({ tagId: 1, capturedAtMs: t, positionScan: [-0.494293 + offset, 0.803722, -0.504025] });
    }
    for (const [t, g4, g3] of [
      [93900.3, [-0.533, 0.8058, -0.4063], [-0.476, 0.8074, -0.3599]],
      [94400.3, [-0.532, 0.8058, -0.4063], [-0.475, 0.8074, -0.3599]],
    ] as const) {
      evidence.observe({ tagId: 4, capturedAtMs: t, positionScan: [...g4] });
      evidence.observe({ tagId: 3, capturedAtMs: t, positionScan: [...g3] });
    }
    evidence.observe({ tagId: 1, capturedAtMs: 94433.5, positionScan: [-0.507, 0.8110, -0.5073] });
    evidence.observe({ tagId: 1, capturedAtMs: 94774.0, positionScan: [-0.506, 0.8110, -0.5073] });
    expect(evidence.evaluateSpatialShift(94774.0).status).toBe('suspected');

    // Only G1 returns to baseline -> single witness cannot clear suspicion
    for (const t of [94900, 95000, 95100]) {
      evidence.observe({ tagId: 1, capturedAtMs: t, positionScan: [-0.494293, 0.803722, -0.504025] });
    }
    expect(evidence.evaluateSpatialShift(95100).status).toBe('suspected');
    expect(evidence.isSuspected()).toBe(true);

    // 2. If the remaining tags disappear beyond SUSPICION_TIMEOUT_MS the timeout is reported once, and the suspicion STAYS: nothing
    //    has proven the reference again, so the capture must not reopen on elapsed time alone.
    expect(evidence.checkSuspicionTimeout(99500)).toBe(true);
    expect(evidence.checkSuspicionTimeout(99600)).toBe(false);
    expect(evidence.isSuspected()).toBe(true);
    expect(evidence.evaluateSpatialShift(99700).status).toBe('suspected');

    // 3. Conflicting observations (2 tags match baseline, 1 remains shifted > 100mm) must NOT clear suspicion
    const evidence2 = new TagSpatialIntegrity();
    const base = [[0.18, 0, 0], [-0.09, 0.15588457, 0], [-0.09, -0.15588457, 0]] as const;
    const angle = 0.12;
    const rot = (x: number, y: number, z: number): [number, number, number] => [
      x * Math.cos(angle) - y * Math.sin(angle),
      x * Math.sin(angle) + y * Math.cos(angle),
      z,
    ];
    for (let f = 1; f <= 3; f += 1) {
      for (const [tagId, [x, y, z]] of base.entries()) {
        evidence2.observe({ tagId, capturedAtMs: f * 100, positionScan: [x, y, z] });
      }
    }
    for (let f = 4; f <= 5; f += 1) {
      for (const [tagId, [x, y, z]] of base.entries()) {
        evidence2.observe({ tagId, capturedAtMs: f * 100, positionScan: rot(x, y, z) });
      }
    }
    expect(evidence2.evaluateSpatialShift(500).status).toBe('suspected');
    for (const t of [600, 700, 800]) {
      evidence2.observe({ tagId: 0, capturedAtMs: t, positionScan: [...base[0]] });
      evidence2.observe({ tagId: 1, capturedAtMs: t, positionScan: [...base[1]] });
      evidence2.observe({ tagId: 2, capturedAtMs: t, positionScan: [base[2][0] + 0.15, base[2][1], base[2][2]] });
    }
    expect(evidence2.evaluateSpatialShift(800).status).toBe('suspected');
  });
});

/* Issue #45, run 114311: 6-19 mm jitter on ~8 cm vectors produced a false rotation veto that blocked scanning and Continue. */
describe('false rotation veto from jitter', () => {
  const run = (radiusM: number, angle: number, camera: ((frame: number) => [number, number, number]) | null) => {
    const base = [0, 1, 2].map(i => [radiusM * Math.cos(i * 2 * Math.PI / 3), radiusM * Math.sin(i * 2 * Math.PI / 3), 0]);
    const evidence = new TagSpatialIntegrity();
    for (let frame = 1; frame <= 5; frame++) {
      for (const [tagId, [x, y, z]] of base.entries()) {
        const positionScan: [number, number, number] = frame <= 3 ? [x, y, z]
          : [x * Math.cos(angle) - y * Math.sin(angle), x * Math.sin(angle) + y * Math.cos(angle), z];
        evidence.observe({ tagId, capturedAtMs: frame * 100, positionScan, ...(camera === null ? {} : { cameraPosition: camera(frame) }) });
      }
    }
    return evidence.commonShift(500);
  };
  const smooth = (frame: number): [number, number, number] => [frame * 0.01, 1.5, 0];
  const jumping = (frame: number): [number, number, number] => [frame <= 3 ? 0 : 0.8, 1.5, 0];

  it('does not veto a turn measured on vectors shorter than 10 cm, even without camera data', () => {
    // 0.045 m radius: ~7.8 cm sides, 22 mm displacement at 0.5 rad (lower bound clears 0.05 rad only without the length guard)
    expect(run(0.045, 0.5, null)).toBeNull();
  });

  it('does not veto small displacements while the camera pose is continuous', () => {
    expect(run(0.18, 0.1, smooth)).toBeNull();           // 18 mm per marker, smooth camera path
  });

  it('still vetoes the same small displacements when the camera pose jumped', () => {
    expect(run(0.18, 0.1, jumping)?.map(({ tagId }) => tagId)).toEqual([0, 1, 2]);
  });

  it('still vetoes a genuine turn without camera evidence', () => {
    expect(run(0.18, 0.1, null)?.map(({ tagId }) => tagId)).toEqual([0, 1, 2]);
  });

  it('still vetoes a large turn even with a continuous camera path', () => {
    expect(run(0.5, 0.2, smooth)?.map(({ tagId }) => tagId)).toEqual([0, 1, 2]);   // 100 mm per marker
  });
});

/* Issue #45, run 135929: tags go out of view between looks, so the camera samples have multi-second gaps. */
describe('rotation veto with gaps between tag looks', () => {
  const run = (noteBreak: boolean) => {
    const radius = 0.18, angle = 0.1;
    const base = [0, 1, 2].map(i => [radius * Math.cos(i * 2 * Math.PI / 3), radius * Math.sin(i * 2 * Math.PI / 3), 0]);
    const evidence = new TagSpatialIntegrity();
    const times = [1000, 4000, 7000, 10000, 13000];            // 3 s between looks
    times.forEach((ms, index) => {
      for (const [tagId, [x, y, z]] of base.entries()) {
        const turned = index >= 3;
        const positionScan: [number, number, number] = turned ? [x * Math.cos(angle) - y * Math.sin(angle), x * Math.sin(angle) + y * Math.cos(angle), z] : [x, y, z];
        evidence.observe({ tagId, capturedAtMs: ms, positionScan, cameraPosition: [index * 0.05, 1.5, 0] });
      }
    });
    if (noteBreak) evidence.noteDiscontinuity(9000);            // the runtime saw tracking break between baseline and centre
    return evidence.commonShift(13000);
  };
  it('does not veto 18 mm when the runtime saw no tracking break', () => { expect(run(false)).toBeNull(); });
  it('vetoes the same 18 mm once the runtime reported a tracking break', () => { expect(run(true)?.map(({ tagId }) => tagId)).toEqual([0, 1, 2]); });
});

/* Issue #45, run 2026-12-05_152829: aggregated witnesses copied verbatim from XR_SPATIAL_SHIFT_SUSPECTED. */
describe('CONTINUE-AWAY-01: stale witness must not corrupt a fresh triangle', () => {
  const witness = (lastMs: number, baseline: Record<string, unknown>, centre: Record<string, unknown>) =>
    ({ lastMs, samples: [], baseline, centre, displaced: false });
  const recorded = () => {
    const evidence = new TagSpatialIntegrity();
    const tags = (evidence as unknown as { tags: Map<number, unknown> }).tags;
    tags.set(2, witness(23953.7,
      { position: [-0.7389975637358032, 0.8239523883065937, 0.009372009356349423], uncertainty: 0.003, sampleRadiusM: 0.0020884550551943716, sampleCount: 3, firstCaptureMs: 18707.9, lastCaptureMs: 19763 },
      { position: [-0.7409427245869324, 0.8173879076169491, -0.004639409572455795], uncertainty: 0.014112106523284852, sampleRadiusM: 0.014112106523284852, sampleCount: 2, firstCaptureMs: 19763, lastCaptureMs: 23953.7 }));
    tags.set(4, witness(37393,
      { position: [-0.7190515919562296, 0.8209166290929191, 0.30758608913500346], uncertainty: 0.004778630202600395, sampleRadiusM: 0.004778630202600395, sampleCount: 3, firstCaptureMs: 21516.3, lastCaptureMs: 22198.1 },
      { position: [-0.7209371265542552, 0.7864259777535172, 0.29476873254343394], uncertainty: 0.005112399296598443, sampleRadiusM: 0.005112399296598443, sampleCount: 2, firstCaptureMs: 37061.8, lastCaptureMs: 37393 }));
    tags.set(1, witness(37393,
      { position: [-0.775123688262294, 0.8144302333654657, 0.20118958730538491], uncertainty: 0.005257117652981014, sampleRadiusM: 0.005257117652981014, sampleCount: 3, firstCaptureMs: 25376.6, lastCaptureMs: 35611.3 },
      { position: [-0.7797021658544119, 0.8042447999875049, 0.19639535026321217], uncertainty: 0.003, sampleRadiusM: 0.0028889943520455865, sampleCount: 2, firstCaptureMs: 36692, lastCaptureMs: 37393 }));
    return evidence;
  };

  it('does not suspect a shift from a 13.4 s old witness and records why', () => {
    const evidence = recorded();
    const result = evidence.evaluateSpatialShift(37393);
    expect(result.status).toBe('none');
    expect(evidence.isSuspected()).toBe(false);
    expect(evidence.rejectedCandidates[0]).toMatchObject({ tagIds: [2, 4, 1], reason: 'stale_witness' });
  });

  it('never turns elapsed time into confirmed corruption, and never into clearance either', () => {
    const evidence = recorded();
    // a genuinely suspected state that then goes silent for longer than the timeout
    (evidence as unknown as { suspicion: unknown }).suspicion = { startedAtMs: 37393, lastWitnessMs: new Map([[4, 37393], [1, 37393], [2, 23953.7]]), corroborations: 0 };
    expect(evidence.evaluateSpatialShift(37393 + 5000).status).toBe('suspected');
    expect(evidence.isSuspected()).toBe(true);
  });
});

/* Issue #45: the ORIGINAL 201951 timings, kept verbatim. Witnesses 2.8 s apart were once enough for a rotation hypothesis;
   they are not simultaneous evidence, so the correct outcome is no hypothesis at all (and certainly no veto). */
describe('201951 original timings after the stale-witness rule', () => {
  const original = () => {
    const evidence = new TagSpatialIntegrity();
    for (const [offset, t] of [[0, 24572.7], [0.001, 24950], [-0.001, 25363.1]] as const) {
      evidence.observe({ tagId: 4, capturedAtMs: t, positionScan: [-0.545189 + offset, 0.794968, -0.400253] });
      evidence.observe({ tagId: 3, capturedAtMs: t, positionScan: [-0.491413 + offset, 0.797394, -0.355094] });
    }
    for (const [offset, t] of [[0, 33115.3], [0.001, 35500], [-0.001, 38214.2]] as const) {
      evidence.observe({ tagId: 1, capturedAtMs: t, positionScan: [-0.494293 + offset, 0.803722, -0.504025] });
    }
    for (const [t, g4, g3] of [
      [90578.3, [-0.533, 0.8058, -0.4063], [-0.476, 0.8074, -0.3599]],
      [91964.3, [-0.532, 0.8058, -0.4063], [-0.475, 0.8074, -0.3599]],
    ] as const) {
      evidence.observe({ tagId: 4, capturedAtMs: t, positionScan: [...g4] });
      evidence.observe({ tagId: 3, capturedAtMs: t, positionScan: [...g3] });
    }
    evidence.observe({ tagId: 1, capturedAtMs: 94433.5, positionScan: [-0.507, 0.8110, -0.5073] });
    evidence.observe({ tagId: 1, capturedAtMs: 94774.0, positionScan: [-0.506, 0.8110, -0.5073] });
    return evidence;
  };

  it('SPATIAL-ROTATION-01-original: no hypothesis, no suspicion, a recorded stale-witness refusal', () => {
    const evidence = original();
    expect(evidence.evaluateSpatialShift(94774.0).status).toBe('none');
    expect(evidence.isSuspected()).toBe(false);
    expect(evidence.rejectedCandidates).toEqual([expect.objectContaining({ reason: 'stale_witness', skewMs: expect.any(Number) })]);
    expect(evidence.rejectedCandidates[0].skewMs).toBeGreaterThan(1000);
  });

  it('SPATIAL-ROTATION-05-original: silence afterwards still cannot produce a confirmed veto', () => {
    const evidence = original();
    expect(evidence.evaluateSpatialShift(94774.0).status).toBe('none');
    expect(evidence.checkSuspicionTimeout(99500)).toBe(false);
    expect(evidence.evaluateSpatialShift(99500).status).toBe('none');
  });

  it('a timeout never reopens the capture: the suspicion stays until the tags themselves clear or confirm it', () => {
    const evidence = new TagSpatialIntegrity();
    const base = [[0.18, 0, 0], [-0.09, 0.15588457, 0], [-0.09, -0.15588457, 0]] as const;
    const rot = (x: number, y: number, z: number, a: number): [number, number, number] => [x * Math.cos(a) - y * Math.sin(a), x * Math.sin(a) + y * Math.cos(a), z];
    for (let f = 1; f <= 3; f += 1) for (const [id, [x, y, z]] of base.entries()) evidence.observe({ tagId: id, capturedAtMs: f * 100, positionScan: [x, y, z], cameraPosition: [f * 0.1, 0, 0] });
    for (let f = 4; f <= 5; f += 1) for (const [id, [x, y, z]] of base.entries()) evidence.observe({ tagId: id, capturedAtMs: f * 100, positionScan: rot(x, y, z, 0.3), cameraPosition: [f * 0.1, 0, 0] });
    expect(evidence.evaluateSpatialShift(500).status).toBe('suspected');
    expect(evidence.evaluateSpatialShift(500 + 5000).status).toBe('suspected');          // time alone: neither confirmed nor cleared
    expect(evidence.isSuspected()).toBe(true);
    for (let f = 60; f <= 61; f += 1) for (const [id, [x, y, z]] of base.entries()) evidence.observe({ tagId: id, capturedAtMs: f * 100, positionScan: rot(x, y, z, 0.3), cameraPosition: [f * 0.1, 0, 0] });
    expect(['suspected', 'confirmed']).toContain(evidence.evaluateSpatialShift(6100).status);   // the corrupted frame is still not accepted
  });
});

/* Run 2026-12-05_181458: the MAIN tag turned green, then yellow, then the AR session lost tracking with no confirmed tag left to recover on.
   The tag's world position was still settling during the first seconds (y 0.955 -> 0.792 m while the camera hardly moved). A baseline taken
   from that settling stretch made the settled position look "displaced" by 18 cm, and the tag was excluded for the rest of the scan. */
describe('settling tag position must not become a displacement baseline (run 181458)', () => {
  const settling: ReadonlyArray<readonly [number, [number, number, number], [number, number, number]]> = [
    [7845, [0.266, 0.806, -0.247], [0.293, 1.139, 0.039]],
    [10600, [0.148, 0.955, -0.088], [0.172, 1.292, 0.075]],
    [13000, [0.059, 0.893, -0.122], [0.097, 1.123, 0.062]],
    [15100, [0.056, 0.867, -0.128], [0.117, 1.126, 0.074]],
    [17210, [0.059, 0.792, -0.166], [0.072, 1.1, 0.166]],
    [20155, [0.069, 0.782, -0.168], [-0.084, 1.016, 0.045]],
    [23500, [0.07, 0.781, -0.17], [-0.08, 0.995, 0.066]],
    [26100, [0.062, 0.788, -0.171], [0.027, 1.064, 0.05]],
    [28300, [0.058, 0.79, -0.169], [0.083, 1.067, 0.022]],
    [30600, [0.059, 0.792, -0.168], [0.093, 1.089, 0.086]],
  ];

  it('keeps MAIN usable after its position settles (a one-viewpoint burst is not a baseline)', () => {
    const evidence = new TagSpatialIntegrity();
    // The detector runs every 330 ms, so three samples of one look agree with each other although the position is still settling.
    const burst = (startMs: number, position: [number, number, number], camera: [number, number, number]) =>
      [0, 1, 2].map(i => evidence.observe({ tagId: 0, capturedAtMs: startMs + i * 330, positionScan: [position[0] + i * 0.002, position[1], position[2]], cameraPosition: camera }));
    const results = [
      ...burst(10000, [0.148, 0.955, -0.088], [0.172, 1.292, 0.075]),
      ...burst(13000, [0.059, 0.893, -0.122], [0.097, 1.123, 0.062]),
      ...settling.slice(4).flatMap(([capturedAtMs, positionScan, cameraPosition]) => [evidence.observe({ tagId: 0, capturedAtMs, positionScan, cameraPosition })]),
    ];
    expect(results.filter(d => d !== undefined)).toEqual([]);
    expect(evidence.isDisplaced(0)).toBe(false);
    expect(evidence.excludedTagIds()).toEqual([]);
  });

  it('still flags a tag that really moves after it had settled', () => {
    const evidence = new TagSpatialIntegrity();
    let t = 0;
    for (let i = 0; i < 12; i++) evidence.observe({ tagId: 0, capturedAtMs: (t += 400), positionScan: [0.06 + (i % 4) * 0.002, 0.79, -0.17], cameraPosition: [(i % 4) * 0.1, 1.1, 0] });
    let moved: unknown;
    for (let i = 0; i < 4; i++) moved ??= evidence.observe({ tagId: 0, capturedAtMs: (t += 400), positionScan: [0.06, 0.79, 0.05 + i * 0.002], cameraPosition: [0.5 - i * 0.1, 1.1, 0.2] });
    expect(moved).toBeDefined();
    expect(evidence.isDisplaced(0)).toBe(true);
  });
});
