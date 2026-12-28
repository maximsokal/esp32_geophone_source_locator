import type { ComponentProps } from 'react';
import { screen } from '@testing-library/react';
import { describe, expect, it, vi } from 'vitest';
import CalibrationSection from '../../src/features/workflow/CalibrationSection';
import WorkflowPanel from '../../src/features/workflow/WorkflowPanel';
import { translate } from '../../src/i18n';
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

describe('geophone calibration audit proofs (RED)', () => {
  it('D8a: offers a retry action when barometers pass but electrical calibration fails', async () => {
    const props = panelProps('CALIB_RESULT', ['PLACE_SENSORS', 'BACK']);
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
    await screen.findByText(translate('en', 'seismic.calibration.short'));
    expect(screen.queryByRole('button', { name: translate('en', 'workflow.action.retry') })).not.toBeNull();
  });

  it.each([
    { phase: 'running', result: null },
    { phase: 'failed', result: false },
  ])('D8c: does not leak "Before placing the geophones" heading when electrical section is absent ($phase)', ({ phase, result }) => {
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
});
