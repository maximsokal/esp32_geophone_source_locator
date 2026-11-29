import { afterEach, describe, expect, it, vi } from 'vitest';

import type { DisplayEvidence } from '../../src/xr/meshDisplayCleanup';
import { assessMeshReconstructionPreflight } from '../../src/xr/meshReconstructionPreflight';
import { SparseTsdfMeshClient, type SparseTsdfReconstructInput } from '../../src/xr/sparseTsdfClient';

/*
 * The drawn copy of the finished mesh is built in the reconstruction worker (phone run 2026-11-28 18:42: 300-500 ms even on a desktop). The worker here
 * is the REAL worker module, reached through structuredClone with the transfer lists the two sides pass, so an array that is handed over is gone from
 * the sender, as in a browser.
 */
type Listener = (event: { data: unknown }) => void;

class PreflightWorker {
  private listeners = new Set<Listener>();
  addEventListener(type: string, listener: Listener): void { if (type === 'message') this.listeners.add(listener); }
  removeEventListener(_type: string, listener: Listener): void { this.listeners.delete(listener); }
  postMessage(message: Record<string, unknown>): void {
    if (message.type !== 'preflight') return;
    const { positions, normals, confidence } = message as unknown as Record<'positions' | 'normals' | 'confidence', Float32Array>;
    const result = assessMeshReconstructionPreflight({ positions, normals, confidence, voxelSizeMeters: Number(message.voxelSizeMeters) });
    const data = { type: 'preflight-result', requestId: message.requestId, positions, normals, confidence, result, computeMs: 1 };
    queueMicrotask(() => { for (const listener of this.listeners) listener({ data }); });
  }
  terminate(): void {}
}

async function realWorker(options: { onDisplay?: 'answer' | 'hold' | 'worker-error' } = {}) {
  let handle: Listener = () => undefined;
  const messages = new Set<Listener>();
  const errors = new Set<(event: { message: string }) => void>();
  const posted: Array<Record<string, unknown>> = [];
  const state = { terminated: false, created: 0 };
  vi.resetModules();
  vi.stubGlobal('self', {
    addEventListener: (_type: string, listener: Listener) => { handle = listener; },
    postMessage: (message: unknown, transfer: Transferable[] = []) => {
      const data = structuredClone(message, { transfer });
      queueMicrotask(() => { if (!state.terminated) for (const listener of messages) listener({ data }); });
    },
  });
  await import('../../src/xr/sparseTsdf.worker');
  const factory = (): Worker => {
    state.created += 1;
    state.terminated = false;
    return {
      addEventListener: (type: string, listener: never) => { (type === 'error' ? errors : messages).add(listener); },
      removeEventListener: (type: string, listener: never) => { (type === 'error' ? errors : messages).delete(listener); },
      postMessage: (message: Record<string, unknown>, transfer: Transferable[] = []) => {
        posted.push({ ...message });
        const data = structuredClone(message, { transfer });
        if (message.type === 'display' && options.onDisplay === 'hold') return;
        if (message.type === 'display' && options.onDisplay === 'worker-error') { queueMicrotask(() => { for (const listener of errors) listener({ message: 'worker crashed' }); }); return; }
        queueMicrotask(() => handle({ data }));
      },
      terminate: () => { state.terminated = true; },
    } as unknown as Worker;
  };
  return { client: new SparseTsdfMeshClient(factory, () => new PreflightWorker() as unknown as Worker), posted, state, types: () => posted.map((message) => message.type) };
}

function wall(size = 14, spacing = 0.04): SparseTsdfReconstructInput {
  const positions: number[] = [], normals: number[] = [], confidence: number[] = [];
  for (let y = 0; y < size; y += 1) for (let x = 0; x < size; x += 1) { positions.push(x * spacing, y * spacing, 0); normals.push(0, 0, 1); confidence.push(0.92); }
  return { positions: Float32Array.from(positions), normals: Float32Array.from(normals), confidence: Float32Array.from(confidence), voxelSizeMeters: spacing };
}
const evidence = (): DisplayEvidence => ({ measured: wall().positions, freeAir: new Float32Array(0), freeAirVoxelMeters: 0.18 });
const SINGLE = { postScanWorkerBudget: 1, allowOptionalAi: false };

afterEach(() => { vi.unstubAllGlobals(); vi.restoreAllMocks(); });

