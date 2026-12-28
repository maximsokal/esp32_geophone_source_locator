import type { GeophoneCalibration, WorkflowCalibrationNode } from '../../domain/device';
import { useLocale, useT, type I18nKey } from '../../i18n';
import { formatNumber } from '../../i18n/format';
import { ChannelTiming } from '../seismic/ChannelTiming';
import { cmText, workflowNumberText, WORKFLOW_UNKNOWN, yesNo, type WorkflowBodySection } from './workflowViewModel';

const CALIBRATION_REASON_KEYS: Record<string, I18nKey> = {
  insufficient_nodes: 'workflow.calibration.reason.insufficient_nodes',
  cs_spread_too_high: 'workflow.calibration.reason.cs_spread_too_high',
  timeout: 'workflow.calibration.reason.timeout',
};

const NODE_CALIBRATION_REASON_KEYS: Record<string, I18nKey> = {
  height_rejected_moving: 'workflow.calibration.reason.height_rejected_moving',
  height_sensor_invalid: 'workflow.calibration.reason.height_sensor_invalid',
  imu_rejected_moving: 'workflow.calibration.reason.imu_rejected_moving',
  imu_unconfirmed: 'workflow.calibration.reason.imu_unconfirmed',
  imu_rejected_gravity: 'workflow.calibration.reason.imu_rejected_gravity',
  imu_sensor_invalid: 'workflow.calibration.reason.imu_sensor_invalid',
};

function calibrationReasonLabel(reason: string, t: (key: I18nKey, params?: Readonly<Record<string, string | number>>) => string): string {
  const normalized = reason.trim();
  const key = CALIBRATION_REASON_KEYS[normalized];
  if (key !== undefined) return t(key);
  const pair = normalized.match(/^cs_pair_invalid:(.+)$/);
  if (pair !== null) return t('workflow.calibration.reason.cs_pair_invalid', { pair: pair[1] });
  const nodeReason = normalized.match(/^([^:]+):([a-z_]+)$/);
  if (nodeReason !== null) {
    const nodeKey = NODE_CALIBRATION_REASON_KEYS[nodeReason[2]];
    if (nodeKey !== undefined) return t(nodeKey, { node: nodeReason[1] });
  }
  return t('workflow.reason.unknown', { reason: normalized || WORKFLOW_UNKNOWN });
}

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

// Matches the channel fault codes in geophone_calibration.h. Zero alone is not proof of a successful measurement.
const CHANNEL_FAULTS: Record<number, I18nKey> = {
  1: 'seismic.calibration.amp',
  2: 'seismic.calibration.short',
  3: 'seismic.calibration.coil',
  4: 'seismic.calibration.cable',
  5: 'seismic.calibration.resistance',
  6: 'seismic.calibration.motion',
  7: 'seismic.calibration.path',
};

function ElectricalCalibration({ result, stale }: { result: GeophoneCalibration; stale?: boolean }) {
  const { locale } = useLocale();
  const t = useT();
  if (stale) return <p role="status">{t('seismic.calibration.stale')}</p>;
  if (result.state === 'running') return (
    <div role="status">
      <strong>{t('seismic.calibration.running', { percent: result.progress })}</strong>
      <p>{t('seismic.calibration.hold')}</p>
    </div>
  );
  const complete = result.state === 'calibrated';
  return (
    <section>
      <h3 role="status">{t(complete ? 'seismic.calibration.done' : 'seismic.calibration.missing')}</h3>
      <ChannelTiming result={result} />
      {result.state === 'unavailable' && <p>{t('seismic.calibration.unavailable')}</p>}
      {result.state === 'failed' && <p className="console-error">{t('seismic.calibration.failed')}</p>}
      {(complete || result.state === 'failed') && <div className="workflow-node-list">
        {result.channels.map((channel, index) => {
          if (!complete && !channel.fault && !channel.gain) return null;
          return (
            <article className="workflow-node" key={index}>
              <strong>G{index + 1}</strong>
              {complete && (result.timing === 'ok' || result.timing === 'skew') && channel.delay_us !== undefined &&
                <p>{t('seismic.calibration.delay', { us: channel.delay_us })}</p>}
              {channel.fault !== 0 && <p className="console-error">{t(CHANNEL_FAULTS[channel.fault] ?? 'workflow.state.failed')}</p>}
              {channel.gain > 0 && <p>{t('seismic.calibration.measurements', {
                gain: formatNumber(locale, channel.gain, { maximumFractionDigits: 1 }),
                offset: formatNumber(locale, channel.offset_mv),
                noise: formatNumber(locale, channel.noise_mv),
              })}</p>}
              {channel.resistance_ohm > 0 && <p>{t('seismic.calibration.response', {
                resistance: formatNumber(locale, channel.resistance_ohm, { maximumFractionDigits: 1 }),
                peak: formatNumber(locale, channel.peak_mv, { maximumFractionDigits: 1 }),
              })}</p>}
              {result.progress === 100 && <details>
                <summary>{t('seismic.calibration.details')}</summary>
                <p>{t('seismic.calibration.limits', {
                  error: formatNumber(locale, channel.nonlinearity_mv),
                  low: formatNumber(locale, channel.clip_negative_mv),
                  high: formatNumber(locale, channel.clip_positive_mv),
                })}</p>
                <p>{t('seismic.calibration.path_voltage', {
                  steady: formatNumber(locale, channel.steady_mv),
                  path: formatNumber(locale, channel.path_mv),
                })}</p>
              </details>}
            </article>
          );
        })}
      </div>}
    </section>
  );
}

export default function CalibrationSection({ value, electrical, stale }: {
  value: Extract<WorkflowBodySection, { kind: 'calibration' }>['value'];
  electrical?: GeophoneCalibration;
  stale?: boolean;
}) {
  const { locale } = useLocale();
  const t = useT();
  return (
    <>
      {value.result === true && electrical && <ElectricalCalibration result={electrical} stale={stale} />}
      <div className="workflow-calibration">
        {value.result === true && electrical && <h3>{t('seismic.calibration.before')}</h3>}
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
      {value.reasons.length > 0 && (
        <div>
          <strong>{t('workflow.calibration.reasons')}</strong>
          <ul>{value.reasons.map((reason, index) => <li key={`${reason}-${index}`}>{calibrationReasonLabel(reason, t)}</li>)}</ul>
        </div>
      )}
    </>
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
