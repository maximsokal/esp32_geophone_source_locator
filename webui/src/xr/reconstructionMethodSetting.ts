import type { ReconstructionMethod } from './sparseTsdf';

const KEY = 'geolocator.finalMesh';

/**
 * The mesh shown while nothing was chosen. Issue #43: it becomes 'surface-nets' once the low-poly mesh has passed acceptance; until then the TSDF stays,
 * and either can be chosen in Layers and quality.
 */
export const DEFAULT_RECONSTRUCTION_METHOD: ReconstructionMethod = 'tsdf';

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
