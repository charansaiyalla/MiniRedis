import { useEffect, useState } from 'react';

import { describeError, type KeyEntry } from '../api/client.ts';
import { formatBytes, formatTtl } from '../lib/format.ts';

interface KeyValueRowProps {
  entry: KeyEntry;
  // Fetches the whole value (GET key); undefined if the key cannot be sent
  // as a command (it contains spaces).
  loadFull: (() => Promise<string>) | undefined;
  onDelete: (() => void) | undefined;
  showActions: boolean;
}

export function KeyValueRow({ entry, loadFull, onDelete, showActions }: KeyValueRowProps) {
  const [full, setFull] = useState<string | undefined>(undefined);
  const [error, setError] = useState<string | undefined>(undefined);
  const [busy, setBusy] = useState(false);
  // A value loaded with "Show all" belongs to the value it was loaded for:
  // when a later poll shows the key changed, it is dropped.
  useEffect(() => {
    setFull(undefined);
  }, [entry.value, entry.valueBytes]);
  const value = full ?? entry.value;

  async function expand() {
    if (loadFull === undefined) return;
    setBusy(true);
    try {
      setFull(await loadFull());
      setError(undefined);
    } catch (cause) {
      setError(describeError(cause));
    } finally {
      setBusy(false);
    }
  }

  return (
    <tr>
      <td className="kv__key">
        <code>{entry.key}</code>
      </td>
      <td className="kv__value">
        {value === '' ? (
          <span className="muted kv__empty">(empty string)</span>
        ) : (
          <code className="kv__text">
            {value}
            {full === undefined && entry.valueTruncated && '…'}
          </code>
        )}
        {entry.valueTruncated && full === undefined && loadFull !== undefined && (
          <button type="button" className="link-button" onClick={() => void expand()} disabled={busy}>
            {busy ? 'Loading…' : `Show all (${formatBytes(entry.valueBytes)})`}
          </button>
        )}
        {full !== undefined && (
          <button type="button" className="link-button" onClick={() => setFull(undefined)}>
            Show less
          </button>
        )}
        {error !== undefined && <span className="form-error"> {error}</span>}
      </td>
      <td className="kv__num muted">{formatBytes(entry.valueBytes)}</td>
      <td className="kv__num muted">{formatTtl(entry.ttlMs)}</td>
      {showActions && (
        <td className="kv__actions">
          {onDelete !== undefined && (
            <button type="button" className="button button--small button--danger" onClick={onDelete}>
              Delete
            </button>
          )}
        </td>
      )}
    </tr>
  );
}
