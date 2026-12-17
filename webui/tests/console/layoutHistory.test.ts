import { afterEach, describe, expect, it, vi } from 'vitest';
import { fetchLayoutHistory } from '../../src/api/layoutHistory';

const revision = (n: number) => ({
  revision: n, source: 'MANUAL_CAL', xyz_mm: [-n, ...Array<number>(11).fill(0)],
  scan_frame: '', members: Array<number>(50).fill(0), saved_at_ms: null, compatible: false,
});
const first = {object_id:'OBJ_0001', latest_revision:5, next_revision:4, layouts:[revision(5)]};
const second = {...first, next_revision:0, layouts:[revision(4)]};
const reply = (data: unknown) => new Response(JSON.stringify(data), {headers:{'Content-Type':'application/json'}});

afterEach(() => vi.unstubAllGlobals());

describe('layout history API', () => {
  it('uses only GET and reads newest first, ending at the legacy revision', async () => {
    const request = vi.fn().mockResolvedValueOnce(reply(first)).mockResolvedValueOnce(reply(second));
    vi.stubGlobal('fetch', request);
    expect(await fetchLayoutHistory('OBJ_0001')).toEqual([revision(5), revision(4)]);
    const path = '/api/localization/runs?job=layouts&object_id=OBJ_0001';
    expect(request.mock.calls.map(([url, init]) => [url, init.method ?? 'GET'])).toEqual([
      [path, 'GET'], [path + '&revision=4', 'GET'],
    ]);
  });

  it.each([
    {...second,object_id:'OBJ_0002'},
    {...second,latest_revision:6},
    {...second,next_revision:4},
    {...second,layouts:[revision(3)]},
    {...second,layouts:[{...revision(4),members:[0]}]},
    {...second,layouts:[{...revision(4),xyz_mm:[-1]}]},
    {...second,layouts:[{...revision(4),scan_frame:'another scan'}]},
  ])('rejects changed or malformed history %#', async invalid => {
    vi.stubGlobal('fetch', vi.fn().mockResolvedValueOnce(reply(first)).mockResolvedValueOnce(reply(invalid)));
    await expect(fetchLayoutHistory('OBJ_0001')).rejects.toThrow(/Invalid/);
  });
});
