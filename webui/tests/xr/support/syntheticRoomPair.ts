/* A synthetic room cut into two overlapping scans A and B (issue #45, MERGE-212551-03). Everything that can change the answer of a seed-pose check is a
   parameter: overlap, sampling density (also non-uniform), depth noise, voxel quantisation, outliers, and the error of the seed. The room's true
   transform is known, so a verdict can be scored: a seed with no error must not be vetoed, a seed with a real error must not be vouched for. */
export interface Surface { positions: Float32Array; normals: Float32Array }
export interface Pose { yaw: number; tx: number; ty: number; tz: number }

export interface PairOptions {
  /** Overlap as a fraction of the room length along x (A covers [0, a], B covers [b, L]; overlap = a - b). */
  overlap: number;
  /** Spacing of the surface samples (m). */
  spacing?: number;
  /** Standard deviation of the depth noise along the surface normal (m). */
  noise?: number;
  /** Snap points to a voxel grid of this size (m); 0 = no quantisation. */
  voxel?: number;
  /** Fraction of points replaced by gross outliers. */
  outliers?: number;
  /** Keep only this fraction of B's points in the overlap, in a band (non-uniform density), 1 = uniform. */
  overlapDensityB?: number;
  /** Room: which surfaces exist. */
  walls?: { xLow?: boolean; xHigh?: boolean; yLow?: boolean; yHigh?: boolean; furniture?: boolean; floor?: boolean };
  seed?: number;
  /** The pose of B in A's frame (the truth). */
  truth?: Pose;
  /** A repeating wall: ribs every `period` metres on the y-low wall (parallel surfaces). */
  ribPeriod?: number;
}

const LENGTH = 5, WIDTH = 4, HEIGHT = 2.5;

function rng(seed: number): () => number {
  let s = seed >>> 0 || 1;
  return () => { s = (Math.imul(s, 1664525) + 1013904223) >>> 0; return s / 0x100000000; };
}
const gauss = (r: () => number): number => Math.sqrt(-2 * Math.log(Math.max(r(), 1e-12))) * Math.cos(2 * Math.PI * r());

interface Sample { p: [number, number, number]; n: [number, number, number] }

function roomSamples(options: PairOptions, random: () => number): Sample[] {
  const h = options.spacing ?? 0.04;
  const w = { xLow: true, xHigh: true, yLow: true, yHigh: true, furniture: true, floor: true, ...options.walls };
  const out: Sample[] = [];
  const plane = (n: [number, number, number], u0: number, u1: number, v0: number, v1: number, at: (u: number, v: number) => [number, number, number]) => {
    /* independent random positions (a real depth camera never samples the same lattice twice): one point per h x h of area, on average */
    const count = Math.round(((u1 - u0) * (v1 - v0)) / (h * h));
    for (let k = 0; k < count; k += 1) out.push({ p: at(u0 + random() * (u1 - u0), v0 + random() * (v1 - v0)), n });
  };
  if (w.floor) plane([0, 0, 1], 0, LENGTH, 0, WIDTH, (u, v) => [u, v, 0]);
  if (w.xLow) plane([1, 0, 0], 0, WIDTH, 0, HEIGHT, (u, v) => [0, u, v]);
  if (w.xHigh) plane([-1, 0, 0], 0, WIDTH, 0, HEIGHT, (u, v) => [LENGTH, u, v]);
  if (w.yLow) plane([0, 1, 0], 0, LENGTH, 0, HEIGHT, (u, v) => [u, 0, v]);
  if (w.yHigh) plane([0, -1, 0], 0, LENGTH, 0, HEIGHT, (u, v) => [u, WIDTH, v]);
  if (w.furniture) {
    // a cupboard 1.0 x 0.6 x 0.9 m at (2.6, 1.8) and a low table 0.8 x 0.8 x 0.45 m at (1.2, 2.8)
    const box = (x0: number, y0: number, dx: number, dy: number, dz: number) => {
      plane([0, 0, 1], x0, x0 + dx, y0, y0 + dy, (u, v) => [u, v, dz]);
      plane([1, 0, 0], y0, y0 + dy, 0, dz, (u, v) => [x0 + dx, u, v]);
      plane([-1, 0, 0], y0, y0 + dy, 0, dz, (u, v) => [x0, u, v]);
      plane([0, 1, 0], x0, x0 + dx, 0, dz, (u, v) => [u, y0 + dy, v]);
      plane([0, -1, 0], x0, x0 + dx, 0, dz, (u, v) => [u, y0, v]);
    };
    box(2.6, 1.8, 1.0, 0.6, 0.9);
    box(1.2, 2.8, 0.8, 0.8, 0.45);
  }
  if (options.ribPeriod !== undefined) {
    // vertical ribs 4 cm deep, every `period` metres, along the whole y-low wall: parallel surfaces that repeat
    for (let x = options.ribPeriod; x < LENGTH; x += options.ribPeriod) plane([1, 0, 0], 0, 0.04, 0, HEIGHT, (u, v) => [x, u, v]);
  }
  return out;
}

