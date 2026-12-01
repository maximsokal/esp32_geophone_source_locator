import { Matrix4, Quaternion, Vector3 } from 'three';
import { expect, it } from 'vitest';
import { fitProperRigid, type Vector3 as XYZ } from '../../src/xr/fiducial/rigidRegistration';

type Pair = { sensor: XYZ; scan: XYZ };
const indices = [0, 1, 2, 3];
const centroid = (points: XYZ[]) => new Vector3(...[0, 1, 2].map(axis =>
  points.reduce((sum, point) => sum + point[axis], 0) / points.length) as [number, number, number]);

// Horn's symmetric quaternion eigenproblem, solved by cyclic Jacobi sweeps.
// Production instead diagonalizes the 3×3 normal matrix of its SVD.
function horn(pairs: Pair[]) {
  const source = centroid(pairs.map(pair => pair.sensor));
  const target = centroid(pairs.map(pair => pair.scan));
  const s = Array<number>(9).fill(0);
  for (const { sensor, scan } of pairs) {
    const a = new Vector3(...sensor).sub(source).toArray();
    const b = new Vector3(...scan).sub(target).toArray();
    for (let i = 0; i < 3; i++) for (let j = 0; j < 3; j++) s[3 * i + j] += a[i] * b[j];
  }
  const [xx, xy, xz, yx, yy, yz, zx, zy, zz] = s;
  const n = [
    [xx + yy + zz, yz - zy, zx - xz, xy - yx],
    [yz - zy, xx - yy - zz, xy + yx, zx + xz],
    [zx - xz, xy + yx, yy - xx - zz, yz + zy],
    [xy - yx, zx + xz, yz + zy, zz - xx - yy],
  ];
  const vectors: number[][] = indices.map(i => indices.map(j => Number(i === j)));
  for (let pass = 0; pass < 20; pass++) {
    for (const p of indices) for (let q = p + 1; q < 4; q++) {
      if (n[p][q] === 0) continue;
      const angle = Math.atan2(2 * n[p][q], n[q][q] - n[p][p]) / 2;
      const c = Math.cos(angle), s = Math.sin(angle);
      for (const row of n) [row[p], row[q]] = [c * row[p] - s * row[q], s * row[p] + c * row[q]];
      for (const j of indices) [n[p][j], n[q][j]] = [c * n[p][j] - s * n[q][j], s * n[p][j] + c * n[q][j]];
      n[p][q] = n[q][p] = 0;
      for (const row of vectors) [row[p], row[q]] = [c * row[p] - s * row[q], s * row[p] + c * row[q]];
    }
  }
  const best = indices.reduce((a, b) => n[a][a] > n[b][b] ? a : b);
  const [w, x, y, z] = vectors.map(row => row[best]);
  const quaternion = new Quaternion(x, y, z, w).normalize();
  return new Matrix4().makeRotationFromQuaternion(quaternion).setPosition(target.sub(source.applyQuaternion(quaternion)));
}

function production(pairs: Pair[]): Matrix4 {
  const { rotation: r, translation: t } = fitProperRigid(pairs);
  return new Matrix4().set(r[0], r[1], r[2], t[0], r[3], r[4], r[5], t[1], r[6], r[7], r[8], t[2], 0, 0, 0, 1);
}

function point(matrix: Matrix4, xyz: XYZ): XYZ {
  return new Vector3(...xyz).applyMatrix4(matrix).toArray();
}

function rmse(matrix: Matrix4, pairs: Pair[]): number {
  return Math.sqrt(pairs.reduce((sum, pair) => sum + new Vector3(...point(matrix, pair.sensor))
    .distanceToSquared(new Vector3(...pair.scan)), 0) / pairs.length);
}

