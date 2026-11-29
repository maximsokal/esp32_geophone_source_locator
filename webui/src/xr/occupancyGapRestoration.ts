/*
 * Small gaps in a measured flat surface (Issue #43). The voxelised floor had holes: a cell the surface crosses near its far face is mostly air, so the rays
 * that pass over the surface to farther points mark it FREE or leave it UNKNOWN, although the surface was measured around it and often inside it.
 *
 * A cell is restored only when ALL of this holds; none of it alone is enough:
 *  - it is UNKNOWN (neither measured OCCUPIED nor FREE);
 *  - a plane fitted to the measured surfels around it (extractRobustPlanes, 3 cm) passes through it;
 *  - no FREE cell lies behind that plane (this is necessary, never sufficient: the other conditions still apply);
 *  - something was measured inside the cell: a surfel (stable or not yet stable) on that plane, or a depth hit (a hole has nothing at the height of
 *    the surface that surrounds it);
 *  - without a stable surfel of its own on the plane, also: no other surface is measured behind the plane there (a real opening shows what is under
 *    it), and the surface does not already have its measured OCCUPIED cell in the same column;
 *  - the connected gap it belongs to has at most MAX_GAP_CELLS cells, and in all eight directions along the surface every cell of the gap meets either
 *    another cell of the gap or a measured surfel on the same plane: an edge, a doorway or a larger unseen area leaves a direction open.
 *
 * A restored cell is a deduction, not a measurement: it is sent and shown as its own class, and every solver treats it as UNKNOWN.
 */
import { extractRobustPlanes, type RobustPlane, type RobustPlaneSample } from './robustPlaneGeometry';

export const RESTORE_MAX_GAP_CELLS = 4;
export const RESTORE_PLANE_TOLERANCE_METERS = 0.03;
/** The surfels a local plane is fitted to: this near the centre of the cell. */
const FIT_RADIUS_METERS = 0.40;
const MIN_PLANE_SUPPORT = 8;
const MIN_PLANE_SPREAD_METERS = 0.05;
/** The neighbourhood must already be mostly surface before a plane is fitted at all (of the 26 cells around). */
const MIN_SURFACE_NEIGHBOURS = 3;
/** How far behind the plane free air or another surface shows that the surface is open there, in cells. */
const BEHIND_CELLS = 2;
const BEHIND_SURFACE_MIN_METERS = 0.06;
const SAME_PLANE_COSINE = Math.cos((20 * Math.PI) / 180);

export interface GapRestorationInput {
  /** Edge of the occupancy cells, metres. */
  voxelSizeMeters: number;
  /** Stable measured surfels (xyz), their normals (turned toward the camera that saw them) and their count. */
  positions: Float32Array;
  normals: Float32Array;
  pointCount: number;
  /** Measured points that did not become stable. */
  tentativePositions?: Float32Array;
  /** Centres of the measured OCCUPIED cells that are sent, of the FREE cells that are sent, and of every cell with depth hits. */
  occupied: Float32Array;
  free: Float32Array;
  depthHits: Float32Array;
}

export interface GapRestoration {
  /** Centres of the restored cells, xyz. */
  positions: Float32Array;
  /** Cells that passed the per-cell conditions but belong to a gap that is too large or open on a side. */
  rejectedOpenOrLarge: number;
  /** Cells a plane crosses where free air or another surface lies behind it. */
  rejectedOpening: number;
}

type Cell = [number, number, number];
interface Candidate { cell: Cell; normal: [number, number, number]; offset: number }

const keyOf = (x: number, y: number, z: number): string => `${x},${y},${z}`;
const dot = (a: readonly number[], b: readonly number[]): number => a[0] * b[0] + a[1] * b[1] + a[2] * b[2];

