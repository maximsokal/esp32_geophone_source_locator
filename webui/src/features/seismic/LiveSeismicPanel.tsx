import { useEffect, useMemo, useState } from 'react';
import {
  ApiRequestOwnerRetiredError,
  ApiRequestPreemptedError,
  createRequestOwner,
  retireRequestOwner,
} from '../../api/deviceApi';
import { fetchSeismic } from '../../api/liveSeismic';
import type { DeviceNodeLink, Pb2Preview, SeismicSnapshot } from '../../domain/device';
import { useLazyI18n, useLocale, useT } from '../../i18n';
import { formatNumber } from '../../i18n/format';
import { envelopePolylinePoints } from './savedWaveform';
import { NODE_LINK_STATUS_KEYS, nodeLinkClass, waveformLinkStatus } from '../sensors/nodeLinkStatus';

const LIVE_REFRESH_MS = 500;
const LIVE_ERROR_BACKOFF_MIN_MS = 1500;
const LIVE_ERROR_BACKOFF_MAX_MS = 10000;
// Four of the old 320 ms blocks. At 500 Hz each point keeps five samples' extrema.
const LIVE_SPAN_MS = 1280;
const LOW_VARIATION_UV = 5000;

function missingFrames(previous: SeismicSnapshot | null, next: SeismicSnapshot): number {
  if (!previous || previous.preview_generation !== next.preview_generation ||
      previous.sample_rate_hz !== next.sample_rate_hz) return 0;
  return Math.max(0, next.total_frames - next.frame_count - previous.total_frames);
}

interface Props {
  preview?: Pb2Preview;
  /** Current link statuses (status.node_links); presentation only, never changes the waveform data. */
  nodeLinks?: readonly DeviceNodeLink[];
  /** Last status fetch failed: the link colours are the last known. */
  statusStale?: boolean;
}

