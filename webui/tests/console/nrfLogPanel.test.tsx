import { beforeAll, afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { createElement } from 'react';
import { act, create, type ReactTestInstance, type ReactTestRenderer } from 'react-test-renderer';

const api = vi.hoisted(() => ({
  fetchNrfLogs: vi.fn(),
  createRequestOwner: vi.fn(),
  retireRequestOwner: vi.fn(),
  sendControl: vi.fn(),
  actualApi: null as unknown,
}));
vi.mock('../../src/api/deviceApi', async (importOriginal) => {
  const actual = await importOriginal<typeof import('../../src/api/deviceApi')>();
  api.actualApi = actual;
  api.createRequestOwner.mockImplementation(() => actual.createRequestOwner());
  api.retireRequestOwner.mockImplementation((owner: object) => actual.retireRequestOwner(owner));
  return {
    ...actual,
    fetchNrfLogs: api.fetchNrfLogs,
    createRequestOwner: api.createRequestOwner,
    retireRequestOwner: api.retireRequestOwner,
    sendControl: api.sendControl,
  };
});

import NrfLogPanel, { NRF_LOG_PANEL_I18N_KEYS, nrfLogsCsv, nrfLogsJson } from '../../src/features/nrflog/NrfLogPanel';
import { NRF_LOG_EVENTS } from '../../src/features/nrflog/nrfLogEvents.gen';
import type { DeviceStatus, NrfLogNodeSummary, NrfLogPage, NrfLogRecord } from '../../src/domain/device';
import { en as enCore } from '../../src/i18n/catalog.en.gen';
import { enLazy } from '../../src/i18n/catalog.en.lazy.gen';
import { uk as ukCore } from '../../src/i18n/catalog.uk.gen';
import { ukLazy } from '../../src/i18n/catalog.uk.lazy.gen';
import type { I18nKey } from '../../src/i18n';

const en = { ...enCore, ...enLazy } as Record<I18nKey, string>;
const uk = { ...ukCore, ...ukLazy } as Record<I18nKey, string>;

const sample = (overrides: Partial<NrfLogRecord> = {}): NrfLogRecord => ({
  token: 'opaque-token-1', boot_id: 11, seq: 1, uptime_ms: 100, esp_rx_uptime_ms: 120,
  event_id: 1, severity: 1, subsystem: 1, arg0: 0, arg1: 0, ...overrides,
});

const summary = (overrides: Partial<NrfLogNodeSummary> = {}): NrfLogNodeSummary => ({
  node: 'remote2', channel: 2, present: true, logs_unsupported: false, boot_id: 11,
  stored: 1, warn_count: 0, error_count: 0, fatal_count: 0, wire_gap_total: 0,
  local_drop_total: 0, overwritten_total: 0, ...overrides,
});

const status = (...nodes: NrfLogNodeSummary[]): DeviceStatus => ({ nrf_logs: nodes } as unknown as DeviceStatus);

const okPage = (records: NrfLogRecord[], overrides: Partial<NrfLogPage> = {}) => ({
  ok: true as const,
  value: {
    ok: true as const,
    node: 'remote2' as const,
    channel: 2,
    records,
    next_token: records.at(-1)?.token ?? null,
    reset: false,
    counters: { overwritten_total: 10, lost_internal_total: 20, wire_gap_total: 30, local_drop_total: 40 },
    logs_unsupported: false,
    boot_id: 11,
    ...overrides,
  },
});

function text(node: ReactTestInstance | string | number): string {
  return typeof node === 'string' || typeof node === 'number'
    ? String(node)
    : node.children.map((child) => text(child as ReactTestInstance | string | number)).join(' ');
}

let renderer: ReactTestRenderer | undefined;
let rendererMounted = false;

async function mount(nodeStatus: DeviceStatus = status(summary())): Promise<ReactTestRenderer> {
  await act(async () => {
    renderer = create(createElement(NrfLogPanel, { status: nodeStatus }));
    rendererMounted = true;
  });
  return renderer!;
}

function unmount(view: ReactTestRenderer | undefined = renderer): void {
  if (view === undefined || !rendererMounted) return;
  act(() => view.unmount());
  rendererMounted = false;
  if (renderer === view) renderer = undefined;
}

beforeEach(() => {
  vi.useFakeTimers();
  vi.stubGlobal('IS_REACT_ACT_ENVIRONMENT', true);
  vi.stubGlobal('window', {
    setTimeout: (callback: () => void, delay: number) => globalThis.setTimeout(callback, delay),
    clearTimeout: (id: number) => globalThis.clearTimeout(id),
  });
  api.fetchNrfLogs.mockReset().mockResolvedValue(okPage([]));
  api.sendControl.mockReset().mockResolvedValue({ ok: true, action: 'scan_remote_sensors', request_id: 1234 });
  const actual = api.actualApi as typeof import('../../src/api/deviceApi');
  api.createRequestOwner.mockClear().mockImplementation(() => actual.createRequestOwner());
  api.retireRequestOwner.mockClear().mockImplementation((owner: object) => actual.retireRequestOwner(owner));
});

afterEach(() => {
  try {
    unmount();
  } finally {
    rendererMounted = false;
    renderer = undefined;
    vi.useRealTimers();
    vi.unstubAllGlobals();
    vi.restoreAllMocks();
  }
});


import { loadLazyI18nCatalog as __loadLazyI18nForDirectTest } from '../../src/i18n';
beforeAll(async () => { await __loadLazyI18nForDirectTest(); });
describe('nRF log panel', () => {
  it('queues a scan for the selected remote and shows its request ID', async () => {
    const view = await mount();
    const button = view.root.findAllByType('button').find((item) => text(item) === en['nrf_log.panel.scan']);
    expect(button).toBeDefined();
    await act(async () => { button!.props.onClick(); });
    expect(api.sendControl).toHaveBeenCalledWith('scan_remote_sensors', { channel: 2 });
    expect(text(view.root)).toContain('Scan request 1234 queued');
  });

  it('reports scan admission failure', async () => {
    api.sendControl.mockRejectedValueOnce(new Error('offline'));
    const view = await mount();
    const button = view.root.findAllByType('button').find((item) => text(item) === en['nrf_log.panel.scan']);
    await act(async () => { button!.props.onClick(); });
    expect(text(view.root)).toContain(en['nrf_log.panel.scan_failed']);
  });

  it('reports a later ESP32 dispatch failure', async () => {
    api.sendControl.mockResolvedValueOnce({ ok: true, request_id: 1234 })
      .mockResolvedValueOnce({ ok: true, pending: false, dispatch_error: -1 });
    const view = await mount();
    const button = view.root.findAllByType('button').find((item) => text(item) === en['nrf_log.panel.scan']);
    await act(async () => { button!.props.onClick(); });
    await act(async () => { await vi.advanceTimersByTimeAsync(1000); });
    expect(api.sendControl).toHaveBeenLastCalledWith('sensor_scan_dispatch', { request_id: 1234 });
    expect(text(view.root)).toContain(en['nrf_log.panel.scan_failed']);
  });

  it('pages forward with the opaque next token and replaces records on reset', async () => {
    const first = sample({ token: 'opaque/first', event_id: 1 });
    const second = sample({ token: 'opaque/second', seq: 2, event_id: 6 });
    const resetRecord = sample({ token: 'opaque/new-boot', boot_id: 12, seq: 1, event_id: 7 });
    api.fetchNrfLogs
      .mockResolvedValueOnce(okPage([first], { next_token: first.token }))
      .mockResolvedValueOnce(okPage([second], { next_token: second.token }))
      .mockResolvedValueOnce(okPage([resetRecord], { next_token: resetRecord.token, reset: true, boot_id: 12 }));

    const view = await mount();
    expect(text(view.root)).toContain('Device booted');
    expect(api.fetchNrfLogs).toHaveBeenNthCalledWith(1, 'remote2', undefined, 200, expect.objectContaining({ owner: expect.any(Object) }));

    await act(async () => { await vi.advanceTimersByTimeAsync(2000); });
    expect(api.fetchNrfLogs).toHaveBeenNthCalledWith(2, 'remote2', first.token, 200, expect.objectContaining({ owner: expect.any(Object) }));
    expect(text(view.root)).toContain('Network role assigned');

    await act(async () => { await vi.advanceTimersByTimeAsync(2000); });
    expect(api.fetchNrfLogs).toHaveBeenNthCalledWith(3, 'remote2', second.token, 200, expect.objectContaining({ owner: expect.any(Object) }));
    expect(text(view.root)).toContain('Log history changed; reloaded the oldest available records.');
    expect(text(view.root)).toContain('Network role lost');
    expect(text(view.root)).not.toContain('Device booted');
  });

  it('filters by inclusive minimum severity', async () => {
    api.fetchNrfLogs.mockResolvedValue(okPage([
      sample({ token: 'info', event_id: 1, severity: 1 }),
      sample({ token: 'error', event_id: 8, severity: 3 }),
    ]));
    const view = await mount();
    expect(text(view.root)).toContain('Device booted');
    expect(text(view.root)).toContain('IMU fault detected');

    const filter = view.root.findByProps({ 'aria-label': 'Minimum log severity' });
    act(() => filter.props.onChange({ target: { value: '3' } }));
    expect(text(view.root)).not.toContain('Device booted');
    expect(text(view.root)).toContain('IMU fault detected');
  });

  it('keeps unknown event and subsystem values and raw arguments visible', async () => {
    api.fetchNrfLogs.mockResolvedValue(okPage([sample({ event_id: 65000, subsystem: 255, arg0: 1234, arg1: 5678 })]));
    const view = await mount();
    expect(text(view.root)).toContain('Unknown event #65000');
    expect(text(view.root)).toContain('#255');
    expect(text(view.root)).toContain('arg0: Unknown value (1234), arg1: Unknown value (5678)');
  });

  it('renders decoded event arguments and exposes unsigned raw args in the tooltip', async () => {
    api.fetchNrfLogs.mockResolvedValue(okPage([sample({ event_id: 3, arg0: 0x07, arg1: 6 })]));
    const view = await mount();
    expect(text(view.root)).toContain('Message type: 0x00000007, Decoder error: Bad CRC (6)');
    const argsCell = view.root.findAllByType('td').find((cell) => typeof cell.props.title === 'string');
    expect(argsCell?.props.title).toBe('Raw arg0: 7; arg1: 6');
  });
  it('shows radio measurements and explicitly unavailable noise and antenna hardware state', async () => {
    api.fetchNrfLogs.mockResolvedValue(okPage([
      sample({ token: 'rf1', event_id: 34, subsystem: 5, arg0: 42, arg1: 0xf804b0c4 }),
      sample({ token: 'rf2', seq: 2, event_id: 35, subsystem: 5, arg0: 42, arg1: 0x4223c032 }),
      sample({ token: 'rf3', seq: 3, event_id: 36, subsystem: 5, arg0: 7, arg1: 0x804bf221 }),
    ]));
    const view = await mount();
    const output = text(view.root);
    expect(output).toContain('Local mean CS RSSI (dBm): -60');
    expect(output).toContain('Peer selected CS TX (dBm): -8');
    expect(output).toContain('Antenna configuration issue: Observed');
    expect(output).toContain('Physical antenna health: Unknown');
    expect(output).toContain('Measured noise floor (dBm): Not available');
    expect(output).toContain('CS synchronization missing: 1');
  });

  it('renders the four loss counters independently', async () => {
    api.fetchNrfLogs.mockResolvedValue(okPage([], {
      counters: { overwritten_total: 101, lost_internal_total: 202, wire_gap_total: 303, local_drop_total: 404 },
    }));
    const view = await mount();
    expect(view.root.findAllByType('dd').map(text)).toEqual(['101', '202', '303', '404']);
  });

  it('shows the unsupported-firmware message and stops polling', async () => {
    api.fetchNrfLogs.mockResolvedValue(okPage([], { logs_unsupported: true }));
    const view = await mount();
    expect(text(view.root)).toContain("This node's firmware does not support logs");
    await act(async () => { await vi.advanceTimersByTimeAsync(5000); });
    expect(api.fetchNrfLogs).toHaveBeenCalledTimes(1);
  });

  it('inserts a reboot separator when the page boot id changes', async () => {
    api.fetchNrfLogs
      .mockResolvedValueOnce(okPage([sample({ token: 'before', boot_id: 11 })], { boot_id: 11 }))
      .mockResolvedValueOnce(okPage([sample({ token: 'after', boot_id: 12, seq: 1 })], { boot_id: 12 }));
    const view = await mount();
    await act(async () => { await vi.advanceTimersByTimeAsync(2000); });
    expect(view.root.findAllByProps({ className: 'nrf-log-reboot' })).toHaveLength(1);
    expect(text(view.root)).toContain('Node rebooted');
  });

  it('exports the currently loaded records as JSON and escaped CSV', async () => {
    const record = sample({ token: 'token,"one"' });
    api.fetchNrfLogs.mockResolvedValue(okPage([record]));
    const blobs: Blob[] = [];
    const anchors: Array<{ href: string; download: string; click: ReturnType<typeof vi.fn>; remove: ReturnType<typeof vi.fn> }> = [];
    vi.stubGlobal('URL', {
      createObjectURL: vi.fn((blob: Blob) => { blobs.push(blob); return `blob:${blobs.length}`; }),
      revokeObjectURL: vi.fn(),
    });
    vi.stubGlobal('document', {
      visibilityState: 'visible',
      addEventListener: vi.fn(),
      removeEventListener: vi.fn(),
      body: { appendChild: vi.fn() },
      createElement: vi.fn(() => {
        const anchor = { href: '', download: '', click: vi.fn(), remove: vi.fn() };
        anchors.push(anchor);
        return anchor;
      }),
    });
    const view = await mount();
    const buttons = view.root.findAllByType('button');

    act(() => buttons.find((button) => text(button) === 'Export JSON')?.props.onClick());
    expect(anchors[0].download).toBe('nrf-logs-remote2.json');
    expect(JSON.parse(await blobs[0].text())).toEqual([record]);

    act(() => buttons.find((button) => text(button) === 'Export CSV')?.props.onClick());
    expect(anchors[1].download).toBe('nrf-logs-remote2.csv');
    const csv = await blobs[1].text();
    expect(csv.split('\r\n')[0]).toBe('"token","boot_id","seq","uptime_ms","esp_rx_uptime_ms","event_id","severity","subsystem","arg0","arg1","arguments_decoded"');
    expect(csv).toContain('"Reset cause bits (0 = unknown): 0x00000000, Boot ID fallback: Not used (0)"');
    expect(csv).toContain('"token,""one"""');
    expect(anchors.every((anchor) => anchor.click.mock.calls.length === 1 && anchor.remove.mock.calls.length === 1)).toBe(true);
    expect(nrfLogsJson([record])).toBe(JSON.stringify([record], null, 2));
    expect(nrfLogsCsv([record], (key) => en[key])).toBe(csv);
  });

  it('pauses polling while the document is hidden and resumes when visible', async () => {
    let visibilityChange: (() => void) | undefined;
    const documentStub = {
      visibilityState: 'visible',
      addEventListener: (_event: string, listener: () => void) => { visibilityChange = listener; },
      removeEventListener: vi.fn(),
    };
    vi.stubGlobal('document', documentStub);
    const view = await mount();
    expect(api.fetchNrfLogs).toHaveBeenCalledTimes(1);

    documentStub.visibilityState = 'hidden';
    act(() => visibilityChange?.());
    await act(async () => { await vi.advanceTimersByTimeAsync(5000); });
    expect(api.fetchNrfLogs).toHaveBeenCalledTimes(1);

    documentStub.visibilityState = 'visible';
    await act(async () => { visibilityChange?.(); });
    expect(api.fetchNrfLogs).toHaveBeenCalledTimes(2);
    await act(async () => { await vi.advanceTimersByTimeAsync(2000); });
    expect(api.fetchNrfLogs).toHaveBeenCalledTimes(3);
    unmount(view);
  });

  it('retires the active read on unmount without showing a request failure or updating state', async () => {
    const actualApi = api.actualApi as typeof import('../../src/api/deviceApi');
    let signal!: AbortSignal;
    const fetchMock = vi.fn((url: string, init?: RequestInit) => {
      if (url.startsWith('/api/nrf/logs?')) {
        signal = init?.signal as AbortSignal;
        return new Promise<Response>((_resolve, reject) => {
          signal.addEventListener('abort', () => reject(new DOMException('Aborted', 'AbortError')), { once: true });
        });
      }
      return Promise.resolve(new Response('{}', { status: 200 }));
    });
    vi.stubGlobal('fetch', fetchMock);
    api.fetchNrfLogs.mockImplementation((node, after, limit, options) => actualApi.fetchNrfLogs(node, after, limit, options));
    const consoleError = vi.spyOn(console, 'error').mockImplementation(() => undefined);

    const view = await mount();
    await act(async () => { await Promise.resolve(); });
    expect(signal).toBeDefined();
    expect(view.root.findAllByProps({ role: 'alert' })).toHaveLength(0);
    const request = api.fetchNrfLogs.mock.results[0]?.value as Promise<unknown>;
    const retiredOwner = api.createRequestOwner.mock.results[0]?.value;
    expect((api.fetchNrfLogs.mock.calls[0]?.[3] as { owner?: object } | undefined)?.owner).toBe(retiredOwner);
    const rejection = expect(request).rejects.toBeInstanceOf(actualApi.ApiRequestOwnerRetiredError);
    const queuedOwner = actualApi.createRequestOwner();
    const queuedRead = actualApi.fetchLocalizationRuns('OBJ_0001', 'S000001', { owner: queuedOwner });
    expect(fetchMock).toHaveBeenCalledTimes(1);

    unmount(view);
    await rejection;
    /* The minimal mock listing decodes with the documented defaults (absent lists are empty). */
    await expect(queuedRead).resolves.toEqual({ runs: [], picks: [], partial_error: false, partial_errors: [] });

    expect(signal.aborted).toBe(true);
    expect(api.retireRequestOwner).toHaveBeenCalledTimes(1);
    expect(api.retireRequestOwner).toHaveBeenCalledWith(retiredOwner);
    expect(api.retireRequestOwner.mock.calls[0]?.[0]).toBe(retiredOwner);
    expect(fetchMock).toHaveBeenCalledTimes(2);
    /* react-test-renderer prints its own deprecation notice once per process: ignore only that. */
    expect(consoleError.mock.calls.filter(([message]) => !String(message).includes('react-test-renderer is deprecated'))).toEqual([]);
  }, 1500);

  it('includes every nrf_log key used by the panel and generated event lookup in EN and UK', () => {
    const eventKeys = Object.values(NRF_LOG_EVENTS).map((event) => `nrf_log.event.${event.name.toLowerCase()}` as I18nKey);
    for (const key of [...NRF_LOG_PANEL_I18N_KEYS, ...eventKeys]) {
      expect(en[key], `${key} English`).toBeTruthy();
      expect(uk[key], `${key} Ukrainian`).toBeTruthy();
    }
  });

  it('shows only present nodes and nodes with stored records', async () => {
    api.fetchNrfLogs.mockResolvedValue(okPage([]));
    const view = await mount(status(
      summary({ node: 'main', channel: null, present: false, stored: 0 }),
      summary({ node: 'remote0', channel: 0, present: false, stored: 2 }),
      summary({ node: 'remote2', channel: 2, present: true, stored: 0 }),
    ));
    const selector = view.root.findByProps({ 'aria-label': 'Select nRF log node' });
    expect(selector.findAllByType('option').map(text)).toEqual(['Pod 1', 'Pod 3']);
  });
});
