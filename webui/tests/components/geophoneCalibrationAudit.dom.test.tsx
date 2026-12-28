import type { ComponentProps } from 'react';
import { fireEvent, screen } from '@testing-library/react';
import { describe, expect, it, vi } from 'vitest';
import CalibrationSection from '../../src/features/workflow/CalibrationSection';
import WorkflowPanel from '../../src/features/workflow/WorkflowPanel';
import { ensureLazyI18nCatalog, translate } from '../../src/i18n';
import { readyStatus, renderUi } from './setup';

type Props = ComponentProps<typeof WorkflowPanel>;

function panelProps(step: string, actions: string[]): Props {
  const status = readyStatus();
  Object.assign(status.workflow!, { step, allowed_actions: actions, generation: 7 });
  return {
    status,
    objectName: 'Quarry',
    sendCommand: vi.fn<Props['sendCommand']>().mockResolvedValue({ ok: true, workflow: status.workflow! }),
    onRefreshStatus: vi.fn(async () => true),
    onWorkflowUpdate: vi.fn(),
    onOpenScanner: vi.fn(),
  };
}

describe('geophone calibration audit (FSM-compliant)', () => {
  it('D8a: renders Retry and Place-uncalibrated when backend allows RETRY + PLACE_SENSORS, and dispatches RETRY', async () => {
    await ensureLazyI18nCatalog();
    const props = panelProps('CALIB_RESULT', ['RETRY', 'PLACE_SENSORS', 'BACK']);
    const workflow = props.status!.workflow!;
    workflow.calibration.result = true;
    workflow.geophone_calibration = {
      state: 'failed',
      progress: 100,
      channels: [
        { fault: 0, gain: 1000, offset_mv: 0, noise_mv: 2, resistance_ohm: 270, peak_mv: 87, nonlinearity_mv: 1, clip_positive_mv: 3400, clip_negative_mv: -3400, steady_mv: 44, path_mv: 2500 },
        { fault: 2, gain: 1000, offset_mv: 0, noise_mv: 2, resistance_ohm: 0, peak_mv: 0, nonlinearity_mv: 1, clip_positive_mv: 3400, clip_negative_mv: -3400, steady_mv: 1, path_mv: 0 },
        { fault: 0, gain: 1000, offset_mv: 0, noise_mv: 2, resistance_ohm: 270, peak_mv: 87, nonlinearity_mv: 1, clip_positive_mv: 3400, clip_negative_mv: -3400, steady_mv: 44, path_mv: 2500 },
        { fault: 0, gain: 1000, offset_mv: 0, noise_mv: 2, resistance_ohm: 270, peak_mv: 87, nonlinearity_mv: 1, clip_positive_mv: 3400, clip_negative_mv: -3400, steady_mv: 44, path_mv: 2500 },
      ],
    };
    renderUi(<WorkflowPanel {...props} />, 'en');
    const retryBtn = await screen.findByRole('button', { name: translate('en', 'workflow.action.retry') });
    expect(screen.queryByRole('button', { name: translate('en', 'workflow.action.place_uncalibrated') })).not.toBeNull();
    fireEvent.click(retryBtn);
    expect(props.sendCommand).toHaveBeenCalledWith('RETRY', 7);
  });

  it('D8a/D1: withholds Place-uncalibrated when backend omits PLACE_SENSORS (unsafe teardown) and never bypasses allowed_actions', async () => {
    await ensureLazyI18nCatalog();
    const props = panelProps('CALIB_RESULT', ['RETRY', 'BACK']);
    props.status!.workflow!.calibration.result = true;
    props.status!.workflow!.geophone_calibration = { state: 'failed', progress: 0, channels: [] };
    renderUi(<WorkflowPanel {...props} />, 'en');
    await screen.findByRole('button', { name: translate('en', 'workflow.action.retry') });
    expect(screen.queryByRole('button', { name: translate('en', 'workflow.action.place_uncalibrated') })).toBeNull();
    expect(screen.queryByRole('button', { name: translate('en', 'workflow.action.place_sensors') })).toBeNull();

    const noRetryProps = panelProps('CALIB_RESULT', ['PLACE_SENSORS', 'BACK']);
    noRetryProps.status!.workflow!.calibration.result = true;
    noRetryProps.status!.workflow!.geophone_calibration = { state: 'failed', progress: 0, channels: [] };
    const noRetryView = renderUi(<WorkflowPanel {...noRetryProps} />, 'en');
    expect(noRetryView.container.querySelector('button[data-command="RETRY"]')).toBeNull();
  });

  it.each([
    { phase: 'running', result: null },
    { phase: 'failed', result: false },
  ])('D8c (RED): does not leak "Before placing the geophones" heading when electrical section is absent ($phase)', async ({ phase, result }) => {
    await ensureLazyI18nCatalog();
    const status = readyStatus();
    const calibration = { ...status.workflow!.calibration, phase, result };
    const view = renderUi(
      <CalibrationSection
        value={calibration}
        electrical={{ state: 'pending', progress: 0, channels: [] }}
      />,
      'en',
    );
    expect(view.container.textContent).not.toContain(translate('en', 'seismic.calibration.before'));
  });

  it('D8c positive control: renders "Before placing the geophones" when barometer calibration passed and electrical section is present', async () => {
    await ensureLazyI18nCatalog();
    const status = readyStatus();
    const calibration = { ...status.workflow!.calibration, phase: 'complete', result: true };
    const view = renderUi(
      <CalibrationSection
        value={calibration}
        electrical={{ state: 'calibrated', progress: 100, channels: [] }}
      />,
      'en',
    );
    expect(view.container.textContent).toContain(translate('en', 'seismic.calibration.before'));
  });
});
