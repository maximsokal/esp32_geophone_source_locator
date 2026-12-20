import { lazy, Suspense, useState } from 'react';
import { useT } from '../../i18n';
import { nodeName } from '../../domain/layoutFeedback';
import type { Props } from './DistanceFields';

const DistanceFields = lazy(() => import('./DistanceFields'));

export default function ManualDistanceForm({ compact, ...props }: Omit<Props, 'close'> & { compact?: boolean }) {
  const [open, setOpen] = useState(false);
  const t = useT();
  const label = t('workflow.ranging.pair_distance', { a: nodeName(props.pair.node_a), b: nodeName(props.pair.node_b) });
  if (!open) return <button type="button" className="secondary" onClick={() => setOpen(true)}
    aria-label={t('workflow.distance.edit') + ': ' + label}>{t(compact ? 'workflow.distance.inline' : 'workflow.distance.edit')}</button>;
  return <Suspense fallback={null}><DistanceFields {...props} close={() => setOpen(false)} /></Suspense>;
}
