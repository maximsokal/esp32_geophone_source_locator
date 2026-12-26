import { act, fireEvent, screen, waitFor } from '@testing-library/react';
import type { LocalizationRun } from '../../src/api/deviceApi';
import LocalizationOverlay from '../../src/features/objects/LocalizationOverlay';
import { beforeEach, expect, it, vi } from 'vitest';
import WorkflowResultViewer from '../../src/features/workflow/WorkflowResultViewer';
import { notifyLocalizationChanged } from '../../src/domain/localizationUpdate';
import { ensureLazyI18nCatalog, translate } from '../../src/i18n';
import { renderUi } from './setup';

const api = vi.hoisted(() => ({ listing: vi.fn(), scan: vi.fn(), waveform: vi.fn() }));
vi.mock('../../src/features/objects/LocalizationOverlayScene', () => ({
  default: ({model}: {model: unknown}) => <output data-testid="result-scene">{JSON.stringify(model)}</output>,
}));
vi.mock('../../src/api/deviceApi', async (importOriginal) => ({
  ...(await importOriginal<typeof import('../../src/api/deviceApi')>()),
  fetchScanInfo: api.scan,
  fetchLocalizationRuns: api.listing,
  fetchDeviceStatus: async () => ({ recording_sessions: { sessions: [
    { session_id: 's', sample_rate_hz: 500, samples_written: 4000 },
  ] } }),
}));
vi.mock('../../src/domain/resultSegment', async (importOriginal) => ({
  ...(await importOriginal<typeof import('../../src/domain/resultSegment')>()),
  fetchResultSegment: api.waveform,
}));

const identity = { object_id: 'o', session_id: 's' };
const run = { ...identity, computed_at_ms: 100, solved: true, method_name: 'tdoa', dimensionality: 'planar_2d',
  kind: 'individual_method', confidence_score: 0.8, source_position: { x_m: 3, y_m: 4, z_m: 12 } };
it('shows only the geophones used for XY and identifies a missing onset', async () => {
  api.listing.mockResolvedValue({
    ...listing,
    runs: [{ ...run, channel_mask_used: 13, channel_mask_rejected: 2 }],
    picks: [{ ...identity, computed_at_ms: 100, channels: [
      { channel: 2, participating: true, status: 'rejected_no_trigger' },
    ] }],
  });
  renderUi(<WorkflowResultViewer objectId="o" sessionId="s" />, 'en');
  const notice = await screen.findByText(/G1, G3, G4/);
  expect(notice.textContent).toContain('2D');
  expect(notice.textContent).toContain('G2');
  expect(notice.textContent).toContain('Height');
  expect(JSON.parse((await screen.findByTestId('result-scene')).textContent!).sectors[0].dimensionality).toBe('planar_2d');
});

it.each([true, false])('draws a target cube only for a bounded 3D result (%s)', async (bounded) => {
  api.listing.mockResolvedValue({ ...listing, runs: [{ ...run, kind: 'joint_fusion', method_name: 'joint_fusion',
    dimensionality: 'capable_3d', channel_mask_used: 15, search: {
      volume: 'sensors', sensor_axis_mm: bounded ? 150 : 500, within_2m3: bounded, depth: 'determined',
      range: 'determined', at_boundary: false, ambiguous: false,
    } }] });
  renderUi(<WorkflowResultViewer objectId="o" sessionId="s" />, 'en');
  const scene = JSON.parse((await screen.findByTestId('result-scene')).textContent!);
  expect(scene.sectors[0].targetSideM).toBe(bounded ? 1.25992 : undefined);
  expect(screen.getByText(bounded ? /±15 cm/ : /±50 cm/).textContent)
    .toContain(bounded ? 'marked cube' : 'cannot confirm');
});

it('does not blame unstable signals when the four accepted sensors are planar', async () => {
  api.listing.mockResolvedValue({ ...listing, runs: [{ ...run, channel_mask_used: 15, channel_mask_rejected: 0 }] });
  renderUi(<WorkflowResultViewer objectId="o" sessionId="s" />, 'en');
  const notice = await screen.findByText(/G1, G2, G3, G4/);
  expect(notice.textContent).toContain('Height');
  expect(notice.textContent).not.toContain('No reliable arrival');
});

it('never attributes a previous missed arrival to a newer XY solution', async () => {
  api.listing.mockResolvedValue({
    ...listing,
    runs: [{ ...run, channel_mask_used: 13, channel_mask_rejected: 2 }],
    picks: [{ ...identity, computed_at_ms: 99, channels: [
      { channel: 2, participating: true, status: 'rejected_no_trigger' },
    ] }],
  });
  renderUi(<WorkflowResultViewer objectId="o" sessionId="s" />, 'en');
  const notice = await screen.findByText(/G1, G3, G4/);
  expect(notice.textContent).not.toContain('G2');
});

