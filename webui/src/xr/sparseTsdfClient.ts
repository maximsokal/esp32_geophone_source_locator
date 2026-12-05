import { instrumentWorker } from './workerTelemetry';
import { clientDiagnostics } from '../data/clientDiagnostics';
import { deviceComputeProfilePromise } from './deviceComputeProfile';
import type { DisplayEvidence } from './meshDisplayCleanup';
import {
  assessMeshReconstructionPreflight,
  type MeshReconstructionPreflight,
} from './meshReconstructionPreflight';
import { MeshReconstructionPreflightClient } from './meshReconstructionPreflightClient';
import { optionalMonocularPrior } from './monocularPriorRuntime';
import { ParallelDirectionalTsdfClient } from './parallelDirectionalTsdfClient';
import SparseTsdfWorker from './sparseTsdf.worker?worker&inline';
import type { ReconstructionMethod, SparseTsdfMesh } from './sparseTsdf';

export interface SparseTsdfReconstructInput {
  positions: Float32Array;
  normals: Float32Array;
  confidence: Float32Array;
  voxelSizeMeters: number;
  freeSpacePositions?: Float32Array;
  freeSpaceVoxelSizeMeters?: number;
  maxInputPoints?: number;
  maxTriangles?: number;
}

type WorkerReply = { requestId: number; epoch: number } & (
  | { type: 'result'; result: SparseTsdfMesh }
  | { type: 'display-result'; display: NonNullable<SparseTsdfMesh['display']> }
  | { type: 'display-error'; error: string }
  | { type: 'error'; error: string }
);

interface Pending {
  id: number;
  epoch: number;
  resolve: (reply: WorkerReply) => void;
  reject: (reason?: unknown) => void;
}

export interface SparseTsdfReconstructOptions {
  postScanWorkerBudget?: number;
  allowOptionalAi?: boolean;
  /** The TSDF (also when absent) or the low-poly Surface Nets, which is drawn as it is. */
  method?: ReconstructionMethod;
  /** Asks for the drawn copy too (result.display). The arrays are handed over to the worker: pass copies. */
  displayEvidence?: DisplayEvidence;
}

const MAX_AI_REJECT_FRACTION = 0.20;
const MIN_POST_AI_SURFELS = 60;
const MIN_MESH_CONFIDENCE = 0.58;

function filteredPointCount(input: SparseTsdfReconstructInput): number {
  const count = Math.min(
    Math.floor(input.positions.length / 3),
    Math.floor(input.normals.length / 3),
    input.confidence.length,
  );
  let rejected = 0;
  for (let index = 0; index < count; index += 1) {
    const confidence = Number(input.confidence[index]);
    if (!Number.isFinite(confidence) || confidence < MIN_MESH_CONFIDENCE) rejected += 1;
  }
  return rejected;
}

function deferredMesh(
  input: SparseTsdfReconstructInput,
  preflight: MeshReconstructionPreflight,
  computeMs: number,
): SparseTsdfMesh {
  const sourceVoxel = Number.isFinite(input.voxelSizeMeters) ? input.voxelSizeMeters : 0.04;
  const voxelSizeMeters = Math.max(0.035, Math.min(0.075, sourceVoxel * 1.15));
  return {
    trianglePositions: new Float32Array(0),
    triangleCount: 0,
    rawTriangleCount: 0,
    quarantinedTriangleCount: 0,
    topologyDiscardedTriangleCount: 0,
    nonManifoldEdgeCount: 0,
    nonManifoldRepairTriangleCount: 0,
    orientationRepairCount: 0,
    orientationConflictCount: 0,
    meshTopologyComponentCount: 0,
    selfIntersectionPairCount: 0,
    selfIntersectionAffectedTriangleCount: 0,
    selfIntersectionExactTestedPairs: 0,
    selfIntersectionBroadPhaseCandidatePairs: 0,
    selfIntersectionTruncated: false,
    selfIntersectionOversizedTriangleCount: 0,
    localNoiseHotspotCount: 0,
    localNoiseHotspotTriangleCount: 0,
    meshNoiseScore: 0,
    sourcePointCount: preflight.sourcePointCount,
    integratedPointCount: 0,
    skippedLowConfidence: filteredPointCount(input),
    rejectedComponentPoints: Math.max(0, preflight.acceptedPointCount - preflight.eligiblePointCount),
    componentCount: preflight.componentCount,
    eligibleComponentCount: preflight.eligibleComponentCount,
    meshReadiness: preflight.meshReadiness,
    nodeCount: 0,
    voxelSizeMeters,
    truncationMeters: voxelSizeMeters * 2.75,
    computeMs,
  };
}

