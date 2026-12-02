import { render, waitFor } from '@testing-library/react';
import { beforeAll, describe, expect, it, vi } from 'vitest';
import { LiveTagOverlay } from '../../src/components/LiveTagOverlay';
import { loadLazyI18nCatalog } from '../../src/i18n';

beforeAll(async () => { await loadLazyI18nCatalog(); });
import { fuseTagObservations } from '../../src/xr/fiducial/tagObservationFusion';
import { LiveTagTracker } from '../../src/xr/fiducial/liveTagTracker';
import type { WebXrRuntime } from '../../src/xr/webxrRuntime';

/* The runtime is faked only at its projection boundary; the overlay, tracker and geometry are the real ones. */
function fakeRuntime() {
  const camera = { shiftU: 0, visible: true };
  const runtime = {
    projectProjectPointToNormalized: vi.fn((point: readonly [number, number, number]) => (camera.visible
      ? { u: 0.5 + point[0] * 10 + camera.shiftU, v: 0.5 - point[2] * 10, clipDepth: 0, visible: true } : null)),
    getViewRollRadians: vi.fn(() => 0),
  };
  return { camera, runtime: runtime as unknown as WebXrRuntime };
}

function anchored(tracker: LiveTagTracker, tagId = 2, height = 0): void {
  tracker.ingest({
    tagId, corners: [[0.4, 0.6], [0.5, 0.6], [0.5, 0.5], [0.4, 0.5]],
    pose: { ok: true, positionScan: [0, height, -1], rotationScan: [1, 0, 0, 0, 1, 0, 0, 0, 1], reprojectionErrorNorm: 0.001, distanceM: 1 },
    sizeM: 0.032, capturedAtMs: 1,
  });
}
const polygon = (container: HTMLElement, id: number) => container.querySelector(`polygon[data-tag-id="${id}"]`);