const listing = { runs: [run], picks: [{ ...identity, computed_at_ms: 100, channels: [] }],
  geometry: { pods: [{ pod: 1, computed: true, x_mm: 0, y_mm: 0, z_mm: 0 }] } };

it.each([11, 12, 13])('uses the known geometry timestamp as a lower bound with a legacy pod (%i)', async version => {
  const pod = listing.geometry.pods[0];
  api.listing.mockResolvedValue({
    ...listing, geometry: { pods: [pod, { ...pod, pod: 2, x_mm: 2000, computed_at_ms: 12 }] },
    runs: [{ ...run, method_name: 'older', computed_at_ms: 99, geometry_computed_at_ms: 12 },
      { ...run, geometry_computed_at_ms: version }],
  });
  renderUi(<WorkflowResultViewer objectId="o" sessionId="s" />, 'en');
  await screen.findByText(translate('en', 'workflow.result.waveform_unavailable'));
  expect(screen.queryByText(/older/)).toBeNull();
  expect(screen.queryByText(/tdoa.*2D/) !== null).toBe(version >= 12);
});

it.each([10, 12, 13])('requires the exact newest geometry when all timestamps are known (%i)', async version => {
  const pod = listing.geometry.pods[0];
  api.listing.mockResolvedValue({
    ...listing, geometry: { pods: [
      { ...pod, computed_at_ms: 10 }, { ...pod, pod: 2, x_mm: 2000, computed_at_ms: 12 },
      { ...pod, pod: 3, computed: false, computed_at_ms: 13 },
    ] },
    runs: [{ ...run, geometry_computed_at_ms: version }],
  });
  renderUi(<WorkflowResultViewer objectId="o" sessionId="s" />, 'en');
  await screen.findByText(translate('en', 'workflow.result.waveform_unavailable'));
  expect(screen.queryByText(/tdoa.*2D/) !== null).toBe(version === 12);
});

it('does not fall back to an older attempt when the latest geometry is stale', async () => {
  api.listing.mockResolvedValue({
    ...listing, geometry: { pods: [{ ...listing.geometry.pods[0], computed_at_ms: 12 }] },
    runs: [{ ...run, geometry_computed_at_ms: 12 }, { ...run, computed_at_ms: 200, geometry_computed_at_ms: 11 }],
  });
  renderUi(<WorkflowResultViewer objectId="o" sessionId="s" />, 'en');
  await screen.findByText(translate('en', 'workflow.result.waveform_unavailable'));
  expect(screen.queryByText(/tdoa/)).toBeNull();
  expect(api.waveform).not.toHaveBeenCalled();
});

beforeEach(() => {
  api.scan.mockReset();
  api.listing.mockReset();
  api.waveform.mockReset().mockRejectedValue(new Error('unreadable waveform'));
});

it.each(['en', 'uk'] as const)('warns on a partial listing until a complete refresh in %s', async locale => {
  await ensureLazyI18nCatalog();
  api.listing.mockResolvedValue({ ...listing, partial_error: true, partial_errors: ['run_record_read_failed'] });
  renderUi(<WorkflowResultViewer objectId="o" sessionId="s" />, locale);
  await screen.findByText(/tdoa.*2D/);
  const warning = translate(locale, 'calc.partial_listing_warning');
  expect(screen.getByRole('alert').textContent).toBe(warning);
  api.listing.mockResolvedValue({ ...listing, partial_error: false, partial_errors: [] });
  act(() => notifyLocalizationChanged('o', 's'));
  await screen.findByText(/tdoa.*2D/);
  expect(screen.queryByText(warning)).toBeNull();
});

it('plots the saved BLE coordinates in metres and the current source even if waveform reading fails', async () => {
  api.listing.mockResolvedValue({ ...listing, geometry: { available: true, pods: [
    { pod: 1, computed: true, x_mm: -1250, y_mm: 600, z_mm: -30 },
    { pod: 2, computed: false },
    { pod: 3, computed: true, x_mm: 500, y_mm: -700, z_mm: 200 },
  ] }, runs: [{ ...run, dimensionality: 'capable_3d' }, { ...run, method_name: 'failed', solved: false }] });
  renderUi(<WorkflowResultViewer objectId="o" sessionId="s" />, 'en');
  const model = JSON.parse((await screen.findByTestId('result-scene')).textContent!);
  expect(model.sensors).toMatchObject([
    { label: 'MAIN', position: { x_m: 0, y_m: 0, z_m: 0 } },
    { label: 'G1', position: { x_m: -1.25, y_m: .6, z_m: -.03 } },
    { label: 'G3', position: { x_m: .5, y_m: -.7, z_m: .2 } },
  ]);
  expect(model.sectors).toMatchObject([{ position: run.source_position, emphasis: 'selected' }]);
  expect(screen.getByText(/1 \/ 2/)).toBeTruthy();
});

