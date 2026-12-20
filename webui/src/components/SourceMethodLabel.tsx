import { useEffect, useMemo } from 'react';
import * as THREE from 'three';
import { uiTheme } from '../theme';

/** Labels stay camera-facing and own only their canvas texture. */
export function SourceMethodLabel({ method, planar, height, row = 0, fixedSize = false }: {
  method: string; planar?: boolean; height: number; row?: number; fixedSize?: boolean;
}) {
  const label = planar === undefined ? method : method + (planar ? ' · 2D' : ' · 3D');
  const texture = useMemo(() => {
    if (typeof document === 'undefined') return null;
    const canvas = document.createElement('canvas');
    const context = canvas.getContext('2d');
    if (!context) return null;
    const font = '600 28px system-ui, sans-serif';
    context.font = font;
    canvas.width = Math.min(2048, Math.ceil(context.measureText(label).width) + 24);
    canvas.height = 44;
    context.font = font;
    context.fillStyle = uiTheme.header;
    context.fillRect(0, 0, canvas.width, canvas.height);
    context.fillStyle = uiTheme.text;
    context.textBaseline = 'middle';
    context.fillText(label, 12, 22, canvas.width - 24);
    const map = new THREE.CanvasTexture(canvas);
    map.colorSpace = THREE.SRGBColorSpace;
    return map;
  }, [label]);
  useEffect(() => () => texture?.dispose(), [texture]);
  if (!texture) return null;
  return <sprite name={label} position={[0, height * (1.7 + row * 1.1), 0]}
    scale={[height * texture.image.width / 44, height, 1]} center={fixedSize ? [.5, -.25] : [.5, .5]} renderOrder={85}>
    <spriteMaterial map={texture} sizeAttenuation={!fixedSize} depthTest={false} depthWrite={false} transparent />
  </sprite>;
}
