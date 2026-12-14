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

const IMU_STATE_KEYS: Record<string, I18nKey> = {
  pending: 'workflow.state.pending',
  calibrated: 'workflow.state.calibrated',
  calibrated_no_ack: 'workflow.state.no_ack',
  unconfirmed: 'workflow.state.unconfirmed',
  rejected_moving: 'workflow.state.rejected_moving',
  rejected_gravity: 'workflow.state.rejected_gravity',
  sensor_invalid: 'workflow.state.sensor_invalid',
  not_applicable: 'workflow.state.not_applicable',
};

function stateLabel(value: unknown, labels: Record<string, I18nKey>, t: (key: I18nKey) => string): string {
  if (typeof value !== 'string') return WORKFLOW_UNKNOWN;
  return labels[value.trim().toLowerCase()] === undefined
    ? WORKFLOW_UNKNOWN
    : t(labels[value.trim().toLowerCase()]);
}

function mmText(value: unknown, locale: 'en' | 'uk'): string {
  const number = workflowNumberText(value, locale);
  return number === WORKFLOW_UNKNOWN ? number : `${number} mm`;
}

function imuVector(values: readonly (number | null)[] | undefined, locale: 'en' | 'uk'): string {
  if (values === undefined || values.length === 0 || values.some((value) => value === null)) return WORKFLOW_UNKNOWN;
  return values.map((value) => workflowNumberText(value, locale)).join(', ');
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
      <p>
        {t('workflow.calibration.cs_pairs')}: {workflowNumberText(value.cs.pairs_done, locale)} / {workflowNumberText(value.cs.pairs_total, locale)}
        {' · '}{t('workflow.calibration.max_spread')}: {mmText(value.cs.max_spread_mm, locale)}
      </p>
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
        <div><dt>{t('workflow.calibration.imu')}</dt><dd>{node.imu?.confirmed && node.imu.close_error && node.imu.state === 'calibrated'
          ? t('workflow.state.bus_error') : stateLabel(node.imu?.state, IMU_STATE_KEYS, t)}</dd></div>
        <div><dt>{t('workflow.calibration.gyro_bias')}</dt><dd>{imuVector(node.imu?.gyro_bias_mdps, locale)} mdps</dd></div>
        <div><dt>{t('workflow.calibration.gravity')}</dt><dd>{imuVector(node.imu?.gravity_ref_mg, locale)} mg</dd></div>
        <div><dt>{t('workflow.calibration.cs_pairs_ok')}</dt><dd>{yesNo(node.cs_pairs_ok, t)}</dd></div>
      </dl>
    </article>
  );
}