describe('the low-poly mesh from the reconstruction worker', () => {
  it('is built there in one worker even on a multi-core budget, and gets no drawn copy (nothing closes its holes)', async () => {
    const worker = await realWorker();
    const mesh = await worker.client.reconstruct(wall(), { postScanWorkerBudget: 4, allowOptionalAi: false, method: 'surface-nets', displayEvidence: evidence() });
    expect(mesh.reconstructionMethod).toBe('surface-nets');
    expect(mesh.triangleCount).toBeGreaterThan(0);
    expect(mesh.display).toBeUndefined();
    expect(worker.types()).toEqual(['reset', 'reconstruct']);
    expect(worker.posted[1].method).toBe('surface-nets');
    worker.client.dispose();
  });

  it('answers a failed build with an error instead of leaving the request open', async () => {
    const worker = await realWorker();
    const broken = { ...wall(), normals: null as unknown as Float32Array };
    await expect(worker.client.reconstruct(broken, { ...SINGLE, method: 'surface-nets' })).rejects.toThrow();
    worker.client.dispose();
  });

  it('leaves the TSDF request as it was', async () => {
    const worker = await realWorker();
    const mesh = await worker.client.reconstruct(wall(), { ...SINGLE, method: 'tsdf' });
    expect(mesh.reconstructionMethod).toBeUndefined();
    expect(worker.posted[1]).not.toHaveProperty('method');
    worker.client.dispose();
  });
});

describe('the drawn copy comes from the reconstruction worker', () => {
  it('is built there after the reconstruction, thinner than it, and leaves the reconstruction as it is without a copy', async () => {
    const plain = await realWorker();
    const reconstruction = await plain.client.reconstruct(wall(), SINGLE);
    expect(plain.types()).toEqual(['reset', 'reconstruct']);
    expect(reconstruction.display).toBeUndefined();
    plain.client.dispose();

    const worker = await realWorker();
    const copies = evidence();
    const mesh = await worker.client.reconstruct(wall(), { ...SINGLE, displayEvidence: copies });
    expect(worker.types()).toEqual(['reset', 'reconstruct', 'display']);
    expect(mesh.displayError).toBeUndefined();
    expect(mesh.display!.simplified, 'meshoptimizer ran inside the worker').toBe(true);
    expect(mesh.display!.trianglePositions.length).toBeGreaterThan(0);
    expect(mesh.display!.trianglePositions.length).toBeLessThan(mesh.trianglePositions.length / 2);
    expect(mesh.display!.buildMs).toBeGreaterThanOrEqual(0);
    expect(mesh.trianglePositions).toEqual(reconstruction.trianglePositions);
    expect(copies.measured.byteLength, 'the evidence is handed over, not copied again').toBe(0);
    worker.client.dispose();
  });

  it('is asked of the reconstruction worker after a multi-core reconstruction too', async () => {
    const worker = await realWorker();
    const plain = await worker.client.reconstruct(wall(), SINGLE);
    const parallel = (worker.client as unknown as { parallelDirectional: { reconstruct: (...args: unknown[]) => Promise<unknown> } }).parallelDirectional;
    const multi = vi.spyOn(parallel, 'reconstruct').mockResolvedValue({ ...plain, trianglePositions: plain.trianglePositions.slice() });
    worker.posted.length = 0;
    const mesh = await worker.client.reconstruct(wall(), { postScanWorkerBudget: 4, allowOptionalAi: false, displayEvidence: evidence() });
    expect(multi).toHaveBeenCalledTimes(1);
    expect(worker.types()).toEqual(['reset', 'display']);
    expect(mesh.display!.trianglePositions.length).toBeLessThan(mesh.trianglePositions.length / 2);
    worker.client.dispose();
  });

  it('a copy that cannot be built does not lose the mesh: the worker reports it', async () => {
    const worker = await realWorker();
    const broken = { ...evidence(), measured: null as unknown as Float32Array };
    const mesh = await worker.client.reconstruct(wall(), { ...SINGLE, displayEvidence: { ...broken, freeAir: new Float32Array(0) } }).catch((error: Error) => error);
    expect(mesh).not.toBeInstanceOf(Error);
    expect((mesh as { displayError?: string }).displayError).toBeTruthy();
    expect((mesh as { display?: unknown }).display).toBeUndefined();
    expect((mesh as { trianglePositions: Float32Array }).trianglePositions.length).toBeGreaterThan(0);
    worker.client.dispose();
  });

  it('a worker that dies while building the copy is discarded and the mesh is still returned', async () => {
    const worker = await realWorker({ onDisplay: 'worker-error' });
    const mesh = await worker.client.reconstruct(wall(), { ...SINGLE, displayEvidence: evidence() });
    expect(mesh.displayError).toContain('worker crashed');
    expect(mesh.trianglePositions.length).toBeGreaterThan(0);
    expect(worker.state.terminated).toBe(true);
    worker.client.dispose();
  });

  it('cancelling while the copy is being built stops the worker and delivers nothing', async () => {
    const worker = await realWorker({ onDisplay: 'hold' });
    const job = worker.client.reconstruct(wall(), { ...SINGLE, displayEvidence: evidence() });
    const outcome = job.then(() => 'delivered', (error: Error) => error.message);
    await vi.waitFor(() => expect(worker.types()).toContain('display'));
    worker.client.cancel('TSDF reconstruction demand or admission changed.');
    expect(await outcome).toContain('demand or admission changed');
    expect(worker.state.terminated).toBe(true);
    worker.client.dispose();
  });
});
