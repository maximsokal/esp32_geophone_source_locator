import { screen, fireEvent, waitFor } from '@testing-library/react';
import type { ComponentProps } from 'react';
import userEvent from '@testing-library/user-event';
import { expect, it, vi } from 'vitest';
import { ensureLazyI18nCatalog } from '../../src/i18n';
import GeometryEditor from '../../src/features/workflow/GeometryEditor';
import { readyStatus, renderUi } from './setup';

for (const count of [0, 10]) it('edits all four nodes with ' + count + ' failed BLE pairs and submits once', async () => {
  await ensureLazyI18nCatalog();
  const user = userEvent.setup();
  const status = readyStatus();
  const workflow = status.workflow!;
  Object.assign(workflow, { step: 'RANGING_RESULT', object_id: 'OBJ_0001', generation: 5,
    allowed_actions: ['CONFIRM_LAYOUT'], layout: { confirmed: false, tags: false, revision_ms: 0,
      nodes: [1,2,3,4].map(id => ({id, cable: 5000, baro: 0})) } });
  const progress = { started_at_ms: 11, updated_at_ms: 22, complete: true, pairs: Array.from({length: count}, () =>
    ({node_a: 0, node_b: 1, distance_mm: 0, state: 'failed'})) };
  const requests: Record<string, unknown>[] = [];
  vi.stubGlobal('fetch', vi.fn(async (_url: unknown, init?: RequestInit) => {
    requests.push(JSON.parse(String(init?.body)));
    return Response.json({ ok: false, reason: 'stale' });
  }));
  renderUi(<GeometryEditor workflow={workflow} progress={progress as never}
    onSaved={vi.fn()} onRefresh={vi.fn(async () => true)} />, 'en');
  for (const id of [1,2,3,4]) {
    await user.click(screen.getByRole('button', { name: 'G' + id }));
    fireEvent.change(screen.getByLabelText('X (m)'), {target: {value: id % 2 ? '-3' : '3'}});
    fireEvent.change(screen.getByLabelText('Y (m)'), {target: {value: id > 2 ? '-4' : '4'}});
  }
  expect(requests).toHaveLength(0);
  expect(screen.getAllByRole('row')).toHaveLength(11);
  await user.click(screen.getByRole('button', {name: 'Confirm geometry'}));
  await waitFor(() => expect(requests).toHaveLength(1));
  expect(requests[0]).toMatchObject({layout_source: 'MANUAL_CAL', command: 'CONFIRM_LAYOUT', generation: 5,
    ranging_started_at_ms: 11, ranging_updated_at_ms: 22,
    layout_mm: [-3000,4000,0,3000,4000,0,-3000,-4000,0,3000,-4000,0]});
  expect((screen.getByLabelText('Y (m)') as HTMLInputElement).value).toBe('-4');
});

it('shows the manually saved layout again when no BLE run solved positions', async () => {
  await ensureLazyI18nCatalog();
  const workflow = readyStatus().workflow!;
  Object.assign(workflow,{step:'RANGING_RESULT',object_id:'OBJ_0001',generation:8,
    allowed_actions:['SAVE_LAYOUT'],layout:{confirmed:false,tags:false,saved:true,saved_tags:false,
    saved_revision:19,saved_mm:[1001,2000,10,3000,4000,0,0,4000,0,3000,0,0],
    nodes:[1,2,3,4].map(id=>({id,cable:6000,baro:0}))}});
  renderUi(<GeometryEditor workflow={workflow} onSaved={vi.fn()} onRefresh={vi.fn(async()=>true)} />, 'en');
  expectMainLocked();
  expect(at(1)[0]).toBe('1.001');
  expect(screen.getByText(/Earlier coordinates are shown/)).toBeTruthy();
});

