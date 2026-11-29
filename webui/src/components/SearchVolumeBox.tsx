import { useEffect, useMemo } from 'react';
import * as THREE from 'three';

import { uiTheme } from '../theme';

/**
 * Issue #50: the volume the calculation searches, as one translucent box with edges (never voxels). Corners are in viewport coordinates. It cannot be
 * picked, so it never hides the voxel or sensor under it, and it is left out of the camera fit: the view stays on the scan.
 */
export function SearchVolumeBox({ from, to }: { from: readonly [number, number, number]; to: readonly [number, number, number] }) {
  const size: [number, number, number] = [Math.abs(to[0] - from[0]), Math.abs(to[1] - from[1]), Math.abs(to[2] - from[2])];
  const middle: [number, number, number] = [(from[0] + to[0]) / 2, (from[1] + to[1]) / 2, (from[2] + to[2]) / 2];
  const edges = useMemo(() => {
    const box = new THREE.BoxGeometry(size[0], size[1], size[2]);
    const lines = new THREE.EdgesGeometry(box);
    box.dispose();
    return lines;
  }, [size[0], size[1], size[2]]);
  useEffect(() => () => edges.dispose(), [edges]);
  return <group position={middle} name="search-volume">
    <mesh renderOrder={1} raycast={() => null}>
      <boxGeometry args={size} />
      {/* the far faces only: seen from inside the box the near ones would tint the whole scan twice */}
      <meshBasicMaterial color={uiTheme.linkMeasuring} transparent opacity={0.07} depthWrite={false} side={THREE.BackSide} />
    </mesh>
    <lineSegments geometry={edges} renderOrder={2} raycast={() => null}>
      <lineBasicMaterial color={uiTheme.linkMeasuring} transparent opacity={0.65} />
    </lineSegments>
  </group>;
}
