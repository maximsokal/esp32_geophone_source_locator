// XR_FUSION_STATS: the cost of fusion in its worker, which the frame timings of the page cannot see. Real fusion handler and keeper, fake clock.
import { afterEach, describe, expect, it, vi } from 'vitest';

import { RuntimeFusion } from '../../src/xr/depthFusionRuntime';
import { frameContext, HandlerWorker, KeeperWorker, orbitFrames, settle } from './support/fusionHarness';

let now = 0;
afterEach(() => { vi.restoreAllMocks(); });

function start(): { fusion: RuntimeFusion; worker: HandlerWorker; feed: (count: number) => Promise<void> } {
  now = 1_000;
  /* every reading of the clock advances it: the handler's own work then has a duration */
  vi.spyOn(performance, 'now').mockImplementation(() => (now += 0.5));
  const worker = new HandlerWorker();
  const fusion = new RuntimeFusion({ workerFactory: () => worker as unknown as Worker, keeperFactory: () => new KeeperWorker() as unknown as Worker });
  fusion.reset();
  const frames = orbitFrames(60);
  let next = 0;
  const feed = async (count: number): Promise<void> => {
    for (let i = 0; i < count; i += 1) {
      const frame = frames[next++];
      fusion.client.submit({ depth: frame.depth, dataFormat: 'luminance-alpha', geometry: { projectionMatrix: Float32Array.from(frame.view.projectionMatrix as ArrayLike<number>), worldFromView: Float32Array.from(frame.view.transform.matrix as ArrayLike<number>) }, context: frameContext(frame), guidance: null, mandatory: true });
      await settle();
    }
  };
  return { fusion, worker, feed };
}

describe('the periodic fusion record', () => {
  it('reports the worker time, the queue and the recovery state of the interval, and nothing before it is due', async () => {
    const { fusion, feed } = start();
    await feed(12);
    expect(fusion.takeStats()).toBeNull();
    now += 5_000;
    const record = fusion.takeStats()!;
    expect(record).toMatchObject({ mode: 'worker', final: false, frames: 12, accepted: 12, queue: 0, lostFrames: 0, recoveries: 0, droppedKeyframes: 0, failed: null, catchingUp: false });
    expect(record.workMsP95 as number).toBeGreaterThan(0);
    expect(record.workMsMax as number).toBeGreaterThanOrEqual(record.workMsP95 as number);
    expect(record.roundTripMsP95 as number).toBeGreaterThan(0);
    expect(record.captureIntervalMs as number).toBeGreaterThanOrEqual(140);
    expect(record.journalFrames as number).toBeGreaterThan(0);
    expect(record.journalKb as number).toBeGreaterThan((record.journalFrames as number) * 5);
    expect(record.points as number).toBeGreaterThan(0);
    now += 5_000;
    expect(fusion.takeStats(), 'an idle interval is not logged').toBeNull();
    await feed(3);
    now += 5_000;
    expect(fusion.takeStats(), 'the next record counts its own interval; the counters stay those of the scan').toMatchObject({ frames: 3, accepted: 15 });
  });

  it('a worker that stops answering is visible: frames wait, none is done', async () => {
    const { fusion, worker, feed } = start();
    await feed(2);
    now += 5_000;
    fusion.takeStats();
    worker.silent = true;
    await feed(3);
    now += 5_000;
    expect(fusion.takeStats()).toMatchObject({ frames: 0, queue: 3, workMsP95: 0, roundTripMsP95: null });
  });

  it('the scan ends with a final record whatever the interval, and a recovery shows in it', async () => {
    const { fusion, feed } = start();
    await feed(5);
    now += 5_000;
    fusion.takeStats();
    fusion.client.restart('stuck');
    await settle(40);
    expect(fusion.takeStats(true)).toMatchObject({ final: true, recoveries: 1, lostFrames: 0 });
  });

  it('times of the coverage and live mesh requests, which compete with fusion for the worker', async () => {
    const { fusion, feed } = start();
    await feed(8);
    const answered = Promise.all([fusion.client.request('coverage', { budget: 100 }), fusion.client.request('liveMesh', { maxPoints: 500 })]);
    await settle();
    await answered;
    now += 5_000;
    const record = fusion.takeStats()!;
    expect(record.coverageMsP95 as number).toBeGreaterThanOrEqual(0);
    expect(record.coverageMsP95).not.toBeNull();
    expect(record.liveMeshInputMsP95).not.toBeNull();
  });
});
