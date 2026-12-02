import { beforeAll, describe, expect, it } from 'vitest';
import { createElement } from 'react';
import { renderToStaticMarkup } from 'react-dom/server';

import { ScanPointCloudViewport, type Esp32VoxelView } from '../../src/components/ScanPointCloudViewport';
import { encodeVoxelPreviewArtifact, decodeVoxelPreviewArtifact } from '../../src/xr/voxelPreview';
import type { LocalizationSessionGeometry } from '../../src/api/deviceApi';
import type { RegistrationArtifact } from '../../src/xr/fiducial/registrationArtifact';
import type { SensorPlacementMarker, SensorPlacementNode } from '../../src/xr/sensorPlacementScene';
import {
  displayFingerprint,
  scanModeLabel,
  scanViewForMode,
  toggleScanLayer,
  type ScanMode,
  type ScanViewState,
} from '../../src/xr/scanDisplayModes';
import type { ScanPointCloudSnapshot } from '../../src/xr/webxrRuntime';
import { formatDistance, formatNumber } from '../../src/i18n/format';
import { loadUkrainianCatalog, LocaleProvider, translate, type I18nLocale } from '../../src/i18n';

/*
 * The measured 3D search-volume viewport as the operator sees it, rendered
 * on the server: the WebGL layers themselves need a GPU (their mapping is
 * covered by tests/xr/scanViewportScene.test.ts), but the shell, the
 * mode/layer state it exposes and every overlay are plain DOM.
 */

function snapshot(overrides: Partial<ScanPointCloudSnapshot> = {}): ScanPointCloudSnapshot {
  return {
    bounds: { min: [0, 0, 0], max: [2.5, 1.25, 0.8] },
    positions: new Float32Array([0, 0, 0, 1, 1, 0.5]),
    confidence: new Float32Array([0.3, 0.9]),
    tentativePositions: new Float32Array(0),
    tentativeConfidence: new Float32Array(0),
    manualControlPoints: [],
    operatorEdges: [],
    freeAirPositions: new Float32Array([1, 1, 1]),
    unknownCandidatePositions: new Float32Array([1, 1, -1]),
    pointCount: 2,
    knownFreeVoxelCount: 1,
    unknownCandidateVoxelCount: 1,
    tsdfPointCount: 0,
    tsdfPositions: new Float32Array(0),
    tsdfNormals: new Float32Array(0),
    tsdfCoverageConfidence: new Float32Array(0),
    voxelSizeMeters: 0.04,
    occupancyVoxelSizeMeters: 0.18,
    ...overrides,
  } as ScanPointCloudSnapshot;
}

function render(
  view: ScanViewState,
  snap = snapshot(),
  preset: 'perspective' | 'top' | 'front' = 'perspective',
  sensorProps: {
    sensorMarkers?: readonly SensorPlacementMarker[];
    selectedSensorNode?: SensorPlacementNode | null;
    sensorGeometry?: LocalizationSessionGeometry | null;
    registrationArtifact?: RegistrationArtifact | null;
    esp32Voxels?: Esp32VoxelView | null;
    voxelsSelected?: boolean;
  } = {},
  locale: I18nLocale = 'en',
): string {
  return renderToStaticMarkup(createElement(LocaleProvider, { initialLocale: locale }, createElement(ScanPointCloudViewport, {
    snapshot: snap,
    viewCommand: { preset, sequence: 0 },
    display: view.display,
    mode: view.mode,
    ...sensorProps,
  })));
}

const MODES: ScanMode[] = ['quality', 'surface', 'search-volume', 'mesh'];


