import { useCallback } from 'react';

import type { ApiClient } from '../api/client.ts';
import { usePolling } from '../hooks/usePolling.ts';
import { formatCount, formatDuration } from '../lib/format.ts';
import { Freshness } from './Freshness.tsx';
import { DisconnectedNotice, RequestErrorNotice } from './Notice.tsx';

interface ServerInfoProps {
  client: ApiClient;
  connected: boolean;
  paused: boolean;
  onRequestFailed: () => void;
}

// Refreshed slowly: version and configuration rarely change; uptime and
// health do.
const INFO_INTERVAL_MS = 15_000;

export function ServerInfo({ client, connected, paused, onRequestFailed }: ServerInfoProps) {
  const fetchInfo = useCallback(() => client.info(), [client]);
  const info = usePolling(fetchInfo, { enabled: connected, intervalMs: INFO_INTERVAL_MS, paused, onError: onRequestFailed });
  const data = info.data;

  return (
    <div className="page">
      <div className="page__head">
        <div>
          <h2 className="page__title">Server Info</h2>
          <p className="page__subtitle">What is running, how it is set up, and the health of each component.</p>
        </div>
        <Freshness
          updatedAt={info.updatedAt}
          stale={info.stale}
          paused={paused}
          loading={info.loading}
          onRefresh={info.reload}
          disabled={!connected}
        />
      </div>

      {!connected && <DisconnectedNotice apiUrl={client.baseUrl} />}
      {connected && info.error !== undefined && <RequestErrorNotice detail={info.error} hasData={info.data !== undefined} />}
      {connected && data === undefined && info.error === undefined && <p className="muted">Loading…</p>}

      {data !== undefined && (
        <>
          <div className="two-columns">
            <section className="card">
              <h3 className="card__title">Server</h3>
              <dl className="facts">
                <dt>Version</dt>
                <dd>
                  {data.service} {data.version}
                </dd>
                <dt>Uptime</dt>
                <dd>{formatDuration(data.uptimeSeconds)}</dd>
                <dt>Platform</dt>
                <dd>{data.platform}</dd>
                <dt>Build</dt>
                <dd>
                  {data.buildType}, {data.compiler}
                </dd>
                <dt>Commands</dt>
                <dd>{formatCount(data.commands)}</dd>
                <dt>HTTP</dt>
                <dd>
                  <code>
                    {data.http.host}:{data.http.port}
                  </code>
                  , {data.http.rateLimitPerSecond === 0 ? 'no rate limit' : `${data.http.rateLimitPerSecond} requests/s per client`}
                </dd>
                <dt>TCP</dt>
                <dd>{data.listeners.length === 0 ? 'disabled' : data.listeners.join(', ')}</dd>
              </dl>
            </section>
            <section className="card">
              <h3 className="card__title">Features</h3>
              <dl className="facts">
                <dt>Authentication</dt>
                <dd>{data.authEnabled ? 'on' : 'off: anyone who can reach the server can use it'}</dd>
                <dt>Secure cookies</dt>
                <dd>{data.http.secureCookies ? 'on (HTTPS only)' : 'off'}</dd>
                <dt>Persistence</dt>
                <dd>{data.persistenceEnabled ? 'on' : 'off: data is lost when the server stops'}</dd>
                <dt>Metrics</dt>
                <dd>{data.metricsEnabled ? 'on' : 'off'}</dd>
                <dt>Allowed origins</dt>
                <dd>{data.http.allowedOrigins.length === 0 ? 'none' : data.http.allowedOrigins.join(', ')}</dd>
              </dl>
            </section>
          </div>

          <section className="card">
            <h3 className="card__title">
              Health: <span className={`health health--${data.status}`}>{data.status}</span>
            </h3>
            <table className="kv">
              <thead>
                <tr>
                  <th scope="col">Component</th>
                  <th scope="col">State</th>
                  <th scope="col">Detail</th>
                </tr>
              </thead>
              <tbody>
                {data.components.map((component) => (
                  <tr key={component.name}>
                    <td>
                      <code>{component.name}</code>
                    </td>
                    <td>
                      <span className={`health health--${component.status}`}>{component.status}</span>
                    </td>
                    <td className="muted">{component.detail}</td>
                  </tr>
                ))}
              </tbody>
            </table>
          </section>

          <section className="card">
            <h3 className="card__title">Configuration</h3>
            {data.configuration === null ? (
              <p className="muted small">Only administrators can see the configuration.</p>
            ) : (
              <div className="table-scroll">
                <table className="kv">
                  <thead>
                    <tr>
                      <th scope="col">Setting</th>
                      <th scope="col">Value</th>
                      <th scope="col">Source</th>
                    </tr>
                  </thead>
                  <tbody>
                    {data.configuration.map((setting) => (
                      <tr key={setting.key} title={setting.description}>
                        <td>
                          <code>{setting.key}</code>
                          {setting.reloadable && <span className="badge">reloadable</span>}
                        </td>
                        <td>
                          <code>{setting.value}</code>
                        </td>
                        <td className="muted small">{setting.source}</td>
                      </tr>
                    ))}
                  </tbody>
                </table>
              </div>
            )}
            <p className="muted small">Secrets are shown as ***. See docs/configuration.md for every setting.</p>
          </section>
        </>
      )}
    </div>
  );
}
