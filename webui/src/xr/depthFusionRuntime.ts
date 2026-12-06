import { LIVE_MESH_COARSEN_STEP, LIVE_MESH_MAX_COARSEN_STEPS, type LiveMeshDelta } from './liveMeshBlocks';
import type { WebXrDepthDataFormat } from './cpuDepthSampler';
import { prepareCpuDepthSampler } from './cpuDepthSampler';
import type {
  CpuDepthInformationLike, DepthFusionFrameContext, DepthSampleView, LiveCoverageSnapshot, ScanPointCloudSnapshot, StructuralGuideSnapshot,
} from './depthPointCloud';
import { DepthFusionClient, type DepthFusionClientOptions, type SubmitOutcome } from './depthFusionClient';
import type { FusionGuidancePacket, FusionStats } from './depthFusionProtocol';
import { createDepthFusionKeeper, createDepthFusionWorker } from './depthFusionWorkerFactory';
import { FusionStatsReport } from './fusionStatsReport';
import { FusionCaptureGovernor, type FusionCaptureStep } from './fusionCaptureGovernor';
import type { FusionPoseLike, WebXrFusionKeyframeSelector } from './webxrFusionQuality';
import { registerManualPlacementResolver, solveManualPlacementOnStableSurface } from './manualPlacementSurface';
import { optionalMonocularPrior } from './monocularPriorRuntime';
import { rgbGuidanceMatchesView } from './rgbDepthGuidance';
import { getFreshRgbGuidance } from './rgbGuidanceStore';

/**
 * What the XR runtime needs from the depth fusion, with the accumulated state owned by a worker (Phase 2). The runtime keeps the XR-frame-bound work
 * (RGB-guidance matching, the monocular staging that needs the live depth buffer, the keyframe decision) and hands everything else over; the answers
 * (coverage points, live-mesh input, structural snapshots, the final snapshot) come back asynchronously and are cached for the synchronous readers.
 * Every asynchronous answer is tied to the scan generation it was asked in: a late one is dropped.
 */
export interface RuntimeFusionOptions extends Omit<DepthFusionClientOptions, 'workerFactory'> {
  workerFactory?: () => Worker | null;
}

export interface FinishResult {
  snapshot: ScanPointCloudSnapshot;
  drained: boolean;
  outstandingFrames: number;
  outstandingKeyframes: number;
}

const GUIDE_REFRESH_MIN_MS = 1000;

/** What a pin preview sees before the first certified snapshot has arrived: no surface, so the placement is refused with its usual reason. */
export const EMPTY_STRUCTURAL_GUIDE: StructuralGuideSnapshot = {
  positions: new Float32Array(0), normals: new Float32Array(0), confidence: new Float32Array(0), pointCount: 0, keyframeCount: 0, voxelSizeMeters: 0.04,
  freeSpacePositions: new Float32Array(0), freeSpaceVoxelSizeMeters: 0.04,
};

export class RuntimeFusion {
  private clientInstance: DepthFusionClient;
  readonly governor = new FusionCaptureGovernor();
  private readonly report = new FusionStatsReport(() => performance.now());
  private parked = false;
  private readonly options: RuntimeFusionOptions;
  private coverage: LiveCoverageSnapshot | null = null;
  private coverageFetching = false;
  private liveMeshInput: LiveMeshDelta | null = null;
  private liveMeshFetching = false;
  /** The live-mesh hand-over is a delta against what the mesh worker holds: after anything that may have lost one, the next delta starts again. */
  private liveMeshResync = true;
  private liveMeshSyncEpoch = 0;
  private liveMeshCellScale = 1;
  private liveMeshCoarsenings = 0;
  private guideMirror: StructuralGuideSnapshot | null = null;
  private guideFetching: Promise<StructuralGuideSnapshot | null> | null = null;
  private guideFetchedAt = Number.NEGATIVE_INFINITY;

  constructor(options: RuntimeFusionOptions = {}) {
    this.options = options;
    this.clientInstance = this.createClient();
  }

  private createClient(): DepthFusionClient {
    const { workerFactory, ...rest } = this.options;
    const client: DepthFusionClient = new DepthFusionClient({
      keeperFactory: createDepthFusionKeeper,
      ...rest,
      workerFactory: workerFactory ?? createDepthFusionWorker,
      onFrameTiming: (workMs, queueDepth) => {
        if (client !== undefined) this.governor.frameDone(workMs, { ...client.limits, queueDepth });
        this.report.recordFrame(workMs, queueDepth);
        rest.onFrameTiming?.(workMs, queueDepth);
      },
      onRequestTiming: (kind, workMs) => {
        this.report.recordRequest(kind, workMs);
        rest.onRequestTiming?.(kind, workMs);
      },
    });
    if (client.mode === 'worker') {
      /* In worker mode the manual pin resolver reads the mirror of the certified structural snapshot (at most a second old); inline, the accumulator registers its own. */
      registerManualPlacementResolver((candidate) => solveManualPlacementOnStableSurface(candidate, this.guideMirror ?? EMPTY_STRUCTURAL_GUIDE));
    }
    return client;
  }

