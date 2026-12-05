import { defineConfig } from '@playwright/test';
import base from './playwright.config';

export default defineConfig(base, {
  testMatch: ['network.spec.ts', 'i18n-lazy-network.spec.ts', 'checkpoint-recovery.spec.ts', 'hud-rotation.spec.ts', 'hud-drift.spec.ts', 'tracking-and-crash-diagnostics.spec.ts', 'objects-workflow.spec.ts', 'seismic.spec.ts', 'workflow.spec.ts', 'workflow-journey.spec.ts', 'workflow-device-faults.spec.ts', 'workflow-scan-paths.spec.ts', 'scan-distance-refinement.spec.ts', 'scanner-loading.spec.ts', 'continue-relock.spec.ts', 'continue-away.spec.ts', 'merge-212551.spec.ts', 'merge-234829.spec.ts'],
  timeout: 45_000,
  use: { ...base.use, screenshot: { mode: 'on', fullPage: true } },
  outputDir: '../.test-build/ui-network/results',
  reporter: [['line'], ['json', { outputFile: '../.test-build/ui-network/playwright.json' }],
    ['html', { outputFolder: '../.test-build/ui-network/html', open: 'never' }]],
  metadata: { ...base.metadata, selection: 'HTTP faults/recovery, Objects, seismic, workflow and lazy-scanner lifecycle',
    expectedTests: 151, reproduce: 'cd webui; npm run test:ui:network' },
});
