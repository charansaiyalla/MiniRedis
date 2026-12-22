import { formatTime } from '../lib/format.ts';

interface FreshnessProps {
  updatedAt: Date | undefined;
  stale: boolean;
  paused: boolean;
  loading: boolean;
  onRefresh: () => void;
  disabled?: boolean;
}

// "Live · 12:00:01", "Paused", or "Stale" with the time of the last good
// answer, plus a Refresh button. Shown at the top of every polled page.
export function Freshness({ updatedAt, stale, paused, loading, onRefresh, disabled = false }: FreshnessProps) {
  const state = stale ? 'stale' : paused ? 'paused' : 'live';
  const label = stale ? 'Stale' : paused ? 'Paused' : 'Live';
  return (
    <div className="freshness">
      <span className={`freshness__badge freshness__badge--${state}`} role="status">
        <span className="freshness__dot" aria-hidden="true" />
        {label}
        {updatedAt !== undefined && <span className="freshness__time"> · updated {formatTime(updatedAt)}</span>}
      </span>
      <button type="button" className="button button--small" onClick={onRefresh} disabled={disabled || loading}>
        {loading ? 'Refreshing…' : 'Refresh'}
      </button>
    </div>
  );
}
