import { lazy, Suspense, useEffect, useState } from 'react';
import type { DeviceWorkflowStatus, RangingProgressStatus } from '../../domain/device';
import { classifyLinks, stationText } from '../../domain/layoutFeedback';
import { rebuildDraft, deriveLayout, type Station } from '../../domain/geometryDraft';
import { sendWorkflowCommand } from '../../api/deviceApi';
import { fetchLayoutHistory, type LayoutHistoryEntry } from '../../api/layoutHistory';
import { useLocale, useT } from '../../i18n';

import { ViewportFailureBoundary } from '../../components/ViewportFailureBoundary';

const GeometryViewport = lazy(() => import('./GeometryViewport'));

interface Props {
  onPairs?: (pairs: Record<string, number | null>) => void;
  workflow: DeviceWorkflowStatus;
  progress?: RangingProgressStatus;
  onSaved: (workflow: DeviceWorkflowStatus) => void;
  onRefresh: () => Promise<boolean>;
}

const label = (id: number) => id ? 'G' + id : 'MAIN';
const coord = (text: string) => /^-?\d{1,3}([.,]\d{1,3})?$/.test(text) ? Math.round(Number(text.replace(',', '.')) * 1000) : null;
type Fields = { x: string; y: string };
const fields = (x?: number | null, y?: number | null) => ({ x: x == null ? '' : String(x / 1000), y: y == null ? '' : String(y / 1000) });