  get client(): DepthFusionClient { return this.clientInstance; }

  get mode(): 'worker' | 'inline' { return this.client.mode; }
  get stats(): FusionStats { return this.client.stats; }
  get promotedCount(): number { return this.client.stats.promotedCount; }
  get pointCount(): number { return this.client.stats.pointCount; }
  get keyframeCount(): number { return this.client.stats.keyframeCount; }
  get polishFrameCount(): number { return this.client.stats.polishFrameCount; }

  /** A new scan: every cache and every answer still on its way belongs to the old one. */
  reset(): void {
    this.spatialSealed = false;
    ++this.spatialViewEpoch;
    this.coverage = null; this.coverageFetching = false;
    this.liveMeshInput = null; this.liveMeshFetching = false;
    this.liveMeshCellScale = 1; this.liveMeshCoarsenings = 0; this.invalidateLiveMesh();
    this.guideMirror = null; this.guideFetching = null; this.guideFetchedAt = Number.NEGATIVE_INFINITY;
    this.governor.reset();
    this.report.reset();
    if (this.parked) { this.clientInstance = this.createClient(); this.parked = false; }
    this.clientInstance.reset();
  }

  /** Keep the accepted generation drainable by Finish and keeper recovery. */
  sealSpatialEpoch(): void {
    this.client.sealIntake();
    ++this.spatialViewEpoch;
    this.liveMeshInput = null; this.invalidateLiveMesh();
    this.coverage = null;
    this.guideMirror = null;
    this.coverageFetching = false;
    this.liveMeshFetching = false;
    this.guideFetching = null;
    this.guideFetchedAt = Number.NEGATIVE_INFINITY;
    this.spatialSealed = true;
  }

  private spatialSealed = false;
  private spatialViewEpoch = 0;

  resumeSpatialEpoch(): void {
    this.client.resumeIntake();
    this.spatialSealed = false;
    this.governor.reset();
  }

  /** The XR_FUSION_STATS record when one is due (`final`: now, the scan ends); null otherwise. */
  takeStats(final = false): Record<string, number | string | boolean | null> | null {
    const client = this.client;
    return this.report.take({
      mode: client.mode, queueDepth: client.queueDepth, counters: client.counters, journalFrames: client.journalSize, journalBytes: client.journalBytes,
      captureIntervalMs: this.governor.intervalMs, catchingUp: this.governor.catchingUp,
      points: client.stats.pointCount, confirmedPoints: client.stats.promotedCount, failed: client.hasFailed,
    }, final);
  }

  /** The scan's session is over and its snapshot taken: the worker and everything it holds are released; the next reset() starts a fresh one. */
  park(): void {
    if (this.parked) return;
    this.parked = true;
    this.clientInstance.dispose();
  }

  /** Admission and rate control of one XR frame, BEFORE any depth is captured (see {@link FusionCaptureGovernor}). */
  captureStep(timeMs: number, pose: FusionPoseLike, selector: WebXrFusionKeyframeSelector): FusionCaptureStep {
    return this.governor.step(timeMs, pose, selector, this.client.limits);
  }

  /** {@link submitFrame} did not accept the frame of an admitted step: the viewpoint stays a candidate. */
  captureRefused(step: Extract<FusionCaptureStep, { action: 'capture' }>, selector: WebXrFusionKeyframeSelector): void {
    this.governor.refuse(step, selector);
  }

  /** True while not even a new viewpoint can be taken: the operator is asked to hold still. */
  get catchingUp(): boolean { return this.governor.catchingUp; }

  /**
   * True while frames are actually WAITING for the fusion: the tasks that share its worker or the CPU yield to it. A worker that is merely slow per frame
   * but keeps up is not behind, and the live mesh and the coverage guide keep their normal rate.
   */
  get behind(): boolean { const limits = this.client.limits; return this.governor.catchingUp || limits.queueDepth >= limits.maxInFlight - 1; }

