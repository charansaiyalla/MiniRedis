import { useState } from 'react';

import type { KeyEntry } from '../api/client.ts';
import { formatCount } from '../lib/format.ts';

// Values longer than this are shown shortened until expanded.
export const PREVIEW_CHARS = 160;

export function KeyValueRow({ entry }: { entry: KeyEntry }) {
  const [expanded, setExpanded] = useState(false);
  const isLong = entry.value.length > PREVIEW_CHARS;
  const shown = isLong && !expanded ? `${entry.value.slice(0, PREVIEW_CHARS)}…` : entry.value;

  return (
    <tr>
      <td className="kv__key">
        <code>{entry.key}</code>
      </td>
      <td className="kv__value">
        {entry.value === '' ? (
          <span className="muted kv__empty">(empty string)</span>
        ) : (
          <code className="kv__text">{shown}</code>
        )}
        {isLong && (
          <button type="button" className="link-button" onClick={() => setExpanded((value) => !value)}>
            {expanded ? 'Show less' : `Show all (${formatCount(entry.value.length)} characters)`}
          </button>
        )}
      </td>
      <td className="kv__length muted">{formatCount(entry.value.length)}</td>
    </tr>
  );
}
