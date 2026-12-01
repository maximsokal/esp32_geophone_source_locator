import { previewContinuationRegistration, type RigidTransform } from './scanContinuation';

self.addEventListener('message', (event: MessageEvent<{base: Float32Array; extension: Float32Array; seed: RigidTransform}>) => {
  const {base, extension, seed} = event.data;
  self.postMessage(previewContinuationRegistration(base, extension, seed));
});
