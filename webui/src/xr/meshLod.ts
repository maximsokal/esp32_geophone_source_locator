import { pointsFartherThan } from './meshDeviation';
import { indexTriangleSoup } from './meshIndex';
import { diagnoseMeshSelfIntersections, type MeshIntersectionTriangle } from './meshSelfIntersection';

/**
 * The simplifier's error limit, in voxels. It is a quadric estimate, not a hard bound on the distance: on the
 * 2026-11-26 room scan at 0.05 (2.8 mm) 72% of the triangles go, 99% of the surface stays within 2.9 mm and all of it
 * within 6.1 mm both ways, with the borders, components and defect counts unchanged (beside a lone 3 cm spike a test
 * saw 10 mm). At 0.1 and above small features are lost (up to 49 mm) and faces start to cross.
 */
export const DISPLAY_LOD_TOLERANCE_VOXELS = 0.05;
/**
 * The hard bound the estimate does not give: no vertex of the reconstruction ends farther than this from the copy. A 2-3 cm flap or spike has a tiny
 * quadric error and used to vanish (14 and 20 mm on the phone scans once more of the room was meshed): such a vertex and its neighbours are locked
 * and the copy is rebuilt.
 */
export const DISPLAY_LOD_MAX_DEVIATION_VOXELS = 0.12;
const DISPLAY_LOD_MAX_PASSES = 6;

export type SimplifierModule = Pick<typeof import('meshoptimizer/simplifier'), 'MeshoptSimplifier'>;

export interface DisplayLod {
  trianglePositions: Float32Array;
  /** false: the input is returned as it was */
  simplified: boolean;
  /** Why the simplifier could not run (for the caller's log: this also runs inside the reconstruction worker). */
  unavailable?: string;
}

/** Vertices of edges used by more than two faces: they are kept where they are. */
function lockedVertices(indices: Uint32Array, vertexCount: number): Uint8Array {
  const uses = new Map<number, number>();
  const forEachEdge = (visit: (key: number, a: number, b: number) => void): void => {
    for (let corner = 0; corner < indices.length; corner += 3) {
      for (let side = 0; side < 3; side += 1) {
        const a = indices[corner + side], b = indices[corner + (side + 1) % 3];
        visit(a < b ? a * vertexCount + b : b * vertexCount + a, a, b);
      }
    }
  };
  forEachEdge((key) => { uses.set(key, (uses.get(key) ?? 0) + 1); });
  const locked = new Uint8Array(vertexCount);
  forEachEdge((key, a, b) => { if (uses.get(key)! > 2) { locked[a] = 1; locked[b] = 1; } });
  return locked;
}

/**
 * The vertices where the thinned faces have a defect the input does not: a pair of crossing faces, or an edge of three or more faces. The quadric error
 * says nothing about either (phone run 2026-11-28 18:42: one crossing pair and one such edge out of 11 thousand triangles).
 */
function defectVertices(positions: Float32Array, indices: Uint32Array, faces: Uint32Array, voxelSizeMeters: number): Set<number> {
  const crossing = (list: Uint32Array): number[] => {
    const triangles: MeshIntersectionTriangle[] = [];
    const point = (vertex: number): [number, number, number] => [positions[vertex * 3], positions[vertex * 3 + 1], positions[vertex * 3 + 2]];
    for (let corner = 0; corner < list.length; corner += 3) {
      const a = list[corner], b = list[corner + 1], c = list[corner + 2];
      triangles.push({ vertices: [point(a), point(b), point(c)], keys: [a, b, c] });
    }
    const hits = diagnoseMeshSelfIntersections(triangles, new Int32Array(triangles.length), 1, voxelSizeMeters).triangleIntersectionHits;
    const found: number[] = [];
    for (let face = 0; face < triangles.length; face += 1) if (hits[face] > 0) found.push(face);
    return found;
  };
  const broken = new Set<number>();
  const after = crossing(faces);
  if (after.length > 0 && after.length > crossing(indices).length) {
    for (const face of after) for (let corner = 0; corner < 3; corner += 1) broken.add(faces[face * 3 + corner]);
  }
  const ambiguousBefore = lockedVertices(indices, positions.length / 3);
  const ambiguousAfter = lockedVertices(faces, positions.length / 3);
  for (let vertex = 0; vertex < ambiguousAfter.length; vertex += 1) if (ambiguousAfter[vertex] === 1 && ambiguousBefore[vertex] === 0) broken.add(vertex);
  return broken;
}

