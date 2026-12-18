import { useState, type ComponentProps } from 'react';
import type { DeviceStatus } from '../../domain/device';
import GeometryEditor, { type AppliedRanging } from './GeometryEditor';
import RangingHistory from './RangingHistory';

type Props = Pick<ComponentProps<typeof GeometryEditor>, 'onPairs' | 'onSaved' | 'onRefresh'> &
  { status: DeviceStatus; stale?: boolean };

export default function GeometrySection({ status, stale, ...controls }: Props) {
  const workflow = status.workflow;
  const [applied, setApplied] = useState<AppliedRanging>();
  if (!workflow) return null;
  const result = workflow.step === 'RANGING_RESULT';
  const editable = !!workflow.layout && workflow.allowed_actions.includes('CONFIRM_LAYOUT');
  return <>
    {!stale && (result || workflow.step === 'LAYOUT_READY') && <RangingHistory status={status}
      onApply={editable && !workflow.layout!.confirmed ? pairs => setApplied({ pairs }) : undefined} />}
    {editable && <GeometryEditor {...controls} workflow={workflow} applied={applied}
      progress={result ? status.ranging?.progress : undefined} />}
  </>;
}
