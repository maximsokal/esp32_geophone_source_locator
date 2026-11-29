/*
 * The final (post-scan) low-poly reconstruction: Surface Nets on a SIGNED field. It is separate from the live preview (liveSurfaceNets.ts), whose
 * inside/outside rule wraps a closed skin around the occupied cells and so gives a thin floor two sides.
 *
 * Field: every certified surfel writes its signed distance (along its own normal, which fusion turned toward the camera that saw it) into the lattice
 * nodes close to its tangent plane. The lattice is anchored at the world origin, so data added elsewhere (Continue) does not move it. Free space never
 * turns a normal: next to an edge the nearest FREE cell lies beside the surface and said nothing about its sides (it bent the TSDF mesh into curls).
 *
 * Surface: a quad for every lattice edge whose two ends are both measured and differ in sign. Nothing is filled where a node was not measured, so the
 * surface ends open. A cube may hold several vertices, one per sheet that crosses it, which keeps the mesh manifold (VTK vtkSurfaceNets3D duplicates a
 * point per face-connected part of a non-manifold cube; Dual Marching Cubes takes the parts from the crossing segments on the cube faces, here with the
 * asymptotic decider of the measured face values, which the two cubes of a face share). A second, opposite side exists only where surfels with opposing
 * normals were measured apart from each other.
 */
import { simplifyMeshForDisplay, type SimplifierModule } from './meshLod';
import { analyzeMeshTopology } from './meshRefine';
import { indexTriangleSoup } from './meshIndex';
import { measureSelfIntersections } from './directionalTsdf';
import type { SparseTsdfInput, SparseTsdfMesh } from './sparseTsdf';
import { analyzeSurfaceComponents } from './surfaceComponents';

export const SURFACE_NETS_CELL_METERS = 0.10;
export const SURFACE_NETS_MIN_CELL_METERS = 0.08;
export const SURFACE_NETS_MAX_CELL_METERS = 0.12;
const MIN_CONFIDENCE = 0.58;
const BAND_CELLS = 1.5;
const TANGENT_CELLS = 1.0;
const SIGMA_CELLS = 0.6;
const MIN_NODE_WEIGHT = 0.05;
/** A surfel whose normal is more than 120 degrees from a node's side belongs to the other side. */
const OPPOSITE_COSINE = -0.5;
/** Two opposing sides closer than this along the normal are one surface measured with mixed signs, not a thin object. */
const MIXED_SIGN_OFFSET_METERS = 0.008;
const MIN_SECOND_SIDE_SAMPLES = 2;
/*
 * A surfel the component filter set aside still shapes the surface when it lies on an accepted one: this near an accepted surfel, this close to that
 * surfel's plane, with a normal within 30 degrees. It must agree with an ACCEPTED surfel, so set-aside surfels cannot carry each other further.
 */
const CONFIRM_REACH_METERS = 0.25;
const CONFIRM_PLANE_METERS = 0.02;
const CONFIRM_COSINE = Math.cos(Math.PI / 6);
/* a face is kept only where it is measured: its centre this near a surfel it was built from, its corners within SUPPORT_VERTEX_METERS */
const SUPPORT_CENTRE_CELLS = 0.7;
const SUPPORT_CENTRE_MIN_METERS = 0.06;
export const SURFACE_NETS_SUPPORT_VERTEX_METERS = 0.11;

type V = [number, number, number];

interface Side {
  weight: number;
  value: number;
  normal: V;
  point: V;
  samples: number;
}

interface Crossing {
  /** lower node of the lattice edge and its axis */
  at: V;
  axis: number;
  low: number;
  high: number;
  position: V;
  normal: V;
  /** vertex of this crossing's sheet in each of the four cubes around the edge, by cube key */
  vertex: Map<number, number>;
}

export interface SurfaceNetsExtraction {
  triangles: Float32Array;
  nodeCount: number;
  droppedUnsupported: number;
  droppedFreeAir: number;
  droppedCrossing: number;
}