describe('LiveTagOverlay', () => {
  it('rotates rendered HUD labels continuously when the camera rolls while screen stays portrait', async () => {
    const tracker = new LiveTagTracker();
    anchored(tracker, 2);
    const runtime = {
      projectProjectPointToNormalized: () => ({ u: 0.5, v: 0.5, clipDepth: 0, visible: true }),
      getViewRollRadians: () => Math.PI / 2,
    } as unknown as WebXrRuntime;
    const { container } = render(<LiveTagOverlay runtime={runtime} tracker={tracker} active evidence={{}} />);
    const label = () => container.querySelector<HTMLElement>('[data-tag-label="G2"]');
    await waitFor(() => expect(label()?.getAttribute('data-roll-deg')).toBe('90.0'));
    expect(label()!.style.transform).toContain('rotate(90.00deg)');
  });

  it('keeps the three-line G4 label off the visible G3 tag above it at 411x891', async () => {
    vi.stubGlobal('innerWidth', 411);
    vi.stubGlobal('innerHeight', 891);
    try {
      const tracker = new LiveTagTracker();
      anchored(tracker, 3);
      anchored(tracker, 4, -0.048);
      const scale = 30 / 0.032;
      const runtime = { projectProjectPointToNormalized: ([x, , z]: readonly number[]) =>
        ({ u: (205 + x * scale) / 411, v: (415 - z * scale) / 891 }) } as unknown as WebXrRuntime;
      const { container } = render(<LiveTagOverlay runtime={runtime} tracker={tracker} active evidence={{}} suggestedTagIds={[4]} />);
      const label = () => container.querySelector<HTMLElement>('[data-tag-label="G4"]');
      await waitFor(() => expect(label()?.textContent).toContain('Hold still'));
      const x = Number.parseFloat(label()!.style.left), bottom = Number.parseFloat(label()!.style.top);
      const width = Number.parseFloat(label()!.style.width);
      expect(x + width / 2 <= 190 || x - width / 2 >= 220 || bottom <= 400 || bottom - 41 >= 430).toBe(true);
    } finally {
      vi.unstubAllGlobals();
    }
  });
  it('shows Fresh fusion evidence and one-position Continue eligibility separately', async () => {
    const tracker = new LiveTagTracker();
    const { runtime } = fakeRuntime();
    anchored(tracker);
    const evidence = fuseTagObservations(Array.from({ length: 3 }, (_, index) => ({
      tagId: 2, positionScan: [0, 0, -1], cameraPosition: [0, 0, 0], capturedAtMs: index,
    })), { minObservations: 3, minIndependentViews: 1 }).byTagId;
    const { container, rerender } = render(<LiveTagOverlay runtime={runtime} tracker={tracker} active evidence={{
      ...evidence, 2: { ...evidence[2]!, confirmed: false },
    }} />);
    const label = () => container.querySelector('[data-tag-label="G2"]')?.textContent;
    await waitFor(() => expect(label()).toContain('3/5 obs · 1/3 pos'));
    expect(label()).toContain('Move sideways');
    const relock = { known: [2, 3], evidenced: [2], consistent: [], support: [] };
    rerender(<LiveTagOverlay runtime={runtime} tracker={tracker} active evidence={evidence} relock={relock} suggestedTagIds={[3]} />);
    expect(label()).toContain('3/3 obs · 1/1 pos');
    expect(label()).toContain('Enough data');
    expect(label()).toContain('Show G3');
    expect(label()).not.toContain('✓');
    expect(polygon(container, 2)?.getAttribute('data-style')).toBe('provisional');
    rerender(<LiveTagOverlay runtime={runtime} tracker={tracker} active evidence={evidence} relock={{ ...relock, consistent: [2] }} />);
    expect(label()).toContain('Agrees');
    expect(polygon(container, 2)?.getAttribute('data-style')).toBe('anchored');

    rerender(<LiveTagOverlay runtime={runtime} tracker={tracker} active evidence={evidence} relock={{ ...relock, support: [2] }} />);
    expect(label()).toContain('✓ · Support');
    rerender(<LiveTagOverlay runtime={runtime} tracker={tracker} active evidence={{
      2: { ...evidence[2]!, inlierCount: 5, independentViewCount: 3 },
    }} relock={{ ...relock, known: [3], evidenced: [] }} />);
    expect(label()).toContain('New: coords set');
    expect(label()).toContain('5/5 obs · 3/3 pos');
    expect(label()).not.toContain('✓');
  });

  it('distinguishes a visible new MAIN, a green spare and adopted support among four REMOTEs', async () => {
    const tracker = new LiveTagTracker({ staleMs: 100 });
    const { runtime } = fakeRuntime();
    for (const id of [0, 1, 2, 3, 4]) anchored(tracker, id);
    const relock = { known: [1, 2, 3, 4], evidenced: [1, 2, 3, 4], consistent: [1, 2, 3, 4], support: [1, 2, 4] };
    const { container, rerender } = render(<LiveTagOverlay runtime={runtime} tracker={tracker} active relock={relock} />);
    await waitFor(() => expect(polygon(container, 0)?.getAttribute('data-style')).toBe('new'));
    expect(container.querySelector('[data-tag-label="MAIN"]')?.textContent).toContain('New tag');
    expect(polygon(container, 3)?.getAttribute('data-style')).toBe('anchored');
    expect(container.querySelector('[data-tag-label="G3"]')?.textContent).toBe('G3');
    expect(container.querySelector('[data-tag-label="G1"]')?.textContent).toBe('G1 ✓');
    rerender(<LiveTagOverlay runtime={runtime} tracker={tracker} active relock={{ ...relock, support: [2, 3, 4] }} />);
    expect(container.querySelector('[data-tag-label="G1"]')?.textContent).toBe('G1');
    expect(container.querySelector('[data-tag-label="G3"]')?.textContent).toBe('G3 ✓');
    tracker.tick(1000);
    await waitFor(() => expect(polygon(container, 0)?.getAttribute('data-style')).toBe('lost'));
  });

  it('draws the anchored tag square with its device name, and follows the camera', async () => {
    const tracker = new LiveTagTracker();
    const { camera, runtime } = fakeRuntime();
    anchored(tracker);
    const { container } = render(<LiveTagOverlay runtime={runtime} tracker={tracker} active />);
    await waitFor(() => expect(polygon(container, 2)).not.toBeNull());
    // BL, BR, TR, TL of a 32 mm square 1 m ahead, through the fake projection.
    expect(polygon(container, 2)!.getAttribute('points')).toBe('34.00,66.00 66.00,66.00 66.00,34.00 34.00,34.00');
    expect(polygon(container, 2)!.getAttribute('data-style')).toBe('anchored');
    expect(container.querySelector('[data-tag-label="G2"]')!.textContent).toBe('G2');
    camera.shiftU = 0.1; // the phone moved: the same world square lands elsewhere on screen
    await waitFor(() => expect(polygon(container, 2)!.getAttribute('points')).toBe('44.00,66.00 76.00,66.00 76.00,34.00 44.00,34.00'));
  });

  it('shows confirmed and lost states with symbols only', async () => {
    const tracker = new LiveTagTracker({ staleMs: 100 });
    const { runtime } = fakeRuntime();
    anchored(tracker);
    const { container } = render(<LiveTagOverlay runtime={runtime} tracker={tracker} active />);
    await waitFor(() => expect(polygon(container, 2)).not.toBeNull());
    tracker.setConfirmed([2]);
    await waitFor(() => expect(polygon(container, 2)!.getAttribute('data-style')).toBe('confirmed'));
    expect(container.querySelector('[data-tag-label="G2"]')!.textContent).toBe('G2 ✓');
    tracker.tick(10_000);
    await waitFor(() => expect(polygon(container, 2)!.getAttribute('data-style')).toBe('lost'));
  });

  it('turns a spatially excluded Fresh marker yellow until it is readmitted', async () => {
    const tracker = new LiveTagTracker({ staleMs: 100 });
    const { runtime } = fakeRuntime();
    anchored(tracker);
    tracker.setConfirmed([2]);
    const { container } = render(<LiveTagOverlay runtime={runtime} tracker={tracker} active />);
    await waitFor(() => expect(polygon(container, 2)?.getAttribute('data-style')).toBe('confirmed'));
    tracker.setConfirmed([], new Set([2]));
    await waitFor(() => expect(polygon(container, 2)?.getAttribute('stroke')).toBe('#f3b84b'));
    expect(container.querySelector('[data-tag-label="G2"]')?.textContent).toBe('G2');
    tracker.tick(200);
    expect(tracker.states()[0]).toMatchObject({status:'LOST',statusBeforeLost:'POSE_ESTIMATED'});
    await waitFor(() => expect(polygon(container, 2)?.getAttribute('data-style')).toBe('lost'));
    anchored(tracker);
    await waitFor(() => expect(polygon(container, 2)?.getAttribute('data-style')).toBe('provisional'));
    expect(container.querySelector('[data-tag-label="G2"]')?.textContent).toBe('G2');
    tracker.setConfirmed([2]);
    await waitFor(() => expect(polygon(container, 2)?.getAttribute('data-style')).toBe('confirmed'));
  });

  it('omits a tag whose corner is behind the camera and draws nothing while inactive', async () => {
    const tracker = new LiveTagTracker();
    const { camera, runtime } = fakeRuntime();
    anchored(tracker);
    camera.visible = false;
    const hidden = render(<LiveTagOverlay runtime={runtime} tracker={tracker} active />);
    await new Promise((resolve) => setTimeout(resolve, 120));
    expect(hidden.container.querySelector('polygon')).toBeNull();
    hidden.unmount();
    const second = fakeRuntime();
    const idle = render(<LiveTagOverlay runtime={second.runtime} tracker={tracker} active={false} />);
    await new Promise((resolve) => setTimeout(resolve, 120));
    expect(idle.container.querySelector('polygon')).toBeNull();
    expect(second.runtime.projectProjectPointToNormalized).not.toHaveBeenCalled();
  });

  it('stops its animation loop when unmounted or deactivated', async () => {
    const tracker = new LiveTagTracker();
    const { runtime } = fakeRuntime();
    anchored(tracker);
    const cancel = vi.spyOn(window, 'cancelAnimationFrame');
    const view = render(<LiveTagOverlay runtime={runtime} tracker={tracker} active />);
    await waitFor(() => expect(polygon(view.container, 2)).not.toBeNull());
    view.rerender(<LiveTagOverlay runtime={runtime} tracker={tracker} active={false} />);
    expect(view.container.querySelector('polygon')).toBeNull();
    expect(cancel).toHaveBeenCalled();
    const calls = (runtime.projectProjectPointToNormalized as unknown as ReturnType<typeof vi.fn>).mock.calls.length;
    await new Promise((resolve) => setTimeout(resolve, 150));
    expect((runtime.projectProjectPointToNormalized as unknown as ReturnType<typeof vi.fn>).mock.calls.length).toBe(calls);
    view.unmount();
  });
});
