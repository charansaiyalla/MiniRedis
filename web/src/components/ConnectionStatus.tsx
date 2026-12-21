import type { ConnectionState } from '../hooks/useConnection.ts';

const LABELS: Record<ConnectionState, string> = {
  checking: 'Connecting…',
  connected: 'Connected',
  disconnected: 'Disconnected',
};

interface ConnectionStatusProps {
  state: ConnectionState;
  apiUrl: string;
}

export function ConnectionStatus({ state, apiUrl }: ConnectionStatusProps) {
  return (
    <div className={`connection connection--${state}`} role="status" aria-live="polite" title={`API: ${apiUrl}`}>
      <span className="connection__dot" aria-hidden="true" />
      <span className="connection__label">{LABELS[state]}</span>
    </div>
  );
}
