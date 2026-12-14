import { useId, useRef, useState, type PointerEvent } from 'react';
import type { DeviceWorkflowStatus, RangingProgressStatus } from '../../domain/device';
import { cableRadius, deriveLayout, type Station } from '../../domain/geometryDraft';
import { sendWorkflowCommand } from '../../api/deviceApi';
import { useLocale, useT } from '../../i18n';

interface Props {
  workflow: DeviceWorkflowStatus;
  progress?: RangingProgressStatus;
  onSaved: (workflow: DeviceWorkflowStatus) => void;
  onRefresh: () => Promise<boolean>;
}

const label = (id: number) => id ? 'G' + id : 'MAIN';
const coord = (text: string) => /^-?\d{1,3}([.,]\d{1,3})?$/.test(text) ? Math.round(Number(text.replace(',', '.')) * 1000) : null;
type Fields = { x: string; y: string };
const fields = (x?: number | null, y?: number | null) => ({ x: x == null ? '' : String(x / 1000), y: y == null ? '' : String(y / 1000) });

export default function GeometryEditor({ workflow, progress, onSaved, onRefresh }: Props) {
  const layout = workflow.layout!;
  const t = useT();
  const { locale } = useLocale();
  const grid = useId();
  const [selected, select] = useState(1);
  const [manual, setManual] = useState(!layout.tags);
  const [angle, setAngle] = useState(0);
  const [busy, setBusy] = useState(false);
  const [conflict, setConflict] = useState(false);
  const [error, setError] = useState('');
  const [original] = useState(() => layout.nodes.map(n => {
    const p = progress?.complete && progress.geometry?.nodes.find(node => node.node_id === n.id && node.solved);
    return layout.confirmed || layout.tags ? fields(n.x, n.y) : p ? fields(p.x_mm, p.y_mm) : fields();
  }));
  const [draft, setDraft] = useState(original);
  const [history, setHistory] = useState<Fields[][]>([]);
  const drag = useRef<number | null>(null);
  const locked = busy || layout.confirmed || !manual;
  const stations: Station[] = layout.nodes.map((n, i) => ({ id: n.id, cable: n.cable,
    x: coord(draft[i].x), y: coord(draft[i].y), z: !manual || layout.confirmed ? n.z ?? null : n.baro }));
  const active = stations[selected - 1];
  const radius = cableRadius(active.cable, active.z);
  const model = deriveLayout(stations);
  const scale = Math.max(1000, ...stations.map(p => p.cable)) / 116;
  const c = Math.cos(angle), s = Math.sin(angle);
  const metre = (mm: number | null) => mm === null ? '—' : (mm / 1000).toLocaleString(locale, { maximumFractionDigits: 3 }) + ' m';
  const remember = () => setHistory(prev => [...prev.slice(-30), draft]);
  function update(id: number, change: Partial<Fields>) {
    if (locked) return;
    setDraft(prev => prev.map((p, i) => i + 1 === id ? { ...p, ...change } : p));
  }
  function move(e: PointerEvent<SVGSVGElement>, id: number) {
    const rect = e.currentTarget.getBoundingClientRect();
    const f = 300 * scale / rect.width;
    const x = (e.clientX - rect.left - rect.width / 2) * f;
    const y = (rect.top + rect.height / 2 - e.clientY) * f;
    update(id, fields(Math.round(x*c + y*s), Math.round(y*c - x*s)));
  }
  async function save() {
    if (busy || layout.confirmed || model.issue || !workflow.object_id || conflict) return;
    setBusy(true);
    setError('');
    try {
      const result = await sendWorkflowCommand('CONFIRM_LAYOUT', workflow.generation, {}, undefined, {
        layout_source: manual ? 'MANUAL_CAL' : 'APRILTAG_LAYOUT',
        layout_object: workflow.object_id, layout_mm: stations.flatMap(p => [p.x!, p.y!, p.z!]),
        ranging_started_at_ms: progress?.started_at_ms ?? 0, ranging_updated_at_ms: progress?.updated_at_ms ?? 0,
      });
      if (result.ok) onSaved(result.workflow);
      else {
        const uncertain = result.reason === 'unknown_outcome' || result.reason === 'stale';
        setConflict(uncertain);
        setError(t(uncertain ? 'workflow.state_changed' : 'workflow.distance.rejected'));
      }
      await onRefresh();
    } finally { setBusy(false); }
  }

  const spacing = 10 ** Math.max(0, Math.floor(Math.log10(scale * 20 / 1000))) * 1000 / scale;
  const point = (p: Station) => p.x === null || p.y === null ? null :
    [(p.x*c - p.y*s) / scale, -(p.y*c + p.x*s) / scale];
  return <section className="geo-map">
    {workflow.step === 'SCAN_REVIEW' && !layout.tags && <p role="alert">{t('map.failed')}</p>}
    <h3>{t(manual ? 'map.manual' : 'map.tags')}</h3>
    <div className="geo-tools"><strong>MAIN 🔒</strong>{stations.map(p =>
      <button type="button" key={p.id} aria-pressed={selected === p.id} onClick={() => select(p.id)}>{label(p.id)}</button>)}</div>
    <div className="geo-columns">
      <svg viewBox="-150 -150 300 300" aria-label={t('map.plan')}
        onPointerDown={e => {
          const hit = (e.target as SVGElement).closest('[data-node]');
          const id = hit ? Number(hit.getAttribute('data-node')) : selected;
          if (!id) return;
          select(id);
          if (locked) return;
          remember();
          drag.current = id;
          e.currentTarget.setPointerCapture(e.pointerId);
          if (!hit) move(e, id);
        }}
        onPointerMove={e => { if (drag.current) move(e, drag.current); }}
        onLostPointerCapture={() => { drag.current = null; }}
        onPointerUp={() => { drag.current = null; }} onPointerCancel={() => { drag.current = null; }}>
        <defs><pattern id={grid} width={spacing} height={spacing} patternUnits="userSpaceOnUse" patternTransform={'rotate(' + -angle * 180/Math.PI + ')'}>
          <path d={'M0 ' + spacing + 'V0H' + spacing} stroke="currentColor" fill="none" opacity=".23" />
        </pattern></defs>
        <rect x="-150" y="-150" width="300" height="300" fill={'url(#' + grid + ')'} />
        <g transform={'rotate(' + -angle * 180/Math.PI + ')'}>
          <path d="M-132 0H132 M0 132V-132" stroke="currentColor" opacity=".5" />
          <text x="133" y="4">X</text><text x="-4" y="-135">Y</text>
        </g>
        {radius !== null && <circle r={radius / scale} stroke="#13968e" fill="#13968e12" strokeDasharray="4 3" />}
        {stations.map(p => { const xy = point(p); return xy && <line key={p.id} x2={xy[0]} y2={xy[1]} stroke="currentColor" opacity=".5" />; })}
        <g data-node="0"><circle r="6" fill="currentColor" /><text x="0" y="-10" textAnchor="middle">MAIN</text></g>
        {stations.map(p => { const xy = point(p); return xy && <g key={p.id} data-node={p.id} transform={'translate(' + xy.join(' ') + ')'}>
          <circle r="15" fill="transparent"/><circle r="7" fill={selected === p.id ? '#dc7514' : '#13877f'} />
          <text x="0" y="-11" textAnchor="middle">{label(p.id)}</text></g>; })}
      </svg>
      <div>
        <p>{t('map.grid')} {metre(Math.round(spacing*scale))}</p>
        <button type="button" onClick={() => setAngle(a => (a + Math.PI/2) % (2*Math.PI))}>↻ 90°</button>
        <p>{label(selected)} · Z {metre(active.z)} · {t('map.cable')} {metre(active.cable)}</p>
        {!manual && <p>{t('map.baro')} {metre(layout.nodes[selected-1].baro)}</p>}
        {(['x', 'y'] as const).map(axis => <label key={axis}>{axis.toUpperCase()} (m)
          <input type="text" inputMode="decimal" value={draft[selected-1][axis]} readOnly={locked}
            onFocus={remember} onChange={e => update(selected, { [axis]: e.target.value })} />
        </label>)}
        {!layout.confirmed && <div className="geo-tools">
          {!manual ? <button type="button" disabled={busy} onClick={() => setManual(true)}>{t('map.manual')}</button> : <>
            <button type="button" disabled={busy || !history.length} onClick={() => { setDraft(history[history.length-1]); setHistory(history.slice(0,-1)); }}>{t('map.undo')}</button>
            <button type="button" disabled={busy} onClick={() => { remember(); update(selected, fields()); }}>{t('map.clear')}</button>
            <button type="button" disabled={busy} onClick={() => { remember(); setDraft(original); setManual(!layout.tags); }}>{t('map.reset')}</button>
          </>}
        </div>}
      </div>
    </div>
    {model.issue && <p role="status">{t(({ height: 'map.height', duplicate: 'map.duplicate', collinear: 'map.collinear', position: 'map.position', identity: 'map.identity', cable: 'map.too_far' } as const)[model.issue])}</p>}
    {error && <p role="alert">{error}</p>}
    {!layout.confirmed && <button type="button" disabled={busy || conflict || !!model.issue} onClick={() => void save()}>{t('map.confirm')}</button>}
    <table><thead><tr><th>G</th><th>XYZ</th><th>BLE</th><th>Δ</th></tr></thead>
      <tbody>{model.pairs.map(({a,b,mm}) => {
        const pair = progress?.pairs?.find(p => (p.node_a === a && p.node_b === b) || (p.node_a === b && p.node_b === a));
        const raw = pair?.manual ? pair.automatic_distance_mm : pair?.distance_mm;
        const observed = raw && raw > 0 ? raw : null;
        return <tr key={a*10+b}><th>{label(a)}–{label(b)}</th><td>{metre(mm)}</td><td>{metre(observed)}</td>
          <td>{metre(observed && mm !== null ? mm - observed : null)}</td></tr>;
      })}</tbody>
    </table>
  </section>;
}
