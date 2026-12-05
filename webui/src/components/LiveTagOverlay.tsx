import { clientDiagnostics } from '../data/clientDiagnostics';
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
  relock?: { known: readonly number[]; evidenced: readonly number[]; consistent: readonly number[]; support: readonly number[] };
}

type MarkerStyle = OverlayQuad['style'] | 'new';
type ScreenRect = { left: number; top: number; right: number; bottom: number };
const LABEL_WIDTH = 136;
const LABEL_LINE_HEIGHT = 13;
const LABEL_GAP = 4;
const SCAN_HUD = '.xr-overlay-card, .console-floating-back, .xr-ble-chips';
const STYLES: Record<MarkerStyle, { stroke: string; dash: string | undefined; width: number; opacity: number }> = {
  provisional: { stroke: '#f3b84b', dash: '1.2 1', width: 3, opacity: 0.95 },
  anchored: { stroke: '#4be08f', dash: undefined, width: 3, opacity: 1 },
  confirmed: { stroke: '#36ff9a', dash: undefined, width: 5, opacity: 1 },
  lost: { stroke: '#9aa4b2', dash: '1.2 1.6', width: 2, opacity: 0.55 },
  new: { stroke: '#83d9ff', dash: undefined, width: 3, opacity: 1 },
};

function intersects(a: ScreenRect, b: ScreenRect, gap = 0): boolean {
  return a.left < b.right + gap && a.right > b.left - gap && a.top < b.bottom + gap && a.bottom > b.top - gap;
}

function labelPosition(tag: ScreenRect, width: number, height: number, screen: ScreenRect, obstacles: readonly ScreenRect[]): ScreenRect | null {
  const centre = (tag.left + tag.right) / 2;
  const top = tag.top - LABEL_GAP - height;
  const left = centre - width / 2;
  const rightLimit = screen.right - LABEL_GAP - width;
  const bottomLimit = screen.bottom - LABEL_GAP - height;
  let best: ScreenRect | null = null;
  let distance = Infinity;
  // Try above/below the tag and along its sides. Obstacle edges supply the
  // nearest clear rows on each track, without searching pixel by pixel.
  for (const x of new Set([left, tag.left - width - LABEL_GAP, tag.right + LABEL_GAP, LABEL_GAP, rightLimit]
    .map(x => Math.max(LABEL_GAP, Math.min(x, rightLimit))))) {
    const rows = [top, tag.bottom + LABEL_GAP, LABEL_GAP, bottomLimit];
    for (const obstacle of obstacles) {
      if (x < obstacle.right + LABEL_GAP && x + width > obstacle.left - LABEL_GAP) {
        rows.push(obstacle.top - height - LABEL_GAP, obstacle.bottom + LABEL_GAP);
      }
    }
    for (const y of rows) {
      if (y < LABEL_GAP || y > bottomLimit) continue;
      const rect = { left: x, top: y, right: x + width, bottom: y + height };
      const cost = Math.abs(x - left) + Math.abs(y - top);
      if (cost < distance && !obstacles.some(obstacle => intersects(rect, obstacle, LABEL_GAP))) {
        best = rect;
        distance = cost;
      }
    }
  }
  return best;
}

/**
 * Live tag outlines are reprojected against the current view. Continue distinguishes visible new tags,
 * geometry-confirmed tags and the support of the applied transform. Gray indicates tracking loss.
 */