const OFFSET = 32768;
const nodeKey = (x: number, y: number, z: number): number => ((x + OFFSET) * 65536 + (y + OFFSET)) * 65536 + (z + OFFSET);
const dot = (a: V, b: V): number => a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
const unit = (a: V): V => { const length = Math.hypot(a[0], a[1], a[2]) || 1; return [a[0] / length, a[1] / length, a[2] / length]; };

function addToSide(side: Side, value: number, weight: number, normal: V, point: V, sign = 1): void {
  side.weight += weight;
  side.value += sign * value * weight;
  side.samples += 1;
  for (let axis = 0; axis < 3; axis += 1) {
    side.normal[axis] += sign * normal[axis] * weight;
    side.point[axis] += point[axis] * weight;
  }
}

function integrate(input: SparseTsdfInput, indices: readonly number[], cell: number): Map<number, { at: V; sides: Side[] }> {
  const nodes = new Map<number, { at: V; sides: Side[] }>();
  const band = BAND_CELLS * cell;
  const tangentLimit = (TANGENT_CELLS * cell) ** 2;
  const sigma = (SIGMA_CELLS * cell) ** 2;
  const reach = Math.ceil(Math.hypot(BAND_CELLS, TANGENT_CELLS));
  for (const index of indices) {
    const point: V = [input.positions[index * 3], input.positions[index * 3 + 1], input.positions[index * 3 + 2]];
    const raw: V = [input.normals[index * 3], input.normals[index * 3 + 1], input.normals[index * 3 + 2]];
    if (!point.every(Number.isFinite) || !(Math.hypot(...raw) > 1e-9)) continue;
    const normal = unit(raw);
    const confidence = Math.min(1, input.confidence[index]);
    const base = point.map((value) => Math.floor(value / cell));
    for (let dx = -reach; dx <= reach + 1; dx += 1) for (let dy = -reach; dy <= reach + 1; dy += 1) for (let dz = -reach; dz <= reach + 1; dz += 1) {
      const at: V = [base[0] + dx, base[1] + dy, base[2] + dz];
      const away: V = [at[0] * cell - point[0], at[1] * cell - point[1], at[2] * cell - point[2]];
      const signed = dot(away, normal);
      if (Math.abs(signed) > band) continue;
      const tangent = dot(away, away) - signed * signed;
      if (tangent > tangentLimit) continue;
      const weight = confidence * confidence * Math.exp(-0.5 * tangent / sigma);
      const key = nodeKey(at[0], at[1], at[2]);
      let node = nodes.get(key);
      if (node === undefined) { node = { at, sides: [] }; nodes.set(key, node); }
      let best = -1, bestCosine = -2;
      node.sides.forEach((side, at2) => {
        const cosine = dot(unit(side.normal), normal);
        if (cosine > bestCosine) { best = at2; bestCosine = cosine; }
      });
      if (best < 0 || (bestCosine < OPPOSITE_COSINE && node.sides.length < 2)) {
        const side: Side = { weight: 0, value: 0, normal: [0, 0, 0], point: [0, 0, 0], samples: 0 };
        addToSide(side, signed, weight, normal, point);
        node.sides.push(side);
      } else addToSide(node.sides[best], signed, weight, normal, point);
    }
  }
  for (const node of nodes.values()) {
    if (node.sides.length === 2) {
      node.sides.sort((a, b) => b.weight - a.weight);             /* the stronger side names the surface */
      const [first, second] = node.sides;
      const apart: V = [0, 1, 2].map((axis) => first.point[axis] / first.weight - second.point[axis] / second.weight) as V;
      if (Math.abs(dot(apart, unit(first.normal))) < MIXED_SIGN_OFFSET_METERS) {
        first.weight += second.weight;
        first.value -= second.value;
        first.samples += second.samples;
        for (let axis = 0; axis < 3; axis += 1) { first.normal[axis] -= second.normal[axis]; first.point[axis] += second.point[axis]; }
        node.sides.length = 1;
      } else if (second.samples < MIN_SECOND_SIDE_SAMPLES) node.sides.length = 1;
    }
    node.sides = node.sides.filter((side) => side.weight >= MIN_NODE_WEIGHT);
  }
  return nodes;
}

