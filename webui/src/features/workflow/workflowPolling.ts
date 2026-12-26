import type { WorkflowStep } from '../../domain/device';

const FAST_STEPS = new Set(['CALIBRATING', 'CALIB_RESULT', 'PLACEMENT', 'RANGING', 'RECORDING', 'STOPPING', 'CALCULATING']);

export function workflowStatusPollDelay(step: WorkflowStep | string | undefined, succeeded: boolean, failures: number): number {
  // RANGING switches the device radio off, so its failures are expected and the link returns by itself.
  if (!succeeded && (step === 'STOPPING' || step === 'RECORDING' || step === 'GPS_PENDING' || step === 'RANGING')) {
    return Math.min(5000, 1000 * 2 ** Math.max(0, failures - 1));
  }
  if (!succeeded) return Math.min(30000, 5000 * (2 ** Math.min(Math.max(failures, 0), 4)));
  return step !== undefined && FAST_STEPS.has(step) ? 1000 : 5000;
}
