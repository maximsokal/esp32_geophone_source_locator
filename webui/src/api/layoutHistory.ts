import { fetchLayoutPage, isRecord, type ApiRequestOptions } from './deviceApi';

export interface LayoutHistoryEntry {
  revision: number;
  source: 'MANUAL_CAL' | 'APRILTAG_LAYOUT';
  xyz_mm: number[];
  scan_frame: string;
  members: number[];
  saved_at_ms: number | null;
  compatible: boolean;
}

export async function fetchLayoutHistory(objectId: string, options: ApiRequestOptions = {}): Promise<LayoutHistoryEntry[]> {
  const result: LayoutHistoryEntry[] = [];
  let cursor = 0;
  let latest: number | undefined;
  const integer = (n: unknown, min: number, max: number): n is number =>
    typeof n === 'number' && Number.isSafeInteger(n) && n >= min && n <= max;
  do {
    const page = await fetchLayoutPage(objectId,cursor,options);
    if (!isRecord(page) || page.object_id !== objectId || !Array.isArray(page.layouts) ||
        !integer(page.latest_revision, 0, 0xffffffff) || !integer(page.next_revision, 0, 0xffffffff) ||
        page.layouts.length > 8 || (page.layouts.length === 0) !== (page.latest_revision === 0) ||
        (latest !== undefined && latest !== page.latest_revision)) throw new Error('Invalid or changed layout history');
    latest = page.latest_revision;
    let expected = cursor || latest;
    for (const entry of page.layouts as unknown[]) {
      if (!isRecord(entry) || !integer(entry.revision, 1, 0xffffffff) || entry.revision !== expected-- ||
          typeof entry.scan_frame !== 'string' || entry.scan_frame.length >= 48 ||
          entry.source !== (entry.scan_frame ? 'APRILTAG_LAYOUT' : 'MANUAL_CAL') ||
          typeof entry.compatible !== 'boolean' ||
          !(entry.saved_at_ms === null || integer(entry.saved_at_ms, 1577836800000, 4102444799999)) ||
          !Array.isArray(entry.xyz_mm) || entry.xyz_mm.length !== 12 || !entry.xyz_mm.every(n => integer(n,-100000,100000)) ||
          !Array.isArray(entry.members) || entry.members.length !== 50 || !entry.members.every(n => integer(n,0,255))) {
        throw new Error('Invalid layout revision');
      }
      result.push(entry as unknown as LayoutHistoryEntry);
    }
    cursor = page.next_revision;
    if (cursor && cursor !== expected) throw new Error('Invalid layout history cursor');
  } while (cursor);
  return result;
}
