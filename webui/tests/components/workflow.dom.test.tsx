import type { ComponentProps } from 'react';
import { act, fireEvent, screen, waitFor } from '@testing-library/react';
import userEvent from '@testing-library/user-event';
import { describe, expect, it, vi } from 'vitest';
import ManualDistanceForm from '../../src/features/workflow/ManualDistanceForm';
import type { RangingPairStatus } from '../../src/domain/device';
import WorkflowPanel from '../../src/features/workflow/WorkflowPanel';
import { sendWorkflowCommand, type WorkflowCommandResult } from '../../src/api/deviceApi';
import { translate } from '../../src/i18n';
import { formatPercent } from '../../src/i18n/format';
import { readyStatus, renderUi, respondJson } from './setup';

vi.mock('../../src/features/seismic/LiveSeismicPanel', async () => {
  const { createElement } = await import('react');
  return { default: () => createElement('div', { 'data-testid': 'live-seismic' }, 'LIVE_SEISMIC_PANEL') };
});

type Props = ComponentProps<typeof WorkflowPanel>;
function panelProps(step: string, actions: string[]): Props {
  const status = readyStatus();
  Object.assign(status.workflow!, { step, allowed_actions: actions, generation: 7 });
  return {
    status, objectName: 'Quarry',
    sendCommand: vi.fn<Props['sendCommand']>().mockResolvedValue({ ok: true, workflow: status.workflow! }),
    onRefreshStatus: vi.fn(async () => true), onWorkflowUpdate: vi.fn(), onOpenScanner: vi.fn(),
  };
}

