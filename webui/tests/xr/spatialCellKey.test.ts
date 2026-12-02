import { describe, expect, it } from 'vitest';

import { spatialCellKey } from '../../src/xr/spatialCellKey';

describe('spatialCellKey', () => {
  it('produces collision-free keys across negative, zero, boundary, and large coordinates', () => {
    const coords: Array<readonly [number, number, number]> = [
      [0, 0, 0],
      [-1, 0, 0],
      [0, -1, 0],
      [0, 0, -1],
      [-1, -1, -1],
      [1, -1, 1],
      [-65536, -65536, -65536],
      [65535, 65535, 65535],
      [-65536, 65535, 0],
      [65535, -65536, 0],
      [-65537, 0, 0],
      [65536, 0, 0],
      [-1_000_000, 500_000, -999_999],
      [1_000_000, -500_000, 999_999],
    ];
    const keys = new Set(coords.map(([x, y, z]) => spatialCellKey(x, y, z)));
    expect(keys.size).toBe(coords.length);
  });

  it('packs in-range coordinates as safe integers and preserves exact equality', () => {
    const packed = spatialCellKey(-12, 34, -56);
    expect(typeof packed).toBe('number');
    expect(Number.isSafeInteger(packed)).toBe(true);
    expect(packed).toBe(spatialCellKey(-12, 34, -56));

    const boundary = spatialCellKey(65535, 65535, 65535);
    expect(typeof boundary).toBe('number');
    expect(Number.isSafeInteger(boundary)).toBe(true);

    const outOfRange = spatialCellKey(65536, 0, 0);
    expect(typeof outOfRange).toBe('string');
    expect(outOfRange).toBe('65536:0:0');
  });
});
