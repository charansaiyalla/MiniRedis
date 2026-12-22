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

// 1530 -> "1.53 ms", 12.4 -> "12.4 µs", 2_500_000 -> "2.50 s".
export function formatMicros(micros: number | undefined): string {
  if (micros === undefined || !Number.isFinite(micros) || micros < 0) return '—';
  const [value, unit] = micros >= 1e6 ? [micros / 1e6, 's'] : micros >= 1e3 ? [micros / 1e3, 'ms'] : [micros, 'µs'];
  const digits = value < 10 ? 2 : value < 100 ? 1 : 0;
  return `${value.toFixed(digits)} ${unit}`;
}

// 1234.5 -> "1,235/s"; 0.25 -> "0.25/s".
export function formatRate(perSecond: number | undefined, unit = ''): string {
  if (perSecond === undefined || !Number.isFinite(perSecond) || perSecond < 0) return '—';
  const text = perSecond >= 100 ? formatCount(Math.round(perSecond)) : perSecond.toFixed(perSecond >= 10 ? 1 : 2);
  return `${text}${unit}/s`;
}

// 93784 -> "1d 2h 3m"; 59 -> "59s".
export function formatDuration(totalSeconds: number): string {
  if (!Number.isFinite(totalSeconds) || totalSeconds < 0) return '—';
  const seconds = Math.floor(totalSeconds);
  const days = Math.floor(seconds / 86400);
  const hours = Math.floor((seconds % 86400) / 3600);
  const minutes = Math.floor((seconds % 3600) / 60);
  if (days > 0) return `${days}d ${hours}h ${minutes}m`;
  if (hours > 0) return `${hours}h ${minutes}m`;
  if (minutes > 0) return `${minutes}m ${seconds % 60}s`;
  return `${seconds}s`;
}

// Remaining TTL: 1500 -> "2s" (rounded up, as the TTL command does).
export function formatTtl(ms: number | null): string {
  if (ms === null) return 'none';
  return formatDuration(Math.ceil(ms / 1000));
}
