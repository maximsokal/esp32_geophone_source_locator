import { expect, type Page } from '@playwright/test';
import type { RangingPairStatus, WorkflowStep } from '../../../src/domain/device';
import { catalog } from './device';
import type { DeviceApi } from './api';
import { openSection, type Locale, type Section } from '../helpers/layout';
import { installSavedScan, openSavedSessionScan } from './saved-scan';
import actions from '../../fixtures/max460_workflow_allowed_actions.json' with { type: 'json' };

export const workflowActions: Record<WorkflowStep, string[]> = {
  IDLE: [], OBJECT: ['START_MEASUREMENT', 'BACK'], SENSOR_CHECK: ['GO_CALIBRATION', 'BACK'],
  CALIB_PREP: ['SENSORS_PLACED', 'BACK'], CALIBRATING: ['BACK'], CALIB_RESULT: ['RETRY', 'BACK'],
  GEOMETRY_CHOICE: ['REQUEST_GPS', 'SCAN_SKIP', 'BACK'],
  SCAN_REVIEW: ['CONFIRM_LAYOUT', 'SCAN_START', 'SCAN_SKIP', 'BACK'],
  PLACEMENT: actions.PLACEMENT, GPS_CHOICE: actions.GPS_CHOICE, GPS_PENDING: actions.GPS_PENDING,
  LAYOUT_READY: actions.LAYOUT_READY, RANGING: ['BACK'], RANGING_RESULT: ['RETRY', 'BACK'],
  SCAN_CHOICE: actions.SCAN_CHOICE, SCANNING: actions.SCANNING,
  RECORD_READY: ['START_RECORDING', 'MOVE_SENSORS', 'BACK'], RECORDING: ['STOP_RECORDING'],
  STOPPED: ['DELETE_RECORDING', 'RECORD_AGAIN', 'MOVE_SENSORS', 'BACK'], CALCULATING: ['BACK'], RESULT: ['MOVE_SENSORS', 'BACK'],
};

export interface VisualState {
  id: string;
  locale: Locale;
  tier: 'critical' | 'extended';
  section: Section;
  width: number;
  height: number;
  step?: WorkflowStep;
  variant?: 'loading' | 'empty' | 'warning' | 'error' | 'disconnected' | 'confirmation' | 'long' | 'wifi-pending' | 'wifi-off' | 'wifi-back' | 'scan-refinement' | 'pair-failed' | 'partial-usable' | 'channel-health' | 'live-pairs' | 'retry-pairs';
}

export const visualStates: VisualState[] = [];
for (const locale of ['en', 'uk'] as const) {
  const add = (name: string, section: Section, variant?: VisualState['variant'], width = 393,
    height = 852, tier: VisualState['tier'] = 'critical', step?: WorkflowStep) => {
    visualStates.push({ id: `${locale}-${name}-${width}x${height}`, locale, section, variant, width, height, tier, step });
  };
  for (const section of ['home', 'objects', 'sensors', 'scanner'] as const) add(section, section);
  for (const step of Object.keys(workflowActions) as WorkflowStep[]) {
    add(`workflow-${step.toLowerCase().replaceAll('_', '-')}`, 'workflow', step === 'RANGING' ? 'live-pairs' : undefined, 393, 852, 'critical', step);
  }
  add('home-loading', 'home', 'loading');
  add('objects-empty', 'objects', 'empty');
  add('sensors-warning', 'sensors', 'warning');
  add('home-error', 'home', 'error');
  add('sensors-disconnected', 'sensors', 'disconnected');
  add('workflow-confirmation', 'workflow', 'confirmation', 393, 852, 'critical', 'STOPPED');
  /* The Wi-Fi radio goes off while the nodes range and comes back by itself: what the page says at each moment. */
  add('workflow-ranging-wifi-pending', 'workflow', 'wifi-pending', 393, 852, 'critical', 'RANGING');
  add('workflow-ranging-wifi-off', 'workflow', 'wifi-off', 393, 852, 'critical', 'RANGING');
  add('workflow-ranging-retry', 'workflow', 'retry-pairs', 393, 852, 'critical', 'RANGING');
  add('workflow-ranging-result-wifi-back', 'workflow', 'wifi-back', 393, 852, 'critical', 'RANGING_RESULT');
  /* A cycle where five pairs are valid and one failed: the numbers of both directions and the cause are shown (bench 2026-11-03). */
  add('workflow-ranging-result-pair-failed', 'workflow', 'pair-failed', 393, 852, 'critical', 'RANGING_RESULT');
  /* A failed calculation names the channels that were not independent sensors (board log 2026-11-15 20:26). */
  add('workflow-result-channel-health', 'workflow', 'channel-health', 393, 852, 'critical', 'RESULT');
  /* The scan information screen after the devices were scanned (the WebGL canvas is hidden: canvas pixels are separate coverage). */
  add('scan-distance-refinement', 'objects', 'scan-refinement', 393, 852, 'critical');
  add('objects-long', 'objects', 'long');
  add('objects-long', 'objects', 'long', 320, 568);
  add('sensors-disconnected', 'sensors', 'disconnected', 320, 568);
  add('scanner', 'scanner', undefined, 320, 568);
  for (const [width, height] of [[360, 800], [412, 915], [430, 932], [844, 390], [768, 1024]]) {
    add('home', 'home', undefined, width, height, 'extended');
    add('sensors-warning', 'sensors', 'warning', width, height, 'extended');
  }
}

