import PlanarSourceNotice, { kernelPicks } from '../objects/PlanarSourceNotice';
import type { LocalizationRun } from '../../api/deviceApi';
import { primaryCandidate, compareQuality } from '../../domain/currentLocalization';
import { notifyLocalizationChanged } from '../../domain/localizationUpdate';
import { useState } from 'react';
import { useLocale, useT, type I18nKey } from '../../i18n';
import { formatNumber } from '../../i18n/format';
import type { KernelRunner, PhoneCalculationOutcome, PhoneCalculationStage } from '../../wasm/phoneCalculation';
import { channelHealthLabels } from './workflowViewModel';

/**
 * "Calculate on this phone": the recording is downloaded, the firmware's own calculation runs here (WebAssembly) and only
 * the result goes back to the ESP32, which stays free for recording. Offered on the phone only; the device's own screen
 * has no such choice.
 */
const STAGE_KEYS: Record<PhoneCalculationStage, I18nKey> = {
  meta: 'workflow.phone.stage.meta',
  settings: 'workflow.phone.stage.settings',
  download: 'workflow.phone.stage.download',
  calculate: 'workflow.phone.stage.calculate',
  upload: 'workflow.phone.stage.upload',
};

type State =
  | { kind: 'idle' }
  | { kind: 'running'; stage: PhoneCalculationStage; progress: number | null }
  | { kind: 'done'; outcome: PhoneCalculationOutcome }
  | { kind: 'failed'; stage: PhoneCalculationStage; message: string };

interface Props {
  objectId: string | null;
  sessionId: string | null;
  /** The object's calculation settings are valid: until then the calculation cannot start, here or on the device. */
  settingsReady?: boolean;
  backup?: boolean;
  onUploaded?: () => void;
  onRunningChange?: (running: boolean) => void;
  /** The worker in the page; tests hand in their own. */
  loadRunner?: () => Promise<KernelRunner>;
}

async function defaultRunner(): Promise<KernelRunner> {
  return (await import('../../wasm/kernelClient')).runKernelInWorker;
}

export default function PhoneCalculation({ objectId, sessionId, settingsReady = true, backup = false, onRunningChange, onUploaded, loadRunner = defaultRunner }: Props) {
  const t = useT();
  const { locale } = useLocale();
  const [state, setState] = useState<State>({ kind: 'idle' });
  const ready = objectId !== null && sessionId !== null && settingsReady && state.kind !== 'running';

  async function start() {
    if (!ready || objectId === null || sessionId === null) return;
    onRunningChange?.(true);
    setState({ kind: 'running', stage: 'meta', progress: null });
    try {
      const runner = await loadRunner();
      const { calculateOnPhone } = await import('../../wasm/phoneCalculation');
      const outcome = await calculateOnPhone(objectId, sessionId, runner, {
        onStage: (stage) => setState({ kind: 'running', stage, progress: null }),
        onDownloadProgress: (received, total) => setState({ kind: 'running', stage: 'download', progress: total > 0 ? received / total : null }),
      });
      setState({ kind: 'done', outcome });
      notifyLocalizationChanged(objectId, sessionId);
      onUploaded?.();
    } catch (reason) {
      const stage = reason instanceof Error && 'stage' in reason && typeof reason.stage === 'string' && Object.hasOwn(STAGE_KEYS, reason.stage)
        ? reason.stage as PhoneCalculationStage : 'calculate';
      setState({ kind: 'failed', stage, message: reason instanceof Error ? reason.message : String(reason) });
    } finally {
      onRunningChange?.(false);
    }
  }

  const number = (value: number) => formatNumber(locale, value, { maximumFractionDigits: 2 });
  return (
    <section className="workflow-phone-calculation" aria-label={t(backup ? 'workflow.pb2.fallback' : 'workflow.phone.title')}>
      <h3>{t(backup ? 'workflow.pb2.fallback' : 'workflow.phone.title')}</h3>
      <p>{t(backup ? 'workflow.pb2.phone_hint' : 'workflow.phone.hint')}</p>
      <button type="button" disabled={!ready} onClick={() => { void start(); }}>{t('workflow.phone.action')}</button>
      {state.kind === 'running' && (
        <p role="status" data-testid="phone-calculation-stage">
          {t(STAGE_KEYS[state.stage])}
          {state.progress !== null && ` ${formatNumber(locale, Math.round(state.progress * 100))}%`}
        </p>
      )}
      {state.kind === 'failed' && (
        <p role="alert" data-testid="phone-calculation-failed">
          {t('workflow.phone.failed', { stage: t(STAGE_KEYS[state.stage]), message: state.message })}
        </p>
      )}
      {state.kind === 'done' && (() => {
        const runs = state.outcome.result.runs as LocalizationRun[];
        const primary = runs.filter(primaryCandidate).sort(compareQuality)[0];
        const source = primary?.source_position;
        const solved = runs.filter((run) => run.solved === true).length;
        const health = channelHealthLabels({
          flat_channels: bitsToChannels(state.outcome.result.channelHealth.flatChannelMask),
          identical_pairs: pairsFromMask(state.outcome.result.channelHealth.identicalPairMask),
        });
        return (
          <div data-testid="phone-calculation-done">
            <p role="status">{t('workflow.phone.done', { solved: formatNumber(locale, solved), total: formatNumber(locale, runs.length) })}</p>
            <p>{source === undefined
              ? t('workflow.phone.no_source')
              : primary?.dimensionality === 'planar_2d'
                ? primary.method_name + ' · ' + t('overlay.planar_xy', { x: number(source.x_m), y: number(source.y_m) })
                : t('workflow.phone.source', { x: number(source.x_m), y: number(source.y_m), z: number(source.z_m), method: primary?.method_name + ' · 3D' })}</p>
            <PlanarSourceNotice run={primary} picks={kernelPicks(state.outcome.result.picks)} />
            {health.identicalChannels && <p role="alert">{t('workflow.result.channels_identical', { channels: health.identicalChannels })}</p>}
            {health.silentChannels && <p role="alert">{t('workflow.result.channels_silent', { channels: health.silentChannels })}</p>}
          </div>
        );
      })()}
    </section>
  );
}

function bitsToChannels(mask: number): number[] {
  return [1, 2, 3, 4].filter((channel) => (mask & (1 << (channel - 1))) !== 0);
}

/** Pair numbering of localization_channel_health: 0:(1,2) 1:(1,3) 2:(1,4) 3:(2,3) 4:(2,4) 5:(3,4), channels counted from 1. */
const PAIRS: ReadonlyArray<readonly [number, number]> = [[1, 2], [1, 3], [1, 4], [2, 3], [2, 4], [3, 4]];
function pairsFromMask(mask: number): { a: number; b: number }[] {
  return PAIRS.flatMap(([a, b], index) => ((mask & (1 << index)) !== 0 ? [{ a, b }] : []));
}
