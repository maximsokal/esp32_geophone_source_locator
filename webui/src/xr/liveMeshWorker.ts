import { buildLiveMesh, type LiveMeshInput, type LiveMeshResult } from './liveMeshCore';
import { LiveMeshBlockStore, isLiveMeshDelta, type LiveMeshBlockResult, type LiveMeshDelta } from './liveMeshBlocks';

/** The production input is a delta of spatial blocks; the whole-cloud input is the earlier full build, kept for the reference and for tests. */
export type LiveMeshRequestInput = LiveMeshInput | LiveMeshDelta;
export type LiveMeshAnyResult = LiveMeshResult | LiveMeshBlockResult;
export interface LiveMeshRequest { type: 'mesh'; requestId: number; input: LiveMeshRequestInput }
export type LiveMeshResponse =
  | { type: 'result'; requestId: number; result: LiveMeshAnyResult; elapsedMs: number }
  | { type: 'error'; requestId: number; message: string };

interface WorkerScope {
  onmessage: ((event: { data: LiveMeshRequest }) => void) | null;
  postMessage(message: LiveMeshResponse, transfer?: Transferable[]): void;
}
const scope = self as unknown as WorkerScope;
/** The blocks built so far: they live as long as this worker (one scan), and a delta that says `resync` empties them. */
const store = new LiveMeshBlockStore();
scope.onmessage = (event) => {
  const { requestId, input } = event.data;
  const started = performance.now();
  try {
    if (isLiveMeshDelta(input)) {
      const result = store.apply(input);
      scope.postMessage({ type: 'result', requestId, result, elapsedMs: performance.now() - started }, [result.updatedMeta.buffer, result.triangles.buffer, result.removed.buffer]);
      return;
    }
    const result = buildLiveMesh(input);
    scope.postMessage({ type: 'result', requestId, result, elapsedMs: performance.now() - started }, [result.trianglesXr.buffer]);
  } catch (error) {
    scope.postMessage({ type: 'error', requestId, message: error instanceof Error ? error.message : String(error) });
  }
};
