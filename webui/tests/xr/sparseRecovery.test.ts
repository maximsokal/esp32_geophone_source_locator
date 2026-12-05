import { Matrix4, Vector3 } from 'three';
import { describe, expect, it } from 'vitest';
import { evaluateSparseRecovery, evaluateSpatialRelocalization, spatialBaseFromFusion } from '../../src/xr/fiducial/spatialRelocalization';
import { fuseTagObservations, type TagObservation } from '../../src/xr/fiducial/tagObservationFusion';
import type { Matrix3 } from '../../src/xr/fiducial/rigidRegistration';

/* Recovery with fewer than three tags (issue #45). Qualified methods: native anchor + one verified tag; two tags + their orientations. */
const localRotation = (m: Matrix4): Matrix3 => [0, 4, 8, 1, 5, 9, 2, 6, 10].map(i => m.elements[i]) as unknown as Matrix3;
const points = [[0, 0, -1], [0.8, 0, -1], [0, 0.7, -1.2], [-0.4, 0.2, -1.3], [0.3, 0.1, -2]];
function observations(ids: readonly number[], centres: number[][], transform: Matrix4, options: { oriented?: boolean; views?: number } = {}): TagObservation[] {
  const { oriented = true, views = 3 } = options;
  return ids.flatMap(tagId => {
    const [x, y, z] = centres[tagId];
    const rotation = new Matrix4().makeRotationY(Math.PI * tagId / 4);
    const positionScan = new Vector3(x, y, z).applyMatrix4(transform).toArray();
    const rotationScan = oriented ? localRotation(transform.clone().multiply(rotation)) : undefined;
    return Array.from({ length: Math.max(views, 3) }, (_, i) => ({
      tagId, positionScan, rotationScan,
      cameraPosition: new Vector3(x + (views === 1 ? 0 : (i % views - 1) * 0.4), y, z + 0.65).applyMatrix4(transform).toArray(),
    }));
  });
}
const fuse = (o: TagObservation[]) => fuseTagObservations(o, { minObservations: 3, minIndependentViews: 1 });
const shifted = () => new Matrix4().makeRotationY(1.2).setPosition(0.3, 0.4, -0.25);
const baseOf = (ids: readonly number[]) => spatialBaseFromFusion(fuse(observations(ids, points, new Matrix4())));
const offset = (m: Matrix4) => Float32Array.from(m.elements);
const inverseElements = (m: Matrix4) => m.clone().invert().elements.map(p => expect.closeTo(p, 5));

describe('RECOVERY-SPARSE-01: one confirmed tag and an independent native anchor', () => {
  const base = baseOf([0, 1, 2, 3, 4]);
  const current = fuse(observations([0], points, shifted()));

  it('recovers with the transform of the anchor when the tag reproduces its saved position and orientation', () => {
    const result = evaluateSparseRecovery(base, current, offset(shifted()));
    expect(result.method).toBe('native-anchor+one-tag');
    expect(result.fit?.support).toEqual([0]);
    expect(Array.from(result.fit!.scanFromObserved)).toEqual(inverseElements(shifted()));
    expect(result.fit!.rmsMm).toBeLessThan(1);
  });

  it('refuses an anchor that the tag contradicts (the anchor drifted 10 cm)', () => {
    const drifted = shifted().setPosition(0.4, 0.4, -0.25);
    expect(evaluateSparseRecovery(base, current, offset(drifted))).toMatchObject({ fit: null, reason: 'anchor_contradicted_by_tag' });
  });

  it('refuses an anchor whose rotation the tag orientation contradicts', () => {
    const turned = evaluateSparseRecovery(base, fuse(observations([0], points, shifted().clone().multiply(new Matrix4().makeRotationY(0.4)))), offset(shifted()));
    expect(turned.fit).toBeNull();
  });

  it('is unavailable without a native anchor: one tag alone proves nothing', () => {
    expect(evaluateSparseRecovery(base, current, null)).toMatchObject({ fit: null, reason: 'one_tag_without_anchor' });
  });

  it('needs the tag orientation to bound the anchor rotation', () => {
    const noOrientation = fuse(observations([0], points, shifted(), { oriented: false }));
    expect(evaluateSparseRecovery(baseOf([0, 1, 2]).map(tag => ({ ...tag, rotationScan: undefined })), noOrientation, offset(shifted())))
      .toMatchObject({ fit: null, reason: 'orientation_not_witnessed' });
  });
});

