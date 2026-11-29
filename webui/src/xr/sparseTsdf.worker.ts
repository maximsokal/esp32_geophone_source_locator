/// <reference lib="webworker" />

import { MeshoptSimplifier } from 'meshoptimizer/simplifier';

import { buildDirectionalTsdfMesh } from './directionalTsdf';
import { buildFinalSurfaceNetsMesh } from './finalSurfaceNets';
import { buildDisplayMesh, type DisplayEvidence } from './meshDisplayCleanup';
import type { ReconstructionMethod, SparseTsdfInput, SparseTsdfMesh } from './sparseTsdf';

interface ReconstructMessage {
  type: 'reconstruct';
  requestId: number;
  positions: Float32Array;
  normals: Float32Array;
  confidence: Float32Array;
  voxelSizeMeters: number;
  freeSpacePositions?: Float32Array;
  freeSpaceVoxelSizeMeters?: number;
  maxInputPoints?: number;
  maxTriangles?: number;
  method?: ReconstructionMethod;
}

/** The drawn copy of a finished mesh, whichever workers reconstructed it. It takes a few hundred milliseconds even on a desktop. */
interface DisplayMessage {
  type: 'display';
  requestId: number;
  trianglePositions: Float32Array;
  voxelSizeMeters: number;
  evidence: DisplayEvidence;
}

interface ResetMessage { type: 'reset'; epoch: number; }
type WorkerMessage = ReconstructMessage | DisplayMessage | ResetMessage;

let epoch = 0;

self.addEventListener('message', (event: MessageEvent<WorkerMessage>) => {
  const message = event.data;
  if (message.type === 'reset') {
    epoch = message.epoch;
    return;
  }

  const requestEpoch = epoch;
  if (message.type === 'display') {
    const started = performance.now();
    /* the simplifier is imported statically: this worker is one inline script, with no chunk of its own to fetch */
    buildDisplayMesh(message.trianglePositions, message.voxelSizeMeters, message.evidence, async () => ({ MeshoptSimplifier })).then((copy) => {
      if (requestEpoch !== epoch) return;
      const display = { ...copy, buildMs: performance.now() - started };
      self.postMessage({ type: 'display-result', requestId: message.requestId, epoch: requestEpoch, display }, [display.trianglePositions.buffer]);
    }).catch((error: unknown) => {
      if (requestEpoch !== epoch) return;
      self.postMessage({ type: 'display-error', requestId: message.requestId, epoch: requestEpoch, error: error instanceof Error ? error.message : String(error) });
    });
    return;
  }
  const input: SparseTsdfInput = {
    positions: message.positions,
    normals: message.normals,
    confidence: message.confidence,
    voxelSizeMeters: message.voxelSizeMeters,
    freeSpacePositions: message.freeSpacePositions,
    freeSpaceVoxelSizeMeters: message.freeSpaceVoxelSizeMeters,
    maxInputPoints: message.maxInputPoints,
    maxTriangles: message.maxTriangles,
  };
  const send = (result: SparseTsdfMesh): void => {
    if (requestEpoch !== epoch) return;
    self.postMessage({ type: 'result', requestId: message.requestId, epoch: requestEpoch, result }, [result.trianglePositions.buffer]);
  };
  if (message.method === 'surface-nets') {
    /* the low-poly mesh waits for the simplifier (WebAssembly), so its failure has to be answered too */
    buildFinalSurfaceNetsMesh(input, async () => ({ MeshoptSimplifier })).then(send).catch((error: unknown) => {
      if (requestEpoch !== epoch) return;
      self.postMessage({ type: 'error', requestId: message.requestId, epoch: requestEpoch, error: error instanceof Error ? error.message : String(error) });
    });
    return;
  }
  send(buildDirectionalTsdfMesh(input));
});

export {};
