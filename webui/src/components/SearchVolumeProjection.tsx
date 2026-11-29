import { searchVolumeSceneBounds, type SearchVolumeState } from '../domain/searchVolume';
import { uiTheme } from '../theme';

/** Isometric view of the RAM bounds, independent of scan data and WebGL. */
export function SearchVolumeProjection({ state }: { state: SearchVolumeState }) {
  const bounds = searchVolumeSceneBounds(state);
  if (bounds === null) return null;

  const [width, depth, height] = bounds.max.map((value, axis) => value - bounds.min[axis]);
  const scale = Math.max(width, depth, height);
  if (!(scale > 0) || !Number.isFinite(scale)) return null;
  const x = width / scale;
  const y = depth / scale;
  const z = height / scale;
  const horizontal = Math.sqrt(3) / 2;
  const point = (east: number, north: number, up: number) =>
    `${(east - north) * horizontal},${(east + north) / 2 - up}`;
  const bottom = [point(0, 0, 0), point(x, 0, 0), point(x, y, 0), point(0, y, 0)];
  const top = [point(0, 0, z), point(x, 0, z), point(x, y, z), point(0, y, z)];
  const outline = (corners: string[]) => `M ${corners.join(' L ')} Z`;
  const verticals = z === 0 ? '' : bottom.map((corner, i) => `M ${corner} L ${top[i]}`).join(' ');
  const padding = 0.08;
  const viewBox = [
    -y * horizontal - padding, -z - padding,
    (x + y) * horizontal + padding * 2, (x + y) / 2 + z + padding * 2,
  ].join(' ');

  return (
    <svg data-search-volume-projection="" aria-hidden="true" width="100%" height="144" viewBox={viewBox}>
      <path d={outline(top)} fill={uiTheme.linkMeasuring} fillOpacity={0.16} />
      <path
        d={z === 0 ? outline(top) : `${outline(bottom)} ${outline(top)} ${verticals}`}
        fill="none" stroke={uiTheme.linkMeasuring} strokeWidth={1.5} strokeLinejoin="round" vectorEffect="non-scaling-stroke"
      />
    </svg>
  );
}
