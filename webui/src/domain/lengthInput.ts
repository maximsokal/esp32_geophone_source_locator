export function metresText(metres: number, locale: 'uk' | 'en'): string {
  const text = String(metres);
  return locale === 'uk' ? text.replace('.', ',') : text;
}

/** A new measurement uses one decimal place. Never run a stored value through this parser. */
export function lengthInput(text: string, kind: 'distance' | 'cable'): number | null {
  const match = /^(\d+)(?:[.,](\d))?$/.exec(text);
  if (!match) return null;
  const tenths = Number(match[1]) * 10 + Number(match[2] ?? 0);
  if (!Number.isSafeInteger(tenths) || tenths < 1) return null;
  if (kind === 'cable') return tenths <= 1000 ? tenths / 10 : null;
  return tenths <= 21474836 ? tenths * 100 : null;
}