/**
 * A lighter copy of a reconstructed mesh for drawing only; the reconstruction, its diagnostics and the physical data
 * stay as they are. meshoptimizer collapses edges within the tolerance. Border edges (doorways, windows, the limits
 * of the observed surface) and vertices of ambiguous edges are locked, and separate shells (a thin wall) share no edge,
 * so they cannot be merged. Where the simplifier cannot run, the input comes back unchanged.
 */
export async function simplifyMeshForDisplay(
  trianglePositions: Float32Array,
  voxelSizeMeters: number,
  load: () => Promise<SimplifierModule> = () => import('meshoptimizer/simplifier'),
): Promise<DisplayLod> {
  const unchanged: DisplayLod = { trianglePositions, simplified: false };
  const tolerance = Math.abs(voxelSizeMeters) * DISPLAY_LOD_TOLERANCE_VOXELS;
  if (trianglePositions.length < 18 || !(tolerance > 0)) return unchanged;
  try {
    const { MeshoptSimplifier } = await load();
    if (!MeshoptSimplifier.supported) throw new Error('WebAssembly simplifier is not supported here');
    await MeshoptSimplifier.ready;
    const mesh = indexTriangleSoup(trianglePositions);
    const indices = Uint32Array.from(mesh.indices);
    const vertexCount = mesh.positions.length / 3;
    const locked = lockedVertices(indices, vertexCount);
    const limit = Math.abs(voxelSizeMeters) * DISPLAY_LOD_MAX_DEVIATION_VOXELS;
    for (let pass = 0; pass < DISPLAY_LOD_MAX_PASSES; pass += 1) {
      const [kept] = MeshoptSimplifier.simplifyWithAttributes(
        indices, mesh.positions, 3, new Float32Array(0), 0, [], locked,
        0, tolerance, ['LockBorder', 'ErrorAbsolute'],
      );
      if (kept.length === 0 || kept.length >= indices.length) return unchanged;
      const soup = new Float32Array(kept.length * 3);
      const dropped = new Uint8Array(vertexCount).fill(1);
      for (let corner = 0; corner < kept.length; corner += 1) {
        const vertex = kept[corner] * 3;
        soup[corner * 3] = mesh.positions[vertex]; soup[corner * 3 + 1] = mesh.positions[vertex + 1]; soup[corner * 3 + 2] = mesh.positions[vertex + 2];
        dropped[kept[corner]] = 0;
      }
      const far = pointsFartherThan(mesh.positions, dropped, soup, limit);
      const lost = far.length > 0 ? far : [...defectVertices(mesh.positions, indices, kept, voxelSizeMeters)];
      if (lost.length === 0) return { trianglePositions: soup, simplified: true };
      /* the ring too: with only the vertex held, its base can still be collapsed and its faces go with it */
      const ring = new Uint8Array(vertexCount);
      for (const vertex of lost) ring[vertex] = 1;
      for (let corner = 0; corner < indices.length; corner += 3) {
        if (ring[indices[corner]] + ring[indices[corner + 1]] + ring[indices[corner + 2]] === 0) continue;
        locked[indices[corner]] = 1; locked[indices[corner + 1]] = 1; locked[indices[corner + 2]] = 1;
      }
    }
    return unchanged;                              /* still losing something after every pass: draw the reconstruction itself */
  } catch (error) {
    return { ...unchanged, unavailable: error instanceof Error ? error.message : String(error) };
  }
}