export default function LiveSeismicPanel({ preview, nodeLinks, statusStale = false }: Props) {
  useLazyI18n();
  const { locale } = useLocale();
  const t = useT();
  const [response, setSnapshot] = useState<SeismicSnapshot | null>(null);
  const [missed, setMissed] = useState(0);
  const [error, setError] = useState<string | null>(null);

  const active = !preview || (!statusStale && preview.state === 'live');
  const generation = preview?.generation;
  const mismatch = response !== null && response.preview_generation !== generation;
  const snapshot = mismatch || !active ? null : response;
  useEffect(() => {
    let previous: SeismicSnapshot | null = null;
    setSnapshot(null);
    setMissed(0);
    setError(null);
    if (!active) return;
    let cancelled = false;
    let timer: number | null = null;
    let consecutiveFailures = 0;
    const owner = createRequestOwner();

    const schedule = (delay: number): void => {
      if (cancelled) return;
      timer = window.setTimeout(() => void refresh(), delay);
    };

    const refresh = async (): Promise<void> => {
      if (cancelled) return;
      if (document.visibilityState !== 'visible') {
        schedule(2000);
        return;
      }

      try {
        const started = performance.now();
        let next = await fetchSeismic({ spanMs: LIVE_SPAN_MS, maxPoints: 128, owner });
        if (cancelled) return;
        // Recover a slow request from the ring once. Do not join across resets.
        const missing = missingFrames(previous, next);
        if (missing && next.sample_rate_hz > 0 && next.buffered_frames > next.frame_count) {
          const spanMs = LIVE_SPAN_MS * 2 + Math.ceil(missing * 1000 / next.sample_rate_hz);
          next = await fetchSeismic({ spanMs, maxPoints: 128, owner });
          if (cancelled) return;
        }
        if (next.preview_generation === generation) {
          const lost = missingFrames(previous, next);
          if (lost) setMissed((n) => n + lost);
          previous = next;
        }
        consecutiveFailures = 0;
        setSnapshot(next);
        setError(null);
        schedule(Math.max(100, LIVE_REFRESH_MS - (performance.now() - started)));
      }
      catch (reason) {
        if (cancelled || reason instanceof ApiRequestOwnerRetiredError) return;
        if (reason instanceof ApiRequestPreemptedError) {
          schedule(LIVE_REFRESH_MS);
          return;
        }
        consecutiveFailures = Math.min(consecutiveFailures + 1, 5);
        if (generation !== undefined) setSnapshot(null);
        setError(reason instanceof Error ? reason.message : String(reason));
        const delay = Math.min(
          LIVE_ERROR_BACKOFF_MAX_MS,
          LIVE_ERROR_BACKOFF_MIN_MS * (2 ** (consecutiveFailures - 1)),
        );
        schedule(delay);
      }
    };

    void refresh();
    return () => {
      cancelled = true;
      if (timer !== null) window.clearTimeout(timer);
      retireRequestOwner(owner);
    };
  }, [active, generation]);

  const lines = useMemo(() => {
    if (!active || snapshot === null || snapshot.points.length === 0) return [];
    const rangeStartUs = snapshot.points[0].timestamp_us;
    const rangeEndUs = snapshot.points[snapshot.points.length - 1].end_timestamp_us;
    return [0, 1, 2, 3].map((channel) => {
      const line = envelopePolylinePoints(snapshot.points, channel, 720, 120, rangeStartUs, rangeEndUs, undefined, true);
      const low = Math.min(...snapshot.points.map((point) => point.channels[channel].min_uv));
      const high = Math.max(...snapshot.points.map((point) => point.channels[channel].max_uv));
      return { ...line, low, high };
    });
  }, [active, snapshot]);

  const source = !preview ? snapshot?.source : statusStale || mismatch || preview.state === 'stale'
    ? t('seismic.preview_stale') : preview.invalid_map ? t('seismic.preview_map')
      : preview.state === 'offline' ? t('seismic.preview_offline')
      : preview.state === 'live' ? 'PB2' : undefined;

  return (
    <section className="console-card seismic-live-card">
      <div className="card-heading">
        <div><span className="eyebrow">{t('seismic.live_heading')}</span><h3>{source ?? t('seismic.waiting_acquisition')}</h3></div>
        <small>{preview && active ? `${preview.rate_hz} Hz · ${preview.age_ms} ms` : !preview && snapshot?.sample_rate_hz ? `${formatNumber(locale, snapshot.sample_rate_hz)} Hz` : '—'}</small>
      </div>
      {error !== null && <p className="console-error">{error}</p>}
      <div className="seismic-stack">
        {[0, 1, 2, 3].map((index) => {
          const linkStatus = waveformLinkStatus(nodeLinks, index);
          const statusKey = linkStatus === null ? undefined : NODE_LINK_STATUS_KEYS[linkStatus];
          const linkLabel = linkStatus === null ? undefined
            : statusKey === undefined ? t('sensors.node_link.unknown', { status: linkStatus }) : t(statusKey);
          return (
          <div className="seismic-row" key={index}>
            <span
              className={`seismic-link seismic-link--${linkStatus === null ? 'unknown' : nodeLinkClass(linkStatus, statusStale)}`}
              title={linkLabel}
            >G{index + 1}{linkLabel === undefined ? null : <span className="sr-only"> {linkLabel}</span>}</span>
            <svg viewBox="0 0 720 120" role="img" aria-label={t('seismic.live_waveform', { number: index + 1 })} preserveAspectRatio="none">
              <line x1="0" y1="60" x2="720" y2="60" className="seismic-zero" />
              {lines[index]?.range && <path d={lines[index].range} className={`saved-seismic-line seismic-range channel-${index + 1}`} />}
              <path d={lines[index]?.min ?? ''} className={`saved-seismic-line saved-min channel-${index + 1}`} />
              <path d={lines[index]?.max ?? ''} className={`saved-seismic-line saved-max channel-${index + 1}`} />
            </svg>
            {lines[index] && <small className="seismic-scale">
              ±{Math.round(lines[index].scale_uv)} µV
              {lines[index].low === lines[index].high
                ? ` · ${t('seismic.preview_flat')} ${Math.round(lines[index].low)} µV`
                : lines[index].high - lines[index].low < LOW_VARIATION_UV
                  ? ` · ${t('seismic.low_variation')}` : ''}
            </small>}
          </div>
          );
        })}
      </div>
      {snapshot?.first_index !== undefined && <small>#{snapshot.first_index}–{snapshot.last_index} · Δ{snapshot.source_stride}</small>}
      {snapshot && missed > 0 && <p className="console-error">{t('seismic.missed_frames', { count: missed })}</p>}
      {preview && active && !mismatch && <div>
        <small>1 s · n={preview.samples} · µV · {t('seismic.preview_gaps')} {preview.gaps}</small>
        {preview.channels.map((c, i) => (
          <div key={i}>
            {t('seismic.preview_channel', {
              channel: i + 1, input: c.input, min: Math.round(c.min_uv), max: Math.round(c.max_uv),
              span: Math.round(c.span_uv), rms: Math.round(c.rms_uv),
            })}
            {c.max_uv === c.min_uv && ` · ${t('seismic.preview_flat')}`}
          </div>
        ))}
      </div>}
      <small>{active && snapshot ? t('seismic.live_frames', { displayed: formatNumber(locale, snapshot.count), total: formatNumber(locale, snapshot.total_frames) }) : t('seismic.no_samples')}</small>
    </section>
  );
}
