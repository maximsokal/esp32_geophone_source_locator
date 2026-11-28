/*
 * The copy of the finished mesh that is DRAWN (phone run 2026-11-28 18:42: a dense mesh with small holes and loose bits). The reconstruction itself, its
 * diagnostics, the measured points, the occupancy and every saved artifact stay as they are.
 *
 * Three steps, as in polygon soup repair (CGAL PMP mesh repair) but timid:
 *   - a small loose piece goes only when the measured points do not carry it;
 *   - a hole is closed only when it is small and flat, is a hole (not the rim of a patch), no measured free air passes through it, and the cap makes no
 *     triangle without area and no new crossing (it cannot make a non-manifold edge: every edge it uses was a border);
 *   - meshoptimizer then thins the copy (simplifyMeshForDisplay keeps it free of new crossings and ambiguous edges).
 * Borders are not stitched beyond the reconstruction's own checked weld: on three phone scans only 5 to 22 of about 2500 border vertices had an unjoined,
 * like-facing neighbour within 12 mm, and a wider weld would start to eat 1-3 cm relief.
 */
import { pointsFartherThan } from './meshDeviation';
import { indexTriangleSoup } from './meshIndex';
import { simplifyMeshForDisplay, type SimplifierModule } from './meshLod';
import { defaultMeshRefineOptions } from './meshRefine';
import { meshIntersectionEpsilon, meshTrianglesConflict, type MeshIntersectionTriangle } from './meshSelfIntersection';
import { hasNoArea, type WeldPoint } from './meshSafeWeld';

/** Only a piece under this area can be dropped. */
export const DISPLAY_ISLAND_MAX_AREA_M2 = 0.1;
/** ...and only when fewer measured points than this lie on it. */
export const DISPLAY_ISLAND_MIN_SUPPORT = 6;
export const DISPLAY_ISLAND_SUPPORT_METERS = 0.03;
/** More edges than the reconstruction's own hole filling allows (12): on a fine mesh the count says little; perimeter, edge and flatness limits are the same. */
export const DISPLAY_HOLE_MAX_EDGES = 24;

export interface DisplayEvidence {
  /** Measured surface points, xyz, in the frame of the mesh. */
  measured: Float32Array;
  /** Centres of voxels measured as free air. */
  freeAir: Float32Array;
  freeAirVoxelMeters: number;
}

export type HoleRefusal = 'size' | 'notFlat' | 'rim' | 'smallSurface' | 'freeAir' | 'defect';

export interface DisplayCleanup {
  trianglePositions: Float32Array;
  removedIslands: number;
  removedIslandTriangles: number;
  filledHoles: number;
  holeTrianglesAdded: number;
  refusedHoles: Record<HoleRefusal, number>;
}

const edgeKey = (a: number, b: number): string => (a < b ? `${a}_${b}` : `${b}_${a}`);
const sub = (a: WeldPoint, b: WeldPoint): WeldPoint => [a[0] - b[0], a[1] - b[1], a[2] - b[2]];
const dot = (a: WeldPoint, b: WeldPoint): number => a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
const cross = (a: WeldPoint, b: WeldPoint): WeldPoint => [a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]];
const length = (a: WeldPoint): number => Math.hypot(a[0], a[1], a[2]);

/** The border of a mesh as simple cycles, each walked with its faces on the left; a walk that meets a pinched vertex again is cut there. */
function boundaryCycles(outgoing: ReadonlyMap<number, readonly number[]>): number[][] {
  const used = new Set<string>();
  const cycles: number[][] = [];
  for (const [start, firsts] of outgoing) {
    for (const first of firsts) {
      if (used.has(`${start}>${first}`)) continue;
      const path = [start];
      let current = start;
      for (;;) {
        const next = outgoing.get(current)?.find((vertex) => !used.has(`${current}>${vertex}`));
        if (next === undefined) break;
        used.add(`${current}>${next}`);
        const at = path.indexOf(next);
        if (at >= 0) {
          cycles.push([next, ...path.splice(at + 1)]);
        } else path.push(next);
        current = next;
      }
    }
  }
  return cycles.filter((cycle) => cycle.length >= 3);
}

