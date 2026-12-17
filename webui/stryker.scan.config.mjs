import { readFileSync } from 'node:fs';

// Keep mutation targets tied to the actual guards even when imports move.
function range(file, start, end = start) {
  const lines = readFileSync(file, 'utf8').split('\n');
  const first = lines.findIndex(line => line.includes(start));
  const last = lines.findIndex((line, index) => index >= first && line.includes(end));
  if (first < 0 || last < 0) throw new Error(`Missing scan mutation target in ${file}: ${start}`);
  return `${file}:${first + 1}-${last + 1}:${lines[last].length}`;
}

const viewer = 'src/features/workflow/WorkflowScanView.tsx';
export default {
  testRunner: 'vitest',
  testFiles: ['tests/console/deviceApiScan.test.ts', 'tests/console/workflowScanView.test.tsx'],
  mutate: [
    range('src/api/deviceApi.ts', 'const bytes = new Uint8Array(await response.arrayBuffer())', 'throw new Error(`ESP scan load network error'),
    range(viewer, 'const transient = reason instanceof Error', 'reason instanceof ApiRequestPreemptedError)) throw reason'),
    range(viewer, 'if (decoded.snapshot.pointCount <= 0)'),
  ],
  // TS 7 lacks the legacy config parser used by Stryker 10. Vite handles
  // TSX via its React plugin. Run all three tsc gates outside this sandbox.
  ignorePatterns: ['tsconfig*.json', 'dist', 'tests/e2e/snapshots', 'coverage', 'playwright-report', 'test-results'],
  concurrency: 2,
  reporters: ['clear-text', 'json'],
  jsonReporter: { fileName: '../.test-build/stryker-scan.json' },
};
