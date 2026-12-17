import { screen, fireEvent, waitFor } from '@testing-library/react';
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

it('does not pin old manual positions after unsuccessful ranging', async () => {
  await ensureLazyI18nCatalog();
  const workflow = readyStatus().workflow!;
  Object.assign(workflow,{step:'RANGING_RESULT',object_id:'OBJ_0001',generation:8,
    allowed_actions:['SAVE_LAYOUT'],layout:{confirmed:false,tags:false,saved:true,saved_tags:false,
    saved_revision:19,saved_mm:[1001,2000,10,3000,4000,0,0,4000,0,3000,0,0],
    nodes:[1,2,3,4].map(id=>({id,cable:6000,baro:0}))}});
  renderUi(<GeometryEditor workflow={workflow} onSaved={vi.fn()} onRefresh={vi.fn(async()=>true)} />, 'en');
  expect((screen.getByLabelText('X (m)') as HTMLInputElement).value).toBe('');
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
    expect((screen.getByLabelText('X (m)') as HTMLInputElement).value).toBe('');
    fireEvent.click(screen.getByRole('button',{name:/#19/}));
    expect((screen.getByLabelText('X (m)') as HTMLInputElement).value).toBe('1.001');
    expect(submit('Save layout').disabled).toBe(true);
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
  expect((screen.getByLabelText('X (m)') as HTMLInputElement).value).toBe('1.001');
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
  const x=()=> (screen.getByLabelText('X (m)') as HTMLInputElement).value;
  expect(x()).toBe('');
  fireEvent.click(screen.getByRole('button',{name:/Start from verified scan points/}));
  expect(x()).toBe('1.234');
  fireEvent.click(screen.getByRole('button',{name:'New blank layout'}));
  expect(x()).toBe('');
  fireEvent.click(screen.getByRole('button',{name:'Undo'}));
  expect(x()).toBe('1.234');
  fireEvent.click(screen.getByRole('button',{name:'Saved layouts'}));
  expect(await screen.findByText('Different sensor set')).toBeTruthy();
  fireEvent.click(screen.getByText(/#3 Manual placement/));
  fireEvent.click(screen.getByText('Use XY with current heights'));
  expect(x()).toBe('2');
  fireEvent.click(screen.getByRole('button',{name:'Save layout'}));
  await waitFor(()=>expect(writes).toHaveLength(1));
  expect(writes[0]).toMatchObject({layout_revision:4,layout_source:'MANUAL_CAL',
    layout_mm:[2000,1000,20,3000,4000,20,0,4000,20,3000,0,20]});
});
