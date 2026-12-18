import type { ComponentProps } from 'react';
import type { DeviceStatus } from '../../domain/device';
import GeometryEditor from './GeometryEditor';
import RangingHistory from './RangingHistory';

type Props = Pick<ComponentProps<typeof GeometryEditor>, 'onPairs' | 'onSaved' | 'onRefresh'> &
  { status: DeviceStatus; stale?: boolean };

export default function GeometrySection({ status, stale, ...controls }: Props) {
  const workflow = status.workflow;
  if (!workflow) return null;
  const result = workflow.step === 'RANGING_RESULT';
  return <>
    {!stale && (result || workflow.step === 'LAYOUT_READY') && <RangingHistory status={status} />}
    {workflow.layout && workflow.allowed_actions.includes('CONFIRM_LAYOUT') &&
      <GeometryEditor {...controls} workflow={workflow} progress={result ? status.ranging?.progress : undefined} />}
  </>;
}
