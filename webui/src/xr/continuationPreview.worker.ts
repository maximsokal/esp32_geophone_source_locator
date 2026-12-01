import { previewContinuationRegistration, type RigidTransform } from './scanContinuation';

export type ContinuationPreviewMessage = { type: 'ready' } | ({
  type: 'result'; snapshotDeliveryMs: number; workMs: number; finishedAt: number;
} & ReturnType<typeof previewContinuationRegistration>);

self.addEventListener('message', (event: MessageEvent<{
  base: Float32Array; extension: Float32Array; seed: RigidTransform; sentAt: number;
}>) => {
  const {base, extension, seed, sentAt} = event.data;
  const started = performance.now();
  const preview = previewContinuationRegistration(base, extension, seed);
  const finished = performance.now();
  self.postMessage({
    type: 'result', ...preview, snapshotDeliveryMs: Math.max(0, performance.timeOrigin + started - sentAt),
    workMs: finished - started, finishedAt: performance.timeOrigin + finished,
  } satisfies ContinuationPreviewMessage);
});
self.postMessage({ type: 'ready' } satisfies ContinuationPreviewMessage);
