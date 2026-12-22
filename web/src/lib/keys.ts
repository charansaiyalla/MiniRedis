// Key Browser helpers. Pure functions.

// The server's filter is a glob (* ? and \ escapes). Text without wildcards
// is searched as a substring, which is what people usually mean; text with
// * or ? is used as typed.
export function filterToPattern(text: string): string {
  const trimmed = text.trim();
  if (trimmed === '') return '';
  if (/[*?]/.test(trimmed)) return trimmed;
  return `*${trimmed.replace(/[\\*?]/g, (character) => `\\${character}`)}*`;
}
