import { describe, expect, it } from 'vitest';
import { Euler, Matrix4, Quaternion, Vector3 } from 'three';
import { matrixAngularDistance } from '../../src/xr/xrSpatialPose';
import { quaternionAngularDistance } from '../../src/xr/webxrFusionQuality';

import {
  buildRgbDepthGuidanceFrame,
  buildRgbDepthGuidanceFrameFromLuma,
  guidedDepthInMeters,
  guidanceBoundaryWeight,
  rgbGuidanceMatchesView,
  surfaceFusionDepthInMeters,
} from '../../src/xr/rgbDepthGuidance';
import { RAW_CAMERA_GUIDANCE_HEIGHT, RAW_CAMERA_GUIDANCE_WIDTH } from '../../src/xr/rawCameraGuidance';

function depthSampler(values: number[][]) {
  const height = values.length;
  const width = values[0].length;
  return {
    width,
    height,
    getDepthInMeters(u: number, v: number): number {
      const x = Math.max(0, Math.min(width - 1, Math.round(u * (width - 1))));
      const y = Math.max(0, Math.min(height - 1, Math.round(v * (height - 1))));
      return values[y][x];
    },
  };
}

function transform(translationX = 0, yawRadians = 0): Float32Array {
  const c = Math.cos(yawRadians);
  const s = Math.sin(yawRadians);
  return new Float32Array([
    c, 0, -s, 0,
    0, 1, 0, 0,
    s, 0, c, 0,
    translationX, 0, 0, 1,
  ]);
}

