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
