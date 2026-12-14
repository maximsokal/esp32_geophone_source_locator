import { expect, it } from 'vitest';
import { cableRadius, deriveLayout, fromTags, type Station } from '../../src/domain/geometryDraft';

const square: Station[] = [[-3, -4], [3, -4], [3, 4], [-3, 4]].map(([x, y], i) =>
  ({ id: i + 1, x: x * 1000, y: y * 1000, z: 0, cable: 5000 }));
const tags = [{ id: 0, x: 0, y: 0, z: 0 }, ...square.map(p => ({ ...p, z: -58 }))].map(p => ({
  nodeId: p.id, tagId: p.id, xMm: p.x!, yMm: p.y!, zMm: p.z, confirmed: true, views: 3, observations: 5, uncertaintyMm: p.id ? 20 : 0,
}));

it('derives 10 distances without BLE, preserving signed coordinates and identities', () => {
  const stations = structuredClone(square).reverse();
  const result = deriveLayout(stations);
  expect(result.issue).toBeNull();
  expect(result.pairs.map(p => p.mm)).toEqual([5000,5000,5000,5000,6000,10000,8000,8000,10000,6000]);
  expect(stations).toEqual([...square].reverse());
  expect(deriveLayout(stations.map(p => ({ ...p, x: -p.x! }))).pairs).toEqual(result.pairs);
  expect(deriveLayout(stations.slice(1)).issue).toBe('identity');
  expect(deriveLayout([...stations.slice(0, 3), stations[0]]).issue).toBe('identity');
  expect(deriveLayout(stations.map(p => ({ ...p, x: p.id * 500, y: -p.id * 500 }))).issue).toBe('collinear');
});

it('allows drafts, never fabricates height, and checks cable lengths before rounding', () => {
  expect(cableRadius(2000, 600)).toBeCloseTo(1907.87840283, 6);
  expect(cableRadius(2000, -2000)).toBe(0);
  expect(cableRadius(2000, 2001)).toBeNull();
  expect(cableRadius(2000, null)).toBeNull();
  const check = (change: Partial<Station>) => deriveLayout([{ ...square[0], ...change }, ...square.slice(1)]);
  expect(check({ z: null }).issue).toBe('height');
  expect(check({ z: null }).pairs.filter(p => p.mm === null)).toHaveLength(4);
  expect(check({ z: -1 }).issue).toBe('cable');
  expect(check({ x: 1907, y: 0, z: -600, cable: 2000 }).issue).toBeNull();
  expect(check({ x: 1908, y: 0, z: 600, cable: 2000 }).issue).toBe('cable');
  for (const x of [null, NaN, Infinity, 1.5, 2147483647]) expect(check({ x }).issue).not.toBeNull();
});

it('uses base heights, not raw tag centres, and rejects provisional or ambiguous observations', () => {
  expect(fromTags(tags, square.map(p => p.cable))).toEqual(square);
  expect(tags[1].zMm).toBe(-58);
  for (const change of [{ confirmed: false }, { observations: 4 }, { views: 2 }, { uncertaintyMm: 751 }, { tagId: 4 }]) {
    expect(fromTags(tags.map((t, i) => i === 1 ? { ...t, ...change } : t), [5000,5000,5000,5000])).toBeNull();
  }
  expect(fromTags(tags.slice(1), [5000,5000,5000,5000])).toBeNull();
});
