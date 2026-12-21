import type { LocalizationPickRecord, LocalizationRun } from '../../api/deviceApi';
import { hasTargetCube } from '../../domain/currentLocalization';
import { useT } from '../../i18n';

interface Props {
  run: LocalizationRun | undefined;
  picks?: readonly LocalizationPickRecord[] | null;
}

// Worker output uses the device pick schema. Ignore incomplete or older records.
export function kernelPicks(value: unknown): LocalizationPickRecord[] {
  const pick = value as LocalizationPickRecord | null;
  return Array.isArray(pick?.channels) && pick.channels.every(c =>
    c && Number.isInteger(c.channel) && typeof c.participating === 'boolean' && typeof c.status === 'string')
    ? [pick] : [];
}

export default function PlanarSourceNotice({ run, picks }: Props) {
  const t = useT();
  if (!run?.solved || !run.source_position) return null;
  const axis = run.search?.sensor_axis_mm;
  const target = axis !== undefined && <p className="console-alert">
    {t('overlay.sensor_bounds', { cm: axis / 10 })}{' '}
    {t(hasTargetCube(run) ? 'overlay.target_cube' : 'overlay.target_unconfirmed')}
  </p>;
  if (run.dimensionality !== 'planar_2d') return target || null;
  const ids = [1, 2, 3, 4];
  const used = ids.filter(id => run.channel_mask_used & (1 << (id - 1)));
  if (used.length < 3) return null; // Legacy records can lack the channel mask.
  const channels = used.map(id => 'G' + id).join(', ');
  const evidence = picks?.find(pick => pick.computed_at_ms === run.computed_at_ms &&
    pick.object_id === run.object_id && pick.session_id === run.session_id);
  const rejected = ids.filter(id => !used.includes(id) && (run.channel_mask_rejected & (1 << (id - 1))) &&
    evidence?.channels.some(c => c.channel === id && c.participating && c.status !== 'accepted'));
  return <><p className="console-alert" role="status">
    {rejected.length
      ? t('overlay.planar_signal', { channels, rejected: rejected.map(id => 'G' + id).join(', ') })
      : t('overlay.planar_source', { channels })}
  </p>{target}</>;
}
