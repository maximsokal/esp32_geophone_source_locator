import type { SavedSeismicEnvelopePoint } from '../../domain/device';

export interface SavedEnvelopePolyline {
  min: string;
  max: string;
  scale_uv: number;
  range?: string;
}

export function envelopePolylinePoints(
  points: SavedSeismicEnvelopePoint[],
  channelIndex: number,
  width: number,
  height: number,
  rangeStartUs: number,
  rangeEndUs: number,
  /** Draw on this scale instead of the channel's own, to compare channels. */
  commonScaleUv?: number,
  showRange = false,
  centerOnRange = false,
): SavedEnvelopePolyline {
  if (
    points.length === 0 ||
    channelIndex < 0 || channelIndex >= 4 ||
    !Number.isFinite(width) || width < 0 ||
    !Number.isFinite(height) || height < 0 ||
    !Number.isFinite(rangeStartUs) ||
    !Number.isFinite(rangeEndUs) ||
    rangeEndUs < rangeStartUs
  ) {
    return { min: '', max: '', scale_uv: 1 };
  }

  let low = Infinity, high = -Infinity;
  let previousStart = -Infinity;
  let previousEnd = -Infinity;
  for (const point of points) {
    const channel = point.channels[channelIndex];
    if (
      channel === undefined ||
      !Number.isFinite(point.timestamp_us) ||
      !Number.isFinite(point.end_timestamp_us) ||
      point.end_timestamp_us < point.timestamp_us ||
      point.timestamp_us < previousStart ||
      point.end_timestamp_us < previousEnd ||
      !Number.isFinite(channel.min_uv) ||
      !Number.isFinite(channel.max_uv)
    ) {
      return { min: '', max: '', scale_uv: 1 };
    }
    previousStart = point.timestamp_us;
    previousEnd = point.end_timestamp_us;
    low = Math.min(low, channel.min_uv);
    high = Math.max(high, channel.max_uv);
  }

  const center = centerOnRange ? (low + high) / 2 : 0;
  const scale_uv = commonScaleUv ?? Math.max(1, high - center, center - low) * 1.15;
  const toY = (value: number): number => height / 2 - ((value - center) / scale_uv) * height * 0.44;
  const spanUs = rangeEndUs - rangeStartUs;
  const toX = (timestampUs: number): number => spanUs > 0
    ? Math.min(width, Math.max(0, ((timestampUs - rangeStartUs) / spanUs) * width))
    : width / 2;

  const segmentPath = (kind: 'min_uv' | 'max_uv'): string => points.map((point) => {
    const value = point.channels[channelIndex][kind];
    return `M ${toX(point.timestamp_us).toFixed(1)} ${toY(value).toFixed(1)} L ${toX(point.end_timestamp_us).toFixed(1)} ${toY(value).toFixed(1)}`;
  }).join(' ');

  // Connect extrema inside the same time bucket only. Joining neighbouring
  // buckets would draw a signal across missing samples.
  const range = showRange ? points.map((point) => {
    const { min_uv, max_uv } = point.channels[channelIndex];
    if (min_uv === max_uv) return '';
    const x = toX(point.timestamp_us + (point.end_timestamp_us - point.timestamp_us) / 2);
    return `M ${x.toFixed(1)} ${toY(min_uv).toFixed(1)} V ${toY(max_uv).toFixed(1)}`;
  }).join(' ').trim() : '';

  return {
    ...(range ? { range } : {}),
    min: segmentPath('min_uv'),
    max: segmentPath('max_uv'),
    scale_uv,
  };
}
