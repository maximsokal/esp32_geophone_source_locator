// Only the next staging viewer may consume these already committed bytes.
// Never use a display copy as evidence for storage, registration or calculation.
let staged: { objectId: string; id: string; bytes: Uint8Array } | undefined;

export function rememberStagedScan(objectId: string, id: string, bytes: Uint8Array): void {
  staged = { objectId, id, bytes };
}

export function takeStagedScan(objectId: string) {
  if (staged?.objectId !== objectId) return;
  const result = staged;
  staged = undefined;
  return result;
}
