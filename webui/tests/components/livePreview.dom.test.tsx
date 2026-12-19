import { readFileSync } from 'node:fs';
import { waitFor } from '@testing-library/react';
import { describe, expect, it } from 'vitest';
import type { Pb2Preview } from '../../src/domain/device';
import LiveSeismicPanel from '../../src/features/seismic/LiveSeismicPanel';
import { respondJson, renderUi } from './setup';

const peaks = [156250, -312500, 625000, -1250000];
const impulse = {
  source: 'AD7606', preview_generation: 1, sample_rate_hz: 500, count: 4, frame_count: 4,
  requested_span_ms: 440, span_ms: 8, decimation_factor: 1, total_frames: 4, buffered_frames: 4,
  points: peaks.map((_, i) => ({
    timestamp_us: i * 2000, end_timestamp_us: i * 2000,
    channels: peaks.map((value, ch) => ({ id: ch + 1, min_uv: i === ch ? value : 0, max_uv: i === ch ? value : 0 })),
  })),
};

describe.each(['single', 'dual'])('PB2 %s', profile => {
  it('plots signed pulses on separate paths and clears stale traces even when the count has not changed', async () => {
    const directory = process.env.PB2_PREVIEW_CAPTURE;
    const body = directory ? JSON.parse(readFileSync(`${directory}/${profile}.json`, 'utf8')) : impulse;
    respondJson('/api/seismic?span_ms=440&max_points=220', body);
    const inputs = profile === 'dual' ? [1, 2, 5, 6] : [1, 2, 3, 4];
    const preview: Pb2Preview = {
      state: 'live', source: 'PB2', gaps: 3, invalid_map: false, rate_hz: 500, samples: body.count, generation: body.preview_generation, age_ms: 10,
      channels: inputs.map((input, i) => ({
        input, min_uv: Math.min(0, peaks[i]), max_uv: Math.max(0, peaks[i]),
        span_uv: Math.abs(peaks[i]), rms_uv: 1,
      })),
    };
    const view = renderUi(<LiveSeismicPanel preview={preview} />);
    const paths = () => Array.from(view.container.querySelectorAll('path.saved-max'), p => p.getAttribute('d'));
    await waitFor(() => expect(paths()[0]).toContain('M '));
    await waitFor(() => expect(view.container.textContent).toContain('Gaps 3'));
    paths().forEach((path, ch) => {
      expect(view.container.textContent).toContain(`G${ch+1} ← V${inputs[ch]}`);
      const y = path!.split('M ').slice(1, 5).map(x => Number(x.split(' ')[1]));
      expect(y).toHaveLength(4);
      // One scale for all four channels: the strongest one (G4) fills the plot, the others stay in proportion.
      y.forEach((value, i) => {
        if (i !== ch) expect(value).toBe(60);
        else expect(value).toBeCloseTo(60 - (peaks[ch] / (1_250_000 * 1.15)) * 52.8, 0);
      });
    });
    // A status reply can overtake the last waveform request or vice versa.
    view.rerender(<LiveSeismicPanel preview={{ ...preview, generation: preview.generation + 1 }} />);
    await waitFor(() => expect(view.container.textContent).toContain('stale'));
    expect(paths()).toEqual(['', '', '', '']);
    view.rerender(<LiveSeismicPanel preview={{ ...preview, state: 'stale', samples: 0, channels: [] }} />);
    expect(paths()).toEqual(['', '', '', '']);
    expect(view.container.textContent).toContain('stale');
    view.rerender(<LiveSeismicPanel preview={{ ...preview, state: 'waiting', invalid_map: true }} />);
    expect(view.container.textContent).toContain('Invalid PB2 input map');
  });
});

describe('live plot', () => {
  it('draws every channel on one scale and marks the ones that carry only ADC noise', async () => {
    // G1 is shaken, G3 is weak but real, G2 and G4 read converter noise (G4 around an offset).
    const levels = (i: number): [number, number][] => [
      [-400_000, 400_000], [-1_000, 1_000], i === 0 ? [0, 5_000] : [0, 0], i % 2 ? [4_000, 4_000] : [4_900, 4_900],
    ];
    const { preview_generation: unused, ...snapshot } = impulse;
    void unused;
    respondJson('/api/seismic?span_ms=440&max_points=220', {
      ...snapshot,
      points: snapshot.points.map((point, i) => ({
        ...point, channels: levels(i).map(([min_uv, max_uv], ch) => ({ id: ch + 1, min_uv, max_uv })),
      })),
    });
    const view = renderUi(<LiveSeismicPanel />);
    const rows = () => Array.from(view.container.querySelectorAll('.seismic-row'));
    const heights = (ch: number) => rows()[ch].querySelector('path.saved-max')!.getAttribute('d')!
      .split('M ').slice(1).map(x => Number(x.split(' ')[1]));
    await waitFor(() => expect(rows()[0].querySelector('path.saved-max')!.getAttribute('d')).toContain('M '));
    for (const y of heights(0)) expect(y).toBeLessThan(20);
    for (const y of heights(1)) expect(Math.abs(y - 60)).toBeLessThan(1);
    expect(rows().map(row => row.textContent!.includes('No signal'))).toEqual([false, true, false, true]);
  });
});
