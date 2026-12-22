// Display preferences kept in localStorage. Only the refresh interval is
// stored: never credentials, session data or database contents.

export const POLL_INTERVALS = [2000, 5000, 10_000, 30_000] as const;
export const DEFAULT_POLL_INTERVAL = 5000;
const KEY = 'miniredis.pollIntervalMs';

interface StorageLike {
  getItem(key: string): string | null;
  setItem(key: string, value: string): void;
}

function storage(): StorageLike | undefined {
  try {
    return typeof localStorage === 'undefined' ? undefined : localStorage;
  } catch {
    return undefined; // disabled storage throws on access
  }
}

// A stored interval if it is one of the offered values, else the default.
export function loadPollInterval(store: StorageLike | undefined = storage()): number {
  const value = Number(store?.getItem(KEY));
  return (POLL_INTERVALS as readonly number[]).includes(value) ? value : DEFAULT_POLL_INTERVAL;
}

export function savePollInterval(ms: number, store: StorageLike | undefined = storage()): void {
  try {
    store?.setItem(KEY, String(ms));
  } catch {
    // Full or disabled storage: the choice lasts for this page only.
  }
}
