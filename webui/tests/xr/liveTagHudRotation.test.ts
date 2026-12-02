import { describe, expect, it } from 'vitest';
import * as THREE from 'three';

import { liveTagOverlayQuads, LiveTagTracker, xrToProject } from '../../src/xr/fiducial/liveTagTracker';
import { ContinuousRollTracker, projectProjectPointToNormalized, viewRollRadians } from '../../src/xr/projectionMath';

function makeWorldFromView(yawDeg: number, pitchDeg: number, rollDeg: number, pos: [number, number, number] = [0, 1.2, 0.5]): Float32Array {
  const euler = new THREE.Euler(
    THREE.MathUtils.degToRad(pitchDeg),
    THREE.MathUtils.degToRad(yawDeg),
    THREE.MathUtils.degToRad(rollDeg),
    'YXZ',
  );
  const q = new THREE.Quaternion().setFromEuler(euler);
  const m = new THREE.Matrix4().compose(new THREE.Vector3(...pos), q, new THREE.Vector3(1, 1, 1));
  return Float32Array.from(m.elements);
}

function makeProjection(aspect = 886 / 1920): Float32Array {
  const m = new THREE.Matrix4().makePerspective(
    -0.5 * aspect, 0.5 * aspect, 0.5, -0.5, 0.1, 100,
  );
  return Float32Array.from(m.elements);
}

