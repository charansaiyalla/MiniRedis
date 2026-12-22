// Display helpers. Pure functions, no state.

const UNITS = ['B', 'KiB', 'MiB', 'GiB', 'TiB'] as const;

// 1536 -> "1.5 KiB". Binary units (1 KiB = 1024 bytes), as the OS reports memory.
export function formatBytes(bytes: number): string {
  if (!Number.isFinite(bytes) || bytes < 0) return '—';
  let value = bytes;
  let unit = 0;
  while (value >= 1024 && unit < UNITS.length - 1) {
    value /= 1024;
    unit += 1;
  }
  if (unit === 0) return `${bytes} B`;
  const digits = value < 10 ? 2 : value < 100 ? 1 : 0;
  return `${value.toFixed(digits)} ${UNITS[unit]}`;
}

// 12345 -> "12,345" (fixed locale so the output does not depend on the browser).
export function formatCount(count: number): string {
  return new Intl.NumberFormat('en-US').format(count);
}

// (512, 1024) -> "50.0%". Truncated to one decimal like the engine's INFO
// memory_usage_percent, so both show the same figure. "—" without a limit.
export function formatPercent(part: number, whole: number): string {
  if (!Number.isFinite(part) || !Number.isFinite(whole) || part < 0 || whole <= 0) return '—';
  const tenths = Math.floor((part * 1000) / whole);
  return `${Math.floor(tenths / 10)}.${tenths % 10}%`;
}

export function formatTime(date: Date): string {
  return date.toLocaleTimeString('en-GB', { hour12: false });
}
