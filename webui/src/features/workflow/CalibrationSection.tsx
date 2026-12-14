import type { WorkflowCalibrationNode } from '../../domain/device';
import { useLocale, useT, type I18nKey } from '../../i18n';
import { cmText, workflowNumberText, WORKFLOW_UNKNOWN, yesNo, type WorkflowBodySection } from './workflowViewModel';

const HEIGHT_STATE_KEYS: Record<string, I18nKey> = {
  valid: 'workflow.state.valid',
  pending: 'workflow.state.pending',
  rejected_moving: 'workflow.state.rejected_moving',
  sensor_invalid: 'workflow.state.sensor_invalid',
  not_applicable: 'workflow.state.not_applicable',
};

function stateLabel(value: unknown, labels: Record<string, I18nKey>, t: (key: I18nKey) => string): string {
  if (typeof value !== 'string') return WORKFLOW_UNKNOWN;
  return labels[value.trim().toLowerCase()] === undefined
    ? WORKFLOW_UNKNOWN
    : t(labels[value.trim().toLowerCase()]);
}

export default function CalibrationSection({ value }: { value: Extract<WorkflowBodySection, { kind: 'calibration' }>['value'] }) {
  const { locale } = useLocale();
  const t = useT();
  return (
    <div className="workflow-calibration">
      <p>{t('workflow.calibration.phase')}: {stateLabel(value.phase, {
        pending: 'workflow.state.pending',
        calibrating: 'workflow.state.calibrating',
        complete: 'workflow.state.complete',
        failed: 'workflow.state.failed',
      }, t)}</p>
      <div className="workflow-node-list">
        {value.per_node.map((node) => <CalibrationNode key={node.node} node={node} locale={locale} />)}
      </div>
      {value.per_node.map(({ node, imu }) => {
        const warning = imu?.state === 'calibrated_no_ack' ? 'workflow.state.no_ack'
          : imu?.confirmed && imu.close_error && imu.state === 'calibrated' ? 'workflow.state.bus_error' : null;
        return warning && <p key={node}>{node}: {t(warning)}</p>;
      })}
      {value.result !== null && <p>{t('workflow.calibration.result')}: {yesNo(value.result, t)}</p>}
    </div>
  );
}

function CalibrationNode({ node, locale }: { node: WorkflowCalibrationNode; locale: 'en' | 'uk' }) {
  const t = useT();
  return (
    <article className="workflow-node">
      <h3>{node.node || WORKFLOW_UNKNOWN}</h3>
      <dl className="console-dl">
        <div><dt>{t('workflow.calibration.height')}</dt><dd>{stateLabel(node.height?.state, HEIGHT_STATE_KEYS, t)}</dd></div>
        <div><dt>{t('workflow.calibration.relative_z')}</dt><dd>{cmText(node.height?.relative_z_mm, locale, 'nearest')}</dd></div>
        <div><dt>{t('sensors.pressure')}</dt><dd>{node.height?.pressure_pa != null && node.height.pressure_pa > 0
          ? `${workflowNumberText(node.height.pressure_pa, locale)} ${locale === 'uk' ? 'Па' : 'Pa'}`
          : WORKFLOW_UNKNOWN}</dd></div>
      </dl>
    </article>
  );
}
