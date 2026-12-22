import assert from 'node:assert/strict';
import { describe, it } from 'node:test';

import type { HistogramSummary, MetricsResponse } from '../api/client.ts';
import { metricValue, monitorSample, quantileFromBuckets, ratePerSecond, valuesByLabel, windowLatency } from './metrics.ts';

const BOUNDS = [1, 2.5, 5, 10, 25];

function hist(counts: number[], sumSeconds: number): HistogramSummary {
  const count = counts.reduce((a, b) => a + b, 0);
  return {
    count,
    sumSeconds,
    avgMicros: 0,
    minMicros: 0,
    maxMicros: 0,
    p50Micros: 0,
    p95Micros: 0,
    p99Micros: 0,
    boundsMicros: BOUNDS,
    counts,
  };
}

function reading(timestampMs: number, commands: Record<string, number>, latency: HistogramSummary): MetricsResponse {
  return {
    timestampMs,
    commandLatency: latency,
    metrics: {
      miniredis_commands_total: {
        type: 'counter',
        help: '',
        series: Object.entries(commands).map(([command, value]) => ({ labels: { command }, value })),
      },
      miniredis_command_errors_total: { type: 'counter', help: '', series: [{ labels: { command: 'get' }, value: 1 }] },
      miniredis_command_duration_seconds: { type: 'histogram', help: '', series: [{ labels: {}, histogram: latency }] },
      miniredis_connections_open: {
        type: 'gauge',
        help: '',
        series: [
          { labels: { server: 'line' }, value: 2 },
          { labels: { server: 'resp' }, value: 3 },
        ],
      },
    },
  };
}

describe('series', () => {
  it('sums series, optionally by label', () => {
    const r = reading(0, { get: 10, set: 5 }, hist([0, 0, 0, 0, 0, 0], 0));
    assert.equal(metricValue(r, 'miniredis_commands_total'), 15);
    assert.equal(metricValue(r, 'miniredis_commands_total', { command: 'set' }), 5);
    assert.equal(metricValue(r, 'miniredis_connections_open'), 5);
    assert.equal(metricValue(r, 'missing'), undefined);
    assert.deepEqual([...valuesByLabel(r, 'miniredis_commands_total', 'command')], [
      ['get', 10],
      ['set', 5],
    ]);
  });

  it('computes rates and refuses a counter reset', () => {
    assert.equal(ratePerSecond(10, 30, 2), 10);
    assert.equal(ratePerSecond(30, 10, 2), undefined);
    assert.equal(ratePerSecond(undefined, 10, 2), undefined);
    assert.equal(ratePerSecond(1, 2, 0), undefined);
  });
});

describe('percentiles', () => {
  it('interpolates inside the bucket, like the server', () => {
    // 10 observations: 4 in (0,1], 4 in (1,2.5], 2 in (2.5,5].
    const counts = [4, 4, 2, 0, 0, 0];
    assert.equal(quantileFromBuckets(BOUNDS, counts, 0.4), 1);
    assert.equal(quantileFromBuckets(BOUNDS, counts, 0.6), 1 + 1.5 * (2 / 4));
    assert.equal(quantileFromBuckets(BOUNDS, counts, 1), 5);
    assert.equal(quantileFromBuckets(BOUNDS, [0, 0, 0, 0, 0, 0], 0.5), undefined);
    // The open last bucket reports its lower bound.
    assert.equal(quantileFromBuckets(BOUNDS, [0, 0, 0, 0, 0, 3], 0.99), 25);
  });

  it('computes latency for the interval between two readings', () => {
    const before = hist([5, 0, 0, 0, 0, 0], 0.000005);
    const after = hist([5, 0, 0, 10, 0, 0], 0.000005 + 0.0001);
    const window = windowLatency(before, after);
    assert.equal(window?.count, 10);
    assert.ok(Math.abs((window?.avgMicros ?? 0) - 10) < 1e-6);
    // All 10 new observations are in (5, 10]: so are the percentiles.
    assert.ok((window?.p50Micros ?? 0) > 5 && (window?.p99Micros ?? 0) <= 10);
    // A reset (fewer observations) or other buckets: no answer.
    assert.equal(windowLatency(after, before), undefined);
    assert.equal(windowLatency(before, { ...after, counts: [1] }), undefined);
  });

  it('builds monitoring samples', () => {
    const first = reading(1000, { get: 10 }, hist([10, 0, 0, 0, 0, 0], 0.00001));
    const second = reading(3000, { get: 30, set: 10 }, hist([10, 30, 0, 0, 0, 0], 0.00007));
    const initial = monitorSample(undefined, first);
    assert.equal(initial.commandsPerSecond, undefined);
    assert.equal(initial.connections, 5);
    const sample = monitorSample(first, second);
    assert.equal(sample.commandsPerSecond, 15);
    assert.equal(sample.errorsPerSecond, 0);
    assert.equal(sample.latency?.count, 30);
    assert.ok((sample.latency?.p99Micros ?? 0) > 1 && (sample.latency?.p99Micros ?? 0) <= 2.5);
  });
});

describe('window percentiles', () => {
  it('never exceed the observed maximum', () => {
    const before = hist([0, 0, 0, 0, 0, 0], 0);
    const after = { ...hist([0, 0, 0, 4, 0, 0], 0.00003), maxMicros: 7 };
    const window = windowLatency(before, after);
    assert.equal(window?.p99Micros, 7);
    assert.ok((window?.p50Micros ?? 0) <= 7);
  });
});
