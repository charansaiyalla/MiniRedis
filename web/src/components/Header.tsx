import type { ConnectionState } from '../hooks/useConnection.ts';
import { ConnectionStatus } from './ConnectionStatus.tsx';

interface HeaderProps {
  connection: ConnectionState;
  apiUrl: string;
}

export function Header({ connection, apiUrl }: HeaderProps) {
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
        <code className="header__api" title="API base URL (VITE_API_BASE_URL)">
          {apiUrl}
        </code>
        <ConnectionStatus state={connection} apiUrl={apiUrl} />
      </div>
    </header>
  );
}