/** The side of `others` that faces the same way as `side`, if any. */
function matching(side: Side, others: readonly Side[]): Side | null {
  let best: Side | null = null, bestCosine = OPPOSITE_COSINE;
  for (const other of others) {
    const cosine = dot(unit(side.normal), unit(other.normal));
    if (cosine >= bestCosine) { best = other; bestCosine = cosine; }
  }
  return best;
}

function findCrossings(nodes: ReadonlyMap<number, { at: V; sides: Side[] }>, cell: number): Crossing[] {
  const crossings: Crossing[] = [];
  for (const node of nodes.values()) {
    for (let axis = 0; axis < 3; axis += 1) {
      const end: V = [node.at[0], node.at[1], node.at[2]];
      end[axis] += 1;
      const other = nodes.get(nodeKey(end[0], end[1], end[2]));
      if (other === undefined) continue;
      for (const side of node.sides) {
        const mate = matching(side, other.sides);
        if (mate === null || matching(mate, node.sides) !== side) continue;
        const low = side.value / side.weight, high = mate.value / mate.weight;
        if ((low < 0) === (high < 0)) continue;
        const position: V = [node.at[0] * cell, node.at[1] * cell, node.at[2] * cell];
        position[axis] += (low / (low - high)) * cell;
        const a = unit(side.normal), b = unit(mate.normal);
        crossings.push({ at: node.at, axis, low, high, position, normal: unit([a[0] + b[0], a[1] + b[1], a[2] + b[2]]), vertex: new Map() });
      }
    }
  }
  return crossings;
}

/* the four cubes around a lattice edge, in order around it, as offsets along the two other axes */
const RING: ReadonlyArray<readonly [number, number]> = [[-1, -1], [0, -1], [0, 0], [-1, 0]];

interface CubeEdge { crossing: Crossing; /** edge id 0..11 inside the cube */ edge: number }

/* edge id = axis * 4 + offsetOnNextAxis + 2 * offsetOnTheAxisAfter */
const edgeId = (axis: number, u: number, v: number): number => axis * 4 + u + 2 * v;

/* every face of a cube: its four edges in order around it; edge i joins corner i and corner i+1 */
const FACES: ReadonlyArray<readonly number[]> = (() => {
  const faces: number[][] = [];
  for (let normal = 0; normal < 3; normal += 1) {
    const a = (normal + 1) % 3, b = (normal + 2) % 3;
    for (let level = 0; level < 2; level += 1) {
      const edgeBetween = (from: V, to: V): number => {
        const axis = [0, 1, 2].find((k) => from[k] !== to[k])!;
        const low = from[axis] < to[axis] ? from : to;
        return edgeId(axis, low[(axis + 1) % 3], low[(axis + 2) % 3]);
      };
      const corner = (i: number, j: number): V => { const c: V = [0, 0, 0]; c[normal] = level; c[a] = i; c[b] = j; return c; };
      const round = [corner(0, 0), corner(1, 0), corner(1, 1), corner(0, 1)];
      faces.push(round.map((from, i) => edgeBetween(from, round[(i + 1) % 4])));
    }
  }
  return faces;
})();

const compatible = (a: Crossing, b: Crossing): boolean => dot(a.normal, b.normal) >= OPPOSITE_COSINE;

