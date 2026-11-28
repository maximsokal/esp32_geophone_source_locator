import { describe, expect, it } from 'vitest';

import { GUIDE_MARKER_HIT_PX, layoutGuideMarkers, placeGuidePopup, tagScreenBoxes, type GuideLineCandidate, type ScreenBox, type ScreenPoint } from '../../src/xr/guideMarkerLayout';

const line = (id: string, a: ScreenPoint, b: ScreenPoint, confidence = 0.8): GuideLineCandidate => ({ id, a, b, confidence });
const box = ([x, y]: ScreenPoint): ScreenBox => ({ left: x - GUIDE_MARKER_HIT_PX / 2, top: y - GUIDE_MARKER_HIT_PX / 2, right: x + GUIDE_MARKER_HIT_PX / 2, bottom: y + GUIDE_MARKER_HIT_PX / 2 });
const overlap = (a: ScreenBox, b: ScreenBox): boolean => a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom;

describe('structural suggestion markers (phone run 2026-11-28 18:42: stacked buttons over the AprilTags)', () => {
  it('four suggestions crossing at one spot: no two markers overlap, and the strongest keeps the middle of its line', () => {
    const lines = [
      line('a', [100, 400], [300, 400], 0.84), line('b', [200, 300], [200, 500], 0.82),
      line('c', [120, 330], [280, 470], 0.77), line('d', [280, 330], [120, 470], 0.76),
    ];
    const layout = layoutGuideMarkers({ lines, corners: [], blocked: [] });
    expect(layout.lines.map((entry) => entry.id)).toEqual(['a', 'b', 'c', 'd']);
    expect(layout.lines[0].marker).toEqual([200, 400]);
    const markers = layout.lines.flatMap((entry) => (entry.marker === null ? [] : [box(entry.marker)]));
    expect(markers.length).toBe(4);
    markers.forEach((one, i) => markers.slice(i + 1).forEach((other) => expect(overlap(one, other)).toBe(false)));
  });

  it('the same edge seen twice is drawn once: the stronger one', () => {
    const layout = layoutGuideMarkers({ lines: [line('weak', [101, 405], [299, 395], 0.7), line('strong', [100, 400], [300, 400], 0.9)], corners: [], blocked: [] });
    expect(layout.lines.map((entry) => entry.id)).toEqual(['strong']);
  });

  it('parallel edges apart, and a longer line over a short stronger one, are both kept', () => {
    const apart = layoutGuideMarkers({ lines: [line('a', [100, 400], [300, 400]), line('b', [100, 440], [300, 440])], corners: [], blocked: [] });
    expect(apart.lines.length).toBe(2);
    const longer = layoutGuideMarkers({ lines: [line('short', [150, 400], [200, 400], 0.9), line('long', [50, 400], [350, 400], 0.7)], corners: [], blocked: [] });
    expect(longer.lines.length).toBe(2);
  });

  it('a marker never covers an AprilTag or its name: it moves along the line, and a line wholly under tags keeps its line without a marker', () => {
    const tags = tagScreenBoxes([{ points: [[0.45, 0.49], [0.55, 0.49], [0.55, 0.52], [0.45, 0.52]] }], 400, 800);
    for (const [side, pixels] of Object.entries({ left: 174, top: 360, right: 226, bottom: 422 })) expect(tags[0][side as keyof ScreenBox]).toBeCloseTo(pixels, 6);
    const moved = layoutGuideMarkers({ lines: [line('a', [100, 400], [300, 400])], corners: [], blocked: tags });
    expect(moved.lines[0].marker).not.toBeNull();
    expect(overlap(box(moved.lines[0].marker!), tags[0])).toBe(false);
    const covered = layoutGuideMarkers({ lines: [line('a', [100, 400], [300, 400])], corners: [], blocked: [{ left: 0, top: 0, right: 400, bottom: 800 }] });
    expect(covered.lines).toEqual([{ id: 'a', marker: null }]);
  });

  it('a corner under a tag or another corner is not shown, and lines make way for corners', () => {
    const layout = layoutGuideMarkers({
      lines: [line('a', [100, 400], [300, 400])], corners: [{ id: 'under-tag', at: [50, 50] }, { id: 'one', at: [200, 400] }, { id: 'on-one', at: [210, 405] }],
      blocked: [{ left: 30, top: 30, right: 70, bottom: 70 }],
    });
    expect([...layout.corners]).toEqual(['one']);
    expect(overlap(box(layout.lines[0].marker!), box([200, 400]))).toBe(false);
  });

  it('a marker stays where it was on its line while that place is free', () => {
    const first = layoutGuideMarkers({ lines: [line('a', [100, 400], [300, 400])], corners: [], blocked: [box([200, 400])] });
    const at = first.positions.get('a')!;
    expect(at).not.toBe(0.5);
    const next = layoutGuideMarkers({ lines: [line('a', [110, 400], [310, 400])], corners: [], blocked: [], previous: first.positions });
    expect(next.positions.get('a')).toBe(at);
  });

  it('the card of a selected suggestion opens on the screen, off the marker and off every tag, or not at all', () => {
    const size = { width: 168, height: 40 };
    const viewport = { width: 390, height: 800 };
    const above: ScreenBox = { left: 0, top: 300, right: 390, bottom: 380 };
    const centre = placeGuidePopup([20, 400], size, viewport, [above])!;
    const card = { left: centre[0] - 84, top: centre[1] - 20, right: centre[0] + 84, bottom: centre[1] + 20 };
    expect(card.left).toBeGreaterThanOrEqual(0);
    expect(card.right).toBeLessThanOrEqual(390);
    expect(overlap(card, above)).toBe(false);
    expect(overlap(card, box([20, 400]))).toBe(false);
    expect(placeGuidePopup([200, 400], size, viewport, [{ left: 0, top: 0, right: 390, bottom: 800 }])).toBeNull();
  });
});
