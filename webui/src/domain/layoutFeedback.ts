import { deriveLayout, type Station } from './geometryDraft';
import type { RangingPairStatus } from './device';

export const nodeName = (id: number) => id ? 'G' + id : 'MAIN';

export function stationText(station: Station) {
  const m = (mm: number | null) => mm == null ? '?' : (mm / 1000).toFixed(3);
  return `G${station.id}  X ${m(station.x)}  Y ${m(station.y)}  Z ${m(station.z)} m`;
}

type Observation = Pick<RangingPairStatus,'node_a'|'node_b'|'state'|'distance_mm'|'manual'>;

export function classifyLinks(stations: Station[], observations: readonly Observation[], model = deriveLayout(stations)) {
  return model.pairs.map(({a,b,mm}) => {
    const left = a === 0 ? { x:0,y:0,z:0 } : stations.find(p=>p.id===a)!;
    const right = stations.find(p=>p.id===b)!;
    const pair = observations.find(p=>(p.node_a===a && p.node_b===b) || (p.node_a===b && p.node_b===a));
    // Use unrounded XYZ for the firmware's 10 mm and cable limits.
    const squared = (left.x!-right.x!)**2 + (left.y!-right.y!)**2 + (left.z!-right.z!)**2;
    const problem = mm === null ? 'missing' :
      squared < 100 ? 'duplicate' :
      a === 0 && squared > right.cable**2 ? 'cable' :
      a !== 0 && model.issue === 'collinear' ? 'collinear' :
      pair && !pair.manual && (pair.state !== 'valid' || pair.distance_mm <= 0) ? 'ble' : null;
    return {a,b,mm,problem} as const;
  });
}
