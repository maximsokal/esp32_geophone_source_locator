import { screen, fireEvent, waitFor } from '@testing-library/react';
import userEvent from '@testing-library/user-event';
import { expect, it, vi } from 'vitest';
import { ensureLazyI18nCatalog } from '../../src/i18n';
import GeometryEditor from '../../src/features/workflow/GeometryEditor';
import { readyStatus, renderUi } from './setup';

for (const count of [0, 10]) it('edits all four nodes with ' + count + ' failed BLE pairs and submits once', async () => {
  await ensureLazyI18nCatalog();
  const user = userEvent.setup();
  const status = readyStatus();
  const workflow = status.workflow!;
  Object.assign(workflow, { step: 'RANGING_RESULT', object_id: 'OBJ_0001', generation: 5,
    allowed_actions: ['CONFIRM_LAYOUT'], layout: { confirmed: false, tags: false, revision_ms: 0,
      nodes: [1,2,3,4].map(id => ({id, cable: 5000, baro: 0})) } });
  const progress = { started_at_ms: 11, updated_at_ms: 22, complete: true, pairs: Array.from({length: count}, () =>
    ({node_a: 0, node_b: 1, distance_mm: 0, state: 'failed'})) };
  const requests: Record<string, unknown>[] = [];
  vi.stubGlobal('fetch', vi.fn(async (_url: unknown, init?: RequestInit) => {
    requests.push(JSON.parse(String(init?.body)));
    return Response.json({ ok: false, reason: 'stale' });
  }));
  renderUi(<GeometryEditor workflow={workflow} progress={progress as never}
    onSaved={vi.fn()} onRefresh={vi.fn(async () => true)} />, 'en');
  for (const id of [1,2,3,4]) {
    await user.click(screen.getByRole('button', { name: 'G' + id }));
    fireEvent.change(screen.getByLabelText('X (m)'), {target: {value: id % 2 ? '-3' : '3'}});
    fireEvent.change(screen.getByLabelText('Y (m)'), {target: {value: id > 2 ? '-4' : '4'}});
  }
  expect(requests).toHaveLength(0);
  expect(screen.getAllByRole('row')).toHaveLength(11);
  await user.click(screen.getByRole('button', {name: 'Confirm geometry'}));
  await waitFor(() => expect(requests).toHaveLength(1));
  expect(requests[0]).toMatchObject({layout_source: 'MANUAL_CAL', command: 'CONFIRM_LAYOUT', generation: 5,
    ranging_started_at_ms: 11, ranging_updated_at_ms: 22,
    layout_mm: [-3000,4000,0,3000,4000,0,-3000,-4000,0,3000,-4000,0]});
  expect((screen.getByLabelText('Y (m)') as HTMLInputElement).value).toBe('-4');
});
