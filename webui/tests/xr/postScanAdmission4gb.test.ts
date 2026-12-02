import { describe, expect, it } from 'vitest';

import { evaluatePostScanAdmission } from '../../src/xr/postScanAdmission';
import { deriveDeviceComputeProfile } from '../../src/xr/deviceComputeProfile';
import { makeValidScanSnapshot } from './support/validScanSnapshot';

describe('P0.4 — 4 GB Android post-scan admission', () => {
  it('defers heavy TSDF/viewport materialization while primary durable persistence is active and caps concurrency', () => {
    const profile = deriveDeviceComputeProfile({
      reportedLogicalProcessors: 8,
      reportedDeviceMemoryGiB: 4,
      workerApi: true,
      crossOriginIsolated: false,
      sharedArrayBufferApi: false,
      wasmApi: true,
      wasmSharedMemory: false,
      webGpuApi: false,
      webGpuAdapter: false,
    });
    const snapshot = makeValidScanSnapshot();
    const admission = evaluatePostScanAdmission({
      snapshot,
      profile,
      persistenceBusy: true,
      meshRequested: true,
      aiRequested: false,
      materialization: { good: true, bad: true, freeAir: true, unknownSpace: false, manualPoints: false, dimensions: false },
      generation: 4,
    });
    expect(admission.bytes.workerConcurrency).toBe(1);
  });
});
