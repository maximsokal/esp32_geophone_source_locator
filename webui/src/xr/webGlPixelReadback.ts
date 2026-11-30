import { WebGlStateTracker } from './webGlStateTracker';
import type { TagCaptureProfile } from './xrPerformanceProfiler';

export interface PixelReadbackResult<T> {
  pixels: Uint8Array;
  metadata: T;
}

interface ReadbackSlot<T> {
  buffer: WebGLBuffer;
  sync: WebGLSync | null;
  metadata: T | null;
  sequence: number;
  queuedAt?: number;
}

/**
 * Small WebGL2 PIXEL_PACK_BUFFER ring for camera guidance readback.
 *
 * The XR render callback must never wait for the GPU. enqueue() writes pixels
 * GPU->GPU into a PBO and attaches a fence. poll() uses clientWaitSync(..., 0)
 * and calls getBufferSubData only after the oldest fence has already signalled.
 * If every slot is still in flight, the new advisory RGB frame is dropped.
 * Physical XR depth/fusion is therefore never delayed by camera guidance.
 *
 * PIXEL_PACK_BUFFER binding is preserved internally only around operations that
 * actually bind a PBO (the previous one comes from the state tracker, not from a
 * blocking query). An unsignalled poll performs no bindBuffer calls.
 */
export class NonBlockingRgbaReadback<T> {
  private readonly slots: ReadbackSlot<T>[] = [];
  private readonly output: Uint8Array;
  private nextSequence = 1;
  private disposed = false;

  constructor(
    private readonly gl: WebGL2RenderingContext,
    readonly width: number,
    readonly height: number,
    slotCount = 3,
    private readonly profile?: TagCaptureProfile,
  ) {
    const safeWidth = Number.isFinite(width) ? Math.max(1, Math.floor(width)) : 1;
    const safeHeight = Number.isFinite(height) ? Math.max(1, Math.floor(height)) : 1;
    const byteLength = safeWidth * safeHeight * 4;
    this.output = new Uint8Array(byteLength);
    const requestedSlots = Number.isFinite(slotCount) ? Math.floor(slotCount) : 3;
    const count = Math.max(2, Math.min(4, requestedSlots));
    const previous = WebGlStateTracker.of(gl).pixelPackBuffer;
    try {
      for (let index = 0; index < count; index += 1) {
        const buffer = gl.createBuffer();
        if (buffer === null) throw new Error('Unable to allocate camera pixel-pack buffer.');
        gl.bindBuffer(gl.PIXEL_PACK_BUFFER, buffer);
        gl.bufferData(gl.PIXEL_PACK_BUFFER, byteLength, gl.STREAM_READ);
        this.slots.push({ buffer, sync: null, metadata: null, sequence: 0 });
      }
    } catch (error) {
      for (const slot of this.slots) gl.deleteBuffer(slot.buffer);
      this.slots.length = 0;
      throw error;
    } finally {
      gl.bindBuffer(gl.PIXEL_PACK_BUFFER, previous);
    }
  }

  get pendingCount(): number {
    let count = 0;
    for (const slot of this.slots) if (slot.sync !== null) count += 1;
    return count;
  }

  private releaseSlot(slot: ReadbackSlot<T>): void {
    if (slot.sync !== null) this.gl.deleteSync(slot.sync);
    slot.sync = null;
    slot.metadata = null;
    slot.sequence = 0;
    slot.queuedAt = undefined;
  }

  /** Queue the currently bound READ framebuffer without a CPU readback. */
  enqueue(metadata: T): boolean {
    if (this.disposed) return false;
    const slot = this.slots.find((candidate) => candidate.sync === null);
    if (slot === undefined) {
      this.profile?.record('submitSkipped');
      return false;
    }

    const gl = this.gl;
    const previous = WebGlStateTracker.of(gl).pixelPackBuffer;
    let sync: WebGLSync | null = null;
    const started = this.profile === undefined ? 0 : performance.now();
    try {
      gl.bindBuffer(gl.PIXEL_PACK_BUFFER, slot.buffer);
      gl.readPixels(0, 0, this.width, this.height, gl.RGBA, gl.UNSIGNED_BYTE, 0);
      sync = gl.fenceSync(gl.SYNC_GPU_COMMANDS_COMPLETE, 0);
    } finally {
      gl.bindBuffer(gl.PIXEL_PACK_BUFFER, previous);
    }
    if (sync === null) {
      this.profile?.record('submitSkipped');
      return false;
    }
    this.profile?.record('gpuSubmit', performance.now() - started);

    slot.sync = sync;
    slot.metadata = metadata;
    slot.sequence = this.nextSequence++;
    if (this.profile !== undefined) slot.queuedAt = started;
    return true;
  }

  /**
   * Return the oldest completed frame, or null immediately when it is not ready.
   * GPU commands execute in order, so if the oldest fence has not signalled yet,
   * checking newer slots cannot produce a useful earlier frame.
   */
  poll(destination?: () => Uint8Array): PixelReadbackResult<T> | null {
    if (this.disposed) return null;
    let oldest: ReadbackSlot<T> | null = null;
    for (const slot of this.slots) {
      if (slot.sync === null) continue;
      if (oldest === null || slot.sequence < oldest.sequence) oldest = slot;
    }
    if (oldest === null || oldest.sync === null || oldest.metadata === null) {
      this.profile?.record('pollEmpty');
      return null;
    }

    const gl = this.gl;
    const pollStarted = this.profile === undefined ? 0 : performance.now();
    const status = gl.clientWaitSync(oldest.sync, 0, 0);
    this.profile?.record('fencePoll', performance.now() - pollStarted);
    if (status === gl.TIMEOUT_EXPIRED) {
      this.profile?.record('pollPending');
      return null;
    }
    if (status === gl.WAIT_FAILED) {
      this.profile?.record('pollFailed');
      this.releaseSlot(oldest);
      return null;
    }
    if (status !== gl.ALREADY_SIGNALED && status !== gl.CONDITION_SATISFIED) return null;
    if (oldest.queuedAt !== undefined) this.profile?.record('fenceAge', performance.now() - oldest.queuedAt);

    const metadata = oldest.metadata;
    const previous = WebGlStateTracker.of(gl).pixelPackBuffer;
    try {
      gl.bindBuffer(gl.PIXEL_PACK_BUFFER, oldest.buffer);
      const allocStarted = this.profile === undefined ? 0 : performance.now();
      const pixels = destination === undefined ? this.output : destination();          /* asked only for a finished frame */
      if (destination !== undefined) this.profile?.record('bufferAlloc', performance.now() - allocStarted);
      const copyStarted = this.profile === undefined ? 0 : performance.now();
      gl.getBufferSubData(gl.PIXEL_PACK_BUFFER, 0, pixels);
      this.profile?.record('pboCopy', performance.now() - copyStarted);
      return { pixels, metadata };
    } finally {
      gl.bindBuffer(gl.PIXEL_PACK_BUFFER, previous);
      // A context-loss/readback error must not poison this slot forever.
      this.releaseSlot(oldest);
    }
  }

  dispose(): void {
    if (this.disposed) return;
    this.disposed = true;
    for (const slot of this.slots) {
      this.releaseSlot(slot);
      this.gl.deleteBuffer(slot.buffer);
    }
    this.slots.length = 0;
  }
}