export function restoreSurfaceGaps(input: GapRestorationInput): GapRestoration {
  const size = input.voxelSizeMeters;
  const half = size / 2;
  const cellAt = (x: number, y: number, z: number): Cell => [Math.floor(x / size), Math.floor(y / size), Math.floor(z / size)];
  const cellsOf = (centres: Float32Array): Set<string> => {
    const out = new Set<string>();
    for (let o = 0; o + 2 < centres.length; o += 3) out.add(keyOf(...cellAt(centres[o], centres[o + 1], centres[o + 2])));
    return out;
  };
  const occupied = cellsOf(input.occupied), free = cellsOf(input.free), depthHits = cellsOf(input.depthHits);
  const surfels = new Map<string, number[]>();
  const count = Math.min(input.pointCount, Math.floor(input.positions.length / 3), Math.floor(input.normals.length / 3));
  for (let i = 0; i < count; i += 1) {
    const key = keyOf(...cellAt(input.positions[i * 3], input.positions[i * 3 + 1], input.positions[i * 3 + 2]));
    const list = surfels.get(key);
    if (list === undefined) surfels.set(key, [i]); else list.push(i);
  }
  const tentative = new Map<string, number[]>();
  const loose = input.tentativePositions ?? new Float32Array(0);
  for (let i = 0; i * 3 + 2 < loose.length; i += 1) {
    const key = keyOf(...cellAt(loose[i * 3], loose[i * 3 + 1], loose[i * 3 + 2]));
    const list = tentative.get(key);
    if (list === undefined) tentative.set(key, [i]); else list.push(i);
  }

  /* every UNKNOWN cell next to enough measured surface */
  const near = new Map<string, number>();
  for (const key of surfels.keys()) {
    const [x, y, z] = key.split(',').map(Number);
    for (let dx = -1; dx <= 1; dx += 1) for (let dy = -1; dy <= 1; dy += 1) for (let dz = -1; dz <= 1; dz += 1) {
      if (dx === 0 && dy === 0 && dz === 0) continue;
      const other = keyOf(x + dx, y + dy, z + dz);
      near.set(other, (near.get(other) ?? 0) + 1);
    }
  }

  const position = (i: number): [number, number, number] => [input.positions[i * 3], input.positions[i * 3 + 1], input.positions[i * 3 + 2]];
  const onPlane = (indices: readonly number[] | undefined, points: ArrayLike<number>, plane: Candidate): number[] =>
    (indices ?? []).filter((i) => Math.abs(dot(plane.normal, [points[i * 3], points[i * 3 + 1], points[i * 3 + 2]]) - plane.offset) <= RESTORE_PLANE_TOLERANCE_METERS);
  const reach = Math.ceil(FIT_RADIUS_METERS / size);
  const candidates = new Map<string, Candidate>();
  let rejectedOpening = 0;
  for (const [key, neighbours] of [...near].sort(([a], [b]) => (a < b ? -1 : a > b ? 1 : 0))) {
    if (neighbours < MIN_SURFACE_NEIGHBOURS || occupied.has(key) || free.has(key)) continue;
    /* nothing at all was measured inside: not restorable whatever the surroundings say, so no plane is fitted for it */
    if (!surfels.has(key) && !tentative.has(key) && !depthHits.has(key)) continue;
    const cell = key.split(',').map(Number) as Cell;
    const centre = cell.map((value) => (value + 0.5) * size) as [number, number, number];
    const around: number[] = [];
    for (let dx = -reach; dx <= reach; dx += 1) for (let dy = -reach; dy <= reach; dy += 1) for (let dz = -reach; dz <= reach; dz += 1) {
      for (const i of surfels.get(keyOf(cell[0] + dx, cell[1] + dy, cell[2] + dz)) ?? []) {
        const p = position(i);
        if (Math.hypot(p[0] - centre[0], p[1] - centre[1], p[2] - centre[2]) <= FIT_RADIUS_METERS) around.push(i);
      }
    }
    if (around.length < MIN_PLANE_SUPPORT) continue;
    around.sort((a, b) => a - b);
    const samples: RobustPlaneSample[] = around.map((i) => ({
      position: position(i), normal: [input.normals[i * 3], input.normals[i * 3 + 1], input.normals[i * 3 + 2]], weight: 1,
    }));
    const crosses = (plane: RobustPlane): boolean =>
      Math.abs(dot(plane.normal, centre) - plane.d) <= half * (Math.abs(plane.normal[0]) + Math.abs(plane.normal[1]) + Math.abs(plane.normal[2]));
    const plane = extractRobustPlanes(samples, {
      maxPlanes: 3, minSupport: MIN_PLANE_SUPPORT, inlierThresholdMeters: RESTORE_PLANE_TOLERANCE_METERS, minimumTangentSpreadMeters: MIN_PLANE_SPREAD_METERS,
    }).filter(crosses).sort((a, b) => b.support - a.support)[0];
    if (plane === undefined) continue;
    /* which side is behind: opposite to the way the surfels face */
    const facing = [0, 0, 0];
    for (const index of plane.inlierIndices) for (let axis = 0; axis < 3; axis += 1) facing[axis] += input.normals[around[index] * 3 + axis];
    if (!(Math.abs(dot(facing, plane.normal)) > 0.5 * plane.inlierIndices.length)) continue;
    const sign = dot(facing, plane.normal) < 0 ? -1 : 1;
    const normal = plane.normal.map((value) => value * sign) as [number, number, number];
    const candidate: Candidate = { cell, normal, offset: plane.d * sign };
    const above = dot(normal, centre) - candidate.offset;
    const foot = centre.map((value, axis) => value - above * normal[axis]) as [number, number, number];

    const ownSurfel = onPlane(surfels.get(key), input.positions, candidate).length > 0;
    /* open there? free air behind the plane, or (where the cell holds no surfel of this surface) another surface seen under it */
    let open = false;
    for (let step = 1; step <= BEHIND_CELLS && !open; step += 1) {
      const behind = foot.map((value, axis) => value - normal[axis] * step * size) as [number, number, number];
      open = free.has(keyOf(...cellAt(...behind)));
    }
    if (!open && !ownSurfel) {
      for (let dx = -reach; dx <= reach && !open; dx += 1) for (let dy = -reach; dy <= reach && !open; dy += 1) for (let dz = -reach; dz <= reach && !open; dz += 1) {
        for (const i of surfels.get(keyOf(cell[0] + dx, cell[1] + dy, cell[2] + dz)) ?? []) {
          const p = position(i);
          const depth = -(dot(normal, p) - candidate.offset);
          if (depth <= BEHIND_SURFACE_MIN_METERS || depth > FIT_RADIUS_METERS) continue;
          if (Math.hypot(p[0] + normal[0] * depth - foot[0], p[1] + normal[1] * depth - foot[1], p[2] + normal[2] * depth - foot[2]) <= half) { open = true; break; }
        }
      }
    }
    if (open) { rejectedOpening += 1; continue; }

    /* the surface already has its measured cell in this column: there is no gap to restore */
    const dominant = [0, 1, 2].reduce((best, axis) => (Math.abs(normal[axis]) > Math.abs(normal[best]) ? axis : best), 0);
    const represented = !ownSurfel && [-1, 1].some((step) => {
      const other: Cell = [cell[0], cell[1], cell[2]];
      other[dominant] += step;
      const otherKey = keyOf(...other);
      return occupied.has(otherKey) && onPlane(surfels.get(otherKey), input.positions, candidate).length > 0;
    });
    if (represented) continue;
    /* a point inside the cell but off this plane is not a measurement of this surface */
    if (!ownSurfel && !depthHits.has(key) && onPlane(tentative.get(key), loose, candidate).length === 0) continue;
    candidates.set(key, candidate);
  }

  const samePlane = (a: Candidate, b: Candidate): boolean => dot(a.normal, b.normal) >= SAME_PLANE_COSINE &&
    Math.abs(dot(a.normal, b.cell.map((value) => (value + 0.5) * size)) - a.offset - (dot(b.normal, b.cell.map((value) => (value + 0.5) * size)) - b.offset)) <= RESTORE_PLANE_TOLERANCE_METERS;

  const restored: number[] = [];
  const done = new Set<string>();
  let rejectedOpenOrLarge = 0;
  for (const [key, first] of candidates) {
    if (done.has(key)) continue;
    const gap = new Map<string, Candidate>([[key, first]]);
    done.add(key);
    for (const member of gap.values()) {                       /* grows while it is walked */
      for (let dx = -1; dx <= 1; dx += 1) for (let dy = -1; dy <= 1; dy += 1) for (let dz = -1; dz <= 1; dz += 1) {
        const otherKey = keyOf(member.cell[0] + dx, member.cell[1] + dy, member.cell[2] + dz);
        const other = candidates.get(otherKey);
        if (other === undefined || done.has(otherKey) || !samePlane(member, other)) continue;
        gap.set(otherKey, other);
        done.add(otherKey);
      }
    }
    const enclosed = gap.size <= RESTORE_MAX_GAP_CELLS && [...gap.values()].every((member) => {
      const dominant = [0, 1, 2].reduce((best, axis) => (Math.abs(member.normal[axis]) > Math.abs(member.normal[best]) ? axis : best), 0);
      const [u, v] = [(dominant + 1) % 3, (dominant + 2) % 3];
      for (let du = -1; du <= 1; du += 1) for (let dv = -1; dv <= 1; dv += 1) {
        if (du === 0 && dv === 0) continue;
        const met = [-1, 0, 1].some((dw) => {
          const other: Cell = [member.cell[0], member.cell[1], member.cell[2]];
          other[u] += du; other[v] += dv; other[dominant] += dw;
          const otherKey = keyOf(...other);
          return gap.has(otherKey) || onPlane(surfels.get(otherKey), input.positions, member).length > 0;
        });
        if (!met) return false;
      }
      return true;
    });
    if (!enclosed) { rejectedOpenOrLarge += gap.size; continue; }
    for (const member of gap.values()) restored.push((member.cell[0] + 0.5) * size, (member.cell[1] + 0.5) * size, (member.cell[2] + 0.5) * size);
  }
  return { positions: Float32Array.from(restored), rejectedOpenOrLarge, rejectedOpening };
}
