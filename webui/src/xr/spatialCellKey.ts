const CELL_KEY_BIAS = 0x10000;
const CELL_KEY_STRIDE = 0x20000;
const CELL_KEY_MAX = CELL_KEY_BIAS - 1;
const CELL_KEY_MIN = -CELL_KEY_BIAS;

export type SpatialCellKey = number | string;

/**
 * Collision-free 3D integer cell key.
 * Packs [-65536, 65535]^3 into an exact 51-bit safe integer (< Number.MAX_SAFE_INTEGER)
 * and falls back to a canonical string key outside that range.
 */
export function spatialCellKey(x: number, y: number, z: number): SpatialCellKey {
  if (
    Number.isInteger(x) && Number.isInteger(y) && Number.isInteger(z) &&
    x >= CELL_KEY_MIN && x <= CELL_KEY_MAX &&
    y >= CELL_KEY_MIN && y <= CELL_KEY_MAX &&
    z >= CELL_KEY_MIN && z <= CELL_KEY_MAX
  ) {
    return ((x + CELL_KEY_BIAS) * CELL_KEY_STRIDE + (y + CELL_KEY_BIAS)) * CELL_KEY_STRIDE + (z + CELL_KEY_BIAS);
  }
  return `${x}:${y}:${z}`;
}