describe('RECOVERY-SPARSE-02: two tags with trustworthy orientation', () => {
  const base = baseOf([0, 1, 2, 3, 4]);

  it('recovers yaw and translation from two well separated, oriented tags', () => {
    const result = evaluateSparseRecovery(base, fuse(observations([0, 1], points, shifted())), null);
    expect(result.method).toBe('two-tags+orientation');
    expect(result.fit?.mode).toBe('gravity-yaw');
    expect(result.fit?.support).toEqual([0, 1]);
    expect(Array.from(result.fit!.scanFromObserved)).toEqual(inverseElements(shifted()));
  });

  it('refuses tags without a witnessed orientation, with a contradicting one, or too close to fix the yaw', () => {
    expect(evaluateSparseRecovery(base, fuse(observations([0, 1], points, shifted(), { oriented: false })), null).reason).toBe('orientation_not_witnessed');
    const contradicting = observations([0, 1], points, shifted()).map(sample => ({ ...sample, rotationScan: localRotation(new Matrix4().makeRotationX(0.5)) }));
    expect(evaluateSparseRecovery(base, fuse(contradicting), null).reason).toBe('orientation_contradicts');
    const close = [[0, 0, -1], [0.1, 0, -1]];
    const closeBase = spatialBaseFromFusion(fuse(observations([0, 1], close, new Matrix4())));
    expect(evaluateSparseRecovery(closeBase, fuse(observations([0, 1], close, shifted())), null).reason).toBe('tags_too_close');
  });

  it('refuses two tags whose distance changed (they are not the saved geometry)', () => {
    const moved = points.map((p, i) => i === 1 ? [1.4, 0, -1] : p);
    expect(evaluateSparseRecovery(base, fuse(observations([0, 1], moved, shifted())), null).reason).toBe('distances_disagree');
  });
});

describe('RECOVERY-SPARSE-03: insufficient or ambiguous information forbids recovery', () => {
  const base = baseOf([0, 1, 2, 3, 4]);

  it('tags seen from one viewpoint only are not qualified', () => {
    const oneView = fuse(observations([0, 1], points, shifted(), { views: 1 }));
    expect(evaluateSparseRecovery(base, oneView, offset(shifted()))).toMatchObject({ fit: null, reason: 'no_qualified_tag' });
  });

  it('nothing observed, or a lone tag without an anchor, gives no fit', () => {
    expect(evaluateSparseRecovery(base, fuse([]), offset(shifted())).fit).toBeNull();
    expect(evaluateSparseRecovery(base, fuse(observations([2], points, shifted())), null).fit).toBeNull();
  });

  it('three reliable tags stay with the exhaustive three-tag fit, which is not weakened', () => {
    const three = fuse(observations([0, 1, 2], points, shifted()));
    expect(evaluateSparseRecovery(base, three, offset(shifted()))).toMatchObject({ fit: null, reason: 'three_tag_path_owns_it' });
    expect(evaluateSpatialRelocalization(base, three).fit?.support).toEqual([0, 1, 2]);
    // three tags that contradict each other still produce no fit from the sparse path
    const broken = observations([0, 1, 2], points, shifted()).map(sample => sample.tagId === 2 ? { ...sample, positionScan: [5, 5, 5] as [number, number, number] } : sample);
    expect(evaluateSparseRecovery(base, fuse(broken), offset(shifted())).fit).toBeNull();
  });
});
