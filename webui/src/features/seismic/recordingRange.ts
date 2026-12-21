import type { KernelRecording } from '../../wasm/localizationKernel';

// The worker transfers ownership of both buffers. Never detach playback data.
export function recordingRange(r: KernelRecording, first: number, end: number): KernelRecording {
  if (!Number.isSafeInteger(first) || !Number.isSafeInteger(end) || first < 0 ||
      end > r.gapBefore.length || end <= first) throw new RangeError('Invalid frame interval');
  const count = end - first;
  return {
    sampleRateHz: r.sampleRateHz,
    channelUv: r.channelUv.slice(first * 4, end * 4),
    gapBefore: r.gapBefore.slice(first, end),
    timestampsUs: Array.from({length: count}, (_, i) => r.timestampsUs[first + i]),
    sourceIndices: Array.from({length: count}, (_, i) => r.sourceIndices[first + i]),
  };
}

// Display only. Keep narrow impulses and use a separate vertical scale per sensor.
export function trace(r: KernelRecording, ch: number): string {
  const n = r.gapBefore.length;
  const bins = Math.min(800, n);
  const ranges = [];
  let low = Infinity, high = -Infinity;
  for (let b = 0; b < bins; b++) {
    let min = Infinity, max = -Infinity;
    for (let i = Math.floor(b*n/bins); i < Math.floor((b+1)*n/bins); i++) {
      const v = r.channelUv[i*4+ch];
      min = Math.min(min,v);
      max = Math.max(max,v);
    }
    low = Math.min(low,min);
    high = Math.max(high,max);
    ranges.push([min,max]);
  }
  const y = (v: number) => Math.round(44 - (v-low)*40/(high-low || 1));
  return ranges.map(([a,b],i) => 'M'+(i*800/bins)+' '+y(a)+'V'+(y(b)-1)).join('');
}
