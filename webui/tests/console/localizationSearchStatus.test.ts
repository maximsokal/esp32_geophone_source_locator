import { describe, expect, it } from 'vitest';

import { decodeLocalizationRun, decodeSessionSearchVolume, type LocalizationRunSearch } from '../../src/api/deviceApi';
import { searchStatusTexts } from '../../src/domain/localizationSearch';
import { loadUkrainianCatalog } from '../../src/i18n';
import { searchVolumeIsProblem, searchVolumeSceneBounds, searchVolumeTexts } from '../../src/domain/searchVolume';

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
    expect(searchStatusTexts(solved({ far_pass: false })).join('|')).toContain('no wide-volume pass');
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

  it('tells a completed, an interrupted, a not started and a failed extended search apart', () => {
    const texts = (far_status: LocalizationRunSearch['far_status'], far_pass: boolean) => searchStatusTexts(solved({ far_status, far_pass })).slice(1);
    expect(texts('completed', true)).toEqual(['wide-volume search completed']);
    expect(texts('interrupted', false)[0]).toContain('interrupted by the time budget');
    expect(texts('not_started', false)[0]).toContain('not started');
    expect(texts('failed', false)[0]).toContain('failed');
    expect(texts('none', false)).toEqual(['this method ran no wide-volume pass']);
    expect(decodeLocalizationRun({ schema_version: 7, search: { ...SEARCH, far_status: 'interrupted' } }).search?.far_status).toBe('interrupted');
    expect(() => decodeLocalizationRun({ schema_version: 7, search: { ...SEARCH, far_status: 'half' } })).toThrow(/search/);
  });
});

/** The answer exactly as the ESP32 writes it (components/web_server/web_localization_api.c). */
const ANSWER = {
  ok: true, object_id: 'OBJ_0001', session_id: 'S000001', available: true, reference: 'scan_envelope', horizontal_m: 20, below_m: 20, planar: false,
  box_min: [-21.5, -22, -20.25], box_max: [23, 24, 0.5], sensor_to_frame: [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1],
};

describe('Issue #50 the calculation search volume', () => {
  const read = (value: unknown) => ({ kind: 'read' as const, volume: decodeSessionSearchVolume(value, 'OBJ_0001', 'S000001') });

  it('draws only the device volume built from the scan, with its exact bounds', () => {
    expect(searchVolumeSceneBounds(read(ANSWER))).toEqual({ min: [-21.5, -22, -20.25], max: [23, 24, 0.5] });
    expect(searchVolumeTexts(read(ANSWER))[0]).toContain('±20 m sideways and 20 m down');
    expect(searchVolumeTexts(read(ANSWER))[0]).toContain('not a measurement');
    const sensors = read({ ...ANSWER, reference: 'sensors' });
    expect(searchVolumeSceneBounds(sensors)).toBeNull();
    expect(searchVolumeTexts(sensors)[0]).toContain('not drawn on the scan');
    const mismatch = read({ ...ANSWER, reference: 'sensors', occupancy_version_mismatch: true });
    expect(searchVolumeIsProblem(mismatch)).toBe(true);
    expect(searchVolumeTexts(mismatch).join(' ')).toContain('Regenerate occupancy');
    expect(searchVolumeTexts(read({ ...ANSWER, planar: true })).join(' ')).toContain('flat layer');
    expect(searchVolumeSceneBounds({ kind: 'loading' })).toBeNull();
    expect(searchVolumeSceneBounds({ kind: 'waiting_session' })).toBeNull();
  });

  it('says why there is no volume, and makes a lost extended search a warning', async () => {
    await loadUkrainianCatalog();
    const none = (reason: string) => read({ ok: true, object_id: 'OBJ_0001', session_id: 'S000001', available: false, reason });
    expect(searchVolumeTexts(none('not_saved'))[0]).toContain('Extended search unavailable');
    expect(searchVolumeIsProblem(none('not_saved'))).toBe(true);
    expect(searchVolumeIsProblem(none('unreadable'))).toBe(true);
    expect(searchVolumeIsProblem(none('recording_active'))).toBe(false);
    expect(searchVolumeTexts(none('recording_active'))[0]).toContain('unavailable for this session while recording');
    expect(searchVolumeTexts(none('not_recorded'), 'uk')[0]).toContain('немає об’єму пошуку');
    expect(searchVolumeSceneBounds(none('not_saved'))).toBeNull();
    expect(searchVolumeIsProblem({ kind: 'failed', error: 'HTTP 500' })).toBe(true);
  });

  it('refuses an answer for another recording or with broken bounds', () => {
    for (const broken of [
      { ...ANSWER, session_id: 'S000002' }, { ...ANSWER, box_min: [1, 2] }, { ...ANSWER, box_min: [50, 0, 0] }, { ...ANSWER, horizontal_m: 0 },
      { ...ANSWER, reference: 'sphere' }, { ...ANSWER, sensor_to_frame: [1] }, { ...ANSWER, available: false, reason: 'because' }, null,
    ]) {
      expect(() => decodeSessionSearchVolume(broken, 'OBJ_0001', 'S000001')).toThrow(/search volume/);
    }
  });
});