function filterWithCalibratedPostScanPrior(
  input: SparseTsdfReconstructInput,
): { input: SparseTsdfReconstructInput; rejected: number; applied: boolean } {
  const pointCount = Math.min(
    Math.floor(input.positions.length / 3),
    Math.floor(input.normals.length / 3),
    input.confidence.length,
  );
  if (pointCount < MIN_POST_AI_SURFELS || optionalMonocularPrior.calibrationConfidence <= 0) {
    return { input, rejected: 0, applied: false };
  }

  const retained = new Uint8Array(pointCount);
  let acceptedCount = 0;
  for (let index = 0; index < pointCount; index += 1) {
    const offset = index * 3;
    if (!optionalMonocularPrior.postScanAcceptsSurfaceXYZ(
      input.positions[offset], input.positions[offset + 1], input.positions[offset + 2],
    )) continue;
    retained[index] = 1;
    acceptedCount += 1;
  }

  const rejected = pointCount - acceptedCount;
  if (rejected === 0) return { input, rejected: 0, applied: true };
  const rejectFraction = rejected / pointCount;
  if (rejectFraction > MAX_AI_REJECT_FRACTION || acceptedCount < MIN_POST_AI_SURFELS) {
    clientDiagnostics.warn('SCAN_AI_POST_SCAN_FAIL_OPEN', {
      sourcePoints: pointCount,
      proposedRejected: rejected,
      rejectFraction: Number(rejectFraction.toFixed(3)),
      calibration: Number(optionalMonocularPrior.calibrationConfidence.toFixed(3)),
      calibrationModel: optionalMonocularPrior.calibrationModel,
    });
    return { input, rejected: 0, applied: false };
  }

  const positions = new Float32Array(acceptedCount * 3);
  const normals = new Float32Array(acceptedCount * 3);
  const confidence = new Float32Array(acceptedCount);
  let target = 0;
  for (let source = 0; source < pointCount; source += 1) {
    if (retained[source] === 0) continue;
    const sourceOffset = source * 3;
    const targetOffset = target * 3;
    positions[targetOffset] = input.positions[sourceOffset];
    positions[targetOffset + 1] = input.positions[sourceOffset + 1];
    positions[targetOffset + 2] = input.positions[sourceOffset + 2];
    normals[targetOffset] = input.normals[sourceOffset];
    normals[targetOffset + 1] = input.normals[sourceOffset + 1];
    normals[targetOffset + 2] = input.normals[sourceOffset + 2];
    confidence[target] = input.confidence[source];
    target += 1;
  }

  return {
    input: { ...input, positions, normals, confidence, maxInputPoints: Math.min(input.maxInputPoints ?? acceptedCount, acceptedCount) },
    rejected,
    applied: true,
  };
}

export class SparseTsdfMeshClient {
  private worker: Worker | null = null;
  private nextRequestId = 1;
  private epoch = 0;
  private generation = 0;
  private pending: Pending | null = null;
  private readonly preflightClient: MeshReconstructionPreflightClient;
  private readonly parallelDirectional = new ParallelDirectionalTsdfClient();

  constructor(
    private readonly workerFactory: () => Worker = () => new SparseTsdfWorker(),
    preflightWorkerFactory?: () => Worker,
  ) {
    this.preflightClient = new MeshReconstructionPreflightClient(preflightWorkerFactory);
  }

  async reconstruct(
    input: SparseTsdfReconstructInput,
    options: SparseTsdfReconstructOptions = {},
  ): Promise<SparseTsdfMesh> {
    const reconstruction = this.reconstructMesh(input, options);
    const generation = this.generation;                        /* taken after the call: it has just started this request's generation */
    const mesh = await reconstruction;
    /* the drawn copy of the TSDF closes small holes; the low-poly mesh leaves every border as measured and is already light */
    if (options.displayEvidence === undefined || mesh.trianglePositions.length === 0 || options.method === 'surface-nets') return mesh;
    return this.withDisplayCopy(mesh, options.displayEvidence, generation);
  }

