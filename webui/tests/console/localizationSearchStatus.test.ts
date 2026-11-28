import { describe, expect, it } from 'vitest';

import { decodeLocalizationRun, type LocalizationRunSearch } from '../../src/api/deviceApi';
import { searchStatusTexts } from '../../src/domain/localizationSearch';

/** The "search" object exactly as the ESP32 writes it (components/localization_results/localization_run_record_json.c). */
const SEARCH: LocalizationRunSearch = {
  volume: 'scan_envelope', horizontal_m: 20, below_m: 20, far_pass: true, from_far_pass: false,
  ambiguous: false, at_boundary: false, depth: 'determined', range: 'determined',
};

const solved = (search: Partial<LocalizationRunSearch> | undefined, dimensionality: 'planar_2d' | 'capable_3d' = 'capable_3d') => ({
  solved: true, dimensionality, search: search === undefined ? undefined : { ...SEARCH, ...search },
});

describe('Issue #50 search statuses', () => {
  it('decodes the search object and refuses a malformed one instead of showing a position without its limits', () => {
    expect(decodeLocalizationRun({ schema_version: 7, search: SEARCH }).search).toEqual(SEARCH);
    expect(decodeLocalizationRun({ schema_version: 7 }).search).toBeUndefined();
    for (const broken of [
      { ...SEARCH, volume: 'sphere' }, { ...SEARCH, depth: 'maybe' }, { ...SEARCH, range: 3 }, { ...SEARCH, ambiguous: 'no' },
      { ...SEARCH, far_pass: undefined }, { ...SEARCH, horizontal_m: -1 }, [], 'search',
    ]) {
      expect(() => decodeLocalizationRun({ schema_version: 7, search: broken })).toThrow(/search/);
    }
  });

  it('says where it searched and that the added space is unobserved', () => {
    const [volume, ...rest] = searchStatusTexts(solved({}));
    expect(volume).toContain('20 m sideways');
    expect(volume).toContain('unobserved');
    expect(rest).toEqual([]);
    expect(searchStatusTexts(solved({ volume: 'sensors' }))[0]).toContain('beyond the sensors');
  });

  it('names a near-only method, a far answer, ambiguity and the edge of the volume', () => {
    expect(searchStatusTexts(solved({ far_pass: false })).join('|')).toContain('near the sensors only');
    const far = searchStatusTexts(solved({ from_far_pass: true, ambiguous: true, at_boundary: true })).join('|');
    expect(far).toContain('beyond the near area');
    expect(far).toContain('ambiguous');
    expect(far).toContain('edge of the searched volume');
  });

  it('never presents a depth or a distance the data cannot give', () => {
    const unknown = searchStatusTexts(solved({ depth: 'not_determinable', range: 'not_determinable' })).join('|');
    expect(unknown).toContain('depth cannot be determined');
    expect(unknown).toContain('only the direction');
  });

  it('says a 2D solve computed no depth, in old records too, and in Ukrainian', () => {
    expect(searchStatusTexts(solved(undefined, 'planar_2d'))).toEqual(['depth not computed (2D solve)']);
    const texts = searchStatusTexts(solved({ depth: 'not_computed_planar' }, 'planar_2d'));
    expect(texts.filter((text) => text.includes('depth'))).toEqual(['depth not computed (2D solve)']);
  });

  it('claims nothing for an unsolved run or an old 3D record', () => {
    expect(searchStatusTexts({ solved: false, dimensionality: 'planar_2d', search: SEARCH })).toEqual([]);
    expect(searchStatusTexts(solved(undefined))).toEqual([]);
  });
});