for (const restored of [false,true]) it('separates save and confirm, restored=' + restored, async () => {
  await ensureLazyI18nCatalog();
  const workflow = readyStatus().workflow!;
  const mm = [1001,2000,10,3000,4000,0,0,4000,0,3000,0,0];
  Object.assign(workflow, { step:'LAYOUT_READY', object_id:'OBJ_0001', generation:7,
    allowed_actions:['SAVE_LAYOUT','CONFIRM_LAYOUT'], layout: {confirmed:false,tags:false,
      saved:restored,saved_tags:false,saved_revision:restored?19:0,saved_mm:restored?mm:undefined,
      nodes:[1,2,3,4].map(id=>({id,cable:6000,baro:id===1?10:0}))}});
  const requests: Record<string, unknown>[] = [];
  vi.stubGlobal('fetch',vi.fn(async (_url: unknown, init?: RequestInit)=>{
    requests.push(JSON.parse(String(init?.body)));
    return Response.json({ok:false,reason:'stale'});
  }));
  renderUi(<GeometryEditor workflow={workflow} onSaved={vi.fn()} onRefresh={vi.fn(async()=>true)} />, 'en');
  const submit = (name:string) => screen.getByRole('button',{ name }) as HTMLButtonElement;
  if (restored) {
    expect(submit('Save layout').disabled).toBe(true);
    expectMainLocked();
    expect(at(1)[0]).toBe('1.001');
    fireEvent.focus(screen.getByLabelText('X (m)'));
    fireEvent.change(screen.getByLabelText('X (m)'),{target:{value:'1.2'}});
    expect(submit('Confirm geometry').disabled).toBe(true);
    fireEvent.click(submit('Undo'));
    fireEvent.click(submit('Confirm geometry'));
  } else {
    for (const id of [1,2,3,4]) {
      fireEvent.click(submit('G'+id));
      fireEvent.change(screen.getByLabelText('X (m)'),{target:{value:String(mm[3*(id-1)]/1000)}});
      fireEvent.change(screen.getByLabelText('Y (m)'),{target:{value:String(mm[3*(id-1)+1]/1000)}});
    }
    expect(submit('Confirm geometry').disabled).toBe(true);
    fireEvent.click(submit('Save layout'));
  }
  await waitFor(()=>expect(requests).toHaveLength(1));
  expect(requests[0]).toMatchObject({layout_revision:restored?19:0,command:restored?'CONFIRM_LAYOUT':'SAVE_LAYOUT',layout_mm:mm});
});

