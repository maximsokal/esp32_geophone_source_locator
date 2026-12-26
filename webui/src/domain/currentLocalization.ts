import type { LocalizationPickRecord, LocalizationRun, LocalizationRunListing } from '../api/deviceApi';

export function latestAttempt(runs: readonly LocalizationRun[], picks: readonly LocalizationPickRecord[] = []) {
  let timestamp = -1;
  for (const record of [...runs, ...picks]) {
    if (Number.isSafeInteger(record.computed_at_ms)) timestamp = Math.max(timestamp, record.computed_at_ms);
  }
  return {
    runs: runs.filter((run) => timestamp >= 0 && run.computed_at_ms === timestamp),
    picks: picks.filter((pick) => timestamp >= 0 && pick.computed_at_ms === timestamp),
  };
}

export function currentAttempt(listing: LocalizationRunListing, objectId: string, sessionId: string) {
  const belongs = (item: LocalizationRun | LocalizationPickRecord) =>
    item.object_id === objectId && item.session_id === sessionId;
  const attempt = latestAttempt(listing.runs.filter(belongs), (listing.picks ?? []).filter(belongs));
  // Compare only after selecting the generation. A geometry change must
  // never reactivate an older attempt. Legacy pods may lack timestamps.
  const versions = listing.geometry.pods.filter(pod => pod.computed).map(pod => pod.computed_at_ms);
  const known = versions.filter((v): v is number => Number.isSafeInteger(v));
  if (known.length) {
    // Missing timestamps can raise the maximum, but cannot lower it.
    const latest = Math.max(...known);
    attempt.runs = attempt.runs.filter(run => known.length === versions.length
      ? run.geometry_computed_at_ms === latest : run.geometry_computed_at_ms >= latest);
  }
  return attempt;
}

export function primaryCandidate(run: LocalizationRun): boolean {
  // Same eligibility as localization_run_record_is_primary_candidate on the TFT.
  // A grid search may have zero iterations and no convergence flag.
  const search = run.search;
  if (run.method_name === 'energy_baseline' || search?.ambiguous || search?.at_boundary ||
      search?.depth === 'not_determinable' || search?.range === 'not_determinable' ||
      run.terminal_status === 'iteration_limit' || run.terminal_status === 'time_budget_hit' ||
      run.terminal_status === 'time_budget_skipped' ||
      ((run.iterations ?? 0) !== 0 && run.converged !== true)) return false;
  const confidence = run.confidence_score === undefined ? 0 : run.confidence_score;
  return run.solved && run.velocity_status !== 'inconsistent' && !run.uncertainty_too_high &&
    run.dimensionality !== 'insufficient' && Number.isFinite(confidence) &&
    confidence >= 0 && confidence <= 1 && run.source_position != null &&
    [run.source_position.x_m, run.source_position.y_m, run.source_position.z_m].every(Number.isFinite);
}

export function hasTargetCube(run: LocalizationRun): boolean {
  const s = run.search;
  return primaryCandidate(run) && run.kind === 'joint_fusion' && run.dimensionality === 'capable_3d' &&
    run.channel_mask_used === 15 && !run.uncertainty_too_high && s?.within_2m3 === true &&
    (s.sensor_axis_mm === 150 || s.sensor_axis_mm === 500) && s.volume !== 'none' &&
    s.depth === 'determined' && s.range === 'determined' && !s.ambiguous && !s.at_boundary;
}

export function compareQuality(a: LocalizationRun, b: LocalizationRun): number {
  return Number(b.kind === 'joint_fusion') - Number(a.kind === 'joint_fusion') ||
    (b.confidence_score ?? 0) - (a.confidence_score ?? 0) ||
    (a.method_name < b.method_name ? -1 : a.method_name > b.method_name ? 1 : 0);
}

export function primaryResult(runs: readonly LocalizationRun[]) {
  return latestAttempt(runs).runs.filter(primaryCandidate).sort(compareQuality)[0];
}