it('matches an independent Horn oracle for noisy, scaled and reflected clouds', () => {
  let seed = 236812;
  const random = () => ((seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0) / 2 ** 32) * 2 - 1;
  let matrixError = 0, objectiveError = 0, determinantError = 0, orthogonalityError = 0;
  for (let trial = 0; trial < 300; trial++) {
    const axis = new Vector3(random(), random(), random()).normalize();
    const transform = new Matrix4().makeRotationAxis(axis, trial % 5 === 0 ? Math.PI : random() * Math.PI)
      .setPosition(random(), random(), random());
    const pairs = Array.from({ length: 3 + trial % 3 }, (_, i): Pair => {
      const sensor: XYZ = [random(), random(), trial % 7 === 0 ? i * .00001 : random()];
      const [x, y, z] = point(transform, sensor);
      return { sensor, scan: [((trial % 11 === 0 ? -1 : 1) * x) + random() * .003, y + random() * .003,
        (trial % 13 === 0 ? 1.04 : 1) * z + random() * .003] };
    });
    const reference = horn(pairs);
    const fit = production(trial % 2 === 0 ? pairs : pairs.slice().reverse());
    const rotation = fit.clone().setPosition(0, 0, 0);
    const gram = rotation.clone().transpose().multiply(rotation);
    matrixError = Math.max(matrixError, ...fit.elements.map((v, i) => Math.abs(v - reference.elements[i])));
    objectiveError = Math.max(objectiveError, Math.abs(rmse(fit, pairs) - rmse(reference, pairs)));
    determinantError = Math.max(determinantError, Math.abs(1 - fit.determinant()));
    orthogonalityError = Math.max(orthogonalityError, ...gram.elements.map((v, i) => Math.abs(v - Number(i % 5 === 0))));
  }
  console.info('rigid-oracle', { trials: 300, matrixError, objectiveError, determinantError, orthogonalityError });
  expect(matrixError).toBeLessThan(1e-6);
  expect(objectiveError).toBeLessThan(1e-8);
  expect(determinantError).toBeLessThan(1e-9);
  expect(orthogonalityError).toBeLessThan(1e-9);
});

it('composes 100 independently fitted epoch transforms in the correct order', () => {
  const source: XYZ[] = [[-.5, .3, .2], [.4, -.3, .9], [.5, .9, -.1], [.2, .25, -.8]];
  const cumulative = new Matrix4();
  const cumulativeOracle = new Matrix4();
  let previous = source;
  const errors: number[] = [];
  for (let i = 1; i <= 100; i++) {
    const pose = new Matrix4().makeRotationAxis(new Vector3(1, 2, 3).normalize(), i / 21)
      .setPosition(Math.sin(i), i / 30, Math.cos(i));
    const next = source.map(p => point(pose, p));
    const pairs = previous.map((p, j) => ({ sensor: p, scan: next[j] }));
    cumulative.premultiply(production(pairs));
    cumulativeOracle.premultiply(horn(pairs));
    previous = next;
    if ([10, 50, 100].includes(i)) {
      const expected = source.map((p, j) => ({ sensor: p, scan: next[j] }));
      errors.push(rmse(cumulative, expected));
      expect(rmse(cumulativeOracle, expected)).toBeLessThan(1e-9);
    }
  }
  console.info('rigid-chain-rmse-metres', { '10': errors[0], '50': errors[1], '100': errors[2] });
  expect(Math.max(...errors)).toBeLessThan(1e-9);
});

it('separates numerical algorithm error from observation noise across 10/50/100 Float32/outlier/near-degenerate relocalizations', () => {
  let seed = 918273;
  const random = () => ((seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0) / 2 ** 32) * 2 - 1;
  const f32 = (p: XYZ): XYZ => [Math.fround(p[0]), Math.fround(p[1]), Math.fround(p[2])];
  const base: XYZ[] = [[0, 0, 0], [1.5, .2, .03], [.4, 1.8, -.02], [-.9, .7, .05]];
  let maxOracleDiff = 0;
  let maxObsRmse = 0;
  let previous = base;
  for (let step = 1; step <= 100; step += 1) {
    const nearDegenerate = step % 17 === 0;
    const pose = new Matrix4().makeRotationAxis(new Vector3(.3, 1, .2).normalize(), step * .07)
      .setPosition(Math.sin(step * .1), Math.cos(step * .1) * .5, step * .01);
    const cleanNext = (nearDegenerate ? [[0, 0, 0], [1, 0, 0], [.5, .035, 0], [-.5, .035, 0]] as XYZ[] : previous)
      .map(p => point(pose, p));
    const noisyPairs: Pair[] = (nearDegenerate ? [[0, 0, 0], [1, 0, 0], [.5, .035, 0], [-.5, .035, 0]] as XYZ[] : previous)
      .map((p, idx) => ({
        sensor: f32(p),
        scan: f32([
          cleanNext[idx][0] + random() * .002 + (step % 10 === 0 && idx === 3 ? .015 : 0),
          cleanNext[idx][1] + random() * .002,
          cleanNext[idx][2] + random() * .002,
        ]),
      }));
    const inliers = step % 10 === 0 ? noisyPairs.slice(0, 3) : noisyPairs;
    const fit = production(inliers);
    const oracle = horn(inliers);
    maxOracleDiff = Math.max(maxOracleDiff, ...fit.elements.map((v, i) => Math.abs(v - oracle.elements[i])));
    maxObsRmse = Math.max(maxObsRmse, rmse(fit, inliers));
    previous = cleanNext;
  }
  console.info('rigid-noisy-f32-oracle', { steps: 100, maxOracleDiff, maxObsRmse });
  expect(maxOracleDiff).toBeLessThan(1e-5);
  expect(maxObsRmse).toBeLessThan(0.01);
});
