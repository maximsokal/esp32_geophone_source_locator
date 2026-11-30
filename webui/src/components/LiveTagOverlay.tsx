import { useEffect, useMemo, useRef, useState } from 'react';

import { liveTagOverlayQuads, type LiveTagTracker, type OverlayQuad } from '../xr/fiducial/liveTagTracker';
import { TAG_BINDINGS, tagNodeForId } from '../xr/fiducial/tagBindings.gen';
import { RELOCK_MIN_OBSERVATIONS, RELOCK_MIN_VIEWS } from '../xr/fiducial/continuationRelocalization';
import { TAG_CONFIRM_MIN_OBSERVATIONS, TAG_CONFIRM_MIN_POSITIONS, type TagObservationFusion } from '../xr/fiducial/tagObservationFusion';
import type { WebXrRuntime } from '../xr/webxrRuntime';
import { useT } from '../i18n';

interface Props {
  runtime: WebXrRuntime;
  tracker: LiveTagTracker;
  active: boolean;
  evidence?: TagObservationFusion['byTagId'];
  suggestedTagIds?: readonly number[];
  relock?: { known: readonly number[]; eligible?: readonly number[]; confirmed: readonly number[]; support: readonly number[] };
}

type MarkerStyle = OverlayQuad['style'] | 'new';
const STYLES: Record<MarkerStyle, { stroke: string; dash: string | undefined; width: number; opacity: number }> = {
  provisional: { stroke: '#f3b84b', dash: '1.2 1', width: 3, opacity: 0.95 },
  anchored: { stroke: '#4be08f', dash: undefined, width: 3, opacity: 1 },
  confirmed: { stroke: '#36ff9a', dash: undefined, width: 5, opacity: 1 },
  lost: { stroke: '#9aa4b2', dash: '1.2 1.6', width: 2, opacity: 0.55 },
  new: { stroke: '#83d9ff', dash: undefined, width: 3, opacity: 1 },
};

/**
 * Live tag outlines are reprojected against the current view. Continue distinguishes visible new tags,
 * geometry-confirmed tags and the support of the applied transform. Gray indicates tracking loss.
 */