function apply(pose: Pose, p: readonly number[]): [number, number, number] {
  const c = Math.cos(pose.yaw), s = Math.sin(pose.yaw);
  return [c * p[0] - s * p[1] + pose.tx, s * p[0] + c * p[1] + pose.ty, p[2] + pose.tz];
}
function invert(pose: Pose): Pose {
  const c = Math.cos(-pose.yaw), s = Math.sin(-pose.yaw);
  return { yaw: -pose.yaw, tx: -(c * pose.tx - s * pose.ty), ty: -(s * pose.tx + c * pose.ty), tz: -pose.tz };
}
const rotate = (yaw: number, n: readonly number[]): [number, number, number] => [Math.cos(yaw) * n[0] - Math.sin(yaw) * n[1], Math.sin(yaw) * n[0] + Math.cos(yaw) * n[1], n[2]];

function pack(samples: readonly Sample[], options: PairOptions, random: () => number, toFrame: (p: [number, number, number]) => [number, number, number], yaw: number): Surface {
  const noise = options.noise ?? 0, voxel = options.voxel ?? 0, outliers = options.outliers ?? 0;
  const positions = new Float32Array(samples.length * 3), normals = new Float32Array(samples.length * 3);
  samples.forEach((sample, index) => {
    const g = noise * gauss(random);
    let p: [number, number, number] = [sample.p[0] + sample.n[0] * g, sample.p[1] + sample.n[1] * g, sample.p[2] + sample.n[2] * g];
    if (random() < outliers) p = [p[0] + (random() - 0.5) * 0.6, p[1] + (random() - 0.5) * 0.6, p[2] + (random() - 0.5) * 0.6];
    p = toFrame(p);
    if (voxel > 0) p = p.map((v) => (Math.floor(v / voxel) + 0.5) * voxel) as [number, number, number];
    positions.set(p, index * 3);
    normals.set(rotate(yaw, sample.n), index * 3);
  });
  return { positions, normals };
}

export interface RoomPair { base: Surface; extension: Surface; truth: Pose }

/** A is the room's x in [0, a]; B is x in [b, L] expressed in B's own frame (the inverse of the truth), so `truth` is the seed that registers B onto A. */
export function roomPair(options: PairOptions): RoomPair {
  const random = rng(options.seed ?? 7);
  const truth = options.truth ?? { yaw: 0.35, tx: 0.4, ty: -0.3, tz: 0.1 };
  /* A and B see the same room but sample it independently */
  const allA = roomSamples(options, rng((options.seed ?? 7) * 2 + 1)), allB = roomSamples(options, rng((options.seed ?? 7) * 3 + 5));
  const a = (LENGTH + options.overlap * LENGTH) / 2, b = (LENGTH - options.overlap * LENGTH) / 2;
  const inA = allA.filter((s) => s.p[0] <= a);
  const bandStart = b, bandEnd = a;
  const inB = allB.filter((s) => s.p[0] >= b).filter((s) => {
    const density = options.overlapDensityB ?? 1;
    return density >= 1 || s.p[0] > bandEnd || s.p[0] < bandStart || random() < density;
  });
  const toB = invert(truth);
  const base = pack(inA, options, random, (p) => p, 0);
  const extension = pack(inB, options, random, (p) => apply(toB, p), toB.yaw);
  return { base, extension, truth };
}

/** The seed with an error of `dx, dy, dz` metres and `dyaw` radians (in A's frame), so a verdict on it can be scored against the truth. */
export function erroneousSeed(truth: Pose, error: { dx?: number; dy?: number; dz?: number; dyaw?: number }): Pose {
  return { yaw: truth.yaw + (error.dyaw ?? 0), tx: truth.tx + (error.dx ?? 0), ty: truth.ty + (error.dy ?? 0), tz: truth.tz + (error.dz ?? 0) };
}
