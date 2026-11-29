import type { ReconstructionMethod } from './sparseTsdf';

const KEY = 'geolocator.finalMesh';

/**
 * The mesh shown while nothing was chosen: the low-poly one (Issue #43, accepted on 2026-11-29 with a 10 cm lattice). The TSDF stays in Layers and
 * quality for comparison. The acceptance criteria, including the allowed 0.1 percentage point of coverage below the full TSDF, are checked on the saved
 * phone scans by tests/realscan/lowPolyAcceptance.realscan.ts.
 */
export const DEFAULT_RECONSTRUCTION_METHOD: ReconstructionMethod = 'surface-nets';

/** The operator's stored choice; any other stored value is ignored. */
export function readReconstructionMethod(storage: Pick<Storage, 'getItem'> | null = typeof window === 'undefined' ? null : window.localStorage): ReconstructionMethod {
  try {
    const stored = storage?.getItem(KEY);
    return stored === 'surface-nets' || stored === 'tsdf' ? stored : DEFAULT_RECONSTRUCTION_METHOD;
  } catch { return DEFAULT_RECONSTRUCTION_METHOD; }
}

export function writeReconstructionMethod(method: ReconstructionMethod, storage: Pick<Storage, 'setItem'> | null = typeof window === 'undefined' ? null : window.localStorage): void {
  try { storage?.setItem(KEY, method); } catch { /* a private-mode browser keeps the choice for this page only */ }
}
