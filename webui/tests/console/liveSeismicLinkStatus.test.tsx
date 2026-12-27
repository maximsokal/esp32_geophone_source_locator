import { beforeAll, describe, expect, it } from 'vitest';
import { createElement } from 'react';
import { renderToStaticMarkup } from 'react-dom/server';
import type { DeviceNodeLink, GeophoneCalibration } from '../../src/domain/device';
import LiveSeismicPanel from '../../src/features/seismic/LiveSeismicPanel';
import { nodeLinkClass, waveformLinkStatus } from '../../src/features/sensors/nodeLinkStatus';
import { ensureLazyI18nCatalog, loadUkrainianCatalog, LocaleProvider, translate, type I18nLocale } from '../../src/i18n';

const links: DeviceNodeLink[] = [
  { channel: 4, node: 'G4', status: 'MEASURING' },
  { channel: 1, node: 'G1', status: 'NOT_CONNECTED' },
  { channel: 3, node: 'G3', status: 'READY' },
  { channel: 2, node: 'G2', status: 'CONNECTED' },
];

function live(locale: I18nLocale, nodeLinks: DeviceNodeLink[] | undefined, statusStale = false, calibration?: GeophoneCalibration): string {
  return renderToStaticMarkup(createElement(LocaleProvider, { initialLocale: locale },
    createElement(LiveSeismicPanel, { nodeLinks, statusStale, calibration })));
}

/* The class of the label of one graph row, e.g. "G2" -> "seismic-link seismic-link--ready". */
function labelClass(html: string, label: string): string | undefined {
  return html.match(new RegExp(`<span class="(seismic-link[^"]*)"[^>]*>${label}`))?.[1];
}

beforeAll(async () => { await loadUkrainianCatalog(); await ensureLazyI18nCatalog(); });

describe('Live graph link status (TFT parity: API channel n -> waveform n-1)', () => {
  it.each(['en', 'uk'] as const)('reports only the current electrical calibration even before preview data arrives in %s', locale => {
    const done: GeophoneCalibration = { state: 'calibrated', progress: 100,
      channels: Array(4).fill({ fault: 0, gain: 1000, offset_mv: 3, noise_mv: 0.6, resistance_ohm: 270, peak_mv: 87,
        nonlinearity_mv: 5, clip_positive_mv: 3380, clip_negative_mv: -3400, steady_mv: 43, path_mv: 2600 }) };
    const positive = translate(locale, 'seismic.calibration.done');
    const negative = translate(locale, 'seismic.calibration.missing');
    expect(live(locale, links)).toContain(negative);
    expect(live(locale, links, false, done)).toContain(positive);
    expect(live(locale, links, true, done)).not.toContain(positive);
    expect(live(locale, links, false, { ...done, state: 'pending' })).toContain(negative);
    const failedHtml = live(locale, links, false, { ...done, state: 'failed' });
    expect(failedHtml).toContain(translate(locale, 'seismic.calibration.failed'));
    expect(failedHtml).toContain('class="console-error"');
    expect(live(locale, links, false, { ...done, state: 'unavailable' })).toContain(translate(locale, 'seismic.calibration.unavailable'));
    expect(live(locale, links, false, { ...done, state: 'running', progress: 42 })).toContain(translate(locale, 'seismic.calibration.running', { percent: 42 }));
  });

  it('maps 1-based channel to 0-based waveform regardless of array order', () => {
    expect([0, 1, 2, 3].map((i) => waveformLinkStatus(links, i)))
      .toEqual(['NOT_CONNECTED', 'CONNECTED', 'READY', 'MEASURING']);
    expect([0, 1, 2, 3].map((i) => waveformLinkStatus([...links].reverse(), i)))
      .toEqual(['NOT_CONNECTED', 'CONNECTED', 'READY', 'MEASURING']);
  });

  it('does not guess for missing, duplicated or out-of-range channels', () => {
    const odd: DeviceNodeLink[] = [
      { channel: 0, node: 'X', status: 'READY' },
      { channel: 2, node: 'G2', status: 'READY' },
      { channel: 2, node: 'G2b', status: 'MEASURING' },
      { channel: 9, node: 'Y', status: 'READY' },
    ];
    expect([0, 1, 2, 3].map((i) => waveformLinkStatus(odd, i))).toEqual([null, null, null, null]);
    expect(waveformLinkStatus(undefined, 0)).toBeNull();
  });

  it('keeps stale or unknown statuses out of green/blue', () => {
    expect(nodeLinkClass('READY', false)).toBe('ready');
    expect(nodeLinkClass('READY', true)).toBe('unknown');
    expect(nodeLinkClass('MEASURING', true)).toBe('unknown');
    expect(nodeLinkClass('NOT_CONNECTED', true)).toBe('not-connected');
    expect(nodeLinkClass('BOGUS', false)).toBe('unknown');
  });

  it.each(['en', 'uk'] as const)('colours and names every graph label by its link in %s', (locale) => {
    const html = live(locale, links);
    expect(labelClass(html, 'G1')).toBe('seismic-link seismic-link--not-connected');
    expect(labelClass(html, 'G2')).toBe('seismic-link seismic-link--connected');
    expect(labelClass(html, 'G3')).toBe('seismic-link seismic-link--ready');
    expect(labelClass(html, 'G4')).toBe('seismic-link seismic-link--measuring');
    expect(html).toContain(translate(locale, 'sensors.node_link.measuring'));
  });

  it('shows no link colour without status, and neutral READY when stale', () => {
    const none = live('en', undefined);
    for (const g of ['G1', 'G2', 'G3', 'G4']) expect(labelClass(none, g)).toBe('seismic-link seismic-link--unknown');
    const stale = live('en', links, true);
    expect(labelClass(stale, 'G1')).toBe('seismic-link seismic-link--not-connected');
    expect(labelClass(stale, 'G3')).toBe('seismic-link seismic-link--unknown');
    expect(labelClass(stale, 'G4')).toBe('seismic-link seismic-link--unknown');
  });
});
