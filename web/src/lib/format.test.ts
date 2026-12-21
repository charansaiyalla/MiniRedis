import assert from 'node:assert/strict';
import { describe, it } from 'node:test';

import { formatBytes, formatCount } from './format.ts';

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