/** Splits the crossings of every cube into sheets and gives each sheet one vertex: the mean of its crossing points. */
function placeVertices(crossings: readonly Crossing[]): V[] {
  const cubes = new Map<number, CubeEdge[]>();
  for (const crossing of crossings) {
    const j = (crossing.axis + 1) % 3, k = (crossing.axis + 2) % 3;
    for (const [dj, dk] of RING) {
      const cube: V = [crossing.at[0], crossing.at[1], crossing.at[2]];
      cube[j] += dj; cube[k] += dk;
      const key = nodeKey(cube[0], cube[1], cube[2]);
      const list = cubes.get(key);
      const entry = { crossing, edge: edgeId(crossing.axis, -dj, -dk) };
      if (list === undefined) cubes.set(key, [entry]); else list.push(entry);
    }
  }
  const vertices: V[] = [];
  for (const [key, entries] of cubes) {
    const parent = entries.map((_, index) => index);
    const find = (a: number): number => { while (parent[a] !== a) { parent[a] = parent[parent[a]]; a = parent[a]; } return a; };
    const join = (a: number, b: number): void => { parent[find(a)] = find(b); };
    for (const face of FACES) {
      const open: number[] = [];
      face.forEach((edge) => entries.forEach((entry, index) => { if (entry.edge === edge) open.push(index); }));
      while (open.length > 0) {                                      /* one sheet of the face at a time */
        const first = open.shift()!;
        const sheet = [first];
        for (let i = open.length - 1; i >= 0; i -= 1) if (compatible(entries[first].crossing, entries[open[i]].crossing)) sheet.push(...open.splice(i, 1));
        const byEdge = face.map((edge) => sheet.find((index) => entries[index].edge === edge));
        if (sheet.length === 4 && byEdge.every((index) => index !== undefined)) {
          /* Ambiguous face. Corner i lies between edge i-1 and edge i; its value is the end of edge i that is on corner i. */
          const value = face.map((edge, i) => {
            const { crossing } = entries[byEdge[i]!];
            const previous = face[(i + 3) % 4];
            const sharesLow = edgeLowCornerIsShared(edge, previous);
            return sharesLow ? crossing.low : crossing.high;
          });
          const denominator = value[0] + value[2] - value[1] - value[3];
          const saddle = Math.abs(denominator) < 1e-12 ? 0 : (value[0] * value[2] - value[1] * value[3]) / denominator;
          if ((saddle < 0) === (value[0] < 0)) { join(byEdge[0]!, byEdge[1]!); join(byEdge[2]!, byEdge[3]!); }   /* corners 0 and 2 stay joined */
          else { join(byEdge[3]!, byEdge[0]!); join(byEdge[1]!, byEdge[2]!); }
        } else for (let i = 1; i < sheet.length; i += 1) join(sheet[0], sheet[i]);
      }
    }
    const sums = new Map<number, { point: V; count: number; vertex: number }>();
    entries.forEach((entry, index) => {
      const root = find(index);
      let sum = sums.get(root);
      if (sum === undefined) { sum = { point: [0, 0, 0], count: 0, vertex: vertices.length }; vertices.push([0, 0, 0]); sums.set(root, sum); }
      for (let axis = 0; axis < 3; axis += 1) sum.point[axis] += entry.crossing.position[axis];
      sum.count += 1;
      entry.crossing.vertex.set(key, sum.vertex);
    });
    for (const sum of sums.values()) vertices[sum.vertex] = [sum.point[0] / sum.count, sum.point[1] / sum.count, sum.point[2] / sum.count];
  }
  return vertices;
}

/** Whether the lower end of cube edge `edge` is the corner it shares with cube edge `other`. */
function edgeLowCornerIsShared(edge: number, other: number): boolean {
  const corners = (id: number): string[] => {
    const axis = Math.floor(id / 4);
    const low: V = [0, 0, 0];
    low[(axis + 1) % 3] = id & 1; low[(axis + 2) % 3] = (id >> 1) & 1;
    const high: V = [low[0], low[1], low[2]];
    high[axis] = 1;
    return [low.join(''), high.join('')];
  };
  return corners(other).includes(corners(edge)[0]);
}

function pointGrid(positions: ArrayLike<number>, indices: readonly number[], size: number): (point: V, radius: number) => boolean {
  const buckets = new Map<number, number[]>();
  for (const index of indices) {
    const key = nodeKey(Math.floor(positions[index * 3] / size), Math.floor(positions[index * 3 + 1] / size), Math.floor(positions[index * 3 + 2] / size));
    const bucket = buckets.get(key);
    if (bucket === undefined) buckets.set(key, [index]); else bucket.push(index);
  }
  return (point, radius) => {
    const reach = Math.ceil(radius / size);
    const base = point.map((value) => Math.floor(value / size));
    for (let dx = -reach; dx <= reach; dx += 1) for (let dy = -reach; dy <= reach; dy += 1) for (let dz = -reach; dz <= reach; dz += 1) {
      for (const index of buckets.get(nodeKey(base[0] + dx, base[1] + dy, base[2] + dz)) ?? []) {
        if ((positions[index * 3] - point[0]) ** 2 + (positions[index * 3 + 1] - point[1]) ** 2 + (positions[index * 3 + 2] - point[2]) ** 2 <= radius * radius) return true;
      }
    }
    return false;
  };
}

