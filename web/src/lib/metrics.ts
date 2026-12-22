// Pure functions over GET /api/metrics readings (docs/metrics.md): picking
// series, rates between two readings, and latency percentiles for the
// interval between them. No state, no I/O.

import type { HistogramSummary, MetricsResponse } from '../api/client.ts';

type Labels = Record<string, string>;

function labelsMatch(labels: Labels, wanted: Labels | undefined): boolean {
  if (wanted === undefined) return true;
  return Object.entries(wanted).every(([key, value]) => labels[key] === value);
}

// Sum of the values of a family's series whose labels include `labels`
// (all series without it). undefined if the family is absent.
export function metricValue(reading: MetricsResponse, name: string, labels?: Labels): number | undefined {
  const family = reading.metrics[name];
  if (family === undefined) return undefined;
  let total = 0;
  for (const series of family.series) {
    if (labelsMatch(series.labels, labels) && series.value !== undefined) total += series.value;
  }
  return total;
}

// Values by one label, e.g. commands by "command".
export function valuesByLabel(reading: MetricsResponse, name: string, label: string): Map<string, number> {
  const out = new Map<string, number>();
  for (const series of reading.metrics[name]?.series ?? []) {
    const key = series.labels[label];
    if (key !== undefined && series.value !== undefined) out.set(key, (out.get(key) ?? 0) + series.value);
  }
  return out;
}

export function histogram(reading: MetricsResponse, name: string): HistogramSummary | undefined {
  return reading.metrics[name]?.series[0]?.histogram;
}

// Per second between two readings of a counter. A counter that went down
// (the server restarted) gives undefined rather than a negative rate.
export function ratePerSecond(previous: number | undefined, current: number | undefined, seconds: number) {
  if (previous === undefined || current === undefined || seconds <= 0 || current < previous) return undefined;
  return (current - previous) / seconds;
}

// Percentile estimate from per-bucket counts, the same method as the server
// and Prometheus: linear interpolation inside the bucket where the rank
// falls. The last bucket has no upper bound: its lower bound is returned.
export function quantileFromBuckets(boundsMicros: number[], counts: number[], q: number): number | undefined {
  const total = counts.reduce((sum, count) => sum + count, 0);
  if (total === 0) return undefined;
  const rank = Math.min(Math.max(q, 0), 1) * total;
  let seen = 0;
  for (let i = 0; i < counts.length; i += 1) {
    const count = counts[i] ?? 0;
    if (count > 0 && seen + count >= rank) {
      const lower = i === 0 ? 0 : (boundsMicros[i - 1] ?? 0);
      const upper = boundsMicros[i];
      if (upper === undefined) return lower;
      return lower + ((upper - lower) * (rank - seen)) / count;
    }
    seen += count;
  }
  return boundsMicros[boundsMicros.length - 1];
}

export interface WindowLatency {
  count: number;
  avgMicros: number | undefined;
  p50Micros: number | undefined;
  p95Micros: number | undefined;
  p99Micros: number | undefined;
}

// Latency of the observations made between two readings of a histogram.
// undefined if the buckets do not line up or the histogram was reset.
export function windowLatency(previous: HistogramSummary, current: HistogramSummary): WindowLatency | undefined {
  if (previous.counts.length !== current.counts.length || current.count < previous.count) return undefined;
  const counts = current.counts.map((count, i) => count - (previous.counts[i] ?? 0));
  if (counts.some((count) => count < 0)) return undefined;
  const count = current.count - previous.count;
  const sumMicros = (current.sumSeconds - previous.sumSeconds) * 1e6;
  // Interpolation can land above anything observed; no observation is
  // above the all-time maximum (the server limits its estimates the same way).
  const quantile = (q: number) => {
    const value = quantileFromBuckets(current.boundsMicros, counts, q);
    return value !== undefined && current.maxMicros > 0 ? Math.min(value, current.maxMicros) : value;
  };
  return {
    count,
    avgMicros: count > 0 ? sumMicros / count : undefined,
    p50Micros: quantile(0.5),
    p95Micros: quantile(0.95),
    p99Micros: quantile(0.99),
  };
}

// One point of the Monitoring page's history, computed from two readings.
export interface MonitorSample {
  timestampMs: number;
  commandsPerSecond: number | undefined;
  errorsPerSecond: number | undefined;
  latency: WindowLatency | undefined;
  receivedPerSecond: number | undefined;
  sentPerSecond: number | undefined;
  httpPerSecond: number | undefined;
  connections: number | undefined;
  queuedTasks: number | undefined;
  memoryBytes: number | undefined;
  keys: number | undefined;
}

export function monitorSample(previous: MetricsResponse | undefined, current: MetricsResponse): MonitorSample {
  const seconds = previous === undefined ? 0 : (current.timestampMs - previous.timestampMs) / 1000;
  const rate = (name: string, labels?: Labels) =>
    previous === undefined
      ? undefined
      : ratePerSecond(metricValue(previous, name, labels), metricValue(current, name, labels), seconds);
  const errors = (reading: MetricsResponse) => {
    const run = metricValue(reading, 'miniredis_command_errors_total');
    const parse = metricValue(reading, 'miniredis_command_parse_errors_total');
    return run === undefined ? undefined : run + (parse ?? 0);
  };
  const before = previous === undefined ? undefined : histogram(previous, 'miniredis_command_duration_seconds');
  const after = histogram(current, 'miniredis_command_duration_seconds');
  return {
    timestampMs: current.timestampMs,
    commandsPerSecond: rate('miniredis_commands_total'),
    errorsPerSecond: previous === undefined ? undefined : ratePerSecond(errors(previous), errors(current), seconds),
    latency: before !== undefined && after !== undefined ? windowLatency(before, after) : undefined,
    receivedPerSecond: rate('miniredis_network_received_bytes_total'),
    sentPerSecond: rate('miniredis_network_sent_bytes_total'),
    httpPerSecond: rate('miniredis_http_requests_total'),
    connections: metricValue(current, 'miniredis_connections_open'),
    queuedTasks: metricValue(current, 'miniredis_thread_pool_queued_tasks'),
    memoryBytes: metricValue(current, 'miniredis_memory_estimated_bytes'),
    keys: metricValue(current, 'miniredis_keys'),
  };
}
