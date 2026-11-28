/* Which points of one surface are farther than a limit from a triangle mesh. A hash grid of the triangles: only those within the limit are ever tested. */

/** Squared distance from point p to the triangle abc (closest point by Voronoi region, Ericson, Real-Time Collision Detection 5.1.5). */
function squaredDistanceToTriangle(px: number, py: number, pz: number, t: Float32Array, o: number): number {
  const ax = t[o], ay = t[o + 1], az = t[o + 2];
  const abx = t[o + 3] - ax, aby = t[o + 4] - ay, abz = t[o + 5] - az;
  const acx = t[o + 6] - ax, acy = t[o + 7] - ay, acz = t[o + 8] - az;
  const apx = px - ax, apy = py - ay, apz = pz - az;
  const squared = (v: number, w: number): number => {
    const dx = apx - v * abx - w * acx, dy = apy - v * aby - w * acy, dz = apz - v * abz - w * acz;
    return dx * dx + dy * dy + dz * dz;
  };
  const d1 = abx * apx + aby * apy + abz * apz, d2 = acx * apx + acy * apy + acz * apz;
  if (d1 <= 0 && d2 <= 0) return squared(0, 0);
  const bpx = apx - abx, bpy = apy - aby, bpz = apz - abz;
  const d3 = abx * bpx + aby * bpy + abz * bpz, d4 = acx * bpx + acy * bpy + acz * bpz;
  if (d3 >= 0 && d4 <= d3) return squared(1, 0);
  const vc = d1 * d4 - d3 * d2;
  if (vc <= 0 && d1 >= 0 && d3 <= 0) return squared(d1 / (d1 - d3), 0);
  const cpx = apx - acx, cpy = apy - acy, cpz = apz - acz;
  const d5 = abx * cpx + aby * cpy + abz * cpz, d6 = acx * cpx + acy * cpy + acz * cpz;
  if (d6 >= 0 && d5 <= d6) return squared(0, 1);
  const vb = d5 * d2 - d1 * d6;
  if (vb <= 0 && d2 >= 0 && d6 <= 0) return squared(0, d2 / (d2 - d6));
  const va = d3 * d6 - d5 * d4;
  if (va <= 0 && d4 - d3 >= 0 && d5 - d6 >= 0) {
    const w = (d4 - d3) / (d4 - d3 + (d5 - d6));
    return squared(1 - w, w);
  }
  const denominator = 1 / (va + vb + vc);
  return squared(vb * denominator, vc * denominator);
}

/** The indices of the points (xyz triples) selected by `candidate` that are farther than `limit` from every triangle of the soup. */
export function pointsFartherThan(points: Float32Array, candidate: Uint8Array, soup: Float32Array, limit: number): number[] {
  const cell = limit * 4;
  const grid = new Map<string, number[]>();
  for (let offset = 0; offset + 8 < soup.length; offset += 9) {
    const low = [0, 0, 0], high = [0, 0, 0];
    for (let axis = 0; axis < 3; axis += 1) {
      low[axis] = Math.floor((Math.min(soup[offset + axis], soup[offset + 3 + axis], soup[offset + 6 + axis]) - limit) / cell);
      high[axis] = Math.floor((Math.max(soup[offset + axis], soup[offset + 3 + axis], soup[offset + 6 + axis]) + limit) / cell);
    }
    for (let x = low[0]; x <= high[0]; x += 1) for (let y = low[1]; y <= high[1]; y += 1) for (let z = low[2]; z <= high[2]; z += 1) {
      const key = `${x},${y},${z}`;
      const list = grid.get(key);
      if (list === undefined) grid.set(key, [offset]); else list.push(offset);
    }
  }
  const far: number[] = [];
  const limitSquared = limit * limit;
  for (let index = 0; index < candidate.length; index += 1) {
    if (candidate[index] === 0) continue;
    const x = points[index * 3], y = points[index * 3 + 1], z = points[index * 3 + 2];
    const near = grid.get(`${Math.floor(x / cell)},${Math.floor(y / cell)},${Math.floor(z / cell)}`);
    if (near === undefined || !near.some((offset) => squaredDistanceToTriangle(x, y, z, soup, offset) <= limitSquared)) far.push(index);
  }
  return far;
}