export function LiveTagOverlay({ runtime, tracker, active, evidence, suggestedTagIds, relock }: Props) {
  const t = useT();
  const [quads, setQuads] = useState<OverlayQuad[]>([]);
  const [rollDeg, setRollDeg] = useState(0);
  const [hud, setHud] = useState<ScreenRect[]>([]);
  const lastKey = useRef('');
  useEffect(() => {
    if (!active) return;
    let controls: Element[] = [];
    const measure = () => setHud(controls.map(control => control.getBoundingClientRect())
      .filter(rect => rect.width > 0 && rect.height > 0));
    const resize = typeof ResizeObserver === 'undefined' ? null : new ResizeObserver(measure);
    const observeControls = () => {
      resize?.disconnect();
      controls = [...document.querySelectorAll(SCAN_HUD)];
      controls.forEach(control => resize?.observe(control));
      measure();
    };
    observeControls();
    // The optional BLE HUD mounts as a direct child. Its moving arrows do not
    // trigger measurements of the fixed controls.
    const overlay = document.querySelector('.xr-immersive-overlay');
    const changes = overlay === null ? null : new MutationObserver(observeControls);
    if (overlay !== null) changes?.observe(overlay, { childList: true });
    window.addEventListener('resize', measure);
    return () => {
      resize?.disconnect();
      changes?.disconnect();
      window.removeEventListener('resize', measure);
    };
  }, [active]);
  useEffect(() => {
    if (!active) { setQuads([]); lastKey.current = ''; return undefined; }
    let raf = 0;
    let lastDraw = 0;
    /* Bounded rotation telemetry (issue #45): one sample per 2 s plus exceptional transitions; never per frame, never camera pixels. */
    let lastSampleMs = Number.NEGATIVE_INFINITY;
    let lastRoll = 0;
    let lastRevolutions = 0;
    let lastTracking = true;
    let lastTrustKey = '|0';
    let lastTrustLogMs = Number.NEGATIVE_INFINITY;
    const sampleRotation = (now: number, rollDeg: number, visibleTagIds: readonly number[]): void => {
      /* Diagnostics must never break the HUD: a runtime without a readable state simply produces no sample. */
      const state = runtime.getState?.();
      if (state === undefined) { lastRoll = rollDeg; return; }
      const revolutions = Math.trunc(rollDeg / 360);
      const jump = Math.abs(rollDeg - lastRoll) > 45;
      const exceptional = jump || revolutions !== lastRevolutions || state.tracking !== lastTracking;
      if (!exceptional && now - lastSampleMs < 2000) { lastRoll = rollDeg; return; }
      lastSampleMs = now;
      const q = state.pose?.orientation ?? null;
      /* The camera optical axis is near vertical: the gravity projection that defines roll degenerates there. */
      const forwardY = q === null ? null : 2 * (q[3] * q[0] - q[1] * q[2]);
      clientDiagnostics.info('XR_ROTATION_SAMPLE', {
        reason: jump ? 'roll_jump' : revolutions !== lastRevolutions ? 'revolution' : state.tracking !== lastTracking ? 'tracking' : 'interval',
        rollDeg: Math.round(rollDeg * 10) / 10, deltaDeg: Math.round((rollDeg - lastRoll) * 10) / 10, revolutions,
        quaternion: q === null ? null : q.map((v) => Math.round(v * 1e4) / 1e4),
        tracking: state.tracking, gravitySingularity: forwardY === null ? null : Math.abs(forwardY) > 0.99, forwardY: forwardY === null ? null : Math.round(forwardY * 1e3) / 1e3,
        visibleTagIds, hudRects: hud.length,
        viewport: { w: window.innerWidth, h: window.innerHeight, vw: window.visualViewport?.width ?? null, vh: window.visualViewport?.height ?? null },
      });
      lastRoll = rollDeg; lastRevolutions = revolutions; lastTracking = state.tracking;
    };
    const frame = (now: number): void => {
      raf = requestAnimationFrame(frame);
      if (now - lastDraw < 33) return;
      lastDraw = now;
      const viewer = runtime.getState?.();
      tracker.setViewerTracking(viewer?.tracking ?? true);
      tracker.setViewerPosition(runtime.getViewPositionXr?.() ?? null);
      /* Bounded HUD diagnostics (issue #45): one line per change of which tags are drawn from the world, at most one per second; never per frame. */
      const untrusted = tracker.states().filter((state) => state.cornersWorld !== null && !state.worldTrusted).map((state) => state.tagId);
      const trustKey = `${untrusted.join(',')}|${tracker.viewerJumps}`;
      if (trustKey !== lastTrustKey && now - lastTrustLogMs >= 1000) {
        lastTrustKey = trustKey; lastTrustLogMs = now;
        clientDiagnostics.info('XR_HUD_WORLD_TRUST', { worldUntrustedTagIds: untrusted, outliersRejected: tracker.outliersRejected, viewerJumps: tracker.viewerJumps, tracking: viewer?.tracking ?? null });
      }
      const next = liveTagOverlayQuads(tracker.states(), (point) => runtime.projectProjectPointToNormalized(point));
      const nextRollDeg = ((runtime.getViewRollRadians?.() ?? 0) * 180) / Math.PI;
      sampleRotation(now, nextRollDeg, next.map((q) => q.tagId));
      const key = `${nextRollDeg.toFixed(1)}|${next.map((q) => `${q.tagId}${q.style}${q.points.map((p) => `${p[0].toFixed(3)},${p[1].toFixed(3)}`).join(';')}`).join('|')}`;
      if (key !== lastKey.current) { lastKey.current = key; setQuads(next); setRollDeg(nextRollDeg); }
    };
    raf = requestAnimationFrame(frame);
    return () => cancelAnimationFrame(raf);
  }, [active, runtime, tracker]);

  const labels = useMemo(() => {
    if (evidence === undefined) return null;
    return TAG_BINDINGS.map(({ tag_id }) => {
      const known = relock?.known.includes(tag_id) ?? false;
      const minimum = known ? RELOCK_MIN_OBSERVATIONS : TAG_CONFIRM_MIN_OBSERVATIONS;
      const minimumPositions = known ? RELOCK_MIN_VIEWS : TAG_CONFIRM_MIN_POSITIONS;
      const tag = evidence[tag_id];
      const inliers = tag?.inlierCount ?? 0;
      const positions = tag?.independentViewCount ?? 0;
      const next = suggestedTagIds?.find(id => id !== tag_id);
      const confirmed = tag?.confirmed === true;
      const evidenceText = t('xr.tag.live.evidence', { inliers, minimum, positions, minimumPositions });
      const findNext = next === undefined ? null : t('xr.tag.live.find', { tag: tagNodeForId(next) });

      if (!known) {
        const status = t(confirmed ? 'xr.tag.live.coordinates_confirmed' : 'xr.tag.live.coordinates_pending');
        const advice = confirmed ? findNext
          : t(positions > 0 && positions < minimumPositions ? 'xr.tag.live.move' : 'xr.tag.live.hold');
        return { evidenceText, status: relock === undefined ? status : t(
          confirmed ? 'xr.tag.live.new_confirmed' : 'xr.tag.live.new_pending',
        ), advice };
      }
      const evidenced = relock?.evidenced.includes(tag_id) ?? false;
      const support = relock?.support.includes(tag_id) ?? false;
      const consistent = relock?.consistent.includes(tag_id) ?? false;
      const status = t(support ? 'xr.tag.live.relock_support'
        : consistent ? 'xr.tag.live.relock_consistent'
          : evidenced ? 'xr.tag.live.relock_evidence' : 'xr.tag.live.relock_pending');
      const advice = evidenced || support || consistent ? findNext : t('xr.tag.live.hold');
      return { evidenceText, status, advice };
    });
  }, [evidence, relock, suggestedTagIds, t]);

  if (!active || quads.length === 0) return null;
  const { innerWidth, innerHeight } = window;
  const screen = { left: 0, top: 0, right: innerWidth, bottom: innerHeight };
  const visible = quads.flatMap((quad) => {
    const xs = quad.points.map(([u]) => u * innerWidth);
    const ys = quad.points.map(([,v]) => v * innerHeight);
    const bounds = { left: Math.min(...xs), top: Math.min(...ys), right: Math.max(...xs), bottom: Math.max(...ys) };
    if (!intersects(bounds, screen)) return [];
    const style: MarkerStyle = quad.style === 'lost' ? 'lost'
      : tracker.isSpatiallyExcluded(quad.tagId) ? 'provisional'
        : relock === undefined ? quad.style
          : relock.support.includes(quad.tagId) ? 'confirmed'
            : relock.consistent.includes(quad.tagId) ? 'anchored'
              : relock.known.includes(quad.tagId) ? 'provisional' : 'new';
    return [{ ...quad, bounds, style }];
  });
  const withAdvice = visible.filter(quad => quad.style !== 'lost' &&
    !tracker.isSpatiallyExcluded(quad.tagId) && labels?.[quad.tagId].advice);
  const coached = suggestedTagIds?.find(id => withAdvice.some(quad => quad.tagId === id)) ?? withAdvice[0]?.tagId;
  const width = Math.min(LABEL_WIDTH, innerWidth - 2 * LABEL_GAP);
  const obstacles = [...hud, ...visible.map(quad => quad.bounds)];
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
        const style = STYLES[quad.style];
        const detail = !tracker.isSpatiallyExcluded(quad.tagId) ? labels?.[quad.tagId] : undefined;
        const showDetail = detail !== undefined && quad.style !== 'lost';
        const advice = showDetail && coached === quad.tagId ? detail.advice : null;
        const excluded = labels !== null && quad.style === 'provisional' && detail === undefined;
        const height = LABEL_LINE_HEIGHT * (1 + Number(showDetail || excluded) + Number(Boolean(advice))) + 2;
        const rollRad = (rollDeg * Math.PI) / 180;
        const absCos = Math.abs(Math.cos(rollRad));
        const absSin = Math.abs(Math.sin(rollRad));
        const rotWidth = width * absCos + height * absSin;
        const rotHeight = width * absSin + height * absCos;
        const position = labelPosition(quad.bounds, rotWidth, rotHeight, screen, obstacles);
        if (position === null) return null;
        obstacles.push(position);
        const cx = (position.left + position.right) / 2;
        const cy = (position.top + position.bottom) / 2;
        return (
          <div
            key={quad.tagId}
            data-tag-label={quad.node}
            data-roll-deg={rollDeg.toFixed(1)}
            style={{
              position: 'absolute', left: cx, top: cy, transform: `translate(-50%, -50%) rotate(${rollDeg.toFixed(2)}deg)`,
              padding: '1px 6px', borderRadius: 8, background: 'rgba(8,14,24,0.72)', color: style.stroke, opacity: style.opacity,
              font: `700 11px/${LABEL_LINE_HEIGHT}px system-ui, sans-serif`, textAlign: 'center',
              width, boxSizing: 'border-box', whiteSpace: 'nowrap',
            }}
          >
            <div>{quad.node}{quad.style === 'confirmed' ? ' ✓' : ''}{showDetail ? ` · ${detail.status}` : quad.style === 'new' ? ` · ${t('xr.relock.new_tag')}` : ''}</div>
            {showDetail && <div>{detail.evidenceText}{advice && <><br />{advice}</>}</div>}
            {excluded && <div>{t('xr.tag.live.excluded')}</div>}
          </div>
        );
      })}
    </div>
  );
}
