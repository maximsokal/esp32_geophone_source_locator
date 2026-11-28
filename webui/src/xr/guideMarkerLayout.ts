/*
 * Where the compact markers of the structural suggestions go on the phone screen. Phone run 2026-11-28 18:42: four large "LINE?" buttons sat on top of
 * each other and over the scene. Screen pixels. A marker never covers an AprilTag outline, a fixed control or another marker; a line that runs along a
 * stronger one is not drawn a second time. A suggestion with no free place keeps its line and gets no marker.
 */

export interface ScreenBox { left: number; top: number; right: number; bottom: number }
export type ScreenPoint = readonly [number, number];

export interface GuideLineCandidate { id: string; a: ScreenPoint; b: ScreenPoint; confidence: number }
export interface GuideCornerCandidate { id: string; at: ScreenPoint }

export interface PlacedGuideLine {
  id: string;
  /** null: every position on the line was taken */
  marker: ScreenPoint | null;
}

export interface GuideMarkerLayout {
  lines: PlacedGuideLine[];
  corners: Set<string>;
  /** Where on each line its marker went (0..1): passed back in, so a marker does not jump between places while the camera moves. */
  positions: Map<string, number>;
}

/** The touch target of a marker; its visible dot is much smaller. */
export const GUIDE_MARKER_HIT_PX = 32;
/** Both ends within this distance of a stronger line: the same edge seen twice. */
export const GUIDE_DUPLICATE_LINE_PX = 18;
const MARKER_POSITIONS: readonly number[] = [0.5, 0.32, 0.68, 0.18, 0.82];
/* the device name drawn above a tag outline, and some air around both */
const TAG_LABEL_PX = 26;
const TAG_MARGIN_PX = 6;

const intersects = (a: ScreenBox, b: ScreenBox): boolean => a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom;
const around = ([x, y]: ScreenPoint, width: number, height: number): ScreenBox => ({ left: x - width / 2, top: y - height / 2, right: x + width / 2, bottom: y + height / 2 });

/** The screen areas of the AprilTags (outline and name) from their outlines in normalised view coordinates. */
export function tagScreenBoxes(quads: ReadonlyArray<{ points: ReadonlyArray<readonly [number, number]> }>, width: number, height: number): ScreenBox[] {
  return quads.filter((quad) => quad.points.length > 0).map((quad) => {
    const xs = quad.points.map(([u]) => u * width), ys = quad.points.map(([, v]) => v * height);
    return { left: Math.min(...xs) - TAG_MARGIN_PX, top: Math.min(...ys) - TAG_LABEL_PX - TAG_MARGIN_PX, right: Math.max(...xs) + TAG_MARGIN_PX, bottom: Math.max(...ys) + TAG_MARGIN_PX };
  });
}

function distanceToSegment([px, py]: ScreenPoint, [ax, ay]: ScreenPoint, [bx, by]: ScreenPoint): number {
  const dx = bx - ax, dy = by - ay;
  const squared = dx * dx + dy * dy;
  const t = squared > 0 ? Math.max(0, Math.min(1, ((px - ax) * dx + (py - ay) * dy) / squared)) : 0;
  return Math.hypot(px - ax - t * dx, py - ay - t * dy);
}

export function layoutGuideMarkers(input: {
  lines: readonly GuideLineCandidate[];
  corners: readonly GuideCornerCandidate[];
  blocked: readonly ScreenBox[];
  previous?: ReadonlyMap<string, number>;
}): GuideMarkerLayout {
  const taken: ScreenBox[] = [...input.blocked];
  const free = (box: ScreenBox): boolean => !taken.some((other) => intersects(box, other));

  /* corners first: they are single points and cannot move */
  const corners = new Set<string>();
  for (const corner of input.corners) {
    const box = around(corner.at, GUIDE_MARKER_HIT_PX, GUIDE_MARKER_HIT_PX);
    if (!free(box)) continue;
    taken.push(box);
    corners.add(corner.id);
  }

  const kept: GuideLineCandidate[] = [];
  const lines: PlacedGuideLine[] = [];
  const positions = new Map<string, number>();
  for (const line of [...input.lines].sort((left, right) => right.confidence - left.confidence || left.id.localeCompare(right.id))) {
    if (kept.some((other) => distanceToSegment(line.a, other.a, other.b) <= GUIDE_DUPLICATE_LINE_PX && distanceToSegment(line.b, other.a, other.b) <= GUIDE_DUPLICATE_LINE_PX)) continue;
    kept.push(line);
    const before = input.previous?.get(line.id);
    let marker: ScreenPoint | null = null;
    for (const t of before === undefined ? MARKER_POSITIONS : [before, ...MARKER_POSITIONS]) {
      const at: ScreenPoint = [line.a[0] + (line.b[0] - line.a[0]) * t, line.a[1] + (line.b[1] - line.a[1]) * t];
      const box = around(at, GUIDE_MARKER_HIT_PX, GUIDE_MARKER_HIT_PX);
      if (!free(box)) continue;
      taken.push(box);
      positions.set(line.id, t);
      marker = at;
      break;
    }
    lines.push({ id: line.id, marker });
  }
  return { lines, corners, positions };
}

/**
 * The centre of the card opened for a selected marker: next to the marker, inside the screen, over no AprilTag or fixed control. null when there is no
 * such place (the caller keeps the card closed rather than cover a tag).
 */
export function placeGuidePopup(marker: ScreenPoint, size: { width: number; height: number }, viewport: { width: number; height: number }, blocked: readonly ScreenBox[]): ScreenPoint | null {
  const gapY = (size.height + GUIDE_MARKER_HIT_PX) / 2;
  const gapX = (size.width + GUIDE_MARKER_HIT_PX) / 2;
  const offsets: ReadonlyArray<readonly [number, number]> = [[0, -gapY], [0, gapY], [gapX, 0], [-gapX, 0], [0, -gapY - 2 * size.height], [0, gapY + 2 * size.height]];
  const own = around(marker, GUIDE_MARKER_HIT_PX, GUIDE_MARKER_HIT_PX);
  for (const [dx, dy] of offsets) {
    const centre: ScreenPoint = [
      Math.max(size.width / 2, Math.min(viewport.width - size.width / 2, marker[0] + dx)),
      Math.max(size.height / 2, Math.min(viewport.height - size.height / 2, marker[1] + dy)),
    ];
    const box = around(centre, size.width, size.height);
    if (!intersects(box, own) && !blocked.some((other) => intersects(box, other))) return centre;
  }
  return null;
}
