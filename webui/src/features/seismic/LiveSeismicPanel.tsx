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
/* Peak-to-peak level below which a channel shows converter noise only. An unconnected AD7606 input measured up to
 * 13 codes, about 2 mV on the 5 V range; a tapped geophone gives volts. */
const NO_SIGNAL_SPAN_UV = 5000;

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
  const [error, setError] = useState<string | null>(null);

  const active = !preview || (!statusStale && preview.state === 'live');
  const generation = preview?.generation;
  const mismatch = response !== null && response.preview_generation !== generation;
  const snapshot = mismatch || !active ? null : response;
  useEffect(() => {
    setSnapshot(null);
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
        const next = await fetchSeismic({ spanMs: 440, maxPoints: 220, owner });
        if (cancelled) return;
        consecutiveFailures = 0;
        setSnapshot(next);
        setError(null);
        schedule(LIVE_REFRESH_MS);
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
    const draw = (channel: number, scaleUv?: number) => envelopePolylinePoints(
      snapshot.points,
      channel,
      720,
      120,
      rangeStartUs,
      rangeEndUs,
      scaleUv,
    );
    /* One scale for all four channels: scaled alone, the noise of a dead input looks like a signal. */
    const scaleUv = Math.max(...[0, 1, 2, 3].map((channel) => draw(channel).scale_uv));
    return [0, 1, 2, 3].map((channel) => {
      const line = draw(channel, scaleUv);
      const quiet = line.max !== '' &&
        Math.max(...snapshot.points.map((point) => point.channels[channel].max_uv)) -
        Math.min(...snapshot.points.map((point) => point.channels[channel].min_uv)) < NO_SIGNAL_SPAN_UV;
      return { ...line, quiet };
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
              <path d={lines[index]?.min ?? ''} className={`saved-seismic-line saved-min channel-${index + 1}`} />
              <path d={lines[index]?.max ?? ''} className={`saved-seismic-line saved-max channel-${index + 1}`} />
            </svg>
            {lines[index]?.quiet && <small className="seismic-quiet">{t('seismic.no_signal')}</small>}
          </div>
          );
        })}
      </div>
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
