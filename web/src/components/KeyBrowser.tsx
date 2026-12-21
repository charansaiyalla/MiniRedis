import { useCallback } from 'react';

import type { ApiClient } from '../api/client.ts';
import { useServerResource } from '../hooks/useServerResource.ts';
import { formatCount, formatTime } from '../lib/format.ts';
import { KeyValueRow } from './KeyValueRow.tsx';
import { DisconnectedNotice, Notice } from './Notice.tsx';

interface KeyBrowserProps {
  client: ApiClient;
  connected: boolean;
  dataVersion: number;
  onOpenConsole: () => void;
  onRequestFailed: () => void;
}

export function KeyBrowser({ client, connected, dataVersion, onOpenConsole, onRequestFailed }: KeyBrowserProps) {
  const fetchKeys = useCallback(() => client.keys(), [client]);
  // Reloaded after this page's commands and on Refresh (not polled: a
  // listing can be large).
  const keys = useServerResource(fetchKeys, dataVersion, connected, undefined, onRequestFailed);
  const listing = keys.data;

  return (
    <div className="page">
      <div className="page__head">
        <div>
          <h2 className="page__title">Key Browser</h2>
          <p className="page__subtitle">
            {listing === undefined
              ? 'Entries stored in the server, sorted by key.'
              : `${formatCount(listing.total)} ${listing.total === 1 ? 'key' : 'keys'} stored, sorted by key.`}
          </p>
        </div>
        <div className="page__actions">
          {keys.updatedAt !== undefined && <span className="muted small">Updated {formatTime(keys.updatedAt)}</span>}
          <button type="button" className="button" onClick={keys.reload} disabled={!connected || keys.loading}>
            {keys.loading ? 'Refreshing…' : 'Refresh'}
          </button>
        </div>
      </div>

      {!connected && <DisconnectedNotice apiUrl={client.baseUrl} />}
      {connected && keys.error !== undefined && <DisconnectedNotice apiUrl={client.baseUrl} detail={keys.error} />}
      {connected && listing === undefined && keys.error === undefined && <p className="muted">Loading…</p>}

      {connected && listing !== undefined && listing.total === 0 && (
        <div className="card empty-hint">
          <p>No keys stored yet.</p>
          <p className="muted">
            Add one from the console, for example <code>SET username Charan</code>.
          </p>
          <button type="button" className="button button--accent" onClick={onOpenConsole}>
            Open the CLI Console
          </button>
        </div>
      )}

      {connected && listing !== undefined && listing.total > 0 && (
        <>
          {listing.truncated && (
            <Notice tone="info" title={`Showing the first ${formatCount(listing.returned)} of ${formatCount(listing.total)} keys`}>
              <p>
                The server lists at most {formatCount(listing.limit)} entries per request. Use <code>GET key</code> in the
                console for any other key.
              </p>
            </Notice>
          )}
          <div className="card table-card">
            <table className="kv">
              <thead>
                <tr>
                  <th scope="col">Key</th>
                  <th scope="col">Value</th>
                  <th scope="col" className="kv__length">
                    Characters
                  </th>
                </tr>
              </thead>
              <tbody>
                {listing.entries.map((entry) => (
                  <KeyValueRow key={entry.key} entry={entry} />
                ))}
              </tbody>
            </table>
          </div>
        </>
      )}
    </div>
  );
}
