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

import { rebuildDraft } from '../../src/domain/geometryDraft';
import type { RangingPairStatus } from '../../src/domain/device';

const range = (node_a: number, node_b: number, distance_mm: number, state = 'valid') =>
  ({ node_a, node_b, distance_mm, state, spread_mm: 40 }) as RangingPairStatus;

it('keeps manual anchors and derives unpinned receivers including height and indirect links', () => {
  const points = [[3000,0,0],[0,4000,0],[3000,4000,1200],[6000,4000,0]].map(([x,y,z],i) =>
    ({id:i+1, x:i<2?x:null, y:i<2?y:null, z, cable:8000}));
  const ranges = [range(0,3,5142), range(1,3,4176), range(2,3,3231), range(3,4,3231), range(2,4,6000), range(0,4,7211)];
  const result = rebuildDraft(points, new Set([1,2]), ranges).stations;
  expect(result.slice(0,2)).toEqual(points.slice(0,2));
  expect(result[2].x).toBeCloseTo(3000,-1);
  expect(result[2].y).toBeCloseTo(4000,-1);
  expect(result[3].x).toBeCloseTo(6000,-1);
  expect(result[3].y).toBeCloseTo(4000,-1);
  const rotated = points.map(p=>({...p,x:p.y===null?null:-p.y,y:p.x}));
  expect(rebuildDraft(rotated, new Set([1,2]), ranges).stations[2].x).toBeCloseTo(-4000,-1);
  expect(points[2].x).toBeNull();
});

it('shows reflections after moving one anchor and never silently accepts speculative positions', () => {
  const points = square.map((p,i) => ({...p,x:i===0?3000:null,y:i===0?0:null,cable:6000}));
  const ranges = [range(0,2,5000),range(1,2,4000),range(3,2,900,'missing')];
  const result = rebuildDraft(points,new Set([1]),ranges);
  expect(result.options[2].map(p=>p.y).sort((a,b)=>a-b)).toEqual([-4000,4000]);
  expect(result.stations[1].x).toBeNull();
  expect(result.options[3]).toEqual([]);
  expect(rebuildDraft(points,new Set([1]),[range(0,2,NaN),range(1,2,Infinity)]).options[2]).toEqual([]);
  expect(rebuildDraft(points.map(p=>p.id===2?{...p,z:null}:p),new Set([1]),ranges).options[2]).toEqual([]);
  expect(rebuildDraft(points.map(p=>p.id===2?{...p,cable:4000}:p),new Set([1]),ranges).options[2]).toEqual([]);
});