import { loadLazyI18nCatalog as __loadLazyI18nForDirectTest } from '../../src/i18n';
beforeAll(async () => { await __loadLazyI18nForDirectTest(); });
describe('ScanPointCloudViewport', () => {
  it.each(MODES)('exposes the %s preset and its layer fingerprint', (mode) => {
    const view = scanViewForMode(mode);
    const html = render(view);
    expect(html).toContain(`data-scan-mode="${mode}"`);
    expect(html).toContain(`data-layer-fingerprint="${displayFingerprint(view.display)}"`);
    expect(html).toContain(`${scanModeLabel(mode)} · ${displayFingerprint(view.display).toUpperCase()}`);
  });

  it.each(['en', 'uk'] as const)('renders every source badge count with the %s formatter', async (locale: I18nLocale) => {
    if (locale === 'uk') await loadUkrainianCatalog();
    const html = render(scanViewForMode('search-volume'), snapshot({
      pointCount: 4321, knownFreeVoxelCount: 900, unknownCandidateVoxelCount: 77,
    }), 'perspective', {}, locale);
    expect(html).toContain(`${translate(locale, 'scan.badge.surface')} ${formatNumber(locale, 4321)} · ${translate(locale, 'scan.badge.free')} ${formatNumber(locale, 900)} · ${translate(locale, 'scan.badge.unknown')} ${formatNumber(locale, 77)} · ${translate(locale, 'scan.badge.pins')} ${formatNumber(locale, 0)} · ${translate(locale, 'scan.badge.edges')} ${formatNumber(locale, 0)}`);
  });

  it('shows dimensions only while the dimensions layer is on', () => {
    const view = scanViewForMode('quality');
    expect(render(view)).toContain('X 2.50 m · Y 1.25 m · Z 0.80 m');
    const hidden = toggleScanLayer(view, 'dimensions');
    const html = render(hidden);
    expect(html).not.toContain('scan-dimension-overlay');
    // A hand toggle is labelled as custom, never as the preset it came from.
    expect(html).toContain('data-scan-mode="custom"');
    expect(html).toContain('CUSTOM LAYERS');
  });

  it('shows the mesh status only while the mesh layer is on', () => {
    const tooFew = render(scanViewForMode('mesh'));
    expect(tooFew).toContain('MESH · SCAN MORE FOR CERTIFIED GEOMETRY');
    expect(tooFew).toContain('data-mesh-quality="pending"');
    expect(render(scanViewForMode('search-volume'))).not.toContain('scan-mesh-overlay');
    // Enough certified surfels: the mesh is being built.
    const building = render(scanViewForMode('mesh'), snapshot({ tsdfPointCount: 100000 }));
    expect(building).toContain('MESH · BUILDING…');
  });

  it('tells the operator a provisional tag position is preliminary, and says nothing of the kind for a confirmed one', () => {
    const marker: SensorPlacementMarker = {
      node: 'G3', status: 'visual_only', source: 'apriltag', positionScanM: [0.2, 0.3, 0.95],
      uncertaintyM: 0.02, residualM: null, tagId: 3, details: 'preliminary', provisional: true,
    };
    const provisional = render(scanViewForMode('quality'), snapshot(), 'perspective', { sensorMarkers: [marker], selectedSensorNode: 'G3' });
    expect(provisional).toContain('data-marker-provisional="true"');
    expect(provisional).toContain(translate('en', 'scan.marker_provisional'));
    const confirmed = render(scanViewForMode('quality'), snapshot(), 'perspective', { sensorMarkers: [{ ...marker, provisional: undefined }], selectedSensorNode: 'G3' });
    expect(confirmed).not.toContain('data-marker-provisional');
  });

  it('keeps the operator-facing 3D view shell for every camera preset', () => {
    for (const preset of ['perspective', 'top', 'front'] as const) {
      const html = render(scanViewForMode('quality'), snapshot(), preset);
      expect(html).toContain('aria-label="Measured WebXR rescue search volume"');
      expect(html).toContain('1 finger = orbit · 2 fingers = zoom/pan · X/Y horizontal · Z height');
    }
  });

  it('shows selected sensor details and the unregistered CS geometry inset caption', () => {
    const marker: SensorPlacementMarker = {
      node: 'G1', status: 'anchored', source: 'apriltag', positionScanM: [0.5, 0.2, 0.1],
      uncertaintyM: 0.012, residualM: 0.004, tagId: 1, details: 'Registered channel-sounding geometry.',
    };
    const details = render(scanViewForMode('quality'), snapshot(), 'perspective', {
      sensorMarkers: [marker], selectedSensorNode: 'G1',
    });
    expect(details).toContain(`aria-label="${translate('en', 'scan.selected_sensor_details')}"`);
    expect(details).toContain(`G1 · ${translate('en', 'scan.marker_status.anchored')}`);
    expect(details).toContain(`<dt>${translate('en', 'scan.source')}</dt><dd>${translate('en', 'scan.tag_apriltag')}</dd>`);
    expect(details).toContain(`<dt>${translate('en', 'scan.uncertainty')}</dt><dd>${formatDistance('en', 0.012, 3)}</dd>`);
    expect(details).toContain(`<dt>${translate('en', 'scan.residual')}</dt><dd>${formatDistance('en', 0.004, 3)}</dd>`);
    expect(details).toContain(`<dt>${translate('en', 'scan.tag_id')}</dt><dd>1</dd>`);

    const barometricDetails = render(scanViewForMode('quality'), snapshot(), 'perspective', {
      sensorMarkers: [{ ...marker, source: 'channel_sounding_baro' }], selectedSensorNode: 'G1',
    });
    expect(barometricDetails).toContain(`<dt>${translate('en', 'scan.source')}</dt><dd>${translate('en', 'scan.channel_sounding_baro')}</dd>`);

    const sensorGeometry: LocalizationSessionGeometry = {
      available: true,
      pods: [
        { pod: 0, node_id: 0, computed: true, assigned: true, leveled: true, position_source: 'none', x_mm: 0, y_mm: 0, z_mm: 0 },
        { pod: 1, node_id: 1, computed: true, assigned: true, leveled: true, position_source: 'channel_sounding_baro', x_mm: 1000, y_mm: 0, z_mm: 200 },
      ],
    };
    const invalidRegistration: RegistrationArtifact = {
      schema: 1, source: 'apriltag', family: 'tag36h11', geometry_computed_at_ms: 1, created_at_ms: 1,
      tag_size_m: { '0': 0.032, '1': 0.032, '2': 0.032, '3': 0.032, '4': 0.032 },
      bindings: [], sensor_to_scan: null, mirrored: false, residual_rms_m: 0, threshold_m: 0.01,
      per_node: [], tier: null, valid: false, reason: 'missing_main',
    };
    const inset = render(scanViewForMode('quality'), snapshot(), 'perspective', {
      sensorGeometry, registrationArtifact: invalidRegistration,
    });
    expect(inset).toContain(translate('en', 'scan.unregistered_geometry'));
  });
});