  /**
   * Hands one XR depth frame to the fusion. Called inside the frame callback: the device buffer is COPIED here and nothing of the XR frame leaves it.
   * RGB guidance is matched exactly as the synchronous path matched it, and the monocular (AI) staging, which needs the live depth, is done here.
   */
  submitFrame(depth: CpuDepthInformationLike, view: DepthSampleView, context: DepthFusionFrameContext, dataFormat: WebXrDepthDataFormat, nowMs: number, spatialEpoch?: number): SubmitOutcome {
    if (this.spatialSealed) return 'unavailable';
    const geometry = { projectionMatrix: Float32Array.from(view.projectionMatrix as ArrayLike<number>), worldFromView: Float32Array.from(view.transform.matrix as ArrayLike<number>) };
    const fresh = getFreshRgbGuidance(nowMs);
    const guidance = fresh !== null && (spatialEpoch === undefined || fresh.spatialEpoch === spatialEpoch) &&
      rgbGuidanceMatchesView(fresh, geometry.worldFromView) ? fresh : null;
    if (context.evidenceKeyframe && guidance !== null && optionalMonocularPrior.isEnabled) optionalMonocularPrior.stagePostScan?.(guidance, prepareCpuDepthSampler(depth, dataFormat).sampler);
    const packet: FusionGuidancePacket | null = guidance === null ? null : {
      width: guidance.width, height: guidance.height,
      /* reading the maps here would compute them on the XR thread: the pixels go to the fusion as they are */
      ...(guidance.sourceRgbaBottomUp === undefined
        ? { luma: guidance.luma, edgeStrength: guidance.edgeStrength, gradientX: guidance.gradientX, gradientY: guidance.gradientY }
        : { rgbaBottomUp: guidance.sourceRgbaBottomUp }),
      ...(guidance.projectionMatrix === undefined ? {} : { projectionMatrix: guidance.projectionMatrix }),
      ...(guidance.worldFromView === undefined ? {} : { worldFromView: guidance.worldFromView }),
    };
    return this.client.submit({ depth, dataFormat, geometry, context, guidance: packet, mandatory: context.evidenceKeyframe });
  }

  /** Asks for a coverage snapshot unless one is on its way; the answer is picked up with {@link takeCoverage}. */
  requestCoverage(budget: number): void {
    if (this.spatialSealed || this.coverageFetching || this.client.hasFailed !== null) return;
    this.coverageFetching = true;
    const client = this.client;
    const generation = client.currentGeneration;
    const epoch=this.spatialViewEpoch;
    const owns = () => client === this.client && generation === client.currentGeneration && epoch===this.spatialViewEpoch;
    client.request<LiveCoverageSnapshot>('coverage', { budget }).then((snapshot) => {
      if (!this.spatialSealed && owns()) this.coverage = snapshot;
    }, () => undefined).finally(() => { if (owns()) this.coverageFetching = false; });
  }

  takeCoverage(): LiveCoverageSnapshot | null { const value = this.coverage; this.coverage = null; return value; }

  /** Live-mesh input, same pattern: ask when none is held or on its way, take it when the mesh client is ready for it. True when it was asked for now. */
  requestLiveMeshInput(maxPoints: number): boolean {
    if (this.spatialSealed || this.liveMeshFetching || this.liveMeshInput !== null || this.client.hasFailed !== null) return false;
    this.liveMeshFetching = true;
    const client = this.client;
    const generation = client.currentGeneration;
    const epoch=this.spatialViewEpoch;
    const owns = () => client === this.client && generation === client.currentGeneration && epoch===this.spatialViewEpoch;
    const syncEpoch = this.liveMeshSyncEpoch;
    const resync = this.liveMeshResync;
    client.request<LiveMeshDelta | null>('liveMesh', { maxPoints, resync, cellScale: this.liveMeshCellScale, canCoarsen: this.liveMeshCoarsenings < LIVE_MESH_MAX_COARSEN_STEPS }).then((input) => {
      if (!this.spatialSealed && owns() && syncEpoch === this.liveMeshSyncEpoch) {
        this.liveMeshInput = input;
        if (resync && input !== null) this.liveMeshResync = false;
      }
    }, () => undefined).finally(() => { if (owns()) this.liveMeshFetching = false; });
    return true;
  }

  takeLiveMeshInput(): LiveMeshDelta | null { const value = this.liveMeshInput; this.liveMeshInput = null; return value; }

  /** The mesh worker's cache and the fusion side's record of it no longer agree (a cleared mesh, a dropped or failed build): hand everything over again. */
  invalidateLiveMesh(): void { this.liveMeshResync = true; this.liveMeshSyncEpoch += 1; this.liveMeshInput = null; }

  /** The live mesh exceeded its triangle budget: a cell 1.3 times coarser, at most four times, and the cache starts again (the lattice is otherwise fixed). */
  coarsenLiveMesh(): boolean {
    if (this.liveMeshCoarsenings >= LIVE_MESH_MAX_COARSEN_STEPS) return false;
    this.liveMeshCoarsenings += 1; this.liveMeshCellScale *= LIVE_MESH_COARSEN_STEP; this.invalidateLiveMesh();
    return true;
  }