export function LiveTagOverlay({ runtime, tracker, active, evidence, suggestedTagIds, relock }: Props) {
  const t = useT();
  const [quads, setQuads] = useState<OverlayQuad[]>([]);
  const lastKey = useRef('');
  useEffect(() => {
    if (!active) { setQuads([]); lastKey.current = ''; return undefined; }
    let raf = 0;
    let lastDraw = 0;
    const frame = (now: number): void => {
      raf = requestAnimationFrame(frame);
      if (now - lastDraw < 33) return;
      lastDraw = now;
      const next = liveTagOverlayQuads(tracker.states(), (point) => runtime.projectProjectPointToNormalized(point));
      const key = next.map((q) => `${q.tagId}${q.style}${q.points.map((p) => `${p[0].toFixed(3)},${p[1].toFixed(3)}`).join(';')}`).join('|');
      if (key !== lastKey.current) { lastKey.current = key; setQuads(next); }
    };
    raf = requestAnimationFrame(frame);
    return () => cancelAnimationFrame(raf);
  }, [active, runtime, tracker]);

  const labels = useMemo(() => {
    if (evidence === undefined) return null;
    const minimum = relock === undefined ? TAG_CONFIRM_MIN_OBSERVATIONS : RELOCK_MIN_OBSERVATIONS;
    const minimumPositions = relock === undefined ? TAG_CONFIRM_MIN_POSITIONS : RELOCK_MIN_VIEWS;
    return TAG_BINDINGS.map(({ tag_id }) => {
      const tag = evidence[tag_id];
      const inliers = tag?.inlierCount ?? 0;
      const positions = tag?.independentViewCount ?? 0;
      const next = suggestedTagIds?.find(id => id !== tag_id);
      const confirmed = tag?.confirmed === true;
      const evidenceText = t('xr.tag.live.evidence', { inliers, minimum, positions, minimumPositions });
      const findNext = next === undefined ? null : t('xr.tag.live.find', { tag: tagNodeForId(next) });

      if (relock === undefined) {
        const status = t(confirmed ? 'xr.tag.live.coordinates_confirmed' : 'xr.tag.live.coordinates_pending');
        const advice = confirmed ? findNext
          : t(positions > 0 && positions < minimumPositions ? 'xr.tag.live.move' : 'xr.tag.live.hold');
        return { evidenceText, status, advice };
      }
      const known = relock.known.includes(tag_id);
      const eligible = relock.eligible?.includes(tag_id) === true;
      const support = relock.support.includes(tag_id);
      const status = t(support ? 'xr.tag.live.relock_support'
        : !known ? 'xr.relock.new_tag'
          : eligible ? 'xr.tag.live.relock_eligible' : 'xr.tag.live.relock_pending');
      const advice = !known || eligible ? findNext : t('xr.tag.live.hold');
      return { evidenceText, status, advice };
    });
  }, [evidence, relock, suggestedTagIds, t]);

  if (!active || quads.length === 0) return null;
  const visible = quads.map((quad) => {
    if (quad.style === 'lost') return quad;
    if (tracker.isSpatiallyExcluded(quad.tagId)) return { ...quad, style: 'provisional' as const };
    if (relock === undefined) return quad;
    const style: MarkerStyle = relock.support.includes(quad.tagId) ? 'confirmed'
      : relock.confirmed.includes(quad.tagId) ? 'anchored'
        : relock.known.includes(quad.tagId) ? 'provisional' : 'new';
    return { ...quad, style };
  });
  return (
    <div className="xr-live-tags" data-testid="xr-live-tags" style={{ position: 'fixed', inset: 0, zIndex: 47, pointerEvents: 'none' }} aria-hidden="true">
      <svg viewBox="0 0 100 100" preserveAspectRatio="none" style={{ position: 'absolute', inset: 0, width: '100%', height: '100%' }}>
        {visible.map((quad) => {
          const style = STYLES[quad.style];
          return (
            <polygon
              key={quad.tagId}
              data-tag-id={quad.tagId}
              data-style={quad.style}
              points={quad.points.map(([u, v]) => `${(u * 100).toFixed(2)},${(v * 100).toFixed(2)}`).join(' ')}
              fill="rgba(0,0,0,0)"
              stroke={style.stroke}
              strokeWidth={style.width}
              strokeDasharray={style.dash}
              strokeOpacity={style.opacity}
              strokeLinejoin="round"
              vectorEffect="non-scaling-stroke"
            />
          );
        })}
      </svg>
      {visible.map((quad) => {
        const top = quad.points.reduce((best, point) => (point[1] < best[1] ? point : best), quad.points[0]);
        const style = STYLES[quad.style];
        const detail = !tracker.isSpatiallyExcluded(quad.tagId) ? labels?.[quad.tagId] : undefined;
        const showDetail = detail !== undefined && quad.style !== 'lost';
        return (
          <div
            key={quad.tagId}
            data-tag-label={quad.node}
            style={{
              position: 'absolute', left: `${top[0] * 100}%`, top: `${top[1] * 100}%`, transform: 'translate(-50%, calc(-100% - 4px))',
              padding: '1px 6px', borderRadius: 8, background: 'rgba(8,14,24,0.72)', color: style.stroke, opacity: style.opacity,
              font: '700 13px system-ui, sans-serif', textAlign: 'center',
              width: 'max-content', maxWidth: 'min(15rem, 65vw)',
            }}
          >
            <div>{quad.node}{quad.style === 'confirmed' ? ' ✓' : ''}{showDetail ? ` · ${detail.status}` : quad.style === 'new' ? ` · ${t('xr.relock.new_tag')}` : ''}</div>
            {showDetail && <div>{detail.evidenceText}{detail.advice && <><br />{detail.advice}</>}</div>}
            {labels !== null && quad.style === 'provisional' && detail === undefined && <div>{t('xr.tag.live.excluded')}</div>}
          </div>
        );
      })}
    </div>
  );
}
