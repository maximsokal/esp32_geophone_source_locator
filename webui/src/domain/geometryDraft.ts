import type { TagLayoutNode } from '../xr/fiducial/tagLayout';
import { TAG_CONFIRM_MIN_OBSERVATIONS, TAG_CONFIRM_MIN_POSITIONS } from '../xr/fiducial/tagObservationFusion';

/** Positions of device bases, relative to MAIN, in integer millimetres. */
export interface Station {
  id: number;
  x: number | null;
  y: number | null;
  z: number | null;
  cable: number;
}

export function cableRadius(cable: number, z: number | null): number | null {
  if (!Number.isSafeInteger(cable) || cable < 100 || cable > 100000 ||
      z === null || !Number.isSafeInteger(z) || Math.abs(z) > cable) return null;
  return Math.sqrt((cable - z) * (cable + z));
}

type Issue = 'identity' | 'position' | 'height' | 'cable' | 'duplicate' | 'collinear';
const integer = (v: number | null): v is number => v !== null && Number.isSafeInteger(v) && Math.abs(v) <= 100000;

export function deriveLayout(stations: readonly Station[]) {
  const ordered = [...stations].sort((a, b) => a.id - b.id);
  const pairs: { a: number; b: number; mm: number | null }[] = [];
  let issue: Issue | null = null;
  if (ordered.length !== 4 || ordered.some((p, i) => p.id !== i + 1)) return { issue: 'identity' as const, pairs };
  for (const { x, y, z, cable } of ordered) {
    if (!integer(z)) issue ??= 'height';
    else if (!integer(x) || !integer(y)) issue ??= 'position';
    else if (cableRadius(cable, z) === null || x * x + y * y + z * z > cable * cable) issue ??= 'cable';
  }
  const nodes = [{ id: 0, x: 0, y: 0, z: 0 }, ...ordered];
  for (const a of nodes) {
    for (const b of nodes.slice(a.id + 1)) {
      const distance = integer(a.x) && integer(a.y) && integer(a.z) && integer(b.x) && integer(b.y) && integer(b.z)
        ? Math.hypot(a.x - b.x, a.y - b.y, a.z - b.z) : null;
      if (distance !== null && distance < 10) issue ??= 'duplicate';
      pairs.push({ a: a.id, b: b.id, mm: distance === null ? null : Math.round(distance) });
    }
  }
  // Only the remotes sample the wavefield. MAIN cannot make a line of four receivers observable in XY.
  if (!issue) {
    const [a, ...rest] = ordered;
    const area = rest.some(b => rest.some(c => (b.x! - a.x!) * (c.y! - a.y!) !== (b.y! - a.y!) * (c.x! - a.x!)));
    if (!area) issue = 'collinear';
  }
  return { issue, pairs };
}

/** Separate from the raw scan. Tag centres remain in the original registration frame. */
export function fromTags(tags: readonly TagLayoutNode[], cables: readonly number[]): Station[] | null {
  const nodes = [...tags].sort((a, b) => a.nodeId - b.nodeId);
  if (nodes.length !== 5 || cables.length !== 4 || nodes.some((p, i) =>
    p.nodeId !== i || p.tagId !== i || !p.confirmed || !Number.isSafeInteger(p.views) ||
    !Number.isSafeInteger(p.observations) || p.views > p.observations || p.views < TAG_CONFIRM_MIN_POSITIONS ||
    p.observations < TAG_CONFIRM_MIN_OBSERVATIONS || !Number.isSafeInteger(p.uncertaintyMm) ||
    p.uncertaintyMm < 0 || p.uncertaintyMm > 750)) return null;
  const main = nodes[0];
  if (main.xMm !== 0 || main.yMm !== 0 || main.zMm !== 0 || main.uncertaintyMm !== 0) return null;
  const stations = nodes.slice(1).map((p, i) => ({
    id: p.nodeId, x: p.xMm, y: p.yMm, z: p.zMm + (100 - 42), cable: cables[i],
  }));
  return deriveLayout(stations).issue === null ? stations : null;
}

import type { RangingPairStatus } from './device';
import { solveLinear } from './solveLinear';

type XY = { x: number; y: number };
type Link = XY & { dz: number; range: number; radius: number; sigma: number };

// Match nrf_geometry_solver.c refine_solution (Huber IRLS, fixed height).
// Here the user can lock BOTH axes of any number of stations. The normal
// equations have just two variables per trilateration, no anchor columns.
function refine(start: XY, links: Link[], limit: number): XY | null {
  let { x, y } = start;
  for (let step = 0; step < 12; step++) {
    let a = 0, b = 0, c = 0, u = 0, v = 0;
    for (const p of links) {
      const distance = Math.hypot(x-p.x, y-p.y, p.dz);
      if (distance < 1) continue;
      const r = distance - p.range;
      const w = Math.min(1, 1.5 * p.sigma / Math.abs(r)) / (p.sigma ** 2);
      const gx = (x-p.x) / distance, gy = (y-p.y) / distance;
      a += w * gx * gx; b += w * gx * gy; c += w * gy * gy;
      u -= w * gx * r; v -= w * gy * r;
    }
    const delta = solveLinear([[a,b],[b,c]], [u,v]);
    if (!delta || !(a*c > b*b) || (a+c)/(a*c-b*b) > 750**2) return null;
    x += delta[0]; y += delta[1];
    if (Math.hypot(...delta) < 0.1) break;
    if (step === 11) return null;
  }
  x = Math.round(x); y = Math.round(y);
  if (!integer(x) || !integer(y) || Math.hypot(x,y) > limit) return null;
  if (links.some(p => Math.abs(Math.hypot(x-p.x, y-p.y, p.dz)-p.range) > 750)) return null;
  return { x,y };
}

