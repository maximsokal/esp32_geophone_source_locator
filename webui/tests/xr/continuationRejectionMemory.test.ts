import { beforeEach, describe, expect, it, vi } from 'vitest';
import {
  CONTINUATION_REGISTRATION_VERSION, type ContinuationInputs, continuationInputsFingerprint, forgetContinuationRejection, rememberContinuationRejection, rememberedContinuationRejection,
} from '../../src/xr/continuationRejectionMemory';

/* DRAFT-RETRY (issue #45, run 212551): the recovery of a refused Continue draft must not merge identical inputs again. */
const inputs = { baseId: 'scan-crc32:2c25ca25', seed: { yaw: -1.6161487238920618, tx: -0.12756759119275352, ty: -0.29966469601319196, tz: 0.12020384826115776 }, pointCount: 2003, acceptedFrames: 103 };
const KEY = 'OBJ_0001:staging';

beforeEach(() => {
  const store = new Map<string, string>();
  vi.stubGlobal('localStorage', { getItem: (k: string) => store.get(k) ?? null, setItem: (k: string, v: string) => { store.set(k, v); }, removeItem: (k: string) => { store.delete(k); } });
});

describe('DRAFT-RETRY-01: a refusal of identical inputs is remembered, and the draft is not merged again', () => {
  it('knows nothing before a refusal, then returns the refusal for exactly the same draft, saved scan and seed', () => {
    expect(rememberedContinuationRejection(KEY, inputs)).toBeNull();
    rememberContinuationRejection(KEY, inputs, 'registration_rejected', 'Continuation alignment rejected: 184 matches, 20% overlap, 7.3 cm RMS.');
    expect(rememberedContinuationRejection(KEY, inputs)).toMatchObject({ code: 'registration_rejected', version: CONTINUATION_REGISTRATION_VERSION });
    expect(rememberedContinuationRejection(KEY, { ...inputs, seed: { ...inputs.seed } })).not.toBeNull();   // same values, new object
  });

  it('is per checkpoint key and survives a reload (it lives in storage, not in memory)', () => {
    rememberContinuationRejection(KEY, inputs, 'registration_rejected', 'x');
    expect(rememberedContinuationRejection('OBJ_0002:staging', inputs)).toBeNull();
    expect(JSON.parse(localStorage.getItem('geolocator-continuation-rejections')!)[KEY].fingerprint).toBe(continuationInputsFingerprint(inputs));
  });
});

describe('DRAFT-RETRY-02: anything that can change the answer allows a new attempt', () => {
  it.each([
    ['a different saved scan', { ...inputs, baseId: 'scan-crc32:deadbeef' }],
    ['a refined seed (another transform)', { ...inputs, seed: { ...inputs.seed, tx: inputs.seed.tx + 0.01 } }],
    ['more geometry in the draft', { ...inputs, pointCount: inputs.pointCount + 120 }],
    ['more accepted frames', { ...inputs, acceptedFrames: inputs.acceptedFrames + 10 }],
  ])('retries with %s', (_name, changed) => {
    rememberContinuationRejection(KEY, inputs, 'registration_rejected', 'x');
    expect(rememberedContinuationRejection(KEY, changed)).toBeNull();
  });

  it('retries with a different cloud, tag correspondences or depth lock even when pointCount, acceptedFrames and seed are identical', () => {
    const cloud = (shift: number) => Float32Array.from({ length: 3 * 2003 }, (_, i) => Math.sin(i * 0.37) + (i === 1500 ? shift : 0));
    const withContent = (content: ContinuationInputs['content']): ContinuationInputs => ({ ...inputs, content });
    const base = { positions: cloud(0), normals: cloud(0), tentativePositions: cloud(0), tagCorrespondences: [{ tagId: 1, base: [0, 0, 0], extension: [0.1, 0, 0] }] };
    rememberContinuationRejection(KEY, withContent(base) as typeof inputs, 'registration_rejected', 'x');
    expect(rememberedContinuationRejection(KEY, withContent({ ...base, positions: cloud(0) }))).not.toBeNull();   // equal content, new arrays
    expect(rememberedContinuationRejection(KEY, withContent({ ...base, positions: cloud(0.02) }))).toBeNull();
    expect(rememberedContinuationRejection(KEY, withContent({ ...base, normals: cloud(0.02) }))).toBeNull();
    expect(rememberedContinuationRejection(KEY, withContent({ ...base, tentativePositions: cloud(0.02) }))).toBeNull();
    expect(rememberedContinuationRejection(KEY, withContent({ ...base, tagCorrespondences: [{ tagId: 1, base: [0, 0, 0], extension: [0.1, 0.01, 0] }] }))).toBeNull();
    expect(rememberedContinuationRejection(KEY, withContent({ ...base, firstDepthLock: { rms: 0.01 } }))).toBeNull();
    expect(rememberedContinuationRejection(KEY, inputs)).toBeNull();   // no content at all is not the refused draft either
  });

  it('retries after the registration algorithm changed (an old record with another version is ignored)', () => {
    localStorage.setItem('geolocator-continuation-rejections', JSON.stringify({
      [KEY]: { fingerprint: continuationInputsFingerprint(inputs), version: CONTINUATION_REGISTRATION_VERSION - 1, code: 'registration_rejected', reason: 'old', atMs: 1 },
    }));
    expect(rememberedContinuationRejection(KEY, inputs)).toBeNull();
  });

  it('forgets the refusal once the draft is merged, and never throws without storage', () => {
    rememberContinuationRejection(KEY, inputs, 'registration_rejected', 'x');
    forgetContinuationRejection(KEY);
    expect(rememberedContinuationRejection(KEY, inputs)).toBeNull();
    vi.stubGlobal('localStorage', undefined);
    expect(() => rememberContinuationRejection(KEY, inputs, 'registration_rejected', 'x')).not.toThrow();
    expect(rememberedContinuationRejection(KEY, inputs)).toBeNull();
  });
});
