import { act, screen, waitFor } from '@testing-library/react';
import { beforeEach, expect, it, vi } from 'vitest';
import WorkflowResultViewer from '../../src/features/workflow/WorkflowResultViewer';
import { notifyLocalizationChanged } from '../../src/domain/localizationUpdate';
import { translate } from '../../src/i18n';
import { renderUi } from './setup';

const api = vi.hoisted(() => ({ listing: vi.fn(), waveform: vi.fn() }));
vi.mock('../../src/api/deviceApi', async (importOriginal) => ({
  ...(await importOriginal<typeof import('../../src/api/deviceApi')>()),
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
const listing = { runs: [run], picks: [{ ...identity, computed_at_ms: 100, channels: [] }],
  geometry: { pods: [{ pod: 1, computed: true, x_mm: 0, y_mm: 0, z_mm: 0 }] } };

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
  api.listing.mockReset();
  api.waveform.mockReset().mockRejectedValue(new Error('unreadable waveform'));
});

it('keeps a planar result when waveform loading fails, then invalidates it on a failed rerun', async () => {
  api.listing.mockResolvedValue(listing);
  renderUi(<WorkflowResultViewer objectId="o" sessionId="s" />, 'en');
  expect(await screen.findByText(/tdoa.*2D/)).toBeTruthy();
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
});

it('does not borrow an old position when only new picks are available', async () => {
  api.listing.mockResolvedValue({ ...listing, picks: [{ ...identity, computed_at_ms: 200, channels: [] }] });
  renderUi(<WorkflowResultViewer objectId="o" sessionId="s" />, 'en');
  await screen.findByText(translate('en', 'workflow.result.waveform_unavailable'));
  expect(api.waveform).toHaveBeenCalled();
  expect(screen.queryByText(/tdoa/)).toBeNull();
});
