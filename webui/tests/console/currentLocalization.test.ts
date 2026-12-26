import { describe, expect, it } from 'vitest';
import type { LocalizationRun } from '../../src/api/deviceApi';
import { hasTargetCube, primaryCandidate, primaryResult } from '../../src/domain/currentLocalization';

const run = {
  schema_version: 7, computed_at_ms: 10, method_name: 'semblance', kind: 'individual_method',
  solved: true, dimensionality: 'capable_3d', terminal_status: 'none', iterations: 0, converged: false,
  confidence_score: 0.99, channel_mask_used: 15, source_position: { x_m: 8.586, y_m: 4.996, z_m: -0.384 },
  search: { volume: 'sensors', ambiguous: false, at_boundary: false, depth: 'determined', range: 'determined' },
} as LocalizationRun;

describe('primary eligibility shared with TFT', () => {
  it('rejects the wrong-speed bench estimate and never falls back to a previous attempt', () => {
    const wrong: LocalizationRun = { ...run, dimensionality: 'planar_2d',
      search: { ...run.search!, ambiguous: true, depth: 'not_computed_planar', range: 'not_determinable' } };
    expect(primaryResult([{...run, computed_at_ms: 9}, wrong])).toBeUndefined();
    const planar: LocalizationRun = { ...run, dimensionality: 'planar_2d', confidence_score: 0.5,
      search: { ...run.search!, depth: 'not_computed_planar' } };
    expect(primaryResult([wrong, planar])).toBe(planar);
  });

  it('keeps diagnostic-only, interrupted and unresolved estimates out of automatic selection', () => {
    const bad: Partial<LocalizationRun>[] = [
      { method_name: 'energy_baseline' }, { iterations: 3, converged: false },
      { terminal_status: 'iteration_limit' }, { terminal_status: 'time_budget_hit' },
      { terminal_status: 'time_budget_skipped' }, { velocity_status: 'inconsistent' },
      { search: {...run.search!, ambiguous: true} }, { search: {...run.search!, at_boundary: true} },
      { search: {...run.search!, depth: 'not_determinable'} }, { search: {...run.search!, range: 'not_determinable'} },
      { confidence_score: Number.NaN }, { uncertainty_too_high: true },
    ];
    for (const patch of bad) expect(primaryCandidate({...run, ...patch}), JSON.stringify(patch)).toBe(false);
    expect(primaryCandidate(run)).toBe(true);
    expect(primaryCandidate({...run, iterations: 2, converged: true})).toBe(true);
    expect(primaryCandidate({...run, search: undefined})).toBe(true);
    const joint: LocalizationRun = { ...run, kind: 'joint_fusion', method_name: 'joint_fusion',
      search: {...run.search!, within_2m3: true, sensor_axis_mm: 500} };
    expect(hasTargetCube(joint)).toBe(true);
    expect(hasTargetCube({...joint, terminal_status: 'iteration_limit'})).toBe(false);
  });
});
