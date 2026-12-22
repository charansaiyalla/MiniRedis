import { useState, type FormEvent } from 'react';

import { describeError } from '../api/client.ts';

interface LoginPageProps {
  apiUrl: string;
  expired: boolean;
  onLogin: (username: string, password: string) => Promise<void>;
}

// Shown when the server has authentication on and there is no session. The
// password goes straight to POST /api/login and is never stored: the server
// answers with an HttpOnly cookie the page cannot read.
export function LoginPage({ apiUrl, expired, onLogin }: LoginPageProps) {
  const [username, setUsername] = useState('');
  const [password, setPassword] = useState('');
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState<string | undefined>(undefined);

  async function submit(event: FormEvent) {
    event.preventDefault();
    if (busy) return;
    setBusy(true);
    setError(undefined);
    try {
      await onLogin(username.trim(), password);
    } catch (cause) {
      setError(describeError(cause));
      setPassword('');
    } finally {
      setBusy(false);
    }
  }

  return (
    <div className="login">
      <form className="card login__card" onSubmit={(event) => void submit(event)}>
        <h1 className="header__title">
          Mini<span className="accent">Redis</span>
        </h1>
        <p className="muted small">
          Log in to <code>{apiUrl}</code>
        </p>
        {expired && (
          <p className="notice notice--info" role="status">
            Your session ended. Log in again to continue.
          </p>
        )}
        <label className="field">
          <span className="field__label">User name</span>
          <input
            className="input"
            value={username}
            onChange={(event) => setUsername(event.target.value)}
            autoComplete="username"
            autoCapitalize="off"
            spellCheck={false}
            required
            autoFocus
          />
        </label>
        <label className="field">
          <span className="field__label">Password</span>
          <input
            className="input"
            type="password"
            value={password}
            onChange={(event) => setPassword(event.target.value)}
            autoComplete="current-password"
            required
          />
        </label>
        {error !== undefined && (
          <p className="form-error" role="alert">
            {error}
          </p>
        )}
        <button type="submit" className="button button--accent" disabled={busy || username.trim() === ''}>
          {busy ? 'Logging in…' : 'Log in'}
        </button>
      </form>
    </div>
  );
}