describe('P0.2 — full rotation support for AprilTag HUD', () => {
  it.each([0, 45, 89, 90, 91, 135, 179, 180, 181, 270, 360, 720, -45, -90, -135, -180])(
    'computes continuous roll and matches Three.js matrix projection oracle at %i°',
    (rollDeg) => {
      const worldFromView = makeWorldFromView(0, 0, rollDeg);
      const projection = makeProjection(886 / 1920);
      const rollRad = viewRollRadians(worldFromView);
      const expectedRad = Math.atan2(
        Math.sin(THREE.MathUtils.degToRad(rollDeg)),
        Math.cos(THREE.MathUtils.degToRad(rollDeg)),
      );
      expect(rollRad).toBeCloseTo(expectedRad, 5);

      const tracker = new LiveTagTracker();
      const tagWorldPos: [number, number, number] = [0, 1.2, -0.5];
      const tagRot = [1, 0, 0, 0, 1, 0, 0, 0, 1] as const;
      tracker.ingest({
        tagId: 0,
        corners: [[0.4, 0.4], [0.6, 0.4], [0.6, 0.6], [0.4, 0.6]],
        pose: {
          ok: true,
          tagId: 0,
          positionScan: tagWorldPos,
          rotationScan: [...tagRot],
          distanceM: 1.0,
          reprojectionErrorNorm: 0.001,
          cameraPosition: [0, 1.2, 0.5],
          cameraForward: [0, 0, -1],
          capturedAtMs: 100,
        },
        sizeM: 0.04,
        capturedAtMs: 100,
      });

      const quads = liveTagOverlayQuads(tracker.states(), (p) =>
        projectProjectPointToNormalized(p, projection, worldFromView),
      );
      expect(quads).toHaveLength(1);

      // Independent Three.js oracle for corner 0
      const state = tracker.states()[0];
      const cornerProject = xrToProject(state.cornersWorld![0]);
      const cornerXr = new THREE.Vector3(cornerProject[0], cornerProject[2], -cornerProject[1]);
      const viewFromWorld = new THREE.Matrix4().fromArray(worldFromView).invert();
      const projMat = new THREE.Matrix4().fromArray(projection);
      const ndc = cornerXr.clone().applyMatrix4(viewFromWorld).applyMatrix4(projMat);
      expect(quads[0].points[0][0]).toBeCloseTo((ndc.x + 1) * 0.5, 5);
      expect(quads[0].points[0][1]).toBeCloseTo((1 - ndc.y) * 0.5, 5);
    },
  );

  it('handles combined yaw/pitch/roll and changing viewport dimensions with portrait-locked screen', () => {
    const worldFromView = makeWorldFromView(25, -18, 91);
    const rollRad = viewRollRadians(worldFromView);
    expect(Number.isFinite(rollRad)).toBe(true);
    expect(Math.abs(rollRad)).toBeGreaterThan(Math.PI * 0.45);

    const portraitProj = makeProjection(886 / 1920);
    const landscapeProj = makeProjection(1920 / 886);
    const p1 = projectProjectPointToNormalized([0, 0.5, 1.2], portraitProj, worldFromView);
    const p2 = projectProjectPointToNormalized([0, 0.5, 1.2], landscapeProj, worldFromView);
    expect(p1).not.toBeNull();
    expect(p2).not.toBeNull();
    expect(p1!.v).toBeCloseTo(p2!.v, 5);
    expect(p1!.u).not.toBeCloseTo(p2!.u, 2);
  });

  it('HUD-ROLL-01: tracks continuous camera roll from 0 to +1080 deg and back to -1080 deg without wrap or reset', () => {
    const tracker = new ContinuousRollTracker();
    let prevDeg = 0;
    for (let deg = 0; deg <= 1080; deg += 5) {
      const m = makeWorldFromView(0, 0, deg);
      const rad = tracker.update(m);
      const actualDeg = (rad * 180) / Math.PI;
      expect(Math.abs(actualDeg - deg)).toBeLessThan(0.5);
      if (deg > 0) expect(actualDeg).toBeGreaterThan(prevDeg);
      prevDeg = actualDeg;
    }
    for (let deg = 1075; deg >= -1080; deg -= 5) {
      const m = makeWorldFromView(0, 0, deg);
      const rad = tracker.update(m);
      const actualDeg = (rad * 180) / Math.PI;
      expect(Math.abs(actualDeg - deg)).toBeLessThan(0.5);
      expect(actualDeg).toBeLessThan(prevDeg);
      prevDeg = actualDeg;
    }
  });

  it('HUD-ROLL-02: crosses vertical gravity-projection singularity, handles q/-q and invalid poses smoothly', () => {
    const tracker = new ContinuousRollTracker();
    // Roll to 45 deg while pitched from 0 deg through +90 deg (vertical singularity) to +110 deg
    for (let pitch = 0; pitch <= 110; pitch += 5) {
      const q = new THREE.Quaternion().setFromEuler(new THREE.Euler(
        THREE.MathUtils.degToRad(pitch),
        0,
        THREE.MathUtils.degToRad(45),
        'YXZ',
      ));
      // Alternate q and -q sign equivalence
      if (pitch % 10 === 0) q.set(-q.x, -q.y, -q.z, -q.w);
      const m = new THREE.Matrix4().makeRotationFromQuaternion(q).elements;
      const deg = (tracker.update(m) * 180) / Math.PI;
      // Must never abruptly jump to 0 at pitch = 90 deg
      expect(Math.abs(deg - 45)).toBeLessThan(2);
    }
    const beforeInvalid = tracker.getRollRadians();
    expect(tracker.update(new Float32Array(16).fill(Number.NaN))).toBe(beforeInvalid);
  });

  it('HUD-ROLL-05: expires stale 2D fallback overlays when 3D pose is unavailable', () => {
    const tracker = new LiveTagTracker();
    tracker.ingest({
      tagId: 0,
      corners: [[0.4, 0.4], [0.6, 0.4], [0.6, 0.6], [0.4, 0.6]],
      pose: { ok: false, reason: 'insufficient_pose' } as never,
      sizeM: 0.12,
      capturedAtMs: 1000,
    });
    const projection = makeProjection(9 / 16);
    const worldFromView = makeWorldFromView(0, 0, 0);
    expect(liveTagOverlayQuads(tracker.states(), (p) => projectProjectPointToNormalized(p, projection, worldFromView))).toHaveLength(1);
    tracker.tick(1600);
    expect(liveTagOverlayQuads(tracker.states(), (p) => projectProjectPointToNormalized(p, projection, worldFromView))).toHaveLength(0);
  });
});
