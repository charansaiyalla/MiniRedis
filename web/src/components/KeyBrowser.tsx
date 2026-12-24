import { useCallback, useEffect, useState, type FormEvent } from 'react';

import { describeError, type ApiClient, type KeyEntry } from '../api/client.ts';
import { usePolling } from '../hooks/usePolling.ts';
import { formatCount } from '../lib/format.ts';
import { filterToPattern } from '../lib/keys.ts';
import { Freshness } from './Freshness.tsx';
import { KeyValueRow } from './KeyValueRow.tsx';
import { DisconnectedNotice, Notice, RequestErrorNotice } from './Notice.tsx';

interface KeyBrowserProps {
  client: ApiClient;
  connected: boolean;
  dataVersion: number;
  intervalMs: number;
  paused: boolean;
  canWrite: boolean;
  onOpenConsole: () => void;
  onDataChanged: () => void;
  onRequestFailed: () => void;
}

const PAGE_SIZES = [25, 50, 100, 250] as const;
// Values are previewed: the full value is fetched on demand (GET key).
export const VALUE_PREVIEW_BYTES = 200;

// Pages are fetched from the server (GET /api/keys?after=&match=&limit=), so
// a large store is never sent to the browser at once. A stack of cursors
// gives "Previous" without the server keeping any state.
export function KeyBrowser(props: KeyBrowserProps) {
  const { client, connected, dataVersion, intervalMs, paused, canWrite, onOpenConsole, onDataChanged, onRequestFailed } =
    props;
  const [filterText, setFilterText] = useState('');
  const [pattern, setPattern] = useState('');
  const [pageSize, setPageSize] = useState<number>(50);
  // cursors[i] = the `after` of page i (page 0 starts at '').
  const [cursors, setCursors] = useState<string[]>(['']);
  const [message, setMessage] = useState<{ tone: 'error' | 'info'; text: string } | undefined>(undefined);
  const page = cursors.length - 1;
  const after = cursors[page] ?? '';

  const fetchPage = useCallback(
    () => client.keys({ after, match: pattern, limit: pageSize, valueLimit: VALUE_PREVIEW_BYTES }),
    [client, after, pattern, pageSize],
  );
  const keys = usePolling(fetchPage, {
    enabled: connected,
    intervalMs,
    paused,
    version: dataVersion,
    onError: onRequestFailed,
  });
  const listing = keys.data;

  // A server with a lower limit than the chosen page size answers 400:
  // fall back to the first size.
  useEffect(() => {
    if (keys.error !== undefined && keys.error.includes("'limit'") && pageSize !== PAGE_SIZES[0]) {
      setPageSize(PAGE_SIZES[0]);
    }
  }, [keys.error, pageSize]);

  function applyFilter(event: FormEvent) {
    event.preventDefault();
    setPattern(filterToPattern(filterText));
    setCursors(['']);
  }

  async function fullValue(entry: KeyEntry): Promise<string> {
    const response = await client.command(`GET ${entry.key}`);
    if (response.status !== 'success') throw new Error(response.status === 'error' ? response.error : 'No value');
    return response.output;
  }

  async function remove(entry: KeyEntry) {
    if (!window.confirm(`Delete the key "${entry.key}"? This cannot be undone.`)) return;
    try {
      const response = await client.command(`DELETE ${entry.key}`);
      if (response.status === 'error') {
        setMessage({ tone: 'error', text: response.error });
      } else {
        setMessage({ tone: 'info', text: `Deleted "${entry.key}".` });
        onDataChanged();
      }
    } catch (cause) {
      setMessage({ tone: 'error', text: describeError(cause) });
    }
  }

  // Keys containing spaces or line breaks cannot be sent through the text
  // command line; the row says so instead of offering actions.
  const commandSafe = (key: string) => !/\s/.test(key) && key !== '';

  const first = page * pageSize + 1;

  return (
    <div className="page">
      <div className="page__head">
        <div>
          <h2 className="page__title">Key Browser</h2>
          <p className="page__subtitle">
            {listing === undefined
              ? 'Entries stored in the server, sorted by key.'
              : `${formatCount(listing.total)} ${listing.total === 1 ? 'key' : 'keys'} stored${
                  pattern === '' ? '' : `, ${formatCount(listing.matched)} matching`
                }, sorted by key.`}
          </p>
        </div>
        <Freshness
          updatedAt={keys.updatedAt}
          stale={keys.stale}
          paused={paused}
          loading={keys.loading}
          onRefresh={keys.reload}
          disabled={!connected}
        />
      </div>

      <form className="toolbar" onSubmit={applyFilter} role="search">
        <label className="field field--inline">
          <span className="field__label">Filter</span>
          <input
            className="input"
            value={filterText}
            onChange={(event) => setFilterText(event.target.value)}
            placeholder="user  or  user:*  or  session:??"
            spellCheck={false}
            autoCapitalize="off"
            aria-describedby="filter-help"
          />
        </label>
        <button type="submit" className="button">
          Search
        </button>
        {pattern !== '' && (
          <button
            type="button"
            className="button"
            onClick={() => {
              setFilterText('');
              setPattern('');
              setCursors(['']);
            }}
          >
            Clear filter
          </button>
        )}
        <label className="field field--inline">
          <span className="field__label">Per page</span>
          <select
            className="input"
            value={pageSize}
            onChange={(event) => {
              setPageSize(Number(event.target.value));
              setCursors(['']);
            }}
          >
            {PAGE_SIZES.map((size) => (
              <option key={size} value={size}>
                {size}
              </option>
            ))}
          </select>
        </label>
        <span id="filter-help" className="muted small">
          Plain text finds keys containing it; <code>*</code> and <code>?</code> make a pattern.
        </span>
      </form>

      {message !== undefined && (
        <Notice tone={message.tone} title={message.text}>
          <button type="button" className="link-button" onClick={() => setMessage(undefined)}>
            Dismiss
          </button>
        </Notice>
      )}
      {!connected && <DisconnectedNotice apiUrl={client.baseUrl} />}
      {connected && keys.error !== undefined && <RequestErrorNotice detail={keys.error} hasData={keys.data !== undefined} />}
      {connected && listing === undefined && keys.error === undefined && <p className="muted">Loading…</p>}

      {listing !== undefined && listing.total === 0 && (
        <div className="card empty-hint">
          <p>No keys stored yet.</p>
          {canWrite && (
            <>
              <p className="muted">
                Add one from the console, for example <code>SET username Charan</code>.
              </p>
              <button type="button" className="button button--accent" onClick={onOpenConsole}>
                Open the CLI Console
              </button>
            </>
          )}
        </div>
      )}

      {listing !== undefined && listing.total > 0 && listing.entries.length === 0 && (
        <p className="muted">No keys match {pattern === '' ? 'on this page' : <code>{pattern}</code>}.</p>
      )}

      {listing !== undefined && listing.entries.length === 0 && page > 0 && (
        // A later page emptied (its keys were deleted or expired): a way back.
        <div className="pager">
          <button type="button" className="button" onClick={() => setCursors((previous) => previous.slice(0, -1))}>
            ← Previous
          </button>
          <button type="button" className="button" onClick={() => setCursors([''])}>
            First page
          </button>
        </div>
      )}

      {listing !== undefined && listing.entries.length > 0 && (
        <>
          <div className={`card table-card${keys.stale ? ' table-card--stale' : ''}`}>
            <table className="kv">
              <thead>
                <tr>
                  <th scope="col">Key</th>
                  <th scope="col">Value</th>
                  <th scope="col" className="kv__num">
                    Size
                  </th>
                  <th scope="col" className="kv__num">
                    TTL
                  </th>
                  {canWrite && (
                    <th scope="col" className="kv__actions">
                      <span className="visually-hidden">Actions</span>
                    </th>
                  )}
                </tr>
              </thead>
              <tbody>
                {listing.entries.map((entry) => (
                  <KeyValueRow
                    key={entry.key}
                    entry={entry}
                    loadFull={commandSafe(entry.key) ? () => fullValue(entry) : undefined}
                    onDelete={canWrite && commandSafe(entry.key) ? () => void remove(entry) : undefined}
                    showActions={canWrite}
                  />
                ))}
              </tbody>
            </table>
          </div>
          <div className="pager">
            <button
              type="button"
              className="button"
              onClick={() => setCursors((previous) => previous.slice(0, -1))}
              disabled={page === 0}
            >
              ← Previous
            </button>
            <span className="muted small">
              {formatCount(first)}–{formatCount(first + listing.entries.length - 1)} of {formatCount(listing.matched)}
            </span>
            <button
              type="button"
              className="button"
              onClick={() => {
                const next = listing.nextCursor;
                if (next !== null) setCursors((previous) => [...previous, next]);
              }}
              disabled={listing.nextCursor === null}
            >
              Next →
            </button>
          </div>
        </>
      )}
    </div>
  );
}
