import type { LocalizationRun } from '../api/deviceApi';
import { translate, type I18nLocale, type I18nKey } from '../i18n';
import { formatNumber } from '../i18n/format';

/**
 * What a solved run's position can and cannot claim (Issue #50): where it was searched, whether another position fits as well, and whether the arrival
 * times can tell its depth and distance at all. A 2D solve never computed the depth, also in records written before the search statuses.
 */
export function searchStatusTexts(
  run: Pick<LocalizationRun, 'solved' | 'dimensionality' | 'search'>,
  locale: I18nLocale = 'en',
): string[] {
  if (!run.solved) return [];
  const search = run.search;
  const keys: I18nKey[] = [];
  const texts: string[] = [];
  if (search !== undefined && search.volume !== 'none') {
    texts.push(translate(locale, search.volume === 'scan_envelope' ? 'calc.search.volume_scan' : 'calc.search.volume_sensors', {
      horizontal: formatNumber(locale, search.horizontal_m),
      below: formatNumber(locale, search.below_m),
    }));
    /* the extended search says how it ended: completed, interrupted, not started and failed are told apart */
    if (search.far_status === 'not_started') keys.push('calc.search.far_not_started');
    else if (search.far_status === 'interrupted') keys.push('calc.search.far_interrupted');
    else if (search.far_status === 'failed') keys.push('calc.search.far_failed');
    else if (search.far_status === 'completed') keys.push('calc.search.far_completed');
    else if (!search.far_pass) keys.push('calc.search.near_only');
    if (search.from_far_pass) keys.push('calc.search.from_far');
  }
  if (search?.ambiguous === true) keys.push('calc.search.ambiguous');
  if (search?.at_boundary === true) keys.push('calc.search.at_boundary');
  if (run.dimensionality === 'planar_2d') keys.push('calc.search.depth_planar');
  else if (search?.depth === 'not_determinable') keys.push('calc.search.depth_undeterminable');
  if (search?.range === 'not_determinable') keys.push('calc.search.range_undeterminable');
  return [...texts, ...keys.map((key) => translate(locale, key))];
}