/** Free air all around the point: its cell and the six cells next to it were seen empty. */
export function deepInFreeAir(freeAir: Float32Array | undefined, size: number | undefined): (point: readonly number[]) => boolean {
  if (freeAir === undefined || size === undefined || !(size > 0)) return () => false;
  const cells = new Set<number>();
  for (let offset = 0; offset + 2 < freeAir.length; offset += 3) {
    cells.add(nodeKey(Math.floor(freeAir[offset] / size), Math.floor(freeAir[offset + 1] / size), Math.floor(freeAir[offset + 2] / size)));
  }
  return (point) => {
    const [x, y, z] = point.map((value) => Math.floor(value / size));
    return [[0, 0, 0], [1, 0, 0], [-1, 0, 0], [0, 1, 0], [0, -1, 0], [0, 0, 1], [0, 0, -1]]
      .every(([dx, dy, dz]) => cells.has(nodeKey(x + dx, y + dy, z + dz)));
  };
}

/**
 * The low-poly surface of the surfels at `indices`, before the planar areas are thinned. A face is kept where one of the `measured` surfels lies under it:
 * a surfel too isolated to start a surface of its own still confirms that a neighbouring surface reaches it.
 */
export function extractSignedSurfaceNets(input: SparseTsdfInput, indices: readonly number[], cellMeters = SURFACE_NETS_CELL_METERS,
  measured: readonly number[] = indices): SurfaceNetsExtraction {
  const cell = Math.min(SURFACE_NETS_MAX_CELL_METERS, Math.max(SURFACE_NETS_MIN_CELL_METERS, cellMeters));
  const nodes = integrate(input, indices, cell);
  const crossings = findCrossings(nodes, cell);
  const vertices = placeVertices(crossings);
  const supported = pointGrid(input.positions, measured, SURFACE_NETS_SUPPORT_VERTEX_METERS);
  const inFreeAir = deepInFreeAir(input.freeSpacePositions, input.freeSpaceVoxelSizeMeters);
  const centreRadius = Math.max(SUPPORT_CENTRE_MIN_METERS, SUPPORT_CENTRE_CELLS * cell);
  const vertexSupport = new Map<number, boolean>();
  const vertexSupported = (vertex: number): boolean => {
    let known = vertexSupport.get(vertex);
    if (known === undefined) { known = supported(vertices[vertex], SURFACE_NETS_SUPPORT_VERTEX_METERS); vertexSupport.set(vertex, known); }
    return known;
  };
  const faces: number[][] = [];
  let droppedUnsupported = 0, droppedFreeAir = 0;
  for (const crossing of crossings) {
    const j = (crossing.axis + 1) % 3, k = (crossing.axis + 2) % 3;
    const ring = RING.map(([dj, dk]) => {
      const cube: V = [crossing.at[0], crossing.at[1], crossing.at[2]];
      cube[j] += dj; cube[k] += dk;
      return crossing.vertex.get(nodeKey(cube[0], cube[1], cube[2]))!;
    });
    /* the ring runs around the +axis direction; the face looks from the negative end to the positive one, the side the surface was seen from */
    if (crossing.low >= 0) ring.reverse();
    const length = (p: number, q: number): number => Math.hypot(vertices[p][0] - vertices[q][0], vertices[p][1] - vertices[q][1], vertices[p][2] - vertices[q][2]);
    const split = length(ring[0], ring[2]) <= length(ring[1], ring[3])
      ? [[ring[0], ring[1], ring[2]], [ring[0], ring[2], ring[3]]]
      : [[ring[0], ring[1], ring[3]], [ring[1], ring[2], ring[3]]];
    for (const face of split) {
      if (new Set(face).size < 3) continue;
      const centre: V = [0, 1, 2].map((axis) => (vertices[face[0]][axis] + vertices[face[1]][axis] + vertices[face[2]][axis]) / 3) as V;
      if (!supported(centre, centreRadius) || !face.every(vertexSupported)) { droppedUnsupported += 1; continue; }
      const middles = [0, 1, 2].map((side) => [0, 1, 2].map((axis) => (vertices[face[side]][axis] + vertices[face[(side + 1) % 3]][axis]) / 2) as V);
      if ([centre, ...middles].some(inFreeAir)) { droppedFreeAir += 1; continue; }
      faces.push(face);
    }
  }
  const soupOf = (list: readonly number[][]): Float32Array => {
    const soup = new Float32Array(list.length * 9);
    list.forEach((face, index) => face.forEach((vertex, corner) => soup.set(vertices[vertex], index * 9 + corner * 3)));
    return soup;
  };
  const manifold = withoutCrossedOrCrowdedFaces(soupOf(faces), cell);
  return { triangles: manifold.soup, nodeCount: nodes.size, droppedUnsupported, droppedFreeAir, droppedCrossing: manifold.dropped };
}

