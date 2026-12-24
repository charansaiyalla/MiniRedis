import { useCallback, useEffect, useRef, useState } from 'react';

import type { ApiClient, MetricsResponse } from '../api/client.ts';
import { usePolling } from '../hooks/usePolling.ts';
import { formatBytes, formatCount, formatMicros, formatRate } from '../lib/format.ts';
import { metricValue, monitorSample, valuesByLabel, type MonitorSample } from '../lib/metrics.ts';
import { Freshness } from './Freshness.tsx';
import { LineChart, type ChartPoint } from './LineChart.tsx';
import { DisconnectedNotice, Notice, RequestErrorNotice } from './Notice.tsx';
import { StatCard } from './StatCard.tsx';

interface MonitoringProps {
  client: ApiClient;
  connected: boolean;
  intervalMs: number;
  paused: boolean;
  onRequestFailed: () => void;
}

// Readings kept for the charts (in memory, this page only).
const HISTORY = 90;

export function Monitoring({ client, connected, intervalMs, paused, onRequestFailed }: MonitoringProps) {
  const fetchMetrics = useCallback(() => client.metrics(), [client]);
  const metrics = usePolling(fetchMetrics, { enabled: connected, intervalMs, paused, onError: onRequestFailed });
  const [samples, setSamples] = useState<MonitorSample[]>([]);
  const previous = useRef<MetricsResponse | undefined>(undefined);

  // One sample per new reading, computed against the one before.
  useEffect(() => {
    const reading = metrics.data;
    if (reading === undefined || reading === previous.current) return;
    const sample = monitorSample(previous.current, reading);
    previous.current = reading;
    setSamples((list) => [...list.slice(-(HISTORY - 1)), sample]);
  }, [metrics.data]);

  const reading = metrics.data;
  const latest = samples[samples.length - 1];
  const points = (pick: (sample: MonitorSample) => number | undefined): ChartPoint[] =>
    samples.map((sample) => ({ t: sample.timestampMs, v: pick(sample) }));

  const commandCounts = reading === undefined ? new Map<string, number>() : valuesByLabel(reading, 'miniredis_commands_total', 'command');
  const commandErrors =
    reading === undefined ? new Map<string, number>() : valuesByLabel(reading, 'miniredis_command_errors_total', 'command');
  const used = [...commandCounts.entries()].filter(([, count]) => count > 0).sort((a, b) => b[1] - a[1]);
  const disabled = metrics.error?.includes('MINIREDIS_METRICS=off') === true;

  return (
    <div className="page">
      <div className="page__head">
        <div>
          <h2 className="page__title">Monitoring</h2>
          <p className="page__subtitle">
            Throughput and latency from <code>GET /api/metrics</code>, every {intervalMs / 1000} s. Rates and
            latencies are for the interval between two readings.
          </p>
        </div>
        <Freshness
          updatedAt={metrics.updatedAt}
          stale={metrics.stale}
          paused={paused}
          loading={metrics.loading}
          onRefresh={metrics.reload}
          disabled={!connected}
        />
      </div>

      {!connected && <DisconnectedNotice apiUrl={client.baseUrl} />}
      {disabled && (
        <Notice tone="info" title="Metrics are turned off on this server">
          <p>
            Start it with <code>MINIREDIS_METRICS=on</code> (the default) to see this page.
          </p>
        </Notice>
      )}
      {connected && !disabled && metrics.error !== undefined && (
        <RequestErrorNotice detail={metrics.error} hasData={reading !== undefined} />
      )}
      {connected && reading === undefined && metrics.error === undefined && <p className="muted">Loading…</p>}

      {reading !== undefined && (
        <>
          <div className={`stat-grid${metrics.stale ? ' stat-grid--stale' : ''}`}>
            <StatCard
              label="Commands"
              value={formatRate(latest?.commandsPerSecond)}
              note={`${formatCount(metricValue(reading, 'miniredis_commands_total') ?? 0)} since start; ${formatRate(latest?.errorsPerSecond)} failing.`}
              emphasis
            />
            <StatCard
              label="Latency P50 / P95 / P99"
              badge="Estimated"
              value={`${formatMicros(latest?.latency?.p99Micros)}`}
              note={`P99 of the last interval. P50 ${formatMicros(latest?.latency?.p50Micros)}, P95 ${formatMicros(latest?.latency?.p95Micros)}, average ${formatMicros(latest?.latency?.avgMicros)}. Percentiles come from histogram buckets.`}
            />
            <StatCard
              label="Since start"
              value={reading.commandLatency?.count ? formatMicros(reading.commandLatency.p99Micros) : '—'}
              note={`P99 over all ${formatCount(reading.commandLatency?.count ?? 0)} commands; min ${formatMicros(reading.commandLatency?.minMicros)}, max ${formatMicros(reading.commandLatency?.maxMicros)}.`}
            />
            <StatCard
              label="Connections"
              value={formatCount(latest?.connections ?? 0)}
              note={`${formatCount(metricValue(reading, 'miniredis_connections_accepted_total') ?? 0)} accepted, ${formatCount(metricValue(reading, 'miniredis_connections_rejected_total') ?? 0)} refused at the limit.`}
            />
            <StatCard
              label="Network"
              value={formatRate(latest?.receivedPerSecond === undefined ? undefined : latest.receivedPerSecond / 1024, ' KiB')}
              note={`Received over TCP; ${formatRate(latest?.sentPerSecond === undefined ? undefined : latest.sentPerSecond / 1024, ' KiB')} sent. ${formatRate(latest?.httpPerSecond)} HTTP requests (not counted as TCP bytes).`}
            />
            <StatCard
              label="Thread pools"
              value={`${formatCount(latest?.queuedTasks ?? 0)} queued`}
              note={`${formatCount(metricValue(reading, 'miniredis_thread_pool_workers') ?? 0)} worker threads in all. A growing queue means the workers cannot keep up.`}
            />
          </div>

          <div className="chart-grid">
            <LineChart title="Commands per second" points={points((s) => s.commandsPerSecond)} format={(v) => formatRate(v)} />
            <LineChart
              title="Command latency P99"
              points={points((s) => s.latency?.p99Micros)}
              format={(v) => formatMicros(v)}
              emptyText="Collecting data… (no commands in an interval leave a gap)"
            />
            <LineChart title="Estimated memory" points={points((s) => s.memoryBytes)} format={(v) => formatBytes(v)} />
            <LineChart
              title="Open connections"
              points={points((s) => s.connections)}
              format={(v) => (Number.isInteger(v) ? formatCount(v) : v.toFixed(1))}
            />
          </div>

          <div className="two-columns">
            <section className="card">
              <h3 className="card__title">Commands since start</h3>
              {used.length === 0 ? (
                <p className="muted small">No commands yet.</p>
              ) : (
                <table className="kv">
                  <thead>
                    <tr>
                      <th scope="col">Command</th>
                      <th scope="col" className="kv__num">
                        Calls
                      </th>
                      <th scope="col" className="kv__num">
                        Errors
                      </th>
                    </tr>
                  </thead>
                  <tbody>
                    {used.map(([name, count]) => (
                      <tr key={name}>
                        <td>
                          <code>{name.toUpperCase()}</code>
                        </td>
                        <td className="kv__num">{formatCount(count)}</td>
                        <td className="kv__num">{formatCount(commandErrors.get(name) ?? 0)}</td>
                      </tr>
                    ))}
                  </tbody>
                </table>
              )}
              <p className="muted small">
                Plus {formatCount(metricValue(reading, 'miniredis_command_parse_errors_total') ?? 0)} requests refused
                before execution (unknown command, wrong arguments).
              </p>
            </section>
            <section className="card">
              <h3 className="card__title">Server</h3>
              <dl className="facts">
                <dt>Keys</dt>
                <dd>{formatCount(latest?.keys ?? 0)}</dd>
                <dt>Expired / evicted</dt>
                <dd>
                  {formatCount(metricValue(reading, 'miniredis_expired_keys_total') ?? 0)} /{' '}
                  {formatCount(metricValue(reading, 'miniredis_evicted_keys_total') ?? 0)}
                </dd>
                <dt>HTTP 2xx / 4xx / 5xx</dt>
                <dd>
                  {formatCount(metricValue(reading, 'miniredis_http_requests_total', { code: '2xx' }) ?? 0)} /{' '}
                  {formatCount(metricValue(reading, 'miniredis_http_requests_total', { code: '4xx' }) ?? 0)} /{' '}
                  {formatCount(metricValue(reading, 'miniredis_http_requests_total', { code: '5xx' }) ?? 0)}
                </dd>
                <dt>Rate-limited requests</dt>
                <dd>{formatCount(metricValue(reading, 'miniredis_http_rate_limited_total') ?? 0)}</dd>
                {reading.metrics.miniredis_logins_total !== undefined && (
                  <>
                    <dt>Logins ok / failed / locked out</dt>
                    <dd>
                      {formatCount(metricValue(reading, 'miniredis_logins_total', { result: 'success' }) ?? 0)} /{' '}
                      {formatCount(metricValue(reading, 'miniredis_logins_total', { result: 'failure' }) ?? 0)} /{' '}
                      {formatCount(metricValue(reading, 'miniredis_logins_total', { result: 'throttled' }) ?? 0)}
                    </dd>
                  </>
                )}
                {reading.metrics.miniredis_persistence_healthy !== undefined && (
                  <>
                    <dt>Persistence</dt>
                    <dd>
                      {metricValue(reading, 'miniredis_persistence_healthy') === 1 ? 'healthy' : 'FAILED'},{' '}
                      {formatCount(metricValue(reading, 'miniredis_aof_unsynced_records') ?? 0)} records not yet synced,{' '}
                      {formatBytes(metricValue(reading, 'miniredis_aof_bytes_since_snapshot') ?? 0)} since the last snapshot
                    </dd>
                  </>
                )}
              </dl>
            </section>
          </div>
        </>
      )}
    </div>
  );
}