describe.each(['en', 'uk'] as const)('workflow DOM %s', (locale) => {
  const t = (key: Parameters<typeof translate>[1]) => translate(locale, key);

  it.each(['late success', 'late rejection', 'current rejection', 'current success'])(
    'owns the saved scan response across object changes: %s', async mode => {
      // The preview can be loaded already when another test warmed the lazy module.
      respondJson('/api/client-log', { ok: true });
      const fallback = vi.mocked(fetch).getMockImplementation()!;
      vi.mocked(fetch).mockImplementation(async (url, init) =>
        String(url) === '/api/control?scan=load&object_id=OBJ_0001&session_id=staging'
          ? new Response(null, { status: 404 }) : fallback(url, init));
      const props = panelProps('SCAN_REVIEW', ['SCAN_START', 'BACK']);
      const workflow = props.status!.workflow!;
      Object.assign(workflow, { object_id: 'OBJ_0001', has_scan: true, layout: {
        confirmed: false, tags: false, saved: true, saved_revision: 4,
        nodes: [1,2,3,4].map(id => ({ id, cable: 7000, baro: 0 })),
      } });
      let resolve!: (result: WorkflowCommandResult) => void;
      let reject!: (reason: Error) => void;
      vi.mocked(props.sendCommand).mockImplementationOnce(() => new Promise((ok, fail) => {
        resolve = ok;
        reject = fail;
      }));
      const view = renderUi(<WorkflowPanel {...props} />, locale);
      fireEvent.click(view.container.querySelector('[data-command="SCAN_START"]')!);
      expect(props.sendCommand).toHaveBeenCalledWith('SCAN_START', 7);
      let finishNew: ((result: WorkflowCommandResult) => void) | undefined;
      const scanButton = () => view.container.querySelector<HTMLButtonElement>('[data-command="SCAN_START"]')!;
      if (mode.startsWith('late')) {
        const other = panelProps('SCAN_CHOICE', ['BACK']);
        other.status!.workflow!.object_id = 'OBJ_0002';
        view.rerender(<WorkflowPanel {...other} />);
        view.rerender(<WorkflowPanel {...props} />);
        expect(scanButton().disabled).toBe(false);
        vi.mocked(props.sendCommand).mockImplementationOnce(() => new Promise(ok => { finishNew = ok; }));
        fireEvent.click(scanButton());
        expect(props.sendCommand).toHaveBeenCalledTimes(2);
      }
      await act(async () => {
        if (mode.endsWith('rejection')) reject(new Error('scan transport interrupted'));
        else resolve({ ok: true, workflow: { ...workflow, step: 'SCANNING', generation: 8 } });
      });
      expect(view.container.textContent!.includes('scan transport interrupted')).toBe(mode === 'current rejection');
      const opens = mode === 'current success' ? 1 : 0;
      expect(props.onWorkflowUpdate).toHaveBeenCalledTimes(opens);
      expect(props.onOpenScanner).toHaveBeenCalledTimes(opens);
      if (mode.startsWith('late')) {
        expect(scanButton().disabled).toBe(true);
        await act(async () => finishNew!({ ok: true, workflow: { ...workflow, step: 'SCANNING', generation: 8 } }));
        expect(props.onOpenScanner).toHaveBeenCalledExactlyOnceWith('OBJ_0001', null);
        expect(scanButton().disabled).toBe(false);
      }
    });

  it('restores a device-only attempt when the browser missed the first result', async () => {
    const props = panelProps('RANGING_RESULT', ['BACK']);
    const previous = { started_at_ms: 166984, pairs: [
      { node_a: 3, node_b: 4, distance_mm: 4494, confidence: 930 },
      { node_a: 0, node_b: 1, distance_mm: -10, confidence: 0 },
    ] };
    Object.assign(props.status!.workflow!, { object_id: 'OBJ_0009', session_id: null,
      ranging_history: [previous, { started_at_ms: 380974, pairs: [
        { node_a: 0, node_b: 1, distance_mm: 2955, confidence: 900 }] }] });
    props.status!.system.uptime_ms = 560000;
    props.status!.ranging = { available: true, progress: { complete: true, started_at_ms: 380974 } };
    const view = renderUi(<WorkflowPanel {...props} />, locale);
    await screen.findByText(t('workflow.ranging.previous'), { exact: false });
    const history = view.container.querySelector('details')!;
    expect(history?.textContent).toContain(locale === 'uk' ? '4,494' : '4.494');
    expect(history.querySelectorAll(':scope > section > p')).toHaveLength(1);
    expect(props.status!.ranging.progress!.pairs).toBeUndefined();
    expect(props.sendCommand).not.toHaveBeenCalled();
  });

  it('reopens earlier BLE distances separately from the current run after Wi-Fi resumes', async () => {
    const makeResult = (start: number, pairs: number[][]) => {
      const props = panelProps('RANGING_RESULT', ['BACK']);
      Object.assign(props.status!.workflow!, { object_id: 'OBJ_0001', session_id: null,
        layout: { confirmed: false, tags: false, revision_ms: 0, saved_revision: 0,
          nodes: [1, 2, 3, 4].map(id => ({ id, cable: 7000, baro: 0 })) } });
      props.status!.system.uptime_ms = 560000;
      props.status!.ranging = { available: true, progress: { active: false, complete: true,
        partial: true, started_at_ms: start, updated_at_ms: start + 150000, membership_generation: 1,
        main_height_reference_generation: 1, pairs: pairs.map(([node_a, node_b, distance_mm]) => ({
          node_a, node_b, distance_mm, confidence: distance_mm ? 300 : 0,
          state: distance_mm ? 'valid' : 'retry_exhausted',
        } as RangingPairStatus)) } };
      return props;
    };
    const first = makeResult(166984, [[1,3,3177],[1,4,4459],[2,3,1643],[3,4,4494]]);
    const initial = renderUi(<WorkflowPanel {...first} />, locale);
    await waitFor(() => expect(localStorage.getItem('workflow.ble.history.v1')).toContain('4494'));
    expect(localStorage.getItem('workflow.ble.history.v1')).toContain('"confidence":300');
    const changed = panelProps('LAYOUT_READY', ['BACK']);
    changed.status!.system.uptime_ms = 560000;
    Object.assign(changed.status!.workflow!, { object_id: 'OBJ_0001', session_id: null,
      reason: 'ranging_geometry_changed', layout: undefined });
    delete changed.status!.ranging;
    initial.rerender(<WorkflowPanel {...changed} />);
    const old = initial.container.querySelector('details')!;
    expect(old?.textContent).toContain(t('workflow.ranging.previous_note'));
    expect(old.textContent).toContain(locale === 'uk' ? '4,494' : '4.494');
    expect(old.querySelector('button,input')).toBeNull();
    changed.status!.workflow!.object_id = 'OBJ_0002';
    initial.rerender(<WorkflowPanel {...changed} />);
    expect(initial.container.querySelector('details')).toBeNull();
    initial.rerender(<WorkflowPanel {...panelProps('RANGING', [])} />);
    initial.unmount();
    const next = makeResult(380974, [[0,1,2955],[0,4,2732],[1,3,3177],[1,4,4447],[2,3,1654],[3,4,0]]);
    next.status!.workflow!.ranging_history = [{ started_at_ms: 166984,
      pairs: first.status!.ranging!.progress!.pairs!.map(pair => ({ ...pair, confidence: 900 })) }];
    const current = renderUi(<WorkflowPanel {...next} />, locale);
    const summary = await screen.findByText(t('workflow.ranging.previous'), { exact: false });
    await userEvent.setup().click(summary);
    const history = summary.closest('details')!;
    expect(history.querySelectorAll('section')).toHaveLength(1);
    expect(history.open).toBe(true);
    expect(history.textContent).toContain(t('workflow.ranging.history_note'));
    expect(history.textContent).toContain(locale === 'uk' ? '4,494' : '4.494');
    expect(history.textContent).not.toContain(locale === 'uk' ? '2,955' : '2.955');
    expect(history.querySelector('button,input')).toBeNull();
    expect(next.sendCommand).not.toHaveBeenCalled();
    delete next.status!.workflow!.ranging_history;
    next.status!.ranging!.progress!.membership_generation = 2;
    current.rerender(<WorkflowPanel {...next} />);
    expect(current.container.contains(history)).toBe(false);
    expect(screen.queryByText(t('workflow.ranging.previous'), { exact: false })).toBeNull();
  });

  it('applies a previous measurement from the history to the layout editor', async () => {
    const props = panelProps('RANGING_RESULT', ['SAVE_LAYOUT', 'CONFIRM_LAYOUT']);
    Object.assign(props.status!.workflow!, { object_id: 'OBJ_0001', session_id: null,
      layout: { confirmed: false, tags: false, revision_ms: 0, saved: false, saved_revision: 0,
        nodes: [1, 2, 3, 4].map(id => ({ id, cable: 6000, baro: 0 })) },
      ranging_history: [{ started_at_ms: 166984, pairs: [[0, 1, 3000, 900], [0, 4, 4000, 300], [1, 4, 5000, 900]]
        .map(([node_a, node_b, distance_mm, confidence]) => ({ node_a, node_b, distance_mm, confidence })) }] });
    props.status!.system.uptime_ms = 560000;
    props.status!.ranging = { available: true, progress: { complete: true, started_at_ms: 380974,
      updated_at_ms: 390000, pairs: [] } };
    const view = renderUi(<WorkflowPanel {...props} />, locale);
    fireEvent.click(await screen.findByRole('button', { name: 'G1' }));
    const x = await screen.findByLabelText('X (m)') as HTMLInputElement;
    expect(x.value).toBe('');
    const list = (await screen.findByText(t('workflow.ranging.previous'), { exact: false })).closest('details')!;
    expect(list.textContent!.split(t('workflow.ranging.weak'))).toHaveLength(2);
    await userEvent.setup().click(await screen.findByRole('button', { name: t('workflow.ranging.apply'), hidden: true }));
    expect(screen.getByText(translate(locale, 'map.weak_pairs', { pairs: 'MAIN\u2013G4' }))).toBeTruthy();
    expect(screen.queryByLabelText('X (m)')).toBeNull();
    fireEvent.click(screen.getByRole('button', { name: 'G1' }));
    expect((screen.getByLabelText('X (m)') as HTMLInputElement).value).toBe('3');
    expect(view.container.querySelector('details')!.textContent).toContain('MAIN\u2013G1');
    expect(props.sendCommand).not.toHaveBeenCalled();
  });

  it('keeps solved neighbours and fills the reversed pair from the viewport draft', async () => {
    const props = panelProps('RANGING_RESULT',['SAVE_LAYOUT','CONFIRM_LAYOUT','SET_DISTANCE']);
    Object.assign(props.status!.workflow!, {object_id:'OBJ_0001',layout:{
      confirmed:false,tags:false,saved:false,saved_revision:0,
      nodes:[1,2,3,4].map(id=>({id,cable:7000,baro:0}))}});
    Object.assign(props.status!,{ranging:{available:true,progress:{complete:true,started_at_ms:40,updated_at_ms:90,
      pairs:[{node_a:2,node_b:1,distance_mm:0,state:'failed'}],
      geometry:{nodes:[[2000,0],[0,4000],[-2000,0],[0,-4000]].map(([x_mm,y_mm],i)=>({
        node_id:i+1,solved:true,x_mm,y_mm}))}}}});
    renderUi(<WorkflowPanel {...props} />, locale);
    fireEvent.click(await screen.findByRole('button', { name: 'G1' }));
    const x = await screen.findByLabelText('X (m)');
    fireEvent.change(x,{target:{value:'3'}});
    expect((screen.getByRole('button',{name:t('map.continue')}) as HTMLButtonElement).disabled).toBe(false);
    const edit = screen.getByRole('button',{name:t('workflow.distance.edit') + ': G2–G1'});
    expect(edit.closest('tr')?.textContent).toContain('G1–G2');
    expect(document.querySelector('.workflow-pair-result')).toBeNull();
    fireEvent.click(edit);
    const field = await screen.findByLabelText((label)=>label.startsWith(t('workflow.distance.value'))) as HTMLInputElement;
    expect(field.value).toBe('5');
    expect(field.closest('table')).toBe(x.closest('.geo-map')!.querySelector('table'));
    fireEvent.change(x,{target:{value:'3.12'}});
    expect(field.value).toBe(locale==='uk'?'5,1':'5.1');
    expect(screen.getByText(locale === 'uk' ? 'XYZ 5073 мм → 5,1 м' : 'XYZ 5073 mm → 5.1 m')).toBeDefined();
    fireEvent.change(x,{target:{value:'0'}});
    expect(field.value).toBe('4');
    fireEvent.change(field,{target:{value:'4.2'}});
    fireEvent.change(x,{target:{value:'3'}});
    expect(field.value).toBe('4.2');
  });

  it('retains historical millimetres and the original revision until an explicit edit', async () => {
    const user = userEvent.setup();
    const props = { pair: { node_a: 0, node_b: 2, distance_mm: 2298 } as RangingPairStatus,
      generation: 7, startedAtMs: 40, updatedAtMs: 90, onSaved: vi.fn(), onRefresh: vi.fn(async () => true) };
    const writes: Record<string, unknown>[] = [];
    vi.stubGlobal('fetch', vi.fn(async (_url: unknown, init?: RequestInit) => {
      writes.push(JSON.parse(String(init?.body)));
      return Response.json({ ok: false, reason: 'invalid' });
    }));
    const view = renderUi(<ManualDistanceForm {...props} />, locale);
    await user.click(screen.getByRole('button'));
    const field = await screen.findByRole('textbox') as HTMLInputElement;
    expect(field.value).toBe(locale === 'uk' ? '2,298' : '2.298');
    await user.click(screen.getByRole('button', { name: t('workflow.distance.save') }));
    expect(writes).toHaveLength(1);
    expect(writes[0]).toMatchObject({ distance_mm: 2298, ranging_updated_at_ms: 90 });
    await user.clear(field);
    await user.type(field, '2,');
    view.rerender(<ManualDistanceForm {...props} updatedAtMs={91} />);
    expect(field.value).toBe('2,');
    await user.type(field, '55{Enter}');
    expect(writes).toHaveLength(1);
    await user.clear(field);
    await user.type(field, '20');
    expect(field.value).toBe('20');
    await user.keyboard('{Escape}');
    await user.click(screen.getByRole('button'));
    expect((screen.getByRole('textbox') as HTMLInputElement).value).toBe(locale === 'uk' ? '2,298' : '2.298');
    await user.clear(screen.getByRole('textbox'));
    await user.paste('2.5');
    await user.keyboard('{Enter}');
    expect(writes).toHaveLength(2);
    expect(writes[1]).toMatchObject({ distance_mm: 2500, ranging_updated_at_ms: 91 });
  });

  it('distinguishes a superseded IMU receipt, a rejected identity and a bus fault after ACK', async () => {
    const props = panelProps('CALIB_RESULT', []);
    const calibration = props.status!.workflow!.calibration;
    calibration.reasons = ['G2:imu_unconfirmed'];
    calibration.per_node = ['calibrated_no_ack', 'unconfirmed', 'calibrated'].map((state, i) => ({
      node: `G${i + 1}`,
      height: { state: 'valid', relative_z_mm: 0, pressure_pa: i === 0 ? 100123 : null },
      imu: { state, confirmed: i === 2, close_error: i === 2 ? -1 : 0, gyro_bias_mdps: [], gravity_ref_mg: [] },
      cs_pairs_ok: false,
    }));
    const view = renderUi(<WorkflowPanel {...props} />, locale);
    await waitFor(() => expect(view.container.textContent).toContain(t('workflow.state.no_ack')));
    expect(view.container.textContent).toContain(translate(locale, 'workflow.calibration.reason.imu_unconfirmed', { node: 'G2' }));
    expect(view.container.textContent).toContain(t('workflow.state.bus_error'));
    expect(view.container.textContent).toContain(t('sensors.pressure'));
    expect(view.container.textContent?.replace(/[,\s]/g, '')).toContain('100123');
    expect(view.container.textContent).not.toMatch(/mdps|NaN/);
    for (const key of ['gyro_bias', 'gravity', 'cs_pairs_ok', 'cs_pairs', 'imu'] as const) {
      expect(view.container.textContent).not.toContain(t(`workflow.calibration.${key}`));
    }
  });

  it('draws the cached registered Search Volume on recording start and cold mount', async () => {
    const props = panelProps('RECORDING', ['STOP_RECORDING']);
    Object.assign(props.status!.workflow!, { object_id: 'OBJ_0001', session_id: 'S000001', has_scan: true });
    props.status!.recording = { available: true, running: true, state: 'RECORDING' };
    if (props.status!.measurement !== undefined) props.status!.measurement.state = 'RECORDING';
    respondJson('/api/localization/runs?object_id=OBJ_0001&session_id=S000001&search_volume=1', {
      object_id: 'OBJ_0001', session_id: 'S000001', available: true, reference: 'scan_envelope',
      horizontal_m: 20, below_m: 20, planar: false, box_min: [-21, -22, -20], box_max: [21, 22, 0],
      sensor_to_frame: [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1],
    });
    const started = renderUi(<WorkflowPanel {...props} />, locale);
    const volume = screen.getByLabelText(t('scan.search.heading'));
    await waitFor(() => expect(volume.querySelector('svg[data-search-volume-projection] path')).not.toBeNull());
    expect(volume.textContent).toContain('20');

    started.unmount();
    renderUi(<WorkflowPanel {...props} />, locale);
    const reopened = screen.getByLabelText(t('scan.search.heading'));
    await waitFor(() => expect(reopened.querySelector('svg[data-search-volume-projection] path')).not.toBeNull());
    expect(vi.mocked(fetch).mock.calls.every(([url]) => String(url).includes('search_volume=1'))).toBe(true);
  });

  it('shows saving without calculation or a saved-recording message', () => {
    renderUi(<WorkflowPanel {...panelProps('STOPPING', [])} />, locale);
    expect(screen.getByText(t('workflow.title.stopping'))).toBeTruthy();
    expect(screen.getByText(t('workflow.stopping.instruction'))).toBeTruthy();
    expect(screen.queryByText(t('workflow.title.stopped'))).toBeNull();
    expect(screen.queryByRole('button', { name: t('workflow.action.calculate_sources') })).toBeNull();
  });

  it('shows a recording error and offers recovery without calculation', () => {
    const props = panelProps('RECORD_ERROR', ['RECORD_AGAIN']);
    props.status!.workflow!.reason = 'recording_error';
    renderUi(<WorkflowPanel {...props} />, locale);
    expect(screen.getByText(t('workflow.title.record_error'))).toBeTruthy();
    expect(screen.getByRole('alert').textContent).toContain('recording_error');
    expect(screen.queryByRole('button', { name: t('workflow.action.calculate_sources') })).toBeNull();
  });

  function placementProps(allowed: string[], allStable: boolean): Props {
    const props = panelProps('PLACEMENT', allowed);
    props.status!.workflow!.placement = {
      all_stable: allStable,
      max_range_mm: 100,
      min_samples: 8,
      per_node: [
        { node: 'MAIN', vertical: true, height_rel_main_mm: 0, altitude_asl_m: 10, stable: true,
          reason: 'stable', samples: 30, range_mm: 0 },
        { node: 'G2', vertical: true, height_rel_main_mm: 84, altitude_asl_m: 10.1, stable: allStable,
          reason: allStable ? 'stable' : 'range_exceeded', samples: 9, range_mm: allStable ? 2 : 134 },
      ],
    };
    return props;
  }

  it('shows Continue disabled with the blocking node and reason while placement is not stable', async () => {
    const user = userEvent.setup();
    const props = placementProps(['BACK'], false);
    renderUi(<WorkflowPanel {...props} />, locale);
    const proceed = screen.getByRole('button', { name: t('workflow.action.placement_confirmed') }) as HTMLButtonElement;
    expect(proceed.disabled).toBe(true);
    expect(proceed.getAttribute('aria-disabled')).toBe('true');
    const blocked = screen.getByTestId('placement-blocked');
    expect(blocked.textContent).toContain('G2');
    expect(blocked.textContent).toContain(t('workflow.placement.reason.range_exceeded'));
    // 134 mm of uncertainty is shown rounded up to whole centimetres, in the unit of the locale.
    expect(blocked.textContent).toContain(locale === 'uk' ? '14 см' : '14 cm');
    expect(blocked.textContent).not.toMatch(/mm|мм/);
    await user.click(proceed);
    expect(props.sendCommand).not.toHaveBeenCalled();
    // The per-node reason is listed too.
    expect(document.querySelector('[data-reason="range_exceeded"]')).not.toBeNull();
  });

  it('shows heights and uncertainty in centimetres, rounded as on the TFT, never in millimetres', () => {
    const props = placementProps(['BACK'], false);
    const nodes = props.status!.workflow!.placement.per_node;
    nodes[0].height_rel_main_mm = 0;
    nodes[1].height_rel_main_mm = 1234;     /* 123 cm */
    nodes[1].range_mm = 101;                /* an uncertainty rounds up: 11 cm against the 10 cm limit */
    renderUi(<WorkflowPanel {...props} />, locale);
    const unit = locale === 'uk' ? 'см' : 'cm';
    const text = document.body.textContent ?? '';
    expect(text).toContain(`123 ${unit}`);
    expect(text).toContain(`11 ${unit}`);
    expect(text).toContain(`0 ${unit}`);
    expect(text).not.toContain('1234');
    expect(text).not.toMatch(/\d\s?(mm|мм)/);
    // The rule the operator reads: 10 cm, taken from the limit the firmware reports.
    expect(text).toContain(locale === 'uk' ? '10 см' : '10 cm');
  });

  it('enables Continue and sends it once every node is stable', async () => {
    const user = userEvent.setup();
    const props = placementProps(['PLACEMENT_CONFIRMED', 'BACK'], true);
    renderUi(<WorkflowPanel {...props} />, locale);
    expect(screen.queryByTestId('placement-blocked')).toBeNull();
    const proceed = screen.getByRole('button', { name: t('workflow.action.placement_confirmed') }) as HTMLButtonElement;
    expect(proceed.disabled).toBe(false);
    await user.click(proceed);
    expect(props.sendCommand).toHaveBeenCalledExactlyOnceWith('PLACEMENT_CONFIRMED', 7);
  });

  it('lets the operator listen to the geophones at the ranging result without recording', async () => {
    const user = userEvent.setup();
    const props = panelProps('RANGING_RESULT', ['CONFIRM', 'BACK']);
    props.status!.acquisition.running = false;
    const onAcquisition = vi.fn<NonNullable<Props['onAcquisition']>>().mockResolvedValue(undefined);
    renderUi(<WorkflowPanel {...props} onAcquisition={onAcquisition} />, locale);
    expect(screen.queryByTestId('live-seismic')).toBeNull();
    await user.click(screen.getByRole('button', { name: t('workflow.live.show') }));
    expect(onAcquisition).toHaveBeenCalledExactlyOnceWith(true);
    // No workflow command is involved: listening never starts a recording.
    expect(props.sendCommand).not.toHaveBeenCalled();
  });

  it('shows the live signal panel once the preview runs and stops the preview when hidden', async () => {
    const user = userEvent.setup();
    const props = panelProps('RANGING_RESULT', ['CONFIRM', 'BACK']);
    props.status!.acquisition.running = true;
    const onAcquisition = vi.fn<NonNullable<Props['onAcquisition']>>().mockResolvedValue(undefined);
    renderUi(<WorkflowPanel {...props} onAcquisition={onAcquisition} />, locale);
    await user.click(screen.getByRole('button', { name: t('workflow.live.show') }));
    expect(onAcquisition).not.toHaveBeenCalled();
    expect(await screen.findByTestId('live-seismic')).toBeTruthy();
    await user.click(screen.getByRole('button', { name: t('workflow.live.hide') }));
    expect(onAcquisition).toHaveBeenCalledExactlyOnceWith(false);
    expect(screen.queryByTestId('live-seismic')).toBeNull();
  });

  it('opens PB2 at SENSOR_CHECK independently in two tabs without a shared ADC lease', async () => {
    const user = userEvent.setup();
    const props = panelProps('SENSOR_CHECK', ['BACK']);
    Object.assign(props.status!.acquisition, { running: false, preview: { source: 'PB2', state: 'live', age_ms: 50, rate_hz: 100 } });
    const onAcquisition = vi.fn();
    const first = renderUi(<WorkflowPanel {...props} onAcquisition={onAcquisition} />, locale);
    renderUi(<WorkflowPanel {...props} onAcquisition={onAcquisition} />, locale);
    for (const button of screen.getAllByRole('button', { name: t('workflow.live.show') })) await user.click(button);
    expect(await screen.findAllByTestId('live-seismic')).toHaveLength(2);
    first.unmount();
    expect(screen.getAllByTestId('live-seismic')).toHaveLength(1);
    await user.click(screen.getByRole('button', { name: t('workflow.live.hide') }));
    expect(onAcquisition).not.toHaveBeenCalled();
  });

  // The live signals come only after the BLE Channel Sounding positions: never during calibration, placing or ranging.
  it.each(['SENSOR_CHECK', 'CALIB_PREP', 'CALIBRATING', 'CALIB_RESULT', 'PLACEMENT', 'RANGING', 'RECORD_READY'] as const)('offers no live signals at %s', (step) => {
    if (step === 'RECORD_READY') modelStoppedSettings();
    const props = panelProps(step, ['BACK']);
    renderUi(<WorkflowPanel {...props} onAcquisition={vi.fn()} />, locale);
    expect(screen.queryByRole('button', { name: t('workflow.live.show') })).toBeNull();
  });

  it('tells the operator after the calibration that placing the geophones comes next, not the live view', () => {
    const props = panelProps('CALIB_RESULT', ['PLACE_SENSORS', 'BACK']);
    renderUi(<WorkflowPanel {...props} onAcquisition={vi.fn()} />, locale);
    expect(screen.getByText(t('workflow.calib_result.next'))).toBeTruthy();
    expect(screen.queryByRole('button', { name: t('workflow.live.show') })).toBeNull();
  });

  it('keeps geophones together after barometers and shows electrical progress before placement', async () => {
    const props = panelProps('CALIB_RESULT', ['BACK']);
    const workflow = props.status!.workflow!;
    workflow.calibration.result = true;
    workflow.geophone_calibration = { state: 'running', progress: 42, channels: [] };
    const view = renderUi(<WorkflowPanel {...props} />, locale);
    await screen.findByText(t('seismic.calibration.hold'));
    expect(view.container.textContent).toContain('42%');
    expect(view.container.querySelector('[data-command="PLACE_SENSORS"]')).toBeNull();
    expect(screen.queryByText(t('workflow.calib_result.next'))).toBeNull();
  });

  it('keeps gain calibration and warns about a late G3 before placement', async () => {
    const props = panelProps('CALIB_RESULT', ['PLACE_SENSORS', 'BACK']);
    const workflow = props.status!.workflow!;
    workflow.calibration.result = true;
    workflow.geophone_calibration = { state: 'calibrated', progress: 100,
      timing: 'skew', timing_edges: 6, spread_us: 1000,
      channels: [0, 0, 1000, 0].map(delay_us => ({ delay_us, fault: 0, gain: 1000, offset_mv: 3,
        noise_mv: 0.6, resistance_ohm: 270, peak_mv: 87, nonlinearity_mv: 5, clip_positive_mv: 3380,
        clip_negative_mv: -3400, steady_mv: 43, path_mv: 2600 })) };
    renderUi(<WorkflowPanel {...props} />, locale);
    await screen.findByText(t('seismic.calibration.done'));
    expect(screen.getByText(translate(locale, 'seismic.calibration.skew', { us: 1000 }))).toBeDefined();
    const late = screen.getByText(translate(locale, 'seismic.calibration.delay', { us: 1000 }));
    expect(late.closest('article')?.textContent).toContain('G3');
  });

  it('shows the affected channel and names the option to place without electrical calibration', async () => {
    const props = panelProps('CALIB_RESULT', ['PLACE_SENSORS', 'BACK']);
    const workflow = props.status!.workflow!;
    workflow.calibration.result = true;
    workflow.geophone_calibration = { state: 'failed', progress: 100,
      channels: [0, 2, 0, 0].map(fault => ({ fault, gain: 1000, offset_mv: 3, noise_mv: 0.6, resistance_ohm: 270, peak_mv: 87,
        nonlinearity_mv: 5, clip_positive_mv: 3380, clip_negative_mv: -3400, steady_mv: 43, path_mv: 2600 })) };
    const view = renderUi(<WorkflowPanel {...props} />, locale);
    const error = await screen.findByText(t('seismic.calibration.short'));
    expect(error.closest('article')?.textContent).toContain('G2');
    expect(view.container.querySelectorAll('details')).toHaveLength(4);
    expect(view.container.textContent).not.toContain(t('seismic.calibration.done'));
    fireEvent.click(screen.getByRole('button', { name: t('workflow.action.place_uncalibrated') }));
    expect(props.sendCommand).toHaveBeenCalledWith('PLACE_SENSORS', 7);
  });

  it('shows no next-step hint when the calibration must be repeated', () => {
    const props = panelProps('CALIB_RESULT', ['RETRY', 'BACK']);
    renderUi(<WorkflowPanel {...props} />, locale);
    expect(screen.queryByText(t('workflow.calib_result.next'))).toBeNull();
  });

  // Material settings are available both before capture and after stopping.
  function modelStoppedSettings() {
    respondJson('/api/localization/runs?job=settings&object_id=OBJ_0001', {
      ok: true, settings: null, presets: [],
      standard_processing: {
        timing_uncertainty_us: 2, noise_window_samples: 100, sta_window_samples: 20,
        lta_window_samples: 200, sta_lta_trigger_ratio: 3, refine_lookback_samples: 20,
        refine_lookahead_samples: 20, refine_amplitude_fraction: 0.5,
        snr_signal_window_samples: 40, minimum_snr: 2, semblance_window_half_span_samples: 8,
        s_pick_enabled: false, time_budget_s: 60,
      },
    });
  }

  it.each(['RANGING_RESULT','RECORD_READY'])('starts a staged scan from %s after BLE', async step => {
    if (step === 'RECORD_READY') modelStoppedSettings();
    const props = panelProps(step,['SCAN_START','BACK']);
    Object.assign(props.status!.workflow!,{object_id:'OBJ_0001',has_scan:false});
    const start = vi.fn();
    const view = renderUi(<WorkflowPanel {...props} onStartFreshScan={start}/>,locale);
    await userEvent.click(view.container.querySelector('[data-command="SCAN_START"]')!);
    expect(start).toHaveBeenCalledWith('OBJ_0001',null,7);
  });

  it('allows choosing the propagation material before capture', async () => {
    modelStoppedSettings();
    const props = panelProps('RECORD_READY',['START_RECORDING']);
    Object.assign(props.status!.workflow!,{object_id:'OBJ_0001'});
    renderUi(<WorkflowPanel {...props}/>,locale);
    expect(await screen.findByLabelText(t('workflow.material.label'))).toBeTruthy();
  });

  it('can retry material loading after a network error without leaving STOPPED', async () => {
    const props = panelProps('STOPPED',['BACK']);
    Object.assign(props.status!.workflow!,{object_id:'OBJ_0001',session_id:'S000003'});
    vi.mocked(fetch).mockRejectedValueOnce(new TypeError('Failed to fetch')).mockRejectedValueOnce(new TypeError('Failed to fetch'));
    renderUi(<WorkflowPanel {...props}/>,locale);
    const retry = await screen.findByRole('button',{name:t('workflow.action.retry')});
    modelStoppedSettings();
    await userEvent.click(retry);
    expect(await screen.findByLabelText(t('workflow.material.label'))).toBeTruthy();
  });

  it.each([false,true])('distinguishes recording setup from confirmed samples, previous=%s', previous => {
    const props = panelProps('RECORDING',['STOP_RECORDING']);
    props.status!.recording = {available:true,running:false,state:'IDLE',recording_ms:0,samples_written:0};
    if (previous) {
      props.status!.measurement = {available:true,state:'STARTING'};
      Object.assign(props.status!.recording,{session_id:'S000002',samples_written:59923,recording_ms:119846});
    }
    renderUi(<WorkflowPanel {...props}/>,locale);
    expect(document.body.textContent).not.toContain('S000002');
    expect(document.body.textContent).toContain(t('calc.job_starting'));
    expect(document.body.textContent).not.toContain('0:00');
  });

  it('offers selective retry alongside confirmation for usable partial geometry', () => {
    const props = panelProps('RANGING_RESULT',['CONFIRM','RETRY','BACK']);
    Object.assign(props.status!,{ranging:{available:true,progress:{complete:true,partial:true,success:true,retry_available:true}}});
    renderUi(<WorkflowPanel {...props}/>,locale);
    expect(document.querySelector('[data-command="RETRY"]')?.textContent).toBe(
      locale === 'en' ? 'Retry missing measurements' : t('workflow.action.retry_missing'));
    expect(document.querySelector('[data-command="CONFIRM"]')).toBeTruthy();
  });

  it('identifies a stalled peer at 17/20 without calling it valid coverage', () => {
    const props = panelProps('RANGING',['BACK']);
    Object.assign(props.status!,{ranging:{available:true,progress:{active:true,complete:false,pairs_done:17,pairs_total:20,
      waiting:true,waiting_node:4,waiting_window:17,waiting_initiator:4,waiting_reflector:2,waiting_reason:'stalled',waiting_ms:41100}}});
    renderUi(<WorkflowPanel {...props}/>,locale);
    expect(document.body.textContent).toContain('G4 -> G2');
    expect(document.body.textContent).toContain('41');
    expect(document.body.textContent).toContain('85');
  });

  it('hides an uncomputed BLE residual', () => {
    const props = panelProps('RANGING',['BACK']);
    Object.assign(props.status!,{ranging:{available:true,progress:{pairs_done:6,pairs_total:20,solution_residual_mm:2147483647}}});
    renderUi(<WorkflowPanel {...props}/>,locale);
    expect(document.body.textContent?.replace(/[^0-9]/g,'')).not.toContain('214748365');
  });

  it('shows elapsed recording time with a workflow session even without recorder id', () => {
    const props = panelProps('RECORDING',['STOP_RECORDING']);
    Object.assign(props.status!.workflow!,{object_id:'OBJ_0001',session_id:'S000002',has_scan:false});
    props.status!.recording = {available:true,running:true,state:'RECORDING',recording_ms:119846,samples_written:59923,sample_rate_hz:500};
    renderUi(<WorkflowPanel {...props}/>,locale);
    expect(document.body.textContent).toContain('1:59');
    expect(document.body.textContent).toContain('S000002');
  });

  it('leads from STOPPED to the recordings of this object', async () => {
    const user = userEvent.setup();
    modelStoppedSettings();
    const props = panelProps('STOPPED', ['BACK']);
    Object.assign(props.status!.workflow!, { object_id: 'OBJ_0001', session_id: 'S000002' });
    const onOpenRecordings = vi.fn<NonNullable<Props['onOpenRecordings']>>();
    renderUi(<WorkflowPanel {...props} onOpenRecordings={onOpenRecordings} />, locale);
    await user.click(await screen.findByRole('button', { name: t('workflow.open_recordings') }));
    expect(onOpenRecordings).toHaveBeenCalledExactlyOnceWith('OBJ_0001', 'S000002');
  });

  it.each(['PLACEMENT', 'RECORDING', 'CALCULATING'] as const)('does not offer the object recordings at %s', (step) => {
    const props = panelProps(step, ['BACK']);
    Object.assign(props.status!.workflow!, { object_id: 'OBJ_0001', session_id: 'S000002' });
    if (step === 'RECORDING') {
      respondJson('/api/localization/runs?object_id=OBJ_0001&session_id=S000002&search_volume=1', {
        object_id: 'OBJ_0001', session_id: 'S000002', available: false, reason: 'geometry_unavailable',
      });
    }
    renderUi(<WorkflowPanel {...props} onOpenRecordings={vi.fn()} />, locale);
    expect(screen.queryByRole('button', { name: t('workflow.open_recordings') })).toBeNull();
  });

  it('offers the object recordings only when the app can open them', () => {
    modelStoppedSettings();
    const props = panelProps('STOPPED', ['BACK']);
    Object.assign(props.status!.workflow!, { object_id: 'OBJ_0001', session_id: 'S000002' });
    renderUi(<WorkflowPanel {...props} />, locale);
    expect(screen.queryByRole('button', { name: t('workflow.open_recordings') })).toBeNull();
  });

  it('releases the preview when the workflow moves past the live steps', async () => {
    const user = userEvent.setup();
    const props = panelProps('RANGING_RESULT', ['CONFIRM', 'BACK']);
    props.status!.acquisition.running = false;
    const onAcquisition = vi.fn<NonNullable<Props['onAcquisition']>>().mockResolvedValue(undefined);
    const view = renderUi(<WorkflowPanel {...props} onAcquisition={onAcquisition} />, locale);
    await user.click(screen.getByRole('button', { name: t('workflow.live.show') }));
    expect(onAcquisition).toHaveBeenCalledExactlyOnceWith(true);
    const next = panelProps('SCAN_CHOICE', ['SCAN_START', 'SCAN_SKIP', 'BACK']);
    view.rerender(<WorkflowPanel {...next} onAcquisition={onAcquisition} />);
    await waitFor(() => expect(onAcquisition).toHaveBeenLastCalledWith(false));
    expect(onAcquisition).toHaveBeenCalledTimes(2);
  });

  it('releases the preview when the panel is left while listening', async () => {
    const user = userEvent.setup();
    const props = panelProps('RANGING_RESULT', ['CONFIRM', 'BACK']);
    props.status!.acquisition.running = false;
    const onAcquisition = vi.fn<NonNullable<Props['onAcquisition']>>().mockResolvedValue(undefined);
    const view = renderUi(<WorkflowPanel {...props} onAcquisition={onAcquisition} />, locale);
    await user.click(screen.getByRole('button', { name: t('workflow.live.show') }));
    expect(onAcquisition).toHaveBeenCalledExactlyOnceWith(true);
    view.unmount();
    expect(onAcquisition).toHaveBeenLastCalledWith(false);
    expect(onAcquisition).toHaveBeenCalledTimes(2);
  });

  it('does not touch the acquisition when the preview was never shown', async () => {
    const props = panelProps('RANGING_RESULT', ['CONFIRM', 'BACK']);
    const onAcquisition = vi.fn<NonNullable<Props['onAcquisition']>>().mockResolvedValue(undefined);
    const view = renderUi(<WorkflowPanel {...props} onAcquisition={onAcquisition} />, locale);
    view.rerender(<WorkflowPanel {...panelProps('SCAN_CHOICE', ['SCAN_SKIP', 'BACK'])} onAcquisition={onAcquisition} />);
    view.unmount();
    expect(onAcquisition).not.toHaveBeenCalled();
  });

  it.each([0, 1, 2])('keeps permitted initialization reachable with %i remotes by keyboard', async (count) => {
    const user = userEvent.setup();
    const props = panelProps('SENSOR_CHECK', ['GO_CALIBRATION', 'BACK']);
    props.status!.pods = props.status!.pods.slice(0, count);
    props.status!.workflow!.assigned_remotes = count;
    props.status!.workflow!.sensor_sufficiency = 'INSUFFICIENT';
    renderUi(<WorkflowPanel {...props} />, locale);
    const start = screen.getByRole('button', { name: t('workflow.action.go_calibration') });
    await user.tab();
    expect(document.activeElement).toBe(start);
    expect((start as HTMLButtonElement).disabled).toBe(false);
    await user.keyboard('{Enter}');
    expect(props.sendCommand).toHaveBeenCalledExactlyOnceWith('GO_CALIBRATION', 7);
  });

  it('blocks duplicate submission while pending, then shows rejection and restores controls', async () => {
    const user = userEvent.setup();
    const props = panelProps('CALIB_PREP', ['SENSORS_PLACED', 'BACK']);
    let finish!: (result: WorkflowCommandResult) => void;
    vi.mocked(props.sendCommand).mockImplementation(() => new Promise((resolve) => { finish = resolve; }));
    renderUi(<WorkflowPanel {...props} />, locale);
    const submit = screen.getByRole('button', { name: t('workflow.action.sensors_placed') });
    await user.dblClick(submit);
    expect(props.sendCommand).toHaveBeenCalledExactlyOnceWith('SENSORS_PLACED', 7);
    for (const button of screen.getAllByRole('button')) expect((button as HTMLButtonElement).disabled).toBe(true);
    expect(submit.closest('[aria-busy]')?.getAttribute('aria-busy')).toBe('true');
    await act(async () => { finish({ ok: false, reason: 'error', message: 'fixture calibration rejected' }); });
    expect(screen.getByRole('alert').textContent).toContain('fixture calibration rejected');
    expect((submit as HTMLButtonElement).disabled).toBe(false);
    expect(props.onWorkflowUpdate).not.toHaveBeenCalled();
  });

  // The plan holds one execution per ordered pair, so the same three finished windows are a
  // smaller share of a bigger network: 3 of 6, 3 of 12, 3 of 20.
  it.each([[3, 6, '50'], [4, 12, '25'], [5, 20, '15']] as const)(
    'shows radio ranging progress as a share of all %i-node measurements', (nodes, total, percent) => {
      expect(total).toBe(nodes * (nodes - 1));
      const props = panelProps('RANGING', ['BACK']);
      (props.status as unknown as { ranging: unknown }).ranging = {
        available: true, progress: { pairs_done: 3, pairs_total: total },
      };
      renderUi(<WorkflowPanel {...props} />, locale);
      const text = document.body.textContent ?? '';
      expect(text).toContain(`3 / ${total} (${formatPercent(locale, 3 / total)})`);
      expect(text).toMatch(new RegExp(`\(${percent}\s?%\)`));
      expect(screen.getByRole('progressbar', { name: t('workflow.ranging.pairs') }).getAttribute('value'))
        .toBe(String((3 / total) * 100));
    });

  it.each(['web','esp'] as const)('runs %s GPS through the HTTP serializer', async origin => {
    for (const denied of [false,true]) {
      const props = panelProps(origin === 'web' ? 'GEOMETRY_CHOICE' : 'GPS_PENDING',
        origin === 'web' ? ['REQUEST_GPS','SCAN_SKIP'] : ['GPS_SKIP','BACK']);
      const initial = props.status!.workflow!;
      Object.assign(initial, {object_id:'OBJ_0001', gps_status:origin === 'web' ? 'none' : 'pending'});
      const generation = origin === 'web' ? 8 : 7;
      const calls: Record<string,unknown>[] = [];
      const capture = vi.fn((ok:PositionCallback, fail:PositionErrorCallback) => {
        if (denied) fail({code:1,message:'denied'} as GeolocationPositionError);
        else ok({coords:{latitude:50.25,longitude:-30.125,accuracy:3.5,altitude:null,altitudeAccuracy:null},
          timestamp:1797336000123.8} as GeolocationPosition);
      });
      const original = Object.getOwnPropertyDescriptor(navigator,'geolocation');
      Object.defineProperty(navigator,'geolocation',{configurable:true,value:{getCurrentPosition:capture}});
      vi.mocked(fetch).mockImplementation(async (url,init) => {
        const body = JSON.parse(String(init?.body));
        calls.push({url:String(url),method:init?.method,...body});
        const pending = body.command === 'REQUEST_GPS';
        return Response.json({ok:true,workflow:{...initial,generation:pending ? generation : generation+1,
          step:pending ? 'GPS_PENDING' : denied ? 'GPS_CHOICE' : 'SCAN_CHOICE',
          gps_status:pending ? 'pending' : denied ? 'failed' : 'accepted',allowed_actions:['BACK']}});
      });
      props.sendCommand = (cmd,gen,fix)=>sendWorkflowCommand(cmd,gen,{},fix);
      const view = renderUi(<WorkflowPanel {...props}/>,locale);
      try {
        if (origin === 'web') await userEvent.click(view.container.querySelector('[data-command="REQUEST_GPS"]')!);
        else view.rerender(<WorkflowPanel {...props}/>);
        await waitFor(()=>expect(props.onWorkflowUpdate).toHaveBeenCalledWith(expect.objectContaining({
          step:denied ? 'GPS_CHOICE' : 'SCAN_CHOICE', gps_status:denied ? 'failed' : 'accepted',
        })));
        const base = {url:'/api/control',method:'POST',action:'workflow_command'};
        expect(calls).toEqual([
          ...(origin === 'web' ? [{...base,command:'REQUEST_GPS',generation:7}] : []),
          denied ? {...base,command:'GPS_CAPTURE_FAILED',generation} :
            {...base,command:'GPS_ACCEPT',generation,latitude:50.25,longitude:-30.125,accuracy_m:3.5,captured_at_ms:1797336000123},
        ]);
        expect(capture).toHaveBeenCalledTimes(1);
      } finally {
        view.unmount();
        if (original) Object.defineProperty(navigator,'geolocation',original);
        else Reflect.deleteProperty(navigator,'geolocation');
      }
    }
  });

  it.each([
    {before:null, after:'S000004', generation:9, confirmed:true},
    {before:'', after:'S000004', generation:8, confirmed:true},
    {before:'S000003', after:'S000004', generation:9, confirmed:false},
    {before:null, after:'S000004', generation:12, confirmed:false},
    {before:null, after:null, generation:9, confirmed:false},
  ])('checks early STOP from $before to $after at generation $generation', async ({before,after,generation,confirmed}) => {
    modelStoppedSettings();
    const props = panelProps('RECORDING',['STOP_RECORDING']);
    Object.assign(props.status!.workflow!, {object_id:'OBJ_0001', session_id:before});
    vi.mocked(props.sendCommand).mockResolvedValueOnce({ok:false, reason:'unknown_outcome'});
    const view = renderUi(<WorkflowPanel {...props}/>, locale);
    await userEvent.click(view.container.querySelector('[data-command="STOP_RECORDING"]')!);
    const unknown = t('api.error_control_outcome_unknown');
    expect(view.container.textContent).toContain(unknown);
    const next = {...props.status!, workflow:{...props.status!.workflow!,generation,step:'STOPPED' as const,session_id:after,allowed_actions:[]}};
    view.rerender(<WorkflowPanel {...props} status={next}/>);
    expect(view.container.textContent?.includes(unknown)).toBe(!confirmed);
    expect(props.sendCommand).toHaveBeenCalledTimes(1);
  });

  it('reconciles a lost STOP reply without replaying the command', async () => {
    modelStoppedSettings();
    const props = panelProps('RECORDING', ['STOP_RECORDING']);
    Object.assign(props.status!.workflow!, {object_id:'OBJ_0001', session_id:'S000004'});
    vi.mocked(props.sendCommand).mockResolvedValueOnce({ok:false, reason:'unknown_outcome'});
    const view = renderUi(<WorkflowPanel {...props}/>, locale);
    await userEvent.click(view.container.querySelector('[data-command="STOP_RECORDING"]')!);
    expect(props.onRefreshStatus).toHaveBeenCalled();
    expect(view.container.textContent).toContain(t('api.error_control_outcome_unknown'));
    const next = {...props.status!,workflow:{...props.status!.workflow!,generation:9,step:'STOPPED' as const,allowed_actions:[]}};
    view.rerender(<WorkflowPanel {...props} status={next}/>);
    expect(view.container.textContent).not.toContain(t('api.error_control_outcome_unknown'));
    expect(props.sendCommand).toHaveBeenCalledTimes(1);
  });

  it('reconciles a competing GPS acceptance after refresh', async () => {
    const props = panelProps('GPS_PENDING', ['GPS_SKIP','BACK']);
    Object.assign(props.status!.workflow!, {gps_status:'pending', object_id:'OBJ_0001'});
    const original = Object.getOwnPropertyDescriptor(navigator,'geolocation');
    Object.defineProperty(navigator,'geolocation',{configurable:true,value:{getCurrentPosition:(success:PositionCallback)=>
      success({coords:{latitude:1,longitude:2,accuracy:3,altitude:null,altitudeAccuracy:null},timestamp:123} as GeolocationPosition)}});
    try {
      vi.mocked(props.sendCommand).mockResolvedValueOnce({ok:false,reason:'stale'});
      const view = renderUi(<WorkflowPanel {...props}/>, locale);
      await waitFor(()=>expect(props.onRefreshStatus).toHaveBeenCalled());
      const next = {...props.status!,workflow:{...props.status!.workflow!,generation:8,step:'SCAN_CHOICE' as const,gps_status:'accepted' as const,allowed_actions:[]}};
      view.rerender(<WorkflowPanel {...props} status={next}/>);
      expect(view.container.textContent).not.toContain(t('workflow.state_changed'));
      expect(props.sendCommand).toHaveBeenCalledTimes(1);
    } finally {
      if (original) Object.defineProperty(navigator,'geolocation',original);
      else Reflect.deleteProperty(navigator,'geolocation');
    }
  });

  it('allows retrying the same GPS fix when persistence is refused', async () => {
    const props = panelProps('GPS_PENDING', ['GPS_SKIP','BACK']);
    Object.assign(props.status!.workflow!, {gps_status:'pending', object_id:'OBJ_0001'});
    const original = Object.getOwnPropertyDescriptor(navigator, 'geolocation');
    const getCurrentPosition = vi.fn((success: PositionCallback) => success({
      coords: { latitude:1, longitude:2, accuracy:3, altitude:null, altitudeAccuracy:null }, timestamp:123,
    } as GeolocationPosition));
    Object.defineProperty(navigator, 'geolocation', {configurable:true, value:{getCurrentPosition}});
    try {
      vi.mocked(props.sendCommand).mockResolvedValueOnce({ok:false,reason:'not_allowed'});
      renderUi(<WorkflowPanel {...props} />, locale);
      await waitFor(()=>expect(props.onRefreshStatus).toHaveBeenCalled());
      await userEvent.click(screen.getByRole('button',{name:t('workflow.action.retry')}));
      expect(getCurrentPosition).toHaveBeenCalledTimes(1);
      expect(props.sendCommand).toHaveBeenCalledTimes(2);
      expect(vi.mocked(props.sendCommand).mock.calls[1]).toEqual(vi.mocked(props.sendCommand).mock.calls[0]);
    } finally {
      if (original) Object.defineProperty(navigator,'geolocation',original);
      else Reflect.deleteProperty(navigator,'geolocation');
    }
  });

  it('shows usable pairs after partial ranging instead of 100% success', () => {
    const props = panelProps('RANGING_RESULT', ['BACK']);
    (props.status as unknown as { ranging: unknown }).ranging = {
      available: true, progress: { complete:true, partial:true, pairs_done:20, pairs_total:20,
        pairs: [[0,1],[0,2],[0,3],[0,4],[1,2],[1,3],[1,4],[2,3],[2,4],[3,4]].map(([node_a,node_b],i)=>({
          node_a, node_b, state: i===1 || i===2 ? 'valid' : 'retry_exhausted', distance_mm: i===1 || i===2 ? 3000 : 0,
        })) },
    };
    renderUi(<WorkflowPanel {...props} />, locale);
    expect(screen.getByRole('progressbar').getAttribute('value')).toBe('20');
  });

  it('requires a second delete confirmation and Back cancels the armed action', async () => {
    const user = userEvent.setup();
    const props = panelProps('STOPPED', ['DELETE_RECORDING', 'BACK']);
    respondJson('/api/localization/runs?job=settings&object_id=OBJ_0001', {
      ok: true, settings: null, presets: [],
      standard_processing: {
        timing_uncertainty_us: 2, noise_window_samples: 100, sta_window_samples: 20,
        lta_window_samples: 200, sta_lta_trigger_ratio: 3, refine_lookback_samples: 20,
        refine_lookahead_samples: 20, refine_amplitude_fraction: 0.5,
        snr_signal_window_samples: 40, minimum_snr: 2, semblance_window_half_span_samples: 8,
        s_pick_enabled: false, time_budget_s: 60,
      },
    });
    renderUi(<WorkflowPanel {...props} />, locale);
    await user.click(screen.getByRole('button', { name: t('workflow.action.delete_recording') }));
    expect(screen.getByRole('alert').textContent).toBe(t('workflow.delete_confirm.prompt'));
    expect(props.sendCommand).not.toHaveBeenCalled();
    await user.click(screen.getByRole('button', { name: t('workflow.action.back') }));
    await waitFor(() => expect(screen.queryByRole('alert')).toBeNull());
    expect(props.sendCommand).toHaveBeenCalledExactlyOnceWith('BACK', 7);
    await user.click(screen.getByRole('button', { name: t('workflow.action.delete_recording') }));
    await user.click(screen.getByRole('button', { name: t('workflow.delete_confirm.button') }));
    expect(props.sendCommand).toHaveBeenNthCalledWith(2, 'DELETE_RECORDING', 7);
    expect(props.sendCommand).toHaveBeenCalledTimes(2);
  });

  it('refreshes stale state instead of reporting command success', async () => {
    const user = userEvent.setup();
    const props = panelProps('SENSOR_CHECK', ['GO_CALIBRATION']);
    vi.mocked(props.sendCommand).mockResolvedValue({ ok: false, reason: 'stale' });
    renderUi(<WorkflowPanel {...props} />, locale);
    await user.click(screen.getByRole('button', { name: t('workflow.action.go_calibration') }));
    expect(props.onRefreshStatus).toHaveBeenCalledTimes(1);
    expect(props.onWorkflowUpdate).not.toHaveBeenCalled();
    expect(screen.getByRole('status').textContent).toBe(t('workflow.state_changed'));
  });

  it('offers only actions allowed by the current device state', async () => {
    const user = userEvent.setup();
    const props = panelProps('SENSOR_CHECK', ['BACK']);
    renderUi(<WorkflowPanel {...props} />, locale);
    expect(screen.queryByRole('button', { name: t('workflow.action.go_calibration') })).toBeNull();
    await user.tab();
    expect(document.activeElement).toBe(screen.getByRole('button', { name: t('workflow.action.back') }));
    await user.keyboard(' ');
    expect(props.sendCommand).toHaveBeenCalledExactlyOnceWith('BACK', 7);
  });
});

describe('the Workflow entry owns the gesture (issue #21)', () => {
  it('hands the initial tap to the launch owner without sending a command itself', async () => {
    const user = userEvent.setup();
    const props = panelProps('SCAN_CHOICE', ['SCAN_START', 'SCAN_SKIP', 'BACK']);
    props.status!.workflow!.has_scan = false;
    const start = vi.fn();
    renderUi(<WorkflowPanel {...props} onStartFreshScan={start} />, 'en');
    await user.click(screen.getByRole('button', { name: translate('en', 'workflow.action.scan_start') }));
    expect(start).toHaveBeenCalledExactlyOnceWith('OBJ_0001', null, 7);
    expect(props.onOpenScanner).not.toHaveBeenCalled();
    expect(props.sendCommand).not.toHaveBeenCalled();
  });
});