export default function GeometryEditor({ workflow, progress, onPairs, onSaved, onRefresh }: Props) {
  const layout = workflow.layout!;
  const t = useT();
  const { locale } = useLocale();
  const revisioned = layout.saved !== undefined;
  const saved = layout.saved && layout.saved_revision && layout.saved_mm?.length === 12 ? layout.saved_mm : null;
  const [revisions, setRevisions] = useState<LayoutHistoryEntry[] | null>(null);
  const hints = layout.nodes.filter(n => Number.isInteger(n.hint_x) && Number.isInteger(n.hint_y));
  const [selected, select] = useState(1);
  const [manual, setManual] = useState(!layout.tags);
  const [top, setTop] = useState(false);
  const [busy, setBusy] = useState(false);
  const [conflict, setConflict] = useState(false);
  const [error, setError] = useState('');
  const [original] = useState(() => layout.nodes.map((n,i) => {
    const p = progress?.complete && progress.geometry?.nodes.find(node => node.node_id === n.id && node.solved);
    const initial = layout.confirmed || layout.tags ? fields(n.x, n.y) : p ? fields(p.x_mm, p.y_mm) : fields();
    return {...initial,pin:false};
  }));
  const [draft, setDraft] = useState(original);
  const [history, setHistory] = useState<typeof original[]>([]);
  const locked = busy || layout.confirmed || !manual;
  const pinned = new Set(draft.flatMap((p,i) => p.pin ? [i+1] : []));
  const input: Station[] = layout.nodes.map((n,i) => ({id:n.id,cable:n.cable,
    x:coord(draft[i].x), y:coord(draft[i].y), z:!manual || layout.confirmed ? n.z ?? null : n.baro}));
  // Start from the firmware's geometry. Once an operator fixes a point,
  // rebuild all other estimates from measured ranges in the new frame.
  const solution = rebuildDraft(input,pinned,progress?.complete ? progress.pairs ?? [] : []);
  const stations = !manual || layout.confirmed || !pinned.size ? input : solution.stations;
  const active = stations[selected-1];
  const activeFields = pinned.has(selected) ? draft[selected-1] : fields(active.x,active.y);
  const model = deriveLayout(stations);
  const links = classifyLinks(stations,progress?.complete ? progress.pairs ?? [] : [],model);
  const pairSignature = JSON.stringify(Object.fromEntries(model.pairs.flatMap(({a,b,mm}) => [[10*a+b,mm],[10*b+a,mm]])));
  useEffect(() => {
    if (manual && pinned.size && !layout.confirmed) onPairs?.(JSON.parse(pairSignature));
    else onPairs?.({});
    return () => onPairs?.({});
  }, [manual, pinned.size, layout.confirmed, pairSignature, onPairs]);
  const xyz = stations.flatMap(p=>[p.x!,p.y!,p.z!]);
  const matches = !!saved && layout.saved_tags === !manual && saved.every((v,i)=>v===xyz[i]);
  const metre = (mm: number | null) => mm === null ? '?' : (mm / 1000).toLocaleString(locale, { maximumFractionDigits: 3 }) + ' m';
  const remember = () => setHistory(prev => [...prev.slice(-30), draft]);
  async function browse() {
    if (revisions) { setRevisions(null); return; }
    setBusy(true);
    setError('');
    try {
      const rows = await fetchLayoutHistory(workflow.object_id!);
      if ((rows[0]?.revision ?? 0) !== (layout.saved_revision ?? 0)) {
        setConflict(true);
        await onRefresh();
        setError(t('map.load_failed'));
      } else setRevisions(rows);
    } catch {
      setError(t('map.load_failed'));
    } finally { setBusy(false); }
  }
  function startDraft(source?: number[] | 'scan') {
    remember();
    setManual(true);
    setRevisions(null);
    setDraft(layout.nodes.map((n,i) => {
      if (source === 'scan' && hints.includes(n)) return {...fields(n.hint_x,n.hint_y),pin:true};
      if (Array.isArray(source)) return {...fields(source[3*i],source[3*i+1]),pin:true};
      return {...fields(),pin:false};
    }));
  }
  function update(id: number, change: Partial<Fields>) {
    if (locked) return;
    const station = stations[id-1];
    setDraft(prev => prev.map((p,i)=>i+1===id ?
      {...(p.pin ? p : fields(station.x,station.y)),...change,pin:true} :
      // A first adjustment must not erase the other solved BLE coordinates.
      !pinned.size && p.x !== '' && p.y !== '' ? {...p,pin:true} : p));
  }
  async function save(confirm:boolean, advance=false) {
    if (busy || layout.confirmed || model.issue || !workflow.object_id || conflict || (revisioned && confirm !== matches)) return;
    setBusy(true);
    setError('');
    try {
      const payload = {
        layout_source: manual ? 'MANUAL_CAL' : 'APRILTAG_LAYOUT',
        layout_object: workflow.object_id, layout_mm: xyz,
        ...(revisioned ? { layout_revision: layout.saved_revision ?? 0 } : {}),
        ranging_started_at_ms: progress?.started_at_ms ?? 0, ranging_updated_at_ms: progress?.updated_at_ms ?? 0,
      } as const;
      let result = await sendWorkflowCommand(confirm ? 'CONFIRM_LAYOUT' : 'SAVE_LAYOUT', workflow.generation, {}, undefined, payload);
      if (advance && result.ok && !confirm) {
        const next = result.workflow;
        const stored = next.layout;
        if (next.object_id !== workflow.object_id || next.step !== workflow.step ||
            !next.allowed_actions.includes('CONFIRM_LAYOUT') || next.generation === workflow.generation ||
            !stored?.saved || stored.confirmed || stored.saved_tags !== !manual ||
            !stored.saved_revision || stored.saved_revision === layout.saved_revision ||
            stored.saved_mm?.length !== 12 || !stored.saved_mm.every((v,i)=>v===xyz[i])) {
          setConflict(true);
          setError(t('workflow.state_changed'));
          await onRefresh();
          return;
        }
        result = await sendWorkflowCommand('CONFIRM_LAYOUT', next.generation, {}, undefined,
          {...payload, layout_revision:stored.saved_revision});
      }
      if (result.ok) onSaved(result.workflow);
      else {
        const uncertain = result.reason === 'unknown_outcome' || result.reason === 'stale';
        setConflict(uncertain);
        setError(t(uncertain ? 'workflow.state_changed' : 'workflow.distance.rejected'));
      }
      await onRefresh();
    } finally { setBusy(false); }
  }

  const grid = 10 ** Math.max(0, Math.floor(Math.log10(Math.max(...stations.map(p=>p.cable)) / 5000))) * 1000;
  const fallback = <p role="status">{t('map.no3d')}</p>;
  return <section className="geo-map">
    {workflow.step === 'SCAN_REVIEW' && !layout.tags && <p role="alert">{t('map.failed')}</p>}
    <h3>{t(manual ? 'map.manual' : 'map.tags')}</h3>
    {!layout.confirmed && <>
      {workflow.step === 'SCAN_REVIEW' && !layout.tags && hints.length < 4 &&
        <p>{t('map.scan_missing',{nodes:layout.nodes.filter(n=>!hints.includes(n)).map(n=>label(n.id)).join(', ')})}</p>}
      {hints.length > 0 && !layout.tags && <button type="button" disabled={busy} onClick={()=>startDraft('scan')}>
        {t('map.from_scan',{nodes:hints.map(n=>label(n.id)).join(', ')})}</button>}
      <button type="button" disabled={busy} onClick={()=>startDraft()}>{t('map.blank')}</button>
      {saved && !layout.saved_tags && !matches && <button type="button" disabled={busy} onClick={()=>startDraft(saved)}>
        {t('common.open')} {t('map.manual')} #{layout.saved_revision}</button>}
      {revisioned && workflow.object_id && <button type="button" disabled={busy} aria-expanded={!!revisions}
        onClick={()=>void browse()}>{t('map.history')}</button>}
      {revisions?.length === 0 && <p>{t('map.empty_history')}</p>}
      {revisions?.map(row=><details key={row.revision}>
        <summary>#{row.revision} {t(row.source === 'MANUAL_CAL' ? 'map.manual' : 'map.tags')}
          {row.saved_at_ms && ' ' + new Date(row.saved_at_ms).toLocaleString(locale)}</summary>
        {layout.nodes.map((n,i)=><div key={n.id}>{label(n.id)} {row.xyz_mm.slice(i*3,i*3+3).map(metre).join(' / ')}</div>)}
        {row.compatible ? <button type="button" disabled={busy || conflict} onClick={()=>startDraft(row.xyz_mm)}>
          {t('map.apply_xy')}</button> : <p>{t('map.other_nodes')}</p>}
      </details>)}
    </>}
    <div className="geo-tools"><strong>{t('map.main_locked')}</strong>{stations.map(p =>
      <button type="button" key={p.id} aria-pressed={selected === p.id} onClick={() => select(p.id)}>{label(p.id)}</button>)}</div>
    <div className="geo-columns">
      <div>
        <div className="geo-viewport" aria-label={t('map.scene')} role="group">
          {typeof WebGL2RenderingContext === 'undefined' ? fallback :
            <ViewportFailureBoundary renderFailure={()=>fallback} diagnosticEvent="LAYOUT_VIEW_FAILED">
              <Suspense fallback={<p>{t('console.loading_xr')}</p>}>
                <GeometryViewport links={links} {...solution} stations={stations} pinned={pinned} selected={selected} locked={locked}
                  top={top} grid={grid} select={select} remember={remember} move={(id,x,y)=>update(id,fields(x,y))}/>
              </Suspense>
            </ViewportFailureBoundary>}
        </div>
        <div className="geo-tools">
          <button type="button" aria-pressed={!top} onClick={()=>setTop(false)}>3D</button>
          <button type="button" aria-pressed={top} onClick={()=>setTop(true)}>{t('scan.view.top')}</button>
          <span>{t('map.grid')} {metre(grid)}</span>
        </div>
        <output className="geo-coordinates">{stationText(active)}</output>
        {!locked && <p>{t('map.rotate')}</p>}
      </div>
      <div>
        {manual && !layout.confirmed && <p role="status">{t(pinned.has(selected) ? 'map.fixed' :
          active.x===null || active.y===null ? 'map.uncertain' : 'map.estimate')}</p>}
        {!locked && !pinned.has(selected) && active.x===null && solution.options[selected].map((p,i)=>
          <button type="button" key={i} onClick={()=>{remember();update(selected,fields(p.x,p.y));}}>
            {t('map.pin')} &middot; X {metre(p.x)} &middot; Y {metre(p.y)}
          </button>)}
        <p>{label(selected)} · Z {metre(active.z)} · {t('map.cable')} {metre(active.cable)}</p>
        {!manual && <p>{t('map.baro')} {metre(layout.nodes[selected-1].baro)}</p>}
        {(['x', 'y'] as const).map(axis => <label key={axis}>{axis.toUpperCase()} (m)
          <input type="text" inputMode="decimal" value={activeFields[axis]} readOnly={locked}
            onFocus={remember} onChange={e => update(selected, { [axis]: e.target.value })} />
        </label>)}
        {!layout.confirmed && <div className="geo-tools">
          {!manual ? <button type="button" disabled={busy} onClick={() => {
            setDraft(draft.map(p=>({...p,pin:true})));
            setManual(true);
          }}>{t('map.manual')}</button> : <>
            <button type="button" disabled={busy || !history.length} onClick={() => { setDraft(history[history.length-1]); setHistory(history.slice(0,-1)); }}>{t('map.undo')}</button>
            <button type="button" disabled={busy || (!pinned.has(selected) && (active.x===null || active.y===null))}
              onClick={() => {
                remember();
                if (pinned.has(selected)) setDraft(draft.map((p,i)=>i+1===selected ? {...fields(),pin:false} : p));
                else update(selected,activeFields);
              }}>{t(pinned.has(selected) ? 'map.clear' : 'map.pin')}</button>
            <button type="button" disabled={busy} onClick={() => {
              setDraft(layout.tags ? layout.nodes.map(n=>({...fields(n.x,n.y),pin:false})) : original);
              setHistory([]);
              setManual(!layout.tags);
            }}>{t('map.reset')}</button>
          </>}
        </div>}
      </div>
    </div>
    {model.issue && <p role="status">{t(({ height: 'map.height', duplicate: 'map.duplicate', collinear: 'map.collinear', position: 'map.position', identity: 'map.identity', cable: 'map.too_far' } as const)[model.issue])}</p>}
    {error && <p role="alert">{error}</p>}
    {model.issue && <p>{stations.filter(p=>p.z===null || p.x===null || p.y===null ||
      p.x*p.x+p.y*p.y+p.z*p.z>p.cable*p.cable).map(p=>label(p.id)+' ('+
      (p.z===null ? 'Z' : p.x===null || p.y===null ? 'XY' : t('map.cable'))+')').join(', ')}</p>}
    {!layout.confirmed && revisioned && (matches || workflow.allowed_actions.includes('SAVE_LAYOUT')) &&
      <button type="button" disabled={busy || conflict || !!model.issue}
        onClick={()=>void save(matches,true)}>{t('map.continue')}</button>}
    {!layout.confirmed && revisioned && <button type="button" disabled={busy || conflict || !!model.issue || matches}
      onClick={()=>void save(false)}>{t('map.save')}</button>}
    {!layout.confirmed && <button type="button" disabled={busy || conflict || !!model.issue || (revisioned && !matches)} onClick={() => void save(true)}>{t('map.confirm')}</button>}
    {links.some(p=>p.problem) && <p className="geo-key">{t('map.link_help')}</p>}
    <table><thead><tr><th>G</th><th>{t('map.xyz')}</th><th>{t('map.ble')}</th><th>{t('map.delta')}</th></tr></thead>
      <tbody>{links.map(({a,b,mm,problem}) => {
        const pair = progress?.pairs?.find(p => (p.node_a === a && p.node_b === b) || (p.node_a === b && p.node_b === a));
        const raw = pair?.manual ? pair.automatic_distance_mm : pair?.distance_mm;
        const observed = raw && raw > 0 ? raw : null;
        return <tr key={a*10+b} data-issue={problem ?? undefined}><th>{label(a)}–{label(b)}{problem && <small>{t(({
            missing:'map.missing', cable:'map.too_far', duplicate:'map.duplicate', collinear:'map.collinear', ble:'map.no_ble',
          } as const)[problem])}</small>}</th><td>{metre(mm)}</td><td>{metre(observed)}</td>
          <td>{metre(observed && mm !== null ? mm - observed : null)}</td></tr>;
      })}</tbody>
    </table>
  </section>;
}
