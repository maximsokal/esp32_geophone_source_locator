import type { WebXrRuntime, XrSessionLike } from './webxrRuntime';
import type { DeviceWorkflowStatus } from '../domain/device';

/** Owns one browser grant between the click and the scanner. The runtime outlives scanner mounts. */
export class ScanLaunch {
  private reserved: XrSessionLike | null = null;
  private cancelled = false;
  private handedOff = false;
  private closing: Promise<void> | null = null;
  private readonly onEnd = (): void => {
    this.reserved?.removeEventListener('end', this.onEnd);
    this.reserved = null;
    this.cancelled = true;
  };

  constructor(readonly runtime: WebXrRuntime) {}

  get active(): boolean { return !this.cancelled; }
  get claimed(): boolean { return this.handedOff; }

  async reserve(request: Promise<XrSessionLike>): Promise<boolean> {
    const session = await request;
    if (this.cancelled) {
      await session.end();
      return false;
    }
    this.reserved = session;
    session.addEventListener('end', this.onEnd, { once: true });
    return true;
  }

  claim(): XrSessionLike | null {
    const session = this.reserved;
    if (session === null || this.cancelled) return null;
    this.reserved = null;
    this.handedOff = true;
    session.removeEventListener('end', this.onEnd);
    this.runtime.attach();
    return session;
  }

  close(): Promise<void> {
    if (this.closing !== null) return this.closing;
    this.cancelled = true;
    const session = this.reserved;
    this.reserved = null;
    session?.removeEventListener('end', this.onEnd);
    this.closing = (async () => {
      try { await session?.end(); }
      finally { await this.runtime.dispose(); }
    })();
    return this.closing;
  }
}

export function confirmsScanStart(
  workflow: DeviceWorkflowStatus | undefined, objectId: string, generation: number,
): boolean {
  return workflow?.object_id === objectId && workflow.step === 'SCANNING' &&
    workflow.generation === (((generation + 1) >>> 0) || 1);
}