/*
 * What the construction cannot exclude is removed, which only opens the surface: faces that cross another face, and the faces beyond the second of an
 * edge shared by more than two.
 */
function withoutCrossedOrCrowdedFaces(soup: Float32Array, cell: number): { soup: Float32Array; dropped: number } {
  let current = soup;
  let dropped = 0;
  for (let pass = 0; pass < 4 && current.length >= 18; pass += 1) {
    const hits = measureSelfIntersections(current, cell).triangleIntersectionHits;
    const indexed = indexTriangleSoup(current);
    const uses = new Map<string, number>();
    const keep: number[] = [];
    for (let face = 0; face * 9 < current.length; face += 1) {
      if (hits[face] > 0) continue;
      const corners = [0, 1, 2].map((corner) => indexed.indices[face * 3 + corner]);
      const edges = corners.map((a, i) => { const b = corners[(i + 1) % 3]; return a < b ? `${a}_${b}` : `${b}_${a}`; });
      if (edges.some((edge) => (uses.get(edge) ?? 0) >= 2)) continue;
      for (const edge of edges) uses.set(edge, (uses.get(edge) ?? 0) + 1);
      keep.push(face);
    }
    if (keep.length * 9 === current.length) break;
    dropped += current.length / 9 - keep.length;
    const next = new Float32Array(keep.length * 9);
    keep.forEach((face, index) => next.set(current.subarray(face * 9, face * 9 + 9), index * 9));
    current = next;
  }
  return { soup: current, dropped };
}

/** The set-aside surfels (see CONFIRM_REACH_METERS) that lie on the surface of the accepted ones. */
export function surfelsOnAcceptedSurface(input: SparseTsdfInput, accepted: readonly number[], setAside: readonly number[]): number[] {
  const bucketOf = (index: number): V => [0, 1, 2].map((axis) => Math.floor(input.positions[index * 3 + axis] / CONFIRM_REACH_METERS)) as V;
  const buckets = new Map<number, number[]>();
  for (const index of accepted) {
    const key = nodeKey(...bucketOf(index));
    const bucket = buckets.get(key);
    if (bucket === undefined) buckets.set(key, [index]); else bucket.push(index);
  }
  const normalOf = (index: number): V => unit([input.normals[index * 3], input.normals[index * 3 + 1], input.normals[index * 3 + 2]]);
  return setAside.filter((index) => {
    const base = bucketOf(index);
    const normal = normalOf(index);
    for (let dx = -1; dx <= 1; dx += 1) for (let dy = -1; dy <= 1; dy += 1) for (let dz = -1; dz <= 1; dz += 1) {
      for (const other of buckets.get(nodeKey(base[0] + dx, base[1] + dy, base[2] + dz)) ?? []) {
        const away: V = [0, 1, 2].map((axis) => input.positions[index * 3 + axis] - input.positions[other * 3 + axis]) as V;
        if (Math.hypot(...away) > CONFIRM_REACH_METERS) continue;
        const plane = normalOf(other);
        if (Math.abs(dot(away, plane)) <= CONFIRM_PLANE_METERS && dot(normal, plane) >= CONFIRM_COSINE) return true;
      }
    }
    return false;
  });
}

