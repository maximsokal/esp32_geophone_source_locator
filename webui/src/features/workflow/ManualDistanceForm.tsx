import { lazy, Suspense, useState } from 'react';
import { useT } from '../../i18n';
import type { Props } from './DistanceFields';

const DistanceFields = lazy(() => import('./DistanceFields'));

export default function ManualDistanceForm(props: Omit<Props, 'close'>) {
  const [open, setOpen] = useState(false);
  const t = useT();
  const label = t('workflow.ranging.pair_distance', { a: props.pair.node_a, b: props.pair.node_b });
  if (!open) return <button type="button" className="secondary" onClick={() => setOpen(true)}
    aria-label={t('workflow.distance.edit') + ': ' + label}>{t('workflow.distance.edit')}</button>;
  return <Suspense fallback={null}><DistanceFields {...props} close={() => setOpen(false)} /></Suspense>;
}
