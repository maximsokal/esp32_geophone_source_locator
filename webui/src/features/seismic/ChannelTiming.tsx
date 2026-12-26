import type { GeophoneCalibration } from '../../domain/device';
import { useT } from '../../i18n';

export function ChannelTiming({ result }: {result: GeophoneCalibration}) {
  const t = useT();
  if (result.state !== 'calibrated') return null;
  if (result.timing === 'ok' && result.spread_us !== undefined) {
    return <p>{t('seismic.calibration.sync', { us: result.spread_us })}</p>;
  }
  return <p className="console-error" role="status">
    {result.timing === 'skew' && result.spread_us !== undefined
      ? t('seismic.calibration.skew', { us: result.spread_us })
      : t('seismic.calibration.unknown')}
  </p>;
}