  /** The drawn copy is built in the reconstruction worker, never on this thread. Without it the mesh is still the result. */
  private async withDisplayCopy(mesh: SparseTsdfMesh, evidence: DisplayEvidence, generation: number): Promise<SparseTsdfMesh> {
    const superseded = (): Error => new Error('Sparse TSDF reconstruction superseded while the drawn copy was built.');
    if (generation !== this.generation) throw superseded();
    try {
      const reply = await this.request(
        (requestId) => ({ type: 'display', requestId, trianglePositions: mesh.trianglePositions, voxelSizeMeters: mesh.voxelSizeMeters, evidence }),
        [...new Set([evidence.measured.buffer, evidence.freeAir.buffer])],          /* the mesh is copied, not transferred: it stays here */
      );
      if (generation !== this.generation) throw superseded();
      if (reply.type === 'display-result') return { ...mesh, display: reply.display };
      return { ...mesh, displayError: reply.type === 'display-error' ? reply.error : 'unexpected worker reply' };
    } catch (error) {
      if (generation !== this.generation) throw error;          /* cancelled or replaced */
      this.discardWorker();                                    /* the worker itself failed */
      return { ...mesh, displayError: error instanceof Error ? error.message : String(error) };
    }
  }

  private request(message: (requestId: number) => Record<string, unknown>, transfer: Transferable[]): Promise<WorkerReply> {
    const id = this.nextRequestId++;
    const worker = this.ensureWorker();
    return new Promise((resolve, reject) => {
      this.pending = { id, epoch: this.epoch, resolve, reject };
      try { worker.postMessage(message(id), transfer); }
      catch (error) { this.pending = null; reject(error); }
    });
  }

