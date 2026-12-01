import { previewContinuationRegistration, type RigidTransform } from './scanContinuation';

self.addEventListener('message', (event: MessageEvent<{base: Float32Array; extension: Float32Array; seed: RigidTransform}>) => {
  const {base, extension, seed} = event.data;
  const started = performance.now();
  const result = previewContinuationRegistration(base, extension, seed);
  self.postMessage({result,workMs:performance.now()-started});
});