describe('in-canvas camera controls (issue #41)', () => {
  it.each(['en', 'uk'] as const)('shows a compact camera strip with Fit, Reset, Pan and Focus (%s), Focus disabled without a selected sensor', (locale) => {
    const html = render(scanViewForMode('quality'), snapshot(), 'perspective', {}, locale);
    expect(html).toContain(`aria-label="${translate(locale, 'scan.camera.hud_label')}"`);
    for (const action of ['fit', 'reset', 'pan', 'focus']) expect(html).toContain(`data-camera-action="${action}"`);
    for (const key of ['scan.camera.fit', 'scan.camera.reset', 'scan.camera.pan', 'scan.camera.focus'] as const) {
      expect(html).toContain(translate(locale, key));
    }
    expect(html).toMatch(/data-camera-action="focus"[^>]*disabled|disabled=""[^>]*data-camera-action="focus"/);
    expect(html).toContain('aria-pressed="false"');                                  /* Pan mode starts off: one finger rotates */
  });

  describe('ESP32 voxels in place of the scan layers (issue #44)', () => {
    const artifact = decodeVoxelPreviewArtifact(encodeVoxelPreviewArtifact({
      sourceScanCrc32: 7, geometryComputedAtMs: 0n, registration: null, origin: [0, 0, 0], voxelSizeMeters: 0.25, dimensions: [3, 1, 1],
      voxelCount: 3, indexWidth: 2, indices: new Uint32Array([0, 1, 2]), faceMasks: new Uint8Array([0b111111, 0b110011, 0b111101]), coarseningSteps: 0,
    }));

    it.each(['en', 'uk'] as const)('names the representation, the exact counts and the truthful status in the mode label (%s)', (locale) => {
      const html = render(scanViewForMode('mesh'), snapshot(), 'perspective', { esp32Voxels: { kind: 'preview', artifact, status: 'prepared' } }, locale);
      expect(html).toContain(translate(locale, 'scan.representation.esp32_preview'));
      expect(html).toContain(translate(locale, 'scan.voxels.status.prepared'));
      expect(html).toContain('data-voxel-status="prepared"');
      /* 6 + 4 + 5 exposed faces, 3 cells of 0.25 m */
      expect(html).toContain(translate(locale, 'scan.voxels.summary', { cells: formatNumber(locale, 3), size: formatNumber(locale, 0.25, { maximumFractionDigits: 3 }), faces: formatNumber(locale, 15) }));
      expect(html).not.toContain(displayFingerprint(scanViewForMode('mesh').display).toUpperCase());
    });

    it.each(['prepared', 'uploading', 'saved', 'failed', 'stale', 'unavailable'] as const)('shows the %s status as the device state, nothing more', (status) => {
      const html = render(scanViewForMode('mesh'), snapshot(), 'perspective', { esp32Voxels: { kind: 'preview', artifact, status } });
      expect(html).toContain(`data-voxel-status="${status}"`);
      expect(html).toContain(translate('en', `scan.voxels.status.${status}` as 'scan.voxels.status.prepared'));
    });

    it.each(['en', 'uk'] as const)('the solver view names OCCUPIED / FREE counts and says UNKNOWN is not transmitted (%s)', (locale) => {
      const occupancy = {
        header: { schema: 2, frame_id: 'scan-crc32:00000001', voxel_size_m: 0.25, below_surface_m: 0, envelope: null, free_count: 1, occupied_count: 2, saturated: false, created_at_ms: 0, registration: null },
        free: Int16Array.from([3, 0, 0]), occupied: Int16Array.from([0, 0, 0, 1, 0, 0]), restored: new Int16Array(0), legacyRegistrationIgnored: false,
      };
      const html = render(scanViewForMode('mesh'), snapshot(), 'perspective', { esp32Voxels: { kind: 'solver', occupancy, status: 'saved' } }, locale);
      expect(html).toContain(translate(locale, 'scan.representation.esp32_solver'));
      expect(html).toContain(translate(locale, 'scan.solver.summary', { occupied: formatNumber(locale, 2), free: formatNumber(locale, 1), size: formatNumber(locale, 0.25, { maximumFractionDigits: 3 }) }));
      expect(html).toContain(translate(locale, 'scan.solver.unknown_note'));
      expect(html).toContain('data-voxel-kind="solver"');
      expect(html).toContain('data-voxel-status="saved"');
      expect(html).not.toContain('data-restored-cells');
      /* restored cells are named apart from the measured ones (issue #43) */
      const restored = render(scanViewForMode('mesh'), snapshot(), 'perspective',
        { esp32Voxels: { kind: 'solver', occupancy: { ...occupancy, restored: Int16Array.from([2, 0, 0]) }, status: 'saved' } }, locale);
      expect(restored).toContain('data-restored-cells="1"');
      expect(restored).toContain(translate(locale, 'scan.solver.restored_note', { restored: formatNumber(locale, 1) }));
    });

    it('VOX-09: with a voxel representation SELECTED but no voxel data (loading, missing), the scan layers are not drawn and the mesh is not passed off as voxels', () => {
      const withMesh = render(scanViewForMode('mesh'), snapshot());
      expect(withMesh).toContain('scan-mesh-overlay');
      expect(withMesh).toContain('scan-mode-overlay');
      const html = render(scanViewForMode('mesh'), snapshot(), 'perspective', { esp32Voxels: null, voxelsSelected: true });
      expect(html).not.toContain('scan-mesh-overlay');                                            /* no mesh status line */
      expect(html).not.toContain('scan-mode-overlay');                                            /* no surface-mode label */
      expect(html).not.toContain('data-voxel-status');                                            /* and no invented voxel status either */
    });

    it('without the voxels the viewport is unchanged: the usual mode label and no voxel details', () => {
      const html = render(scanViewForMode('mesh'));
      expect(html).not.toContain('scan-voxel-details');
      expect(html).not.toContain('data-voxel-status');
      expect(html).toContain(scanModeLabel('mesh'));
    });
  });

  it.each(['en', 'uk'] as const)('carries the 3D / Top / Front presets in the strip, so no separate toolbar group is needed (%s)', (locale) => {
    const html = render(scanViewForMode('quality'), snapshot(), 'top', {}, locale);
    for (const preset of ['perspective', 'top', 'front']) expect(html).toContain(`data-camera-action="view-${preset}"`);
    expect(html).toContain(translate(locale, 'scan.view.top'));
    expect(html).toContain(translate(locale, 'scan.view.front'));
    expect(html).toMatch(/data-camera-action="view-top"[^>]*aria-pressed="true"|aria-pressed="true"[^>]*data-camera-action="view-top"/);
    expect(html).toMatch(/data-camera-action="view-front"[^>]*aria-pressed="false"|aria-pressed="false"[^>]*data-camera-action="view-front"/);
  });
});