  private async reconstructMesh(
    input: SparseTsdfReconstructInput,
    options: SparseTsdfReconstructOptions,
  ): Promise<SparseTsdfMesh> {
    this.cancel('Sparse TSDF reconstruction superseded by a newer request.');
    const generation = ++this.generation;
    const epoch = this.epoch;
    if (options.allowOptionalAi === false && optionalMonocularPrior.isEnabled) {
      await optionalMonocularPrior.releaseMemory();
      if (generation !== this.generation || epoch !== this.epoch) {
        throw new Error('Sparse TSDF reconstruction superseded while optional AI memory was released.');
      }
    }

    const physicalPreflightStarted = performance.now();
    const physicalWorkerResult = await this.preflightClient.analyze({
      positions: input.positions,
      normals: input.normals,
      confidence: input.confidence,
      voxelSizeMeters: input.voxelSizeMeters,
    });
    if (generation !== this.generation || epoch !== this.epoch) {
      throw new Error('Sparse TSDF reconstruction superseded during physical mesh preflight.');
    }
    const physicalInput: SparseTsdfReconstructInput = {
      ...input,
      positions: physicalWorkerResult.arrays.positions,
      normals: physicalWorkerResult.arrays.normals,
      confidence: physicalWorkerResult.arrays.confidence,
    };
    let physicalPreflight = physicalWorkerResult.preflight;
    if (physicalPreflight === null) {
      clientDiagnostics.warn('SCAN_MESH_PREFLIGHT_WORKER_FALLBACK', {
        stage: 'physical',
        error: physicalWorkerResult.error,
        workerComputeMs: Number(physicalWorkerResult.computeMs.toFixed(1)),
      });
      physicalPreflight = assessMeshReconstructionPreflight(physicalInput);
    }
    const physicalPreflightElapsed = performance.now() - physicalPreflightStarted;
    if (!physicalPreflight.ready) {
      clientDiagnostics.info('SCAN_MESH_DEFERRED', {
        reason: physicalPreflight.limitingReason,
        sourcePoints: physicalPreflight.sourcePointCount,
        acceptedPoints: physicalPreflight.acceptedPointCount,
        components: physicalPreflight.componentCount,
        eligibleComponents: physicalPreflight.eligibleComponentCount,
        readiness: Number(physicalPreflight.meshReadiness.toFixed(3)),
        workerComputeMs: Number(physicalWorkerResult.computeMs.toFixed(1)),
        roundTripMs: Number(physicalPreflightElapsed.toFixed(1)),
      });
      void clientDiagnostics.flush();
      const deferred = deferredMesh(physicalInput, physicalPreflight, physicalPreflightElapsed);
      return options.method === 'surface-nets' ? { ...deferred, reconstructionMethod: 'surface-nets' } : deferred;
    }

    let reconstructionInput = physicalInput;
    if (options.allowOptionalAi !== false && optionalMonocularPrior.isEnabled && optionalMonocularPrior.hasStagedPostScanFrame) {
      const started = performance.now();
      clientDiagnostics.info('SCAN_AI_POST_SCAN_START', {
        sourcePoints: Math.floor(physicalInput.positions.length / 3),
        model: 'onnx-community/depth-anything-v2-small',
      });
      const calibrated = await optionalMonocularPrior.runStagedPostScan();
      if (generation !== this.generation || epoch !== this.epoch) {
        throw new Error('Sparse TSDF reconstruction superseded during post-scan AI refinement.');
      }
      const filtered = calibrated
        ? filterWithCalibratedPostScanPrior(physicalInput)
        : { input: physicalInput, rejected: 0, applied: false };
      reconstructionInput = filtered.input;

      if (filtered.applied && reconstructionInput !== physicalInput) {
        const filteredWorkerResult = await this.preflightClient.analyze({
          positions: reconstructionInput.positions,
          normals: reconstructionInput.normals,
          confidence: reconstructionInput.confidence,
          voxelSizeMeters: reconstructionInput.voxelSizeMeters,
        });
        if (generation !== this.generation || epoch !== this.epoch) {
          throw new Error('Sparse TSDF reconstruction superseded during filtered mesh preflight.');
        }
        reconstructionInput = {
          ...reconstructionInput,
          positions: filteredWorkerResult.arrays.positions,
          normals: filteredWorkerResult.arrays.normals,
          confidence: filteredWorkerResult.arrays.confidence,
        };
        let filteredPreflight = filteredWorkerResult.preflight;
        if (filteredPreflight === null) {
          clientDiagnostics.warn('SCAN_MESH_PREFLIGHT_WORKER_FALLBACK', {
            stage: 'post-ai',
            error: filteredWorkerResult.error,
            workerComputeMs: Number(filteredWorkerResult.computeMs.toFixed(1)),
          });
          filteredPreflight = assessMeshReconstructionPreflight(reconstructionInput);
        }
        if (!filteredPreflight.ready) {
          clientDiagnostics.warn('SCAN_AI_POST_SCAN_COMPONENT_FAIL_OPEN', {
            physicalReadiness: Number(physicalPreflight.meshReadiness.toFixed(3)),
            filteredReadiness: Number(filteredPreflight.meshReadiness.toFixed(3)),
            rejectedPoints: filtered.rejected,
            retainedPoints: filteredPreflight.sourcePointCount,
            reason: filteredPreflight.limitingReason,
          });
          reconstructionInput = physicalInput;
        }
      }

      clientDiagnostics.info('SCAN_AI_POST_SCAN_READY', {
        calibrated,
        applied: filtered.applied && reconstructionInput !== physicalInput,
        calibration: Number(optionalMonocularPrior.calibrationConfidence.toFixed(3)),
        calibrationModel: optionalMonocularPrior.calibrationModel,
        calibrationDiagnostics: optionalMonocularPrior.calibrationDiagnostics,
        sourcePoints: Math.floor(physicalInput.positions.length / 3),
        rejectedPoints: reconstructionInput === physicalInput ? 0 : filtered.rejected,
        retainedPoints: Math.floor(reconstructionInput.positions.length / 3),
        computeMs: Number((performance.now() - started).toFixed(1)),
        error: optionalMonocularPrior.error,
      });
      void clientDiagnostics.flush();
    }

    if (generation !== this.generation || epoch !== this.epoch) {
      throw new Error('Sparse TSDF reconstruction superseded before worker dispatch.');
    }

    const computeProfile = await deviceComputeProfilePromise;
    if (generation !== this.generation || epoch !== this.epoch) {
      throw new Error('Sparse TSDF reconstruction superseded during compute-budget negotiation.');
    }
    const postScanWorkerBudget = options.postScanWorkerBudget ?? computeProfile.postScanWorkerBudget;
    const lowPoly = options.method === 'surface-nets';
    if (!lowPoly && postScanWorkerBudget >= 2) {
      clientDiagnostics.info('SCAN_TSDF_MULTI_CORE_ENABLED', {
        postScanWorkerBudget,
        logicalProcessors: computeProfile.reportedLogicalProcessors,
        tier: computeProfile.tier,
      });
      const result = await this.parallelDirectional.reconstruct(
        reconstructionInput,
        postScanWorkerBudget,
      );
      if (generation !== this.generation || epoch !== this.epoch) {
        throw new Error('Sparse TSDF reconstruction superseded during multi-core reconstruction.');
      }
      return result;
    }

    const transfer: Transferable[] = [
      reconstructionInput.positions.buffer,
      reconstructionInput.normals.buffer,
      reconstructionInput.confidence.buffer,
    ];
    if (reconstructionInput.freeSpacePositions !== undefined) transfer.push(reconstructionInput.freeSpacePositions.buffer);
    const reply = await this.request((requestId) => ({
      type: 'reconstruct',
      requestId,
      positions: reconstructionInput.positions,
      normals: reconstructionInput.normals,
      confidence: reconstructionInput.confidence,
      voxelSizeMeters: reconstructionInput.voxelSizeMeters,
      freeSpacePositions: reconstructionInput.freeSpacePositions,
      freeSpaceVoxelSizeMeters: reconstructionInput.freeSpaceVoxelSizeMeters,
      maxInputPoints: reconstructionInput.maxInputPoints,
      maxTriangles: reconstructionInput.maxTriangles,
      ...(lowPoly ? { method: options.method } : {}),
    }), transfer);
    if (reply.type === 'error') throw new Error(reply.error);
    if (reply.type !== 'result') throw new Error('Sparse TSDF worker answered a reconstruction with something else.');
    return reply.result;
  }