describe('RGB-guided physical depth', () => {
  it.each(['x','y','z'] as const)('checks rotations through 720 degrees about %s', axis => {
    const reference=buildRgbDepthGuidanceFrameFromLuma(new Uint8Array(4),2,2,1);
    reference.worldFromView=transform();
    for(const degrees of [0,90,180,270,360,720]){
      const euler=new Euler();
      euler[axis]=degrees*Math.PI/180;
      const pose=Float32Array.from(new Matrix4().makeRotationFromEuler(euler).elements);
      const wrapped=degrees%360;
      expect(matrixAngularDistance(reference.worldFromView,pose)).toBeCloseTo(Math.min(wrapped,360-wrapped)*Math.PI/180,6);
      expect(rgbGuidanceMatchesView(reference,pose)).toBe(wrapped===0);
    }
  });

  it('uses the shortest rotation across 180 degrees and ignores quaternion sign', () => {
    const q=new Quaternion().setFromEuler(new Euler(0.3,-0.4,0.7));
    expect(quaternionAngularDistance({qx:q.x,qy:q.y,qz:q.z,qw:q.w},{qx:-q.x,qy:-q.y,qz:-q.z,qw:-q.w})).toBeCloseTo(0,6);
    expect(matrixAngularDistance(transform(0,179*Math.PI/180),transform(0,-179*Math.PI/180))).toBeCloseTo(2*Math.PI/180,6);
    const moved=Float32Array.from(new Matrix4().compose(new Vector3(0.1,-0.2,0.3),q,new Vector3(1,1,1)).elements);
    const frame=buildRgbDepthGuidanceFrameFromLuma(new Uint8Array(4),2,2,1);
    frame.worldFromView=moved;
    expect(rgbGuidanceMatchesView(frame,moved)).toBe(true);
    expect(rgbGuidanceMatchesView(frame,transform())).toBe(false);
  });
  it('keeps raw camera guidance capture defaults at 256x144', () => {
    expect([RAW_CAMERA_GUIDANCE_WIDTH, RAW_CAMERA_GUIDANCE_HEIGHT]).toEqual([256, 144]);
  });

  it('detects a strong visual edge and preserves its orientation', () => {
    const width = 9;
    const height = 7;
    const luma = new Uint8Array(width * height);
    for (let y = 0; y < height; y += 1) {
      for (let x = 0; x < width; x += 1) luma[y * width + x] = x < 4 ? 20 : 235;
    }
    const frame = buildRgbDepthGuidanceFrameFromLuma(luma, width, height, 10);
    const index = 3 * width + 4;
    expect(frame.edgeStrength[index]).toBeGreaterThan(100);
    expect(Math.abs(frame.gradientX[index])).toBeGreaterThan(Math.abs(frame.gradientY[index]));
  });

  it('preserves top-left-origin camera RGBA for the optional monocular prior', () => {
    // readPixels-style bottom-left-origin source: bottom row first, then top row.
    const rgba = Uint8Array.from([
      255, 0, 0, 255,    0, 255, 0, 255,
      0, 0, 255, 255,    255, 255, 255, 255,
    ]);
    const frame = buildRgbDepthGuidanceFrame(rgba, 2, 2, 2, 2, 'bottom-left', 10);
    expect(frame.rgba).toBeDefined();
    expect(Array.from(frame.rgba!.slice(0, 4))).toEqual([0, 0, 255, 255]);
    expect(Array.from(frame.rgba!.slice(4, 8))).toEqual([255, 255, 255, 255]);
    expect(Array.from(frame.rgba!.slice(8, 12))).toEqual([255, 0, 0, 255]);
    expect(Array.from(frame.rgba!.slice(12, 16))).toEqual([0, 255, 0, 255]);
  });

  it('accepts RGB only while the current depth view stays aligned with its capture pose', () => {
    const frame = buildRgbDepthGuidanceFrameFromLuma(new Uint8Array(9).fill(128), 3, 3, 10);
    frame.worldFromView = transform();

    expect(rgbGuidanceMatchesView(frame, transform(0.02, 3 * Math.PI / 180))).toBe(true);
    expect(rgbGuidanceMatchesView(frame, transform(0.08, 0))).toBe(false);
    expect(rgbGuidanceMatchesView(frame, transform(0, 10 * Math.PI / 180))).toBe(false);
  });

  it('keeps legacy/synthetic RGB frames without pose metadata compatible', () => {
    const frame = buildRgbDepthGuidanceFrameFromLuma(new Uint8Array(9).fill(128), 3, 3, 10);
    expect(rgbGuidanceMatchesView(frame, transform(2, Math.PI))).toBe(true);
  });

  it('does not blend foreground and background across an RGB boundary', () => {
    const luma = Uint8Array.from([
      20, 20, 230,
      20, 20, 230,
      20, 20, 230,
    ]);
    const frame = buildRgbDepthGuidanceFrameFromLuma(luma, 3, 3, 10);
    const depth = depthSampler([
      [0.8, 0.8, 2.2],
      [0.8, 0.8, 2.2],
      [0.8, 0.8, 2.2],
    ]);
    const foreground = guidedDepthInMeters(depth, 0.33, 0.5, frame);
    const background = guidedDepthInMeters(depth, 1, 0.5, frame);
    expect(foreground).not.toBeNull();
    expect(background).not.toBeNull();
    expect(foreground!.depthMeters).toBeLessThan(1.0);
    expect(background!.depthMeters).toBeGreaterThan(2.0);
  });

  it('never manufactures metric depth when no physical sample is valid', () => {
    const frame = buildRgbDepthGuidanceFrameFromLuma(new Uint8Array(25).fill(220), 5, 5, 10);
    const depth = depthSampler(Array.from({ length: 5 }, () => Array(5).fill(Number.NaN)));
    expect(guidedDepthInMeters(depth, 0.5, 0.5, frame)).toBeNull();
    expect(Number.isNaN(surfaceFusionDepthInMeters(depth, 0.5, 0.5, frame))).toBe(true);
  });

  it('strongly downweights a physical discontinuity that coincides with an RGB edge', () => {
    const width = 7;
    const height = 5;
    const luma = new Uint8Array(width * height);
    for (let y = 0; y < height; y += 1) {
      for (let x = 0; x < width; x += 1) luma[y * width + x] = x < 3 ? 15 : 245;
    }
    const frame = buildRgbDepthGuidanceFrameFromLuma(luma, width, height, 10);
    const weight = guidanceBoundaryWeight(true, frame, 0.5, 0.5);
    expect(weight).toBeLessThanOrEqual(0.22);
    expect(guidanceBoundaryWeight(false, frame, 0.5, 0.5)).toBe(1);
  });

  it('creates a forbidden fusion band at a strong RGB edge while keeping both side surfaces physical', () => {
    const width = 9;
    const height = 5;
    const luma = new Uint8Array(width * height);
    const depthValues: number[][] = [];
    for (let y = 0; y < height; y += 1) {
      const row: number[] = [];
      for (let x = 0; x < width; x += 1) {
        luma[y * width + x] = x < 4 ? 15 : 245;
        row.push(x < 4 ? 0.85 : 2.25);
      }
      depthValues.push(row);
    }
    const frame = buildRgbDepthGuidanceFrameFromLuma(luma, width, height, 10);
    const depth = depthSampler(depthValues);

    expect(Number.isNaN(surfaceFusionDepthInMeters(depth, 0.5, 0.5, frame))).toBe(true);
    expect(surfaceFusionDepthInMeters(depth, 0.12, 0.5, frame)).toBeLessThan(1.0);
    expect(surfaceFusionDepthInMeters(depth, 0.88, 0.5, frame)).toBeGreaterThan(2.0);
  });
});