export function cleanMeshForDisplay(soup: Float32Array, voxelSizeMeters: number, evidence: DisplayEvidence): DisplayCleanup {
  const refusedHoles: Record<HoleRefusal, number> = { size: 0, notFlat: 0, rim: 0, smallSurface: 0, freeAir: 0, defect: 0 };
  const unchanged: DisplayCleanup = { trianglePositions: soup, removedIslands: 0, removedIslandTriangles: 0, filledHoles: 0, holeTrianglesAdded: 0, refusedHoles };
  if (soup.length < 18) return unchanged;
  const indexed = indexTriangleSoup(soup);
  const vertices: WeldPoint[] = [];
  for (let offset = 0; offset < indexed.positions.length; offset += 3) vertices.push([indexed.positions[offset], indexed.positions[offset + 1], indexed.positions[offset + 2]]);
  let faces: number[][] = [];
  for (let offset = 0; offset < indexed.indices.length; offset += 3) faces.push([indexed.indices[offset], indexed.indices[offset + 1], indexed.indices[offset + 2]]);

  /* loose pieces: connected through shared vertices */
  const parent = vertices.map((_, vertex) => vertex);
  const find = (a: number): number => { while (parent[a] !== a) { parent[a] = parent[parent[a]]; a = parent[a]; } return a; };
  for (const face of faces) { parent[find(face[0])] = find(face[1]); parent[find(face[1])] = find(face[2]); }
  const pieces = new Map<number, { faces: number[]; area: number }>();
  faces.forEach((face, index) => {
    const root = find(face[0]);
    const piece = pieces.get(root) ?? pieces.set(root, { faces: [], area: 0 }).get(root)!;
    piece.faces.push(index);
    piece.area += length(cross(sub(vertices[face[1]], vertices[face[0]]), sub(vertices[face[2]], vertices[face[0]]))) / 2;
  });
  const largest = [...pieces.values()].reduce((best, piece) => (piece.area > best.area ? piece : best));
  const dropped = new Set<number>();
  let removedIslands = 0;
  const pointCount = Math.floor(evidence.measured.length / 3);
  const candidate = new Uint8Array(pointCount);
  for (const piece of pieces.values()) {
    if (piece === largest || piece.area >= DISPLAY_ISLAND_MAX_AREA_M2) continue;
    const triangles = new Float32Array(piece.faces.length * 9);
    const low = [Infinity, Infinity, Infinity], high = [-Infinity, -Infinity, -Infinity];
    piece.faces.forEach((face, at) => faces[face].forEach((vertex, corner) => {
      for (let axis = 0; axis < 3; axis += 1) {
        const value = vertices[vertex][axis];
        triangles[at * 9 + corner * 3 + axis] = value;
        low[axis] = Math.min(low[axis], value - DISPLAY_ISLAND_SUPPORT_METERS); high[axis] = Math.max(high[axis], value + DISPLAY_ISLAND_SUPPORT_METERS);
      }
    }));
    let nearby = 0;
    for (let point = 0; point < pointCount; point += 1) {
      let inside = 1;
      for (let axis = 0; axis < 3; axis += 1) { const value = evidence.measured[point * 3 + axis]; if (value < low[axis] || value > high[axis]) { inside = 0; break; } }
      candidate[point] = inside;
      nearby += inside;
    }
    const support = nearby === 0 ? 0 : nearby - pointsFartherThan(evidence.measured, candidate, triangles, DISPLAY_ISLAND_SUPPORT_METERS).length;
    if (support >= DISPLAY_ISLAND_MIN_SUPPORT) continue;
    removedIslands += 1;
    for (const face of piece.faces) dropped.add(face);
  }
  const removedIslandTriangles = dropped.size;
  faces = faces.filter((_, index) => !dropped.has(index));

  /* small holes */
  const options = defaultMeshRefineOptions(voxelSizeMeters);
  const uses = new Map<string, number>();
  for (const face of faces) for (let e = 0; e < 3; e += 1) { const key = edgeKey(face[e], face[(e + 1) % 3]); uses.set(key, (uses.get(key) ?? 0) + 1); }
  const outgoing = new Map<number, number[]>();
  const borderFace = new Map<string, number>();
  const pieceSize = new Map<number, number>();
  faces.forEach((face, index) => {
    pieceSize.set(find(face[0]), (pieceSize.get(find(face[0])) ?? 0) + 1);
    for (let e = 0; e < 3; e += 1) {
      const a = face[e], b = face[(e + 1) % 3];
      if (uses.get(edgeKey(a, b)) !== 1) continue;
      borderFace.set(`${a}>${b}`, index);
      (outgoing.get(a) ?? outgoing.set(a, []).get(a)!).push(b);
    }
  });
  const epsilon = meshIntersectionEpsilon(voxelSizeMeters);
  const asTriangle = (face: readonly number[]): MeshIntersectionTriangle => ({ vertices: [vertices[face[0]], vertices[face[1]], vertices[face[2]]], keys: [face[0], face[1], face[2]] });
  const overlaps = (a: readonly number[], b: readonly number[]): boolean => {
    for (let axis = 0; axis < 3; axis += 1) {
      if (Math.min(vertices[a[0]][axis], vertices[a[1]][axis], vertices[a[2]][axis]) - epsilon > Math.max(vertices[b[0]][axis], vertices[b[1]][axis], vertices[b[2]][axis])) return false;
      if (Math.min(vertices[b[0]][axis], vertices[b[1]][axis], vertices[b[2]][axis]) - epsilon > Math.max(vertices[a[0]][axis], vertices[a[1]][axis], vertices[a[2]][axis])) return false;
    }
    return true;
  };

  let filledHoles = 0, holeTrianglesAdded = 0;
  for (const cycle of boundaryCycles(outgoing)) {
    const corners = cycle.map((vertex) => vertices[vertex]);
    let perimeter = 0, longest = 0;
    for (let i = 0; i < corners.length; i += 1) { const edge = length(sub(corners[(i + 1) % corners.length], corners[i])); perimeter += edge; longest = Math.max(longest, edge); }
    if (cycle.length > DISPLAY_HOLE_MAX_EDGES || perimeter > options.maxHolePerimeterMeters || longest > options.maxHoleEdgeMeters) { refusedHoles.size += 1; continue; }
    const centre: WeldPoint = [0, 0, 0];
    for (const corner of corners) for (let axis = 0; axis < 3; axis += 1) centre[axis] += corner[axis] / corners.length;
    const normal: WeldPoint = [0, 0, 0];                                               /* Newell normal of the walk */
    for (let i = 0; i < corners.length; i += 1) {
      const p = corners[i], q = corners[(i + 1) % corners.length];
      normal[0] += (p[1] - q[1]) * (p[2] + q[2]); normal[1] += (p[2] - q[2]) * (p[0] + q[0]); normal[2] += (p[0] - q[0]) * (p[1] + q[1]);
    }
    const size = length(normal);
    if (!(size > 1e-9)) { refusedHoles.notFlat += 1; continue; }
    const unit: WeldPoint = [normal[0] / size, normal[1] / size, normal[2] / size];
    if (corners.some((corner) => Math.abs(dot(sub(corner, centre), unit)) > options.maxHoleFlatnessMeters)) { refusedHoles.notFlat += 1; continue; }
    /* walked with the faces on the left: around a hole the walk turns against them, around the rim of a patch with them */
    let facing = 0;
    for (let i = 0; i < cycle.length; i += 1) {
      const face = faces[borderFace.get(`${cycle[i]}>${cycle[(i + 1) % cycle.length]}`)!];
      facing += dot(cross(sub(vertices[face[1]], vertices[face[0]]), sub(vertices[face[2]], vertices[face[0]])), unit);
    }
    if (!(facing < 0)) { refusedHoles.rim += 1; continue; }
    if ((pieceSize.get(find(cycle[0])) ?? 0) < options.minSurroundingTrianglesPerHoleEdge * cycle.length) { refusedHoles.smallSurface += 1; continue; }
    const radius = Math.max(...corners.map((corner) => length(sub(corner, centre))));
    let seenThrough = false;
    for (let offset = 0; offset + 2 < evidence.freeAir.length; offset += 3) {
      const away: WeldPoint = [evidence.freeAir[offset] - centre[0], evidence.freeAir[offset + 1] - centre[1], evidence.freeAir[offset + 2] - centre[2]];
      const height = dot(away, unit);
      if (Math.abs(height) <= evidence.freeAirVoxelMeters / 2 && Math.sqrt(Math.max(0, dot(away, away) - height * height)) <= radius) { seenThrough = true; break; }
    }
    if (seenThrough) { refusedHoles.freeAir += 1; continue; }

    /* the cap walks every border edge the other way round, so it is oriented like the surface; three corners need no centre */
    const centreVertex = vertices.length;
    if (cycle.length > 3) vertices.push(centre);
    const cap = cycle.length === 3 ? [[cycle[0], cycle[2], cycle[1]]] : cycle.map((vertex, i) => [centreVertex, cycle[(i + 1) % cycle.length], vertex]);
    const defect = cap.some((added, at) => hasNoArea(vertices[added[0]], vertices[added[1]], vertices[added[2]])
      || faces.some((face) => overlaps(added, face) && (face.every((vertex) => added.includes(vertex)) || meshTrianglesConflict(asTriangle(added), asTriangle(face), epsilon)))
      || cap.slice(at + 1).some((other) => overlaps(added, other) && meshTrianglesConflict(asTriangle(added), asTriangle(other), epsilon)));
    if (defect) { if (cycle.length > 3) vertices.pop(); refusedHoles.defect += 1; continue; }
    faces.push(...cap);
    filledHoles += 1;
    holeTrianglesAdded += cap.length;
  }

  if (removedIslandTriangles === 0 && filledHoles === 0) return unchanged;
  const out = new Float32Array(faces.length * 9);
  faces.forEach((face, index) => face.forEach((vertex, corner) => out.set(vertices[vertex], index * 9 + corner * 3)));
  return { trianglePositions: out, removedIslands, removedIslandTriangles, filledHoles, holeTrianglesAdded, refusedHoles };
}

export interface DisplayMesh extends DisplayCleanup {
  /** false: the cleaned mesh is drawn unthinned (the simplifier could not run, or could not thin it without a loss) */
  simplified: boolean;
  /** why the simplifier could not run */
  unavailable?: string;
}

export async function buildDisplayMesh(soup: Float32Array, voxelSizeMeters: number, evidence: DisplayEvidence, load?: () => Promise<SimplifierModule>): Promise<DisplayMesh> {
  const cleaned = cleanMeshForDisplay(soup, voxelSizeMeters, evidence);
  const lod = await simplifyMeshForDisplay(cleaned.trianglePositions, voxelSizeMeters, load);
  return { ...cleaned, trianglePositions: lod.trianglePositions, simplified: lod.simplified, ...(lod.unavailable === undefined ? {} : { unavailable: lod.unavailable }) };
}