function liveRanging(retry: boolean) {
  // Two directions per pair. A retry schedules only the three unresolved MAIN links.
  const distances = [3732, 0, 5105, 0, 2181, 2335, 3694, 315, 3763, 2846];
  const pairs: RangingPairStatus[] = [];
  const direction_ids: number[] = [];
  for (let a = 0; a < 4; ++a) {
    for (let b = a + 1; b <= 4; ++b) {
      const retained = retry && (a !== 0 || b === 1);
      if (!retained) direction_ids.push(a * 256 + b, b * 256 + a);
      const finished = retained || (!retry && a === 0 && b <= 3);
      const failed = finished && !distances[pairs.length];
      const valid = finished && !failed;
      pairs.push({
        node_a: a, node_b: b, state: failed ? 'directions_disagree' : valid ? 'valid' : 'pending',
        distance_mm: valid ? distances[pairs.length] : 0, spread_mm: valid ? 90 : 0,
        confidence: valid ? (a === 0 ? 400 : 900) : 0,
        valid_samples: failed ? 13 : valid ? 18 : 0, attempts: finished ? 18 : 0,
        single_direction: false, direction_disagreement_mm: failed ? 1780 : 0,
        ...(failed ? { cause: 'directions_disagree', diag_ab_mm: 4365, diag_ba_mm: 6145,
          diag_ab_samples: 9, diag_ba_samples: 4, diag_ab_accepted: 9, diag_ba_accepted: 4 } : {}),
      });
    }
  }
  const done = retry ? 1 : 7;
  return { pairs, pairs_done: done, pairs_total: direction_ids.length, direction_ids,
    direction_done: (1 << done) - 1, direction_live: 1 << done, direction_lost: 0, direction_attempted: 0 };
}

