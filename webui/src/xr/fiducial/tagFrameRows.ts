/**
 * readPixels delivers the camera image bottom row first; the AprilTag detector reads it top row first. The flip runs in the tag worker, in place: the XR
 * thread hands the buffer over as the GPU wrote it. The pixels the detector sees are the same bytes as before, so poses are unchanged.
 */
export function flipRowsInPlace(rgba: Uint8Array, width: number, height: number): void {
  const rowBytes = width * 4;
  const spare = new Uint8Array(rowBytes);
  for (let top = 0, bottom = height - 1; top < bottom; top += 1, bottom -= 1) {
    const upper = rgba.subarray(top * rowBytes, (top + 1) * rowBytes);
    const lower = rgba.subarray(bottom * rowBytes, (bottom + 1) * rowBytes);
    spare.set(upper);
    upper.set(lower);
    lower.set(spare);
  }
}
