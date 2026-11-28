/*
 * Welding vertices that are close but not equal changes geometry and connectivity, and did create defects: on the 2026-11-26 scan the 6 mm weld made
 * 22 non-manifold edges and 16 self-intersecting pairs out of a soup that had none. So each merge is an operation that is checked before it is made, as in
 * polygon soup repair (CGAL PMP): it is refused if it would give an edge more than two faces, leave a face without area, or make two faces cross that
 * did not cross before. Which vertices are candidates, and where the merged vertex goes, is as before: where every merge passes, so is the result.
 * Corners that are exactly equal are one vertex already and are joined without a check (nothing moves), like meshoptimizer's vertex remap.
 */
import { meshIntersectionEpsilon, meshTrianglesConflict, type MeshIntersectionTriangle } from './meshSelfIntersection';

export type WeldPoint = [number, number, number];

export interface SafeWeld {
  vertices: WeldPoint[];
  triangles: number[][];
  /** Groups of close vertices that could not all be made one. */
  refusedGroups: number;
}

/* below this a triangle has no area: its third corner is within 0.1 mm of the line through the longest edge */
const MIN_ALTITUDE_METERS = 1e-4;

export function hasNoArea(a: WeldPoint, b: WeldPoint, c: WeldPoint): boolean {
  const ux = b[0] - a[0], uy = b[1] - a[1], uz = b[2] - a[2], vx = c[0] - a[0], vy = c[1] - a[1], vz = c[2] - a[2];
  const doubleArea = Math.hypot(uy * vz - uz * vy, uz * vx - ux * vz, ux * vy - uy * vx);
  const longest = Math.max(Math.hypot(ux, uy, uz), Math.hypot(vx, vy, vz), Math.hypot(c[0] - b[0], c[1] - b[1], c[2] - b[2]));
  return doubleArea <= longest * MIN_ALTITUDE_METERS;
}

