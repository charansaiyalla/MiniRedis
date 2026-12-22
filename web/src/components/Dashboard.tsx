import { useCallback } from 'react';

import type { ApiClient } from '../api/client.ts';
import { useServerResource } from '../hooks/useServerResource.ts';
import { formatBytes, formatCount, formatPercent, formatTime } from '../lib/format.ts';
import { DisconnectedNotice } from './Notice.tsx';
import { StatCard } from './StatCard.tsx';

interface DashboardProps {
  client: ApiClient;
  connected: boolean;
  dataVersion: number;
  onOpenConsole: () => void;
  onRequestFailed: () => void;
}

const REFRESH_MS = 5000;

export function Dashboard({ client, connected, dataVersion, onOpenConsole, onRequestFailed }: DashboardProps) {
  const fetchStats = useCallback(() => client.stats(), [client]);
  // Polled so the numbers follow changes made from other tabs or clients.
  const stats = useServerResource(fetchStats, dataVersion, connected, REFRESH_MS, onRequestFailed);

  return (
    <div className="page">
      <div className="page__head">
        <div>
          <h2 className="page__title">Dashboard</h2>
          <p className="page__subtitle">Live figures from the running MiniRedis server.</p>
        </div>
        <div className="page__actions">
          {stats.updatedAt !== undefined && (
            <span className="muted small">Updated {formatTime(stats.updatedAt)}</span>
          )}
          <button type="button" className="button" onClick={stats.reload} disabled={!connected || stats.loading}>
            Refresh
          </button>
        </div>
      </div>

      {!connected && <DisconnectedNotice apiUrl={client.baseUrl} />}
      {connected && stats.error !== undefined && (
        <DisconnectedNotice apiUrl={client.baseUrl} detail={stats.error} />
      )}

      {connected && stats.data === undefined && stats.error === undefined && <p className="muted">Loading…</p>}

      {connected && stats.data !== undefined && (
        <>
          <div className="stat-grid">
            <StatCard
              label="Total Keys"
              value={formatCount(stats.data.keys)}
              note="Exact: number of keys stored in the engine (same as SIZE)."
              emphasis
            />
            <StatCard
              label="Memory Used"
              badge="Estimated"
              value={formatBytes(stats.data.estimatedMemoryBytes)}
              note="Estimate of the engine's heap use: entries, long strings, TTL and LRU bookkeeping, buckets. Not a measurement."
            />
            <StatCard
              label="Memory Limit"
              value={stats.data.maxMemoryBytes === null ? 'None' : formatBytes(stats.data.maxMemoryBytes)}
              note={
                stats.data.maxMemoryBytes === null
                  ? 'No limit set (MINIREDIS_MAX_MEMORY), so keys are never evicted.'
                  : `${formatPercent(stats.data.estimatedMemoryBytes, stats.data.maxMemoryBytes)} of the limit in use. Least recently used keys are evicted to stay within it.`
              }
            />
            <StatCard
              label="Keys with TTL"
              value={formatCount(stats.data.expiringKeys)}
              note={`Exact. Since the server started: ${formatCount(stats.data.expiredKeys)} expired, ${formatCount(stats.data.evictedKeys)} evicted.`}
            />
            <StatCard
              label="Stored Data"
              value={formatBytes(stats.data.dataBytes)}
              note="Exact: total length of all keys and values, without overhead."
            />
            <StatCard
              label="Server Process"
              badge="OS reported"
              value={stats.data.processMemoryBytes === null ? 'Unavailable' : formatBytes(stats.data.processMemoryBytes)}
              note="Memory of the whole server process (working set / RSS), including the HTTP server."
            />
          </div>

          {stats.data.keys === 0 && (
            <div className="card empty-hint">
              <p>The database is empty.</p>
              <button type="button" className="button button--accent" onClick={onOpenConsole}>
                Open the CLI Console
              </button>
            </div>
          )}

          <section className="card about">
            <h3 className="card__title">About this data</h3>
            <ul className="about__list">
              <li>All figures come from the server on every refresh; the browser stores no copy of the data.</li>
              <li>Data lives only in the server's memory. Restarting the server empties the database.</li>
              <li>Every browser tab and client connected to this server shares one database.</li>
            </ul>
          </section>
        </>
      )}
    </div>
  );
}
