import { type ApiRequestOwner, requestLiveWindow } from './deviceApi';
import { isFiniteNumber, isNonNegativeInteger, normalizeSeismicEnvelopePoints, type SeismicSnapshot } from '../domain/device';

/** Validate the four-channel time-window envelope returned for live seismic. */
export function normalizeSeismicSnapshot(value: unknown): SeismicSnapshot {
  if (typeof value !== 'object' || value === null) {
    throw new Error('ESP seismic API returned a non-object payload.');
  }

  const payload = value as Record<string, unknown>;
  const source = payload.source;
  const generation = payload.preview_generation;
  const sampleRate = payload.sample_rate_hz;
  const count = payload.count;
  const frameCount = payload.frame_count;
  const requestedSpanMs = payload.requested_span_ms;
  const spanMs = payload.span_ms;
  const decimationFactor = payload.decimation_factor;
  const bufferedFrames = payload.buffered_frames;
  const totalFrames = payload.total_frames;
  const rawPoints = payload.points;
  const { first_index, last_index, source_stride } = payload;
  const indexed = first_index !== undefined || last_index !== undefined || source_stride !== undefined;

  if (
    typeof source !== 'string' ||
    (generation !== undefined && !isNonNegativeInteger(generation)) ||
    !isFiniteNumber(sampleRate) || sampleRate < 0 ||
    !isNonNegativeInteger(count) ||
    !isNonNegativeInteger(bufferedFrames) ||
    !isNonNegativeInteger(frameCount) || frameCount > bufferedFrames ||
    !isNonNegativeInteger(requestedSpanMs) || requestedSpanMs < 1 ||
    !isNonNegativeInteger(spanMs) ||
    !isNonNegativeInteger(decimationFactor) ||
    (count === 0 ? decimationFactor !== 0 : decimationFactor < 1) ||
    !isNonNegativeInteger(totalFrames) ||
    count > 1200 || count > frameCount ||
    !Array.isArray(rawPoints) || rawPoints.length !== count
  ) {
    throw new Error('ESP seismic API returned an invalid snapshot shape.');
  }
  let indices = {};
  if (indexed) {
    if (!isNonNegativeInteger(first_index) || !isNonNegativeInteger(last_index) ||
      !isNonNegativeInteger(source_stride) || source_stride === 0 ||
      !Number.isSafeInteger(first_index) || !Number.isSafeInteger(last_index) ||
      last_index - first_index !== Math.max(0, frameCount - 1) * source_stride) {
      throw new Error('Invalid preview sample indices.');
    }
    indices = { first_index, last_index, source_stride };
  }
  const points = normalizeSeismicEnvelopePoints(rawPoints, count);

  return {
    ...indices,
    source,
    ...(generation === undefined ? {} : { preview_generation: generation }),
    sample_rate_hz: sampleRate,
    count,
    frame_count: frameCount,
    requested_span_ms: requestedSpanMs,
    span_ms: spanMs,
    decimation_factor: decimationFactor,
    buffered_frames: bufferedFrames,
    total_frames: totalFrames,
    points,
  };
}

let seismicRequest: Promise<SeismicSnapshot> | null = null;

export interface LiveSeismicRequestOptions {
  spanMs?: number;
  maxPoints?: number;
  owner?: ApiRequestOwner;
}

export function fetchSeismic(options: LiveSeismicRequestOptions = {}): Promise<SeismicSnapshot> {
  const coalesce = options.owner === undefined;
  if (coalesce && seismicRequest !== null) return seismicRequest;

  const maxPoints = Math.max(16, Math.min(1200, Math.round(options.maxPoints ?? 220)));
  const spanMs = Math.max(1, Math.min(60000, Math.round(options.spanMs ?? 440)));
  const query = new URLSearchParams({ span_ms: String(spanMs), max_points: String(maxPoints) });
  const rawRequest = requestLiveWindow(query, options).then(normalizeSeismicSnapshot);
  if (!coalesce) return rawRequest;

  let request: Promise<SeismicSnapshot>;
  request = rawRequest.finally(() => {
    if (seismicRequest === request) seismicRequest = null;
  });
  seismicRequest = request;
  return request;
}