/**
 * The final low-poly mesh: components as in the TSDF reconstruction (tiny dense islands and chains make no surface), the signed Surface Nets, then
 * meshoptimizer merging flat areas within its checked deviation limit. No hole is closed.
 */
export async function buildFinalSurfaceNetsMesh(
  input: SparseTsdfInput,
  load?: () => Promise<SimplifierModule>,
  cellMeters = SURFACE_NETS_CELL_METERS,
): Promise<SparseTsdfMesh> {
  const started = performance.now();
  const sourcePointCount = Math.min(Math.floor(input.positions.length / 3), Math.floor(input.normals.length / 3), input.confidence.length);
  const components = analyzeSurfaceComponents({
    positions: input.positions, normals: input.normals, confidence: input.confidence, voxelSizeMeters: input.voxelSizeMeters,
    minimumConfidence: MIN_CONFIDENCE,
    adaptiveLinks: { freeSpacePositions: input.freeSpacePositions, freeSpaceVoxelSizeMeters: input.freeSpaceVoxelSizeMeters },
  });
  const eligible: number[] = [], confident: number[] = [], setAside: number[] = [];
  let skippedLowConfidence = 0;
  for (let index = 0; index < sourcePointCount; index += 1) {
    if (!(input.confidence[index] >= MIN_CONFIDENCE)) { skippedLowConfidence += 1; continue; }
    confident.push(index);
    if (components.eligiblePointMask[index] === 1) eligible.push(index);
    else setAside.push(index);
  }
  const confirming = surfelsOnAcceptedSurface(input, eligible, setAside);
  const integrated = [...eligible, ...confirming].sort((a, b) => a - b);
  const extraction = extractSignedSurfaceNets(input, integrated, cellMeters, confident);
  const cell = Math.min(SURFACE_NETS_MAX_CELL_METERS, Math.max(SURFACE_NETS_MIN_CELL_METERS, cellMeters));
  const lod = await simplifyMeshForDisplay(extraction.triangles, cell, load);
  const trianglePositions = lod.trianglePositions;
  const triangleCount = trianglePositions.length / 9;
  const topology = analyzeMeshTopology(trianglePositions, 1e-5);
  const crossing = measureSelfIntersections(trianglePositions, cell);
  return {
    reconstructionMethod: 'surface-nets',
    trianglePositions,
    triangleCount,
    rawTriangleCount: extraction.triangles.length / 9,
    quarantinedTriangleCount: 0,
    topologyDiscardedTriangleCount: extraction.droppedUnsupported + extraction.droppedFreeAir + extraction.droppedCrossing,
    nonManifoldEdgeCount: topology.nonManifoldEdges,
    nonManifoldRepairTriangleCount: 0,
    orientationRepairCount: 0,
    orientationConflictCount: topology.orientationConflicts,
    meshTopologyComponentCount: topology.components,
    selfIntersectionPairCount: crossing.intersectingPairCount,
    selfIntersectionAffectedTriangleCount: crossing.affectedTriangleCount,
    selfIntersectionExactTestedPairs: crossing.exactTestedPairs,
    selfIntersectionBroadPhaseCandidatePairs: crossing.broadPhaseCandidatePairs,
    selfIntersectionTruncated: crossing.truncated,
    selfIntersectionOversizedTriangleCount: crossing.oversizedTriangleCount,
    localNoiseHotspotCount: 0,
    localNoiseHotspotTriangleCount: 0,
    meshNoiseScore: 0,
    sourcePointCount,
    integratedPointCount: integrated.length,
    skippedLowConfidence,
    rejectedComponentPoints: setAside.length - confirming.length,
    componentCount: components.componentCount,
    eligibleComponentCount: components.eligibleComponentCount,
    meshReadiness: components.bestMeshComponent?.meshReadiness ?? 0,
    nodeCount: extraction.nodeCount,
    voxelSizeMeters: cell,
    truncationMeters: cell * BAND_CELLS,
    computeMs: performance.now() - started,
    ...(lod.unavailable === undefined ? {} : { simplifierUnavailable: lod.unavailable }),
  };
}
