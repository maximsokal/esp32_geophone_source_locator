import type { SessionSearchVolume } from '../api/deviceApi';
import { translate, type I18nKey, type I18nLocale } from '../i18n';
import { formatNumber } from '../i18n/format';

/** What the Search Volume view knows of the recording's calculation volume (Issue #50). */
export type SearchVolumeState =
  | { kind: 'waiting_session' }
  | { kind: 'loading' }
  | { kind: 'failed'; error: string }
  | { kind: 'read'; volume: SessionSearchVolume };

/** The box drawn on the scan, in the scan frame: only a volume the device built from this scan; one in the sensor frame cannot be placed on it. */
export function searchVolumeSceneBounds(state: SearchVolumeState): { min: [number, number, number]; max: [number, number, number] } | null {
  if (state.kind !== 'read' || !state.volume.available || state.volume.reference !== 'scan_envelope') return null;
  return { min: state.volume.boxMin, max: state.volume.boxMax };
}

export function searchVolumeTexts(state: SearchVolumeState, locale: I18nLocale = 'en'): string[] {
  if (state.kind === 'waiting_session') return [translate(locale, 'scan.search.waiting_session')];
  if (state.kind === 'loading') return [translate(locale, 'scan.search.loading')];
  if (state.kind === 'failed') return [translate(locale, 'scan.search.failed', { error: state.error })];
  const volume = state.volume;
  if (!volume.available) return [translate(locale, `scan.search.reason.${volume.reason}` as I18nKey)];
  const extents = { horizontal: formatNumber(locale, volume.horizontalM), below: formatNumber(locale, volume.belowM) };
  return [
    translate(locale, volume.reference === 'scan_envelope' ? 'scan.search.shown' : 'scan.search.sensor_frame', extents),
    ...(volume.planar ? [translate(locale, 'scan.search.planar')] : []),
    ...(volume.occupancyVersionMismatch ? [translate(locale, 'scan.search.occupancy_version_mismatch')] : []),
  ];
}

/** True where the operator must notice: the extended search is lost, not merely not shown yet. */
export function searchVolumeIsProblem(state: SearchVolumeState): boolean {
  if (state.kind !== 'read') return state.kind === 'failed';
  return state.volume.available
    ? state.volume.occupancyVersionMismatch === true
    : state.volume.reason === 'not_saved' || state.volume.reason === 'unreadable';
}
