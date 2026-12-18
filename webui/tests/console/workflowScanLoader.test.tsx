import { Suspense } from 'react';
import { act, create, type ReactTestRenderer } from 'react-test-renderer';
import { expect, it, vi } from 'vitest';
import { WorkflowScanView } from '../../src/features/workflow/WorkflowPanel';
import { clientDiagnostics } from '../../src/data/clientDiagnostics';

it('contains a failed viewer import and retries the same staged scan in place', async () => {
  const error = vi.spyOn(clientDiagnostics, 'error');
  const load = vi.fn(async () => ({ default: ({ objectId }: { objectId: string }) => <span>{objectId}</span> }))
    .mockRejectedValueOnce(new TypeError('Failed to fetch dynamically imported module'));
  let renderer!: ReactTestRenderer;
  try {
    await act(async () => {
      renderer = create(<Suspense fallback={null}>
        <WorkflowScanView objectId="OBJ_0001" sessionId={null} finished={false} load={load} />
      </Suspense>);
    });
    expect(error).toHaveBeenCalledWith('WORKFLOW_SCAN_VIEW_LOAD_FAILED', expect.stringContaining('Failed to fetch'));
    const retry = renderer.root.findByProps({ role: 'alert' }).findByType('button');
    await act(async () => { retry.props.onClick(); });
    expect(load).toHaveBeenCalledTimes(2);
    expect(renderer.root.findByType('span').children).toEqual(['OBJ_0001']);
  } finally {
    error.mockRestore();
    await act(async () => renderer?.unmount());
  }
});
