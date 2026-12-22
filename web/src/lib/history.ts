// Command history for the console: in memory only (commands can contain
// values the user would not want written to disk).

export const HISTORY_LIMIT = 200;

// Adds a command, skipping a repeat of the last one and keeping at most
// HISTORY_LIMIT entries.
export function addToHistory(history: string[], commandLine: string): string[] {
  if (commandLine.trim() === '' || history[history.length - 1] === commandLine) return history;
  const next = [...history, commandLine];
  return next.length > HISTORY_LIMIT ? next.slice(next.length - HISTORY_LIMIT) : next;
}

// One Up/Down step. index undefined = editing a new line (below the newest).
export function recallStep(
  history: string[],
  index: number | undefined,
  direction: 'up' | 'down',
): { index: number | undefined; line: string } {
  if (history.length === 0) return { index: undefined, line: '' };
  if (direction === 'up') {
    const next = index === undefined ? history.length - 1 : Math.max(0, index - 1);
    return { index: next, line: history[next] ?? '' };
  }
  if (index === undefined) return { index: undefined, line: '' };
  const next = index + 1;
  if (next >= history.length) return { index: undefined, line: '' };
  return { index: next, line: history[next] ?? '' };
}
