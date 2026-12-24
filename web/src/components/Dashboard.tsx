import { useCallback, useState } from 'react';

import { ApiError, type ApiClient } from '../api/client.ts';
import { usePolling } from '../hooks/usePolling.ts';
import { formatBytes, formatCount, formatMicros, formatPercent } from '../lib/format.ts';
import { metricValue } from '../lib/metrics.ts';
import { Freshness } from './Freshness.tsx';
import { DisconnectedNotice, RequestErrorNotice } from './Notice.tsx';
import { StatCard } from './StatCard.tsx';

interface DashboardProps {
  client: ApiClient;
  connected: boolean;
  dataVersion: number;
  intervalMs: number;
  paused: boolean;
  canWrite: boolean;
  onOpenConsole: () => void;
  onOpenMonitoring: () => void;
  onRequestFailed: () => void;
}

export function Dashboard(props: DashboardProps) {
  const { client, connected, dataVersion, intervalMs, paused, canWrite, onOpenConsole, onOpenMonitoring, onRequestFailed } =
    props;
  const fetchStats = useCallback(() => client.stats(), [client]);
  // Optional: absent (404) when the server runs with MINIREDIS_METRICS=off;
  // then it is not asked again until the page is opened again.
  const [metricsOff, setMetricsOff] = useState(false);
  const fetchMetrics = useCallback(async () => {
    try {
      return await client.metrics();
    } catch (error) {
      if (error instanceof ApiError && error.httpStatus === 404) setMetricsOff(true);
      throw error;
    }
  }, [client]);
  // Polled so the numbers follow changes made from other tabs or clients.
  const options = { enabled: connected, intervalMs, paused, version: dataVersion, onError: onRequestFailed };
  const stats = usePolling(fetchStats, options);
  const metrics = usePolling(fetchMetrics, { ...options, enabled: connected && !metricsOff, onError: undefined });
  const data = stats.data;
  const reading = metrics.error === undefined ? metrics.data : undefined;

  return (
    <div className="page">
      <div className="page__head">
        <div>
          <h2 className="page__title">Dashboard</h2>
          <p className="page__subtitle">Live figures from the running MiniRedis server.</p>
        </div>
        <Freshness
          updatedAt={stats.updatedAt}
          stale={stats.stale}
          paused={paused}
          loading={stats.loading}
          onRefresh={() => {
            stats.reload();
            metrics.reload();
          }}
          disabled={!connected}
        />
      </div>

      {!connected && <DisconnectedNotice apiUrl={client.baseUrl} />}
      {connected && stats.error !== undefined && <RequestErrorNotice detail={stats.error} hasData={stats.data !== undefined} />}
      {connected && data === undefined && stats.error === undefined && <p className="muted">Loading…</p>}

      {data !== undefined && (
        <>
          <div className={`stat-grid${stats.stale ? ' stat-grid--stale' : ''}`}>
            <StatCard
              label="Total Keys"
              value={formatCount(data.keys)}
              note="Exact: number of keys stored in the engine (same as SIZE)."
              emphasis
            />
            <StatCard
              label="Memory Used"
              badge="Estimated"
              value={formatBytes(data.estimatedMemoryBytes)}
              note="Estimate of the engine's heap use: entries, long strings, TTL and LRU bookkeeping, buckets. Not a measurement."
            />
            <StatCard
              label="Memory Limit"
              value={data.maxMemoryBytes === null ? 'None' : formatBytes(data.maxMemoryBytes)}
              note={
                data.maxMemoryBytes === null
                  ? 'No limit set (MINIREDIS_MAX_MEMORY), so keys are never evicted.'
                  : `${formatPercent(data.estimatedMemoryBytes, data.maxMemoryBytes)} of the limit in use. Least recently used keys are evicted to stay within it.`
              }
            />
            <StatCard
              label="Keys with TTL"
              value={formatCount(data.expiringKeys)}
              note={`Exact. Since the server started: ${formatCount(data.expiredKeys)} expired, ${formatCount(data.evictedKeys)} evicted.`}
            />
            <StatCard
              label="Stored Data"
              value={formatBytes(data.dataBytes)}
              note="Exact: total length of all keys and values, without overhead."
            />
            <StatCard
              label="Server Process"
              badge="OS reported"
              value={data.processMemoryBytes === null ? 'Unavailable' : formatBytes(data.processMemoryBytes)}
              note="Memory of the whole server process (working set / RSS), including the HTTP server."
            />
            {reading !== undefined && (
              <>
                <StatCard
                  label="Commands Executed"
                  value={formatCount(metricValue(reading, 'miniredis_commands_total') ?? 0)}
                  note={
                    <>
                      Since the server started, from every protocol.{' '}
                      <button type="button" className="link-button" onClick={onOpenMonitoring}>
                        Open Monitoring
                      </button>
                    </>
                  }
                />
                <StatCard
                  label="Command Latency P99"
                  badge="Estimated"
                  value={reading.commandLatency?.count ? formatMicros(reading.commandLatency.p99Micros) : '—'}
                  note={`Since start; average ${formatMicros(reading.commandLatency?.avgMicros)}. Time inside the server, without the network.`}
                />
                <StatCard
                  label="Open Connections"
                  value={formatCount(metricValue(reading, 'miniredis_connections_open') ?? 0)}
                  note="TCP clients of the line and RESP protocols. Browser requests are not counted."
                />
              </>
            )}
            {data.persistence?.enabled === true && (
              <StatCard
                label="Persistence"
                value={data.persistence.healthy === false ? 'FAILED' : 'Healthy'}
                note={`Append-only file, fsync ${data.persistence.fsync ?? '?'}; ${formatCount(data.persistence.snapshots ?? 0)} snapshots written.`}
              />
            )}
          </div>

          {data.keys === 0 && (
            <div className="card empty-hint">
              <p>The database is empty.</p>
              {canWrite && (
                <button type="button" className="button button--accent" onClick={onOpenConsole}>
                  Open the CLI Console
                </button>
              )}
            </div>
          )}

          <section className="card about">
            <h3 className="card__title">About this data</h3>
            <ul className="about__list">
              <li>All figures come from the server on every refresh; the browser stores no copy of the data.</li>
              <li>
                {data.persistence?.enabled === true
                  ? 'Data is written to disk by the server and survives restarts.'
                  : 'Persistence is off: restarting the server empties the database.'}
              </li>
              <li>Every browser tab and client connected to this server shares one database.</li>
            </ul>
          </section>
        </>
      )}
    </div>
  );
}