export function weldWithoutNewDefects(soup: Float32Array, toleranceMeters: number, voxelSizeMeters: number): SafeWeld {
  /* exact vertices, and the groups of them the tolerance puts together */
  const vertices: WeldPoint[] = [];
  const weight: number[] = [];
  const exact = new Map<string, number>();
  const groups = new Map<string, number[]>();
  const triangles: number[][] = [];
  const lookup = (o: number): number => {
    const x = soup[o], y = soup[o + 1], z = soup[o + 2];
    const same = `${x},${y},${z}`;
    let id = exact.get(same);
    if (id === undefined) {
      id = vertices.length; exact.set(same, id); vertices.push([x, y, z]); weight.push(0);
      const group = `${Math.round(x / toleranceMeters)},${Math.round(y / toleranceMeters)},${Math.round(z / toleranceMeters)}`;
      const members = groups.get(group);
      if (members === undefined) groups.set(group, [id]); else members.push(id);
    }
    weight[id] += 1;
    return id;
  };
  for (let t = 0; t + 8 < soup.length; t += 9) {
    const a = lookup(t), b = lookup(t + 3), c = lookup(t + 6);
    if (a !== b && b !== c && a !== c) triangles.push([a, b, c]);
  }

  const alive = new Uint8Array(triangles.length).fill(1);
  const incident: number[][] = vertices.map(() => []);
  triangles.forEach((triangle, index) => { for (const vertex of triangle) incident[vertex].push(index); });

  /* a grid of the faces over their boxes; a face that moves is added to its new cells (a stale entry only costs a box test) */
  const cell = Math.min(0.2, Math.max(0.05, Math.abs(voxelSizeMeters) * 1.5));
  const grid = new Map<number, number[]>();
  const boxes = new Float64Array(triangles.length * 6);                            /* min x, y, z, max x, y, z */
  const boxInto = (target: Float64Array, at: number, a: WeldPoint, b: WeldPoint, c: WeldPoint, margin: number): void => {
    for (let axis = 0; axis < 3; axis += 1) {
      target[at + axis] = Math.min(a[axis], b[axis], c[axis]) - margin;
      target[at + 3 + axis] = Math.max(a[axis], b[axis], c[axis]) + margin;
    }
  };
  /* one number per cell, 17 bits per axis around the origin */
  const forCells = (box: Float64Array, at: number, visit: (key: number) => void): void => {
    const lowY = Math.floor(box[at + 1] / cell), highY = Math.floor(box[at + 4] / cell);
    const lowZ = Math.floor(box[at + 2] / cell), highZ = Math.floor(box[at + 5] / cell);
    for (let x = Math.floor(box[at] / cell), highX = Math.floor(box[at + 3] / cell); x <= highX; x += 1) {
      for (let y = lowY; y <= highY; y += 1) for (let z = lowZ; z <= highZ; z += 1) visit(((x + 65536) * 131072 + (y + 65536)) * 131072 + (z + 65536));
    }
  };
  const cornersOf = (triangle: number): [WeldPoint, WeldPoint, WeldPoint] => [vertices[triangles[triangle][0]], vertices[triangles[triangle][1]], vertices[triangles[triangle][2]]];
  const index = (triangle: number): void => {
    boxInto(boxes, triangle * 6, ...cornersOf(triangle), 0);
    forCells(boxes, triangle * 6, (key) => {
      const list = grid.get(key);
      if (list === undefined) grid.set(key, [triangle]); else if (list[list.length - 1] !== triangle) list.push(triangle);
    });
  };
  for (let triangle = 0; triangle < triangles.length; triangle += 1) index(triangle);
  const reach = new Float64Array(6);
  const visited = new Int32Array(triangles.length);
  let visit = 0;

  const epsilon = meshIntersectionEpsilon(voxelSizeMeters);
  const face = (keys: number[], corners: [WeldPoint, WeldPoint, WeldPoint]): MeshIntersectionTriangle => ({ vertices: corners, keys: [keys[0], keys[1], keys[2]] });

  /** Makes `members` one vertex at `position`, if no defect comes of it. */
  const merge = (members: readonly number[], position: WeldPoint): boolean => {
    const target = members[0];
    const merged = new Set(members);
    const touched = new Set<number>();
    for (const member of members) for (const triangle of incident[member]) if (alive[triangle] === 1) touched.add(triangle);
    const survivors = new Map<number, MeshIntersectionTriangle>();
    const edgeUses = new Map<number, number>();
    for (const triangle of touched) {
      const keys = triangles[triangle].map((vertex) => (merged.has(vertex) ? target : vertex));
      if (keys[0] === keys[1] || keys[1] === keys[2] || keys[0] === keys[2]) continue;       /* two of its corners become one: it collapses and goes */
      const corners = keys.map((vertex) => (vertex === target ? position : vertices[vertex])) as [WeldPoint, WeldPoint, WeldPoint];
      if (hasNoArea(...corners)) return false;
      for (const other of keys) {
        if (other === target) continue;
        const uses = (edgeUses.get(other) ?? 0) + 1;                                        /* only edges at the merged vertex can gain a face */
        if (uses > 2) return false;
        edgeUses.set(other, uses);
      }
      survivors.set(triangle, face(keys, corners));
    }
    for (const [triangle, after] of survivors) {
      const [a, b, c] = after.vertices;
      boxInto(reach, 0, a as WeldPoint, b as WeldPoint, c as WeldPoint, epsilon);
      visit += 1;
      let crosses = false;
      forCells(reach, 0, (key) => {
        if (crosses) return;
        for (const other of grid.get(key) ?? []) {
          if (visited[other] === visit) continue;
          visited[other] = visit;
          if (other === triangle || alive[other] === 0 || (touched.has(other) && !survivors.has(other))) continue;
          const moved = survivors.get(other);
          /* a face this merge moves is judged where it will be; its stored box is where it was */
          if (moved === undefined) {
            const o = other * 6;
            if (boxes[o] > reach[3] || boxes[o + 3] < reach[0] || boxes[o + 1] > reach[4] || boxes[o + 4] < reach[1] || boxes[o + 2] > reach[5] || boxes[o + 5] < reach[2]) continue;
          }
          const then = moved ?? face(triangles[other], cornersOf(other));
          if (!meshTrianglesConflict(after, then, epsilon)) continue;
          if (!meshTrianglesConflict(face(triangles[triangle], cornersOf(triangle)), face(triangles[other], cornersOf(other)), epsilon)) { crosses = true; return; }
        }
      });
      if (crosses) return false;
    }
    vertices[target] = position;
    for (const member of members) {
      if (member === target) continue;
      weight[target] += weight[member];
      for (const triangle of incident[member]) if (alive[triangle] === 1 && !incident[target].includes(triangle)) incident[target].push(triangle);
      incident[member] = [];
    }
    for (const triangle of touched) {
      const after = survivors.get(triangle);
      if (after === undefined) { alive[triangle] = 0; continue; }
      triangles[triangle] = [...after.keys] as number[];
      index(triangle);
    }
    return true;
  };

  const centre = (members: readonly number[]): WeldPoint => {
    const sum: WeldPoint = [0, 0, 0];
    let total = 0;
    for (const member of members) { for (let axis = 0; axis < 3; axis += 1) sum[axis] += vertices[member][axis] * weight[member]; total += weight[member]; }
    return [sum[0] / total, sum[1] / total, sum[2] / total];
  };

  let refusedGroups = 0;
  for (const members of groups.values()) {
    if (members.length < 2 || merge(members, centre(members))) continue;
    refusedGroups += 1;
    /* one vertex at a time: join the nearest kept one that accepts it, at their centre or else without moving either */
    const kept: number[] = [members[0]];
    for (const member of members.slice(1)) {
      const nearest = [...kept].sort((left, right) => squared(vertices[left], vertices[member]) - squared(vertices[right], vertices[member]) || left - right);
      const joined = nearest.some((other) => merge([other, member], centre([other, member])) || merge([other, member], vertices[other]) || merge([other, member], vertices[member]));
      if (!joined) kept.push(member);
    }
  }
  return { vertices, triangles: triangles.filter((_, triangle) => alive[triangle] === 1), refusedGroups };
}

function squared(a: WeldPoint, b: WeldPoint): number {
  return (a[0] - b[0]) ** 2 + (a[1] - b[1]) ** 2 + (a[2] - b[2]) ** 2;
}