function candidates(links: Link[], limit: number): XY[] {
  const result: XY[] = [];
  for (let i=0; i<links.length; ++i) for (const b of links.slice(i+1)) {
    const a = links[i];
    const dx = b.x-a.x, dy = b.y-a.y;
    const d = Math.hypot(dx,dy);
    if (d < 1) continue;
    const along = (d*d + a.radius**2 - b.radius**2) / (2*d);
    const height = Math.sqrt(Math.max(0,a.radius**2 - along**2));
    for (const side of [-height, height]) {
      const seed = {x:a.x + (along*dx-side*dy)/d, y:a.y + (along*dy+side*dx)/d};
      const p = refine(seed,links,limit);
      if (p && !result.some(q=>Math.hypot(q.x-p.x,q.y-p.y)<2)) result.push(p);
    }
  }
  return result;
}

/** Start points from MAIN-relative ranges alone. Ranges cannot tell azimuth or mirror, so one station
 * goes on +X and a second one on the +Y side; the operator drags them to match the site and
 * rebuildDraft derives the others. Empty without a distance to MAIN. */
export function seedFromRanges(input: readonly Station[], pairs: readonly RangingPairStatus[]) {
  const range = (a: number, b: number) => pairs.find(p => p.state === 'valid' && p.distance_mm > 0 &&
    ((p.node_a === a && p.node_b === b) || (p.node_a === b && p.node_b === a)))?.distance_mm;
  const flat = (distance: number, dz: number) => Math.sqrt(Math.max(0, distance ** 2 - dz ** 2));
  const reach = input.flatMap(p => {
    const distance = range(0, p.id);
    const limit = cableRadius(p.cable, p.z);
    if (distance === undefined || limit === null) return [];
    const radius = flat(distance, p.z!);
    return radius <= limit + 750 ? [{ id: p.id, z: p.z!, radius: Math.min(radius, limit) }] : [];
  });
  const seeds = new Map<number, XY>();
  const links = (id: number) => reach.filter(other => range(id, other.id) !== undefined).length;
  const [first] = [...reach].sort((a, b) => links(b.id) - links(a.id) || a.id - b.id);
  if (!first) return seeds;
  seeds.set(first.id, { x: Math.trunc(first.radius), y: 0 });
  let second: { id: number; x: number; y: number } | undefined;
  for (const other of reach) {
    const distance = range(first.id, other.id);
    if (distance === undefined || first.radius < 1) continue;
    const x = (first.radius ** 2 + other.radius ** 2 - flat(distance, other.z - first.z) ** 2) / (2 * first.radius);
    const clamped = Math.max(-other.radius, Math.min(other.radius, x));
    const y = Math.sqrt(Math.max(0, other.radius ** 2 - clamped ** 2));
    if (!second || y > second.y) second = { id: other.id, x: clamped, y };
  }
  if (second) seeds.set(second.id, { x: Math.trunc(second.x), y: Math.trunc(second.y) });
  return seeds;
}

export function rebuildDraft(input: readonly Station[], pinned: ReadonlySet<number>, pairs: readonly RangingPairStatus[]) {
  const stations = input.map(p=>pinned.has(p.id) ? {...p} : {...p,x:null,y:null});
  const options: XY[][] = Array.from({length:5},()=>[]);
  const regions: Link[][] = Array.from({length:5},()=>[]);
  const main: Station = {id:0,x:0,y:0,z:0,cable:0};
  const fixed = new Set([0,...pinned]);
  for (let pass=0; pass<4; pass++) {
    let changed = false;
    for (const target of stations) {
      const limit = cableRadius(target.cable,target.z);
      if (fixed.has(target.id) || limit===null || target.z===null) continue;
      const links: Link[] = [];
      for (const anchor of [main,...stations]) {
        if (!fixed.has(anchor.id) || !integer(anchor.x) || !integer(anchor.y) || !integer(anchor.z)) continue;
        const pair = pairs.find(p=>(p.node_a===target.id && p.node_b===anchor.id) ||
          (p.node_b===target.id && p.node_a===anchor.id));
        if (!pair || pair.state!=='valid' || !Number.isSafeInteger(pair.distance_mm) ||
            pair.distance_mm<=0 || pair.distance_mm>200000) continue;
        const dz = target.z-anchor.z;
        const sigma = Math.max(150,pair.spread_mm ?? 0);
        if (!Number.isFinite(sigma) || Math.abs(dz)>pair.distance_mm+750) continue;
        links.push({x:anchor.x,y:anchor.y,dz,range:pair.distance_mm,sigma,
          radius:Math.sqrt(Math.max(0,pair.distance_mm**2-dz**2))});
      }
      regions[target.id] = links;
      const choices = candidates(links,limit);
      options[target.id] = choices;
      // Two circles may fit either side of the baseline. Never choose the
      // orientation implicitly, even if rounding leaves only one candidate.
      const [a,...rest] = links;
      if (choices.length === 1 && rest.some(b=>rest.some(c=>
        (b.x-a.x)*(c.y-a.y)!==(c.x-a.x)*(b.y-a.y)))) {
        Object.assign(target, choices[0]);
        fixed.add(target.id);
        changed=true;
      }
    }
    if (!changed) break;
  }
  return { stations, options, regions };
}
