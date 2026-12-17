import { ApiRequestPreemptedError, BulkTransferPreemptedError, loadSessionTagPositions } from '../api/deviceApi';

/** Only repeat the read. Missing tags, recording conflicts and invalid JSON are final for this attempt. */
export async function readScanTags(objectId: string, sessionId: string, cancelled: () => boolean): Promise<string | null> {
  for (let attempt = 0; ; attempt++) {
    try {
      return await loadSessionTagPositions(objectId, sessionId);
    } catch (error) {
      const transient = error instanceof ApiRequestPreemptedError || error instanceof BulkTransferPreemptedError ||
        error instanceof TypeError || (error instanceof Error && /^ESP scan load (network error|timeout|408:|429:|50[0234]:)/.test(error.message));
      if (!transient || cancelled() || attempt >= 2) throw error;
    }
  }
}