  reset(): void {
    this.cancel('Sparse TSDF reconstruction reset.');
  }

  /** Cancel by terminating every worker so synchronous reconstruction cannot outlive its admission. */
  cancel(reason = 'Sparse TSDF reconstruction cancelled.', releaseOptionalAi = false): void {
    this.generation += 1;
    this.epoch += 1;
    this.resetPending(reason);
    this.preflightClient.reset(reason);
    this.parallelDirectional.reset(reason);
    this.discardWorker();
    if (releaseOptionalAi && optionalMonocularPrior.isEnabled) void optionalMonocularPrior.releaseMemory();
  }

  dispose(): void {
    this.cancel('Sparse TSDF worker disposed.');
    this.preflightClient.dispose();
    this.parallelDirectional.dispose();
    this.discardWorker();
  }

  private discardWorker(): void {
    if (this.worker === null) return;
    this.worker.removeEventListener('message', this.handleMessage);
    this.worker.removeEventListener('error', this.handleError);
    this.worker.terminate();
    this.worker = null;
  }

  private ensureWorker(): Worker {
    if (this.worker !== null) return this.worker;
    const worker = this.workerFactory();
    worker.addEventListener('message', this.handleMessage);
    instrumentWorker('sparse-tsdf', worker);
        worker.addEventListener('error', this.handleError);
    worker.postMessage({ type: 'reset', epoch: this.epoch });
    this.worker = worker;
    return worker;
  }

  private resetPending(message: string): void {
    if (this.pending === null) return;
    this.pending.reject(new Error(message));
    this.pending = null;
  }

  private readonly handleMessage = (event: MessageEvent<WorkerReply>): void => {
    const message = event.data;
    const pending = this.pending;
    if (
      pending === null || (message?.type !== 'result' && message?.type !== 'display-result' && message?.type !== 'display-error' && message?.type !== 'error') ||
      message.requestId !== pending.id || message.epoch !== pending.epoch || message.epoch !== this.epoch
    ) return;
    this.pending = null;
    pending.resolve(message);
  };

  private readonly handleError = (event: ErrorEvent): void => {
    if (this.pending === null) return;
    const pending = this.pending;
    this.pending = null;
    /* An ErrorEvent without message, file or line is how a browser reports a worker script that never loaded (network or dev-server hiccup) (Issue #45, run 135929). */
    pending.reject(event.error ?? new Error(event.message || 'The sparse TSDF worker failed to start or crashed; the browser gave no details (its script probably could not be loaded).'));
  };
}
