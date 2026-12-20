import type { DeviceWorkflowStatus, RangingPairStatus, RangingProgressStatus } from '../../domain/device';
import { nodeName } from '../../domain/layoutFeedback';
import { useLocale, useT, type I18nKey } from '../../i18n';
import { cmText, rangingPairDiagnostics, rangingPairQualityNotes, workflowNumberText } from './workflowViewModel';
import ManualDistanceForm from './ManualDistanceForm';

interface Props {
  layoutMm?: number | null;
  workflow?: DeviceWorkflowStatus | null;
  progress?: RangingProgressStatus;
  pair: RangingPairStatus;
  onSaved: (workflow: DeviceWorkflowStatus) => void;
  onRefresh: () => Promise<boolean>;
  inLayout?: boolean;
}

export default function RangingPairControls({ layoutMm, workflow, progress, pair, onSaved, onRefresh, inLayout }: Props) {
  const { locale } = useLocale();
  const t = useT();
  const diagnostics = rangingPairDiagnostics(pair);
  const notes = rangingPairQualityNotes(pair).filter(note => !inLayout || note.key !== 'workflow.ranging.weak');
  const hasCounts = Number.isFinite(pair.confidence) && pair.attempts > 0 && pair.valid_samples >= 0;
  const hasDetails = hasCounts || notes.length > 0 || diagnostics !== null;
  return <>
    {hasDetails && <details className="pair-evidence">
      <summary>{t('workflow.ranging.status')}{hasCounts && inLayout && ' · ' + pair.confidence + '/1000'}</summary>
      {hasCounts && <p>{t('workflow.distance.evidence', {
        score: pair.confidence, valid: pair.valid_samples, attempts: pair.attempts,
      })}</p>}
      {(() => {
        if (diagnostics === null) return null;
        const side = (entry: typeof diagnostics.forward): string => entry === null
          ? t('workflow.ranging.pair_diag_none')
          : t('workflow.ranging.pair_diag_side', {
            distance: cmText(entry.mm, locale, 'nearest'),
            accepted: workflowNumberText(entry.accepted, locale),
            samples: workflowNumberText(entry.samples, locale),
          });
        return (
          <>
            {diagnostics.cause !== null && (
              <p className="workflow-ranging-quality" data-pair-cause={diagnostics.cause}>
                {t('workflow.ranging.pair_cause_label')}: {t(`workflow.ranging.pair_cause.${diagnostics.cause}` as I18nKey)}
              </p>
            )}
            {(diagnostics.forward !== null || diagnostics.reverse !== null) && (
              <p className="workflow-ranging-quality workflow-ranging-diag">
                {t('workflow.ranging.pair_diag', {
                  a: nodeName(pair.node_a), b: nodeName(pair.node_b), forward: side(diagnostics.forward), reverse: side(diagnostics.reverse),
                })}
              </p>
            )}
          </>
        );
      })()}
      {notes.map((note) => (
        <p key={note.key} className="workflow-ranging-quality">
          {note.key === 'workflow.ranging.pair_disagreement'
            ? t(note.key, { value: cmText(note.value, locale, 'nearest') })
            : note.key === 'workflow.ranging.pair_failed_attempts'
              ? t(note.key, { count: workflowNumberText(note.count, locale) })
              : t(note.key)}
        </p>
      ))}
    </details>}
    {workflow?.step === 'RANGING_RESULT' && progress?.complete === true &&
      workflow.allowed_actions.some(action => action.toUpperCase() === 'SET_DISTANCE') &&
      Number.isSafeInteger(progress.started_at_ms) && Number.isSafeInteger(progress.updated_at_ms) && (
      <ManualDistanceForm compact={inLayout}
        layoutMm={layoutMm}
        pair={pair} generation={workflow.generation} startedAtMs={progress.started_at_ms!}
        updatedAtMs={progress.updated_at_ms!} onSaved={onSaved} onRefresh={onRefresh} />
    )}
  </>;
}
