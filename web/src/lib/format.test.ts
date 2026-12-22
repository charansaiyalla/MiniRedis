import assert from 'node:assert/strict';
import { describe, it } from 'node:test';

import { formatBytes, formatCount, formatDuration, formatMicros, formatPercent, formatRate, formatTtl } from './format.ts';

describe('formatBytes', () => {
  it('formats bytes with binary units', () => {
    assert.equal(formatBytes(0), '0 B');
    assert.equal(formatBytes(1023), '1023 B');
    assert.equal(formatBytes(1024), '1.00 KiB');
    assert.equal(formatBytes(1536), '1.50 KiB');
    assert.equal(formatBytes(50 * 1024), '50.0 KiB');
    assert.equal(formatBytes(7_200_768), '6.87 MiB');
    assert.equal(formatBytes(512 * 1024 * 1024), '512 MiB');
  });

  it('handles invalid input', () => {
    assert.equal(formatBytes(-1), '—');
    assert.equal(formatBytes(Number.NaN), '—');
  });
});

describe('formatCount', () => {
  it('groups thousands', () => {
    assert.equal(formatCount(0), '0');
    assert.equal(formatCount(12345), '12,345');
  });
});

describe('formatPercent', () => {
  it('truncates to one decimal, like INFO memory_usage_percent', () => {
    assert.equal(formatPercent(512, 1024), '50.0%');
    assert.equal(formatPercent(1, 3), '33.3%');
    assert.equal(formatPercent(9996, 10000), '99.9%');
    assert.equal(formatPercent(1024, 1024), '100.0%');
    assert.equal(formatPercent(0, 1024), '0.0%');
  });

  it('handles invalid input', () => {
    assert.equal(formatPercent(5, 0), '—');
    assert.equal(formatPercent(-1, 10), '—');
    assert.equal(formatPercent(Number.NaN, 10), '—');
  });
});

describe('durations and rates', () => {
  it('formats microseconds with a fitting unit', () => {
    assert.equal(formatMicros(undefined), '—');
    assert.equal(formatMicros(12.4), '12.4 µs');
    assert.equal(formatMicros(1530), '1.53 ms');
    assert.equal(formatMicros(2_500_000), '2.50 s');
  });

  it('formats rates', () => {
    assert.equal(formatRate(undefined), '—');
    assert.equal(formatRate(0.25), '0.25/s');
    assert.equal(formatRate(12.34), '12.3/s');
    assert.equal(formatRate(1234.5, ' KiB'), '1,235 KiB/s');
  });

  it('formats uptime and TTLs', () => {
    assert.equal(formatDuration(59), '59s');
    assert.equal(formatDuration(61), '1m 1s');
    assert.equal(formatDuration(93784), '1d 2h 3m');
    assert.equal(formatTtl(null), 'none');
    assert.equal(formatTtl(1500), '2s');
  });
});