it('keeps a planar result when waveform loading fails, then invalidates it on a failed rerun', async () => {
  api.listing.mockResolvedValue(listing);
  renderUi(<WorkflowResultViewer objectId="o" sessionId="s" />, 'en');
  expect(await screen.findByText(/tdoa.*2D/)).toBeTruthy();
  expect(JSON.parse((await screen.findByTestId('result-scene')).textContent!).sectors[0].dimensionality).toBe('planar_2d');
  expect(screen.getByText(translate('en', 'workflow.result.waveform_unavailable'))).toBeTruthy();
  const reads = api.listing.mock.calls.length;
  const waves = api.waveform.mock.calls.length;
  expect(waves).toBeGreaterThan(0);
  api.listing.mockResolvedValue({
    ...listing, runs: [run, { ...run, computed_at_ms: 200, solved: false }],
  });
  act(() => notifyLocalizationChanged('o', 'other'));
  expect(api.listing).toHaveBeenCalledTimes(reads);
  act(() => notifyLocalizationChanged('o', 's'));
  await waitFor(() => expect(api.listing).toHaveBeenCalledTimes(reads + 1));
  await screen.findByText(translate('en', 'workflow.result.waveform_unavailable'));
  expect(screen.queryByText(/tdoa/)).toBeNull();
  expect(api.waveform).toHaveBeenCalledTimes(waves);
  expect(screen.queryByTestId('result-scene')).toBeNull();
});

it('does not draw an unresolved high-confidence fallback from the wrong-speed replay', async () => {
  api.listing.mockResolvedValue({ ...listing, runs: [{ ...run, method_name: 'semblance',
    confidence_score: 0.99, search: { ambiguous: true, range: 'not_determinable', depth: 'not_computed_planar' },
    source_position: { x_m: 8.586, y_m: 4.996, z_m: -0.384 } }] });
  renderUi(<WorkflowResultViewer objectId="o" sessionId="s" />, 'en');
  await screen.findByText(translate('en', 'workflow.result.waveform_unavailable'));
  expect(screen.queryByTestId('result-scene')).toBeNull();
  expect(screen.queryByText(/semblance/)).toBeNull();
});

it('does not let the native select implicitly choose an unresolved diagnostic method', () => {
  const rejected = { ...run, method_name: 'semblance', search: { ambiguous: true } } as LocalizationRun;
  const view = renderUi(<LocalizationOverlay runs={[rejected]} geometry={null} renderScene={false} />);
  const select = screen.getByRole('combobox') as HTMLSelectElement;
  expect(select.value).toBe('');
  expect(select.selectedOptions[0].textContent).toBe(translate('en', 'overlay.no_primary'));
  expect(view.container.querySelector('tr.selected')).toBeNull();
  fireEvent.change(select, { target: { value: 'semblance' } });
  expect(select.value).toBe('semblance');
  expect(screen.getByText(translate('en', 'overlay.diagnostic_only'))).toBeDefined();
  view.rerender(<LocalizationOverlay runs={[{ ...rejected, computed_at_ms: 101 }]} geometry={null} renderScene={false} />);
  expect(select.value).toBe('');
});

it('does not borrow an old position when only new picks are available', async () => {
  api.listing.mockResolvedValue({ ...listing, picks: [{ ...identity, computed_at_ms: 200, channels: [] }] });
  renderUi(<WorkflowResultViewer objectId="o" sessionId="s" />, 'en');
  await screen.findByText(translate('en', 'workflow.result.waveform_unavailable'));
  expect(api.waveform).toHaveBeenCalled();
  expect(screen.queryByText(/tdoa/)).toBeNull();
});

it.each(['listing', 'scan'] as const)('stops obsolete reads after a delayed %s response', async stage => {
  let release!: () => void;
  const pending = new Promise<void>(resolve => { release = resolve; });
  const old = { ...listing, runs: [{ ...run, method_name: 'traveltime_scan_constrained' }] };
  api.listing.mockImplementation(async () => {
    if (stage === 'listing') await pending;
    return old;
  });
  api.scan.mockImplementation(async () => {
    if (stage === 'scan') await pending;
    return { present: false };
  });
  renderUi(<WorkflowResultViewer objectId="o" sessionId="s" />, 'en');
  await waitFor(() => expect(api[stage]).toHaveBeenCalled());
  const scans = api.scan.mock.calls.length;
  api.listing.mockResolvedValue(listing);
  act(() => notifyLocalizationChanged('o', 's'));
  await screen.findByText(/tdoa.*2D/);
  expect(api.waveform).toHaveBeenCalledTimes(1);
  await act(async () => { release(); });
  expect(api.scan).toHaveBeenCalledTimes(scans);
  expect(api.waveform).toHaveBeenCalledTimes(1);
  expect(screen.getByText(/tdoa.*2D/)).not.toBeNull();
});