  requestStructuralWorkerSnapshot(): Promise<StructuralGuideSnapshot> { return this.client.request<StructuralGuideSnapshot>('structural'); }
  requestContinuationSample(maxPoints: number): Promise<Float32Array> {
    return this.mode === 'worker' && !this.behind ?
      this.client.request<Float32Array>('continuationSample',{maxPoints}) : Promise.resolve(new Float32Array());
  }

  /** The certified structural snapshot, fresh from the owner of the state (also refreshes the mirror the manual pin resolver reads). */
  requestStructuralGuideSnapshot(): Promise<StructuralGuideSnapshot> {
    const client = this.client;
    const generation = client.currentGeneration;
    const epoch=this.spatialViewEpoch;
    return client.request<StructuralGuideSnapshot>('structuralGuide').then((snapshot) => {
      if (!this.spatialSealed && client === this.client && generation === client.currentGeneration && epoch===this.spatialViewEpoch) { this.guideMirror = snapshot; this.guideFetchedAt = performance.now(); }
      return snapshot;
    });
  }

  /** What the synchronous readers (manual pin previews) get: the latest certified snapshot, refreshed in the background at most once a second. */
  structuralGuideMirror(): StructuralGuideSnapshot | null {
    if (this.spatialSealed) return null;
    const inline = this.client.inlineCore;
    if (inline !== null) return inline.accumulator.structuralGuideSnapshot();
    if (this.guideFetching === null && performance.now() - this.guideFetchedAt >= GUIDE_REFRESH_MIN_MS) {
      const fetch = this.requestStructuralGuideSnapshot().catch(() => this.guideMirror).finally(() => {
        if (this.guideFetching === fetch) this.guideFetching = null;
      });
      this.guideFetching = fetch;
    }
    return this.guideMirror;
  }

  /** A manual commit can wait for the first on-demand snapshot when the preview cache is cold. */
  async manualPlacementSnapshot(): Promise<StructuralGuideSnapshot | null> {
    return this.structuralGuideMirror() ?? this.guideFetching;
  }

  /** Inline only: a synchronous snapshot (the worker path has none; it must use {@link finish} or {@link checkpointSnapshot}). */
  inlineSnapshot(depthFrames: number, sampledFrames: number): ScanPointCloudSnapshot | null {
    return this.client.inlineCore?.accumulator.snapshot(depthFrames, sampledFrames) ?? null;
  }

  /** Non-destructive snapshot for periodic durable checkpoints in both inline and worker modes. */
  async checkpointSnapshot(depthFrames: number, sampledFrames: number): Promise<ScanPointCloudSnapshot | null> {
    // A sealed epoch is still snapshotted: intake is closed, so the cloud holds exactly the certified prefix (what was admitted before the
    // boundary). Refusing it left up to one checkpoint interval of valid geometry undurable when the page died during the interruption (issue #45).
    if (this.mode === 'inline') return this.inlineSnapshot(depthFrames, sampledFrames);
    const client = this.client;
    const generation = client.currentGeneration;
    try {
      const snapshot = await client.request<ScanPointCloudSnapshot>('snapshot', {
        depthFrameCount: depthFrames,
        sampledDepthFrames: sampledFrames,
      });
      if (this.client !== client || client.currentGeneration !== generation) return null;
      return snapshot;
    } catch {
      return null;
    }
  }

  /**
   * Finish: stop taking frames, let the accepted ones finish (bounded), then take the snapshot. A worker that does not answer in time raises an error
   * the caller reports; the scan is not silently replaced by an empty one.
   */
  async finish(depthFrames: number, sampledFrames: number): Promise<FinishResult> {
    const client = this.client;
    const generation = client.currentGeneration;
    const ownsSnapshot = () => this.client === client && client.currentGeneration === generation;
    const attempt = async (): Promise<FinishResult> => {
      const drain = await client.drain();
      if (!ownsSnapshot()) throw new Error('obsolete depth snapshot');
      if (!drain.drained) throw new Error(`depth fusion did not finish ${drain.outstandingFrames} accepted frames (${drain.outstandingKeyframes} keyframes) in time`);
      const snapshot = await client.request<ScanPointCloudSnapshot>('snapshot', { depthFrameCount: depthFrames, sampledDepthFrames: sampledFrames });
      if (!ownsSnapshot()) throw new Error('obsolete depth snapshot');
      return { snapshot, drained: true, outstandingFrames: 0, outstandingKeyframes: 0 };
    };
    try {
      return await attempt();
    } catch (error) {
      /* A worker that stopped answering is replaced (checkpoint + journal) and asked once more; if that is not possible the error stands. */
      if (!ownsSnapshot() || !client.restart(`finish: ${error instanceof Error ? error.message : String(error)}`)) throw error;
      return attempt();
    }
  }

  dispose(): void { this.parked = true; this.clientInstance.dispose(); }
}
