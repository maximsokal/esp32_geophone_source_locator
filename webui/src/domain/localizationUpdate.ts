let changes: EventTarget | undefined;

export function notifyLocalizationChanged(objectId: string, sessionId: string) {
  changes?.dispatchEvent(new Event(JSON.stringify([objectId, sessionId])));
}

export function watchLocalization(objectId: string | null, sessionId: string | null, onChange: () => void) {
  const name = JSON.stringify([objectId, sessionId]);
  changes ??= new EventTarget();
  changes.addEventListener(name, onChange);
  return () => changes?.removeEventListener(name, onChange);
}
