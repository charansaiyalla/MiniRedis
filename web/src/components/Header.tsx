import type { Role } from '../api/client.ts';
import type { ConnectionState } from '../hooks/useConnection.ts';
import { ConnectionStatus } from './ConnectionStatus.tsx';

interface HeaderProps {
  connection: ConnectionState;
  apiUrl: string;
  paused: boolean;
  onTogglePause: () => void;
  // undefined: authentication is off on the server.
  user?: { name: string; role: Role } | undefined;
  onLogout?: (() => void) | undefined;
}

export const ROLE_LABELS: Record<Role, string> = {
  readonly: 'Read-only',
  readwrite: 'Read-write',
  admin: 'Admin',
};

export function Header({ connection, apiUrl, paused, onTogglePause, user, onLogout }: HeaderProps) {
  return (
    <header className="header">
      <div className="header__brand">
        <span className="header__logo" aria-hidden="true">
          ▤
        </span>
        <div>
          <h1 className="header__title">
            Mini<span className="accent">Redis</span>
          </h1>
          <p className="header__subtitle">In-memory key-value store · C++20 engine</p>
        </div>
      </div>
      <div className="header__status">
        <button
          type="button"
          className={`button button--small${paused ? ' button--accent' : ''}`}
          onClick={onTogglePause}
          aria-pressed={paused}
          title={paused ? 'Live updates are paused' : 'Pause live updates on every page'}
        >
          {paused ? 'Resume updates' : 'Pause updates'}
        </button>
        <code className="header__api" title="API base URL (VITE_API_BASE_URL)">
          {apiUrl}
        </code>
        <ConnectionStatus state={connection} apiUrl={apiUrl} />
        {user !== undefined && (
          <div className="header__user">
            <span className="header__username" title="Logged in">
              {user.name}
            </span>
            <span className={`role role--${user.role}`}>{ROLE_LABELS[user.role]}</span>
            {onLogout !== undefined && (
              <button type="button" className="button button--small" onClick={onLogout}>
                Log out
              </button>
            )}
          </div>
        )}
      </div>
    </header>
  );
}