export async function prepareVisualState(page: Page, api: DeviceApi, state: VisualState) {
  const t = catalog[state.locale];
  if (state.section === 'scanner') api.status.workflow!.has_scan = true;
  if (state.step) Object.assign(api.status.workflow!, { step: state.step, allowed_actions: workflowActions[state.step] });
  // Record-ready: the source is stopped (the live signals are closed), so the sample rate can be chosen.
  if (state.step === 'RECORD_READY') Object.assign(api.status.acquisition, { running: false, requested_running: false, sample_rate_hz: 0 });
  // Native indeterminate progress animates outside CSS animations; visual normal states use known API progress.
  if (state.step === 'CALCULATING') api.status.workflow!.progress = 37;
  if ((state.step === 'RANGING' || state.step === 'RANGING_RESULT') && state.variant !== 'partial-usable') {
    const complete = state.step === 'RANGING_RESULT';
    Object.assign(api.status.ranging!.progress!, { active: !complete, complete, success: complete, pairs_done: complete ? 3 : 1, pairs_total: 3 });
  }
  if (state.variant === 'live-pairs' || state.variant === 'retry-pairs') {
    Object.assign(api.status.ranging!.progress!, liveRanging(state.variant === 'retry-pairs'));
  }
  if (state.variant === 'wifi-pending' || state.variant === 'wifi-off' || state.variant === 'wifi-back') {
    api.status.ranging!.radio = state.variant === 'wifi-pending' ? 'pending' : state.variant === 'wifi-off' ? 'off' : 'resuming';
  }
  if (state.step === 'RANGING_RESULT' && state.variant !== 'partial-usable') {
    const pair = (a: number, b: number, distance: number, ab: number, ba: number, samples: [number, number], accepted: [number, number],
      failed = false) => ({ node_a: a, node_b: b, state: failed ? 'retry_exhausted' : 'valid', distance_mm: distance, spread_mm: 40,
      confidence: failed ? 0 : 900, valid_samples: failed ? 0 : 18, attempts: failed ? 13 : 18, single_direction: false,
      direction_disagreement_mm: 0, cause: failed ? 'low_confidence' : 'none', diag_ab_mm: ab, diag_ba_mm: ba, diag_ab_samples: samples[0],
      diag_ba_samples: samples[1], diag_ab_accepted: accepted[0], diag_ba_accepted: accepted[1] });
    if (state.variant !== 'pair-failed') {
      Object.assign(api.status.ranging!.progress!, { partial: false, pairs: [
        pair(0, 1, 3000, 3000, 3000, [9,9], [9,9]), pair(0, 2, 4000, 4000, 4000, [9,9], [9,9]),
        pair(1, 2, 5000, 5000, 5000, [9,9], [9,9]),
      ] });
    } else Object.assign(api.status.ranging!.progress!, { complete: true, success: false, partial: true, pairs_done: 3, pairs_total: 3,
      failure_reason: 'pair_failed:0-4',
      pairs: [pair(0, 1, 4977, 4977, 4977, [6, 9], [6, 9]), pair(0, 4, 0, 8845, 6421, [3, 10], [1, 9], true), pair(3, 4, 4099, 4099, 4099, [9, 9], [9, 9])] });
  }
  if (state.variant === 'partial-usable') {
    const points = [[0, 0], [3000, 0], [0, 3000], [3000, 3000], [1500, 1000]];
    const pairs = points.flatMap((a, i) => points.slice(i + 1).map((b, offset) => {
      const j = i + offset + 1;
      const failed = i === 3 && j === 4;
      return { node_a: i, node_b: j, state: failed ? 'retry_exhausted' : 'valid',
        distance_mm: failed ? 0 : Math.round(Math.hypot(a[0] - b[0], a[1] - b[1])),
        spread_mm: 20, confidence: failed ? 0 : 900, valid_samples: failed ? 0 : 18,
        attempts: 18, single_direction: false, direction_disagreement_mm: 0 };
    }));
    Object.assign(api.status.ranging!.progress!, { complete: true, success: true, partial: true,
      pairs_done: 20, pairs_total: 20, failure_reason: '', pairs,
      geometry: { nodes: points.map((p, node_id) => ({ node_id, solved: true, x_mm: p[0], y_mm: p[1],
        z_mm: 0, node_residual_mm: 1, uncertainty_mm: 50 })), residual_mm: 1, max_residual_mm: 1 } });
    api.status.workflow!.allowed_actions = ['CONFIRM', 'SET_DISTANCE', 'BACK'];
  }
  if (state.variant === 'scan-refinement') {
    installSavedScan(api, true);
    await page.setViewportSize({ width: state.width, height: state.height });
    await page.goto('/');
    await expect(page.locator('.device-dot')).toHaveClass(/online/);
    await expect(page.locator('.locale-picker select')).toHaveAttribute('aria-busy', 'false');
    await openSavedSessionScan(page, state.locale);
    const card = page.locator('.scan-refinement');
    await expect(card).toHaveAttribute('data-refinement-status', 'ok', { timeout: 30_000 });
    await expect(card.getByText(t['scan.refine.title'], { exact: true })).toBeVisible();
    await page.addStyleTag({ content: '.scan-webgl-canvas { visibility: hidden !important; }' });
    await page.evaluate(() => document.fonts.ready);
    await page.evaluate(() => window.scrollTo(0, 0));
    return;
  }
  if (state.variant === 'loading') api.holdStatus();
  if (state.variant === 'channel-health') {
    Object.assign(api.status.workflow!, {
      calculation_class: 'record_again',
      channel_health: { flat_channels: [1, 4], identical_pairs: [{ a: 2, b: 3 }] },
    });
  }
  if (state.variant === 'error') api.statusFailure = 'http';
  if (state.variant === 'empty') {
    Object.assign(api.status.object_store!, { objects: [], active_id: null });
    Object.assign(api.status.workflow!, { step: 'IDLE', allowed_actions: [], object_id: null, session_id: null });
  }
  if (state.variant === 'long') {
    api.status.object_store!.objects[0].name = state.locale === 'en' ? 'LongQuarryNameWithoutBreaks123456' : 'ДовгаНазваОбєктаБезПробілів123456';
  }
  if (state.variant === 'warning') {
    Object.assign(api.status.power.channels![0], { stale: true, age_ms: 999999999 });
    api.status.pods[0].state = 'WARNING';
  }
  if (state.variant === 'disconnected') {
    api.status.pods = [];
    api.status.system.ready_pods = 0;
    Object.assign(api.status.workflow!, { assigned_remotes: 0, sensor_sufficiency: 'INSUFFICIENT' });
  }
  await page.setViewportSize({ width: state.width, height: state.height });
  await page.goto('/');
  if (state.step === 'SCANNING') {
    await page.getByRole('heading', { name: t['scan.search_volume_title'], exact: true }).waitFor();
  } else {
    if (state.variant === 'error') {
      await expect(page.getByRole('alert')).toContainText('503');
    } else if (state.variant === 'loading') {
      await expect(page.locator('.device-dot')).toHaveText(t['console.api_connecting']);
    } else {
      await expect(page.locator('.device-dot')).toHaveClass(/online/);
      await expect(page.locator('.brand-button small')).toHaveText(api.status.object_store?.objects[0]?.name ?? 'ESP32-S3');
    }
    await expect(page.locator('.locale-picker select')).toHaveAttribute('aria-busy', 'false');
    await openSection(page, state.section, state.locale);
  }
  if (state.variant === 'confirmation') {
    await page.getByRole('button', { name: t['workflow.action.delete_recording'], exact: true }).click();
    await page.getByText(t['workflow.delete_confirm.prompt'], { exact: true }).waitFor();
  }
  await page.evaluate(() => document.fonts.ready);
  if (state.step === 'RANGING_RESULT') {
    const total = state.variant === 'partial-usable' ? 10 : 3;
    const valid = state.variant === 'partial-usable' ? 9 : state.variant === 'pair-failed' ? 2 : 3;
    const name = t['workflow.ranging.pairs_valid'].replace('{valid}', String(valid)).replace('{total}', String(total));
    await expect(page.getByRole('progressbar', { name })).toHaveAttribute('value', String(valid / total * 100));
    await expect(page.getByText(name, { exact: false }).first()).toBeVisible();
  } else if (state.variant === 'live-pairs' || state.variant === 'retry-pairs') {
    const panel = page.locator('.workflow-ranging');
    await expect(panel.getByRole('progressbar', { name: t['workflow.ranging.directions'] }))
      .toHaveAttribute('value', String((state.variant === 'retry-pairs' ? 1 / 6 : 7 / 20) * 100));
    await expect(panel).not.toContainText(t['workflow.ranging.pair_unavailable']);
    const rows = panel.getByRole('table').locator('tbody tr');
    await expect(rows).toHaveCount(10);
    await expect(panel.locator('tr[data-pair-state="queued"]')).toHaveCount(state.variant === 'retry-pairs' ? 2 : 6);
    await expect(rows.filter({ hasText: 'MAIN–G1' })).toContainText('400');
    if (state.variant === 'retry-pairs') {
      await expect(rows.filter({ hasText: 'G3–G4' })).toContainText('900');
      await expect(rows.filter({ hasText: 'MAIN–G2' })).toContainText('G2 → MAIN');
    } else {
      const failed = rows.filter({ hasText: 'MAIN–G2' });
      await expect(failed).toContainText(t['workflow.ranging.pair_cause.directions_disagree']);
      await expect(failed).toContainText('437');
      await expect(failed).toContainText('615');
    }
    expect(await panel.evaluate(el => el.scrollWidth <= el.clientWidth + 1)).toBe(true);
  } else if (state.step === 'RANGING') {
    await expect(page.getByText(/1 \/ 3 \(33\s?%\)/)).toBeVisible();
    await expect(page.getByRole('progressbar', { name: t['workflow.ranging.pairs'] })).toHaveAttribute('value', String(1 / 3 * 100));
  }
  if (state.variant === 'wifi-pending' || state.variant === 'wifi-off' || state.variant === 'wifi-back') {
    const key = state.variant === 'wifi-pending' ? 'workflow.ranging.wifi_pending' : state.variant === 'wifi-off' ? 'workflow.ranging.wifi_off' : 'workflow.ranging.wifi_back';
    await expect(page.locator('.workflow-ranging-wifi')).toHaveText(t[key]);
  }
  await expect(page.getByText(t['workflow.result.loading'], { exact: true })).toHaveCount(0);
  // Force a fresh paint at the original viewport size. Chromium otherwise
  // reuses partially rasterized tiles for rounded borders after navigation.
  if (state.section === 'objects' || (state.section === 'workflow' && state.step !== 'SCANNING')) {
    await page.evaluate(async () => {
      const root = document.documentElement;
      const previous = root.style.visibility;
      try {
        root.style.visibility = 'hidden';
        await new Promise<void>(resolve => requestAnimationFrame(() => requestAnimationFrame(() => resolve())));
      } finally {
        root.style.visibility = previous;
      }
    });
    await expect(page.getByRole('navigation')).toBeVisible();
  }
  await page.evaluate(() => window.scrollTo(0, 0));
  await waitForPaint(page);
}

async function waitForPaint(page: Page) {
  await page.evaluate(() => new Promise<void>(resolve =>
    requestAnimationFrame(() => requestAnimationFrame(() => resolve()))));
}