it('restores a manual save in SCAN_REVIEW even while the original tags remain available', async ()=>{
  await ensureLazyI18nCatalog();
  const workflow=readyStatus().workflow!;
  const mm=[1001,2000,10,3000,4000,0,0,4000,0,3000,0,0];
  Object.assign(workflow,{step:'SCAN_REVIEW',object_id:'OBJ_0001',generation:7,
    allowed_actions:['SAVE_LAYOUT','CONFIRM_LAYOUT'],layout:{confirmed:false,tags:true,
      saved:true,saved_tags:false,saved_revision:18,saved_mm:mm,
      nodes:[1,2,3,4].map(id=>({id,cable:6000,baro:id===1?10:0,x:mm[(id-1)*3]-1,y:mm[(id-1)*3+1],z:75}))}});
  const requests: Record<string, unknown>[] = [];
  vi.stubGlobal('fetch',vi.fn(async (_url:unknown,init?:RequestInit)=>{
    requests.push(JSON.parse(String(init?.body)));
    return Response.json({ok:false,reason:'stale'});
  }));
  renderUi(<GeometryEditor workflow={workflow} onSaved={vi.fn()} onRefresh={vi.fn(async()=>true)} />, 'en');
  expect(screen.getByText('Saved layouts')).toBeTruthy();
  fireEvent.click(screen.getByRole('button',{name:/#18/}));
  expectMainLocked();
  expect(at(1)[0]).toBe('1.001');
  fireEvent.click(screen.getByRole('button',{name:'Confirm geometry'}));
  await waitFor(()=>expect(requests).toHaveLength(1));
  expect(requests[0]).toMatchObject({layout_revision:18,layout_source:'MANUAL_CAL',command:'CONFIRM_LAYOUT',layout_mm:mm});
});
for (const stale of [false,'coordinates','generation'] as const) it('saves then confirms only the matching XYZ revision, stale='+stale, async () => {
  await ensureLazyI18nCatalog();
  const workflow = readyStatus().workflow!;
  const nodes = [1,2,3,4].map(id=>({id,cable:6000,baro:0}));
  const mm = [3000,0,0,0,4000,0,-3000,0,0,0,-4000,0];
  Object.assign(workflow,{step:'RANGING_RESULT',object_id:'OBJ_0001',generation:7,
    allowed_actions:['SAVE_LAYOUT','CONFIRM_LAYOUT'],layout:{nodes,tags:false,confirmed:false,saved:false,saved_revision:0}});
  const requests: Record<string,unknown>[] = [];
  const pairs = vi.fn();
  const refresh = vi.fn(async()=>true);
  vi.stubGlobal('fetch',vi.fn(async (_url:unknown,init?:RequestInit)=>{
    requests.push(JSON.parse(String(init?.body)));
    return Response.json({ok:true,workflow:{...workflow,generation:stale === 'generation' ? 7 : 8,layout:{...workflow.layout,
      saved:true,saved_tags:false,saved_revision:19,saved_mm:stale === 'coordinates' ? mm.map(x=>x+1) : mm}}});
  }));
  renderUi(<GeometryEditor workflow={workflow} progress={{complete:true,started_at_ms:11,updated_at_ms:22} as never}
    onPairs={pairs} onSaved={vi.fn()} onRefresh={refresh} />, 'en');
  for (const id of [1,2,3,4]) {
    fireEvent.click(screen.getByRole('button',{name:'G'+id}));
    for (const [i,axis] of ['X','Y'].entries())
      fireEvent.change(screen.getByLabelText(axis+' (m)'),{target:{value:String(mm[3*id-3+i]/1000)}});
  }
  expect([1,2,3,4,12,13,14,23,24,34].map(k=>pairs.mock.calls.at(-1)![0][k])).toEqual([3000,4000,3000,4000,5000,6000,5000,5000,8000,5000]);
  fireEvent.click(screen.getByRole('button',{name:'Save and continue'}));
  await waitFor(()=>expect(refresh).toHaveBeenCalled());
  expect(requests).toHaveLength(stale?1:2);
  expect(requests[0]).toMatchObject({command:'SAVE_LAYOUT',generation:7,layout_mm:mm});
  if (!stale) expect(requests[1]).toMatchObject({command:'CONFIRM_LAYOUT',generation:8,layout_revision:19,
    layout_mm:mm,ranging_started_at_ms:11,ranging_updated_at_ms:22});
});

it('starts a separate scan draft, restores only compatible history XY and keeps current heights', async () => {
  await ensureLazyI18nCatalog();
  const workflow=readyStatus().workflow!;
  const nodes=[1,2,3,4].map(id=>({id,cable:6000,baro:20,...(id===1?{hint_x:1234,hint_y:-400}:{})}));
  Object.assign(workflow,{step:'RANGING_RESULT',object_id:'OBJ_0001',generation:7,
    allowed_actions:['SAVE_LAYOUT','CONFIRM_LAYOUT'], layout:{nodes,confirmed:false,tags:false,saved:false,saved_revision:4}});
  const xyz_mm=[2000,1000,850,3000,4000,0,0,4000,0,3000,0,0];
  const rows=[4,3].map(revision=>({revision,xyz_mm,source:'MANUAL_CAL',members:Array(50).fill(0),
    saved_at_ms:null,scan_frame:'',compatible:revision===3}));
  const writes:Record<string,unknown>[]=[];
  vi.stubGlobal('fetch',vi.fn(async (_url:unknown,init?:RequestInit)=>{
    if (!init?.body) return Response.json({object_id:'OBJ_0001',latest_revision:4,next_revision:0,layouts:rows});
    writes.push(JSON.parse(String(init.body)));
    return Response.json({ok:false,reason:'stale'});
  }));
  renderUi(<GeometryEditor workflow={workflow} onSaved={vi.fn()} onRefresh={vi.fn(async()=>true)}/>,'en');
  const x=()=> at(1)[0];
  expect(x()).toBe('');
  fireEvent.click(screen.getByRole('button',{name:/Start from verified scan points/}));
  expectMainLocked();
  expect(x()).toBe('1.234');
  fireEvent.click(screen.getByRole('button',{name:'New blank layout'}));
  expect(x()).toBe('');
  fireEvent.click(screen.getByRole('button',{name:'Undo'}));
  expect(x()).toBe('1.234');
  fireEvent.click(screen.getByRole('button',{name:'Saved layouts'}));
  expect(await screen.findByText('Different sensor set')).toBeTruthy();
  fireEvent.click(screen.getByText(/#3 Manual placement/));
  fireEvent.click(screen.getByText('Use XY with current heights'));
  expectMainLocked();
  expect(x()).toBe('2');
  fireEvent.click(screen.getByRole('button',{name:'Save layout'}));
  await waitFor(()=>expect(writes).toHaveLength(1));
  expect(writes[0]).toMatchObject({layout_revision:4,layout_source:'MANUAL_CAL',
    layout_mm:[2000,1000,20,3000,4000,20,0,4000,20,3000,0,20]});
});

const manualWorkflow = (layout: Record<string, unknown> = {}) => {
  const workflow = readyStatus().workflow!;
  Object.assign(workflow, { step: 'LAYOUT_READY', object_id: 'OBJ_0001', generation: 7,
    allowed_actions: ['SAVE_LAYOUT', 'CONFIRM_LAYOUT'], layout: { confirmed: false, tags: false, revision_ms: 0,
      saved: false, saved_revision: 0, nodes: [1, 2, 3, 4].map(id => ({ id, cable: 6000, baro: 0 })), ...layout } });
  return workflow;
};
const editor = (workflow: ReturnType<typeof manualWorkflow>, extra: Partial<ComponentProps<typeof GeometryEditor>> = {}) =>
  <GeometryEditor workflow={workflow} onSaved={vi.fn()} onRefresh={vi.fn(async () => true)} {...extra} />;
const field = (axis: 'X' | 'Y') => (screen.getByLabelText(axis + ' (m)') as HTMLInputElement).value;
const at = (id: number) => { fireEvent.click(screen.getByRole('button', { name: 'G' + id })); return [field('X'), field('Y')]; };

function expectMainLocked() {
  expect(screen.getByRole('button', { name: /MAIN/, pressed: true })).toBeTruthy();
  expect(screen.queryByRole('button', { name: /^G[1-4]$/, pressed: true })).toBeNull();
  expect(screen.queryByLabelText('X (m)')).toBeNull();
  expect(screen.queryByLabelText('Y (m)')).toBeNull();
}

it('locks MAIN until a sensor is chosen and lets the operator return to viewing without losing edits', async () => {
  await ensureLazyI18nCatalog();
  renderUi(editor(manualWorkflow()), 'en');
  expectMainLocked();
  at(3);
  fireEvent.change(screen.getByLabelText('X (m)'), { target: { value: '1.25' } });
  fireEvent.click(screen.getByRole('button', { name: /MAIN/ }));
  expectMainLocked();
  expect(at(3)).toEqual(['1.25', '']);
  fireEvent.click(screen.getByRole('button', { name: 'New blank layout' }));
  expectMainLocked();
  expect(at(3)).toEqual(['', '']);
});

it('keeps the manual draft when the panel remounts the editor', async () => {
  await ensureLazyI18nCatalog();
  const first = renderUi(editor(manualWorkflow()));
  at(1);
  fireEvent.change(screen.getByLabelText('X (m)'), { target: { value: '1.5' } });
  fireEvent.change(screen.getByLabelText('Y (m)'), { target: { value: '2' } });
  first.unmount();
  renderUi(editor({ ...manualWorkflow(), generation: 8 }));
  expectMainLocked();
  expect(at(1)).toEqual(['1.5', '2']);
});

it('drops the kept draft once a newer BLE run has solved positions', async () => {
  await ensureLazyI18nCatalog();
  const run = (started_at_ms: number, x_mm: number) => ({ complete: true, started_at_ms, updated_at_ms: started_at_ms,
    geometry: { nodes: [{ node_id: 1, solved: true, x_mm, y_mm: 1000 }] } }) as never;
  const first = renderUi(editor(manualWorkflow(), { progress: run(11, 1000) }));
  at(1);
  fireEvent.change(screen.getByLabelText('X (m)'), { target: { value: '1.5' } });
  first.unmount();
  const same = renderUi(editor(manualWorkflow(), { progress: run(11, 1000) }));
  expectMainLocked();
  expect(at(1)[0]).toBe('1.5');
  same.unmount();
  renderUi(editor(manualWorkflow(), { progress: run(12, 2000) }));
  expectMainLocked();
  expect(at(1)[0]).toBe('2');
});

it('applies the distances of an earlier run to the scheme', async () => {
  await ensureLazyI18nCatalog();
  // True positions: G1 (3, 0), G2 (-3, 0), G4 (0, 4). G3 has one link; the 9 m MAIN range exceeds its cable.
  const applied = { pairs: [[0, 1, 3000], [0, 2, 3000], [0, 4, 4000], [1, 4, 5000], [1, 2, 6000], [2, 4, 5000],
    [0, 3, 9000], [1, 3, 3177]].map(([a, b, mm]) => ({ a, b, mm })) };
  const view = renderUi(editor(manualWorkflow(), { applied }));
  expect(at(1)).toEqual(['3', '0']);
  expect(at(4)).toEqual(['0', '4']);
  expect(at(2)).toEqual(['-3', '0']);
  expect(at(3)).toEqual(['', '']);
  expect(screen.getByText(/Distances of an earlier measurement are applied/)).toBeTruthy();
  view.unmount();
  renderUi(editor(manualWorkflow()));
  expect(at(2)).toEqual(['-3', '0']);
});

it('says why an earlier run without a MAIN distance cannot place sensors by itself', async () => {
  await ensureLazyI18nCatalog();
  renderUi(editor(manualWorkflow(), { applied: { pairs: [{ a: 1, b: 3, mm: 3177 }] } }));
  expect(at(1)).toEqual(['', '']);
  expect(screen.getByText(/has no distance to MAIN/)).toBeTruthy();
});

const rowOf = (name: string) => screen.getAllByRole('row').find(item => item.textContent!.startsWith(name))!;

it('names the weak distances of an applied run and marks them in the table', async () => {
  await ensureLazyI18nCatalog();
  renderUi(editor(manualWorkflow(), { applied: { pairs: [{ a: 0, b: 1, mm: 3000, confidence: 300 },
    { a: 0, b: 2, mm: 3000, confidence: 900 }, { a: 1, b: 2, mm: 6000 }] } }));
  expect(screen.getByText('Low confidence in BLE distances for MAIN–G1.')).toBeTruthy();
  expect(rowOf('MAIN–G1').textContent).toContain('low BLE confidence');
  expect(rowOf('MAIN–G2').textContent).not.toContain('low BLE confidence');
  expect(rowOf('G1–G2').textContent).not.toContain('low BLE confidence');
});

it('marks a weak distance of the live run, but not a typed or a rejected one', async () => {
  await ensureLazyI18nCatalog();
  const progress = { complete: true, started_at_ms: 11, updated_at_ms: 22, pairs: [
    { node_a: 0, node_b: 1, state: 'valid', distance_mm: 3000, confidence: 300 },
    { node_a: 0, node_b: 2, state: 'valid', distance_mm: 3000, confidence: 300, manual: true },
    { node_a: 0, node_b: 3, state: 'cable_exceeded', distance_mm: 6656, confidence: 300 }] } as never;
  renderUi(editor(manualWorkflow(), { progress }));
  expect(screen.getByText('Low confidence in BLE distances for MAIN–G1.')).toBeTruthy();
  expect(rowOf('MAIN–G2').textContent).not.toContain('low BLE confidence');
  expect(rowOf('MAIN–G3').textContent).not.toContain('low BLE confidence');
});

it('warns about a shifted barometer height without discarding coordinates', async () => {
  await ensureLazyI18nCatalog();
  renderUi(editor(manualWorkflow({ height_shifted: true, saved: true, saved_tags: false, saved_revision: 3,
    saved_mm: [1001, 2000, 10, 3000, 4000, 0, 0, 4000, 0, 3000, 0, 0] })));
  expect(screen.getByText(/The barometer height changed/)).toBeTruthy();
  expect(at(1)).toEqual(['1.001', '2']);
  expect((screen.getByRole('button', { name: 'Save layout' }) as HTMLButtonElement).disabled).toBe(false);
});

it('shows why a measured pair was rejected', async () => {
  await ensureLazyI18nCatalog();
  const progress = { complete: true, started_at_ms: 11, updated_at_ms: 22,
    pairs: [{ node_a: 0, node_b: 2, distance_mm: 6656, state: 'cable_exceeded' }] } as never;
  renderUi(editor(manualWorkflow(), { progress }));
  const row = screen.getAllByRole('row').find(item => item.textContent!.startsWith('MAIN–G2'))!;
  expect(row.textContent).toContain('6.656 m');
  expect(row.textContent).toContain('longer than the cable allows');
});
