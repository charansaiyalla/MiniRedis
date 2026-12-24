import { useCallback, useState, type FormEvent } from 'react';

import { describeError, type ApiClient, type Role, type UserEntry } from '../api/client.ts';
import { usePolling } from '../hooks/usePolling.ts';
import { POLL_INTERVALS } from '../lib/preferences.ts';
import { ROLE_LABELS } from './Header.tsx';
import { Notice } from './Notice.tsx';

interface SettingsProps {
  client: ApiClient;
  connected: boolean;
  authEnabled: boolean;
  username: string | null;
  isAdmin: boolean;
  intervalMs: number;
  paused: boolean;
  onIntervalChange: (ms: number) => void;
  onPausedChange: (paused: boolean) => void;
  // Asks the server who is logged in (after changing one's own role).
  onSessionChanged: () => void;
}

const ROLES: Role[] = ['readonly', 'readwrite', 'admin'];

type Message = { tone: 'error' | 'info'; text: string } | undefined;

export function Settings(props: SettingsProps) {
  const { client, connected, authEnabled, username, isAdmin, intervalMs, paused, onIntervalChange, onPausedChange, onSessionChanged } =
    props;

  return (
    <div className="page">
      <div className="page__head">
        <div>
          <h2 className="page__title">Settings</h2>
          <p className="page__subtitle">Live updates for this browser, your account and, for administrators, users.</p>
        </div>
      </div>

      <section className="card settings">
        <h3 className="card__title">Live updates</h3>
        <label className="field field--inline">
          <span className="field__label">Refresh every</span>
          <select className="input" value={intervalMs} onChange={(event) => onIntervalChange(Number(event.target.value))}>
            {POLL_INTERVALS.map((ms) => (
              <option key={ms} value={ms}>
                {ms / 1000} s
              </option>
            ))}
          </select>
        </label>
        <label className="checkbox">
          <input type="checkbox" checked={paused} onChange={(event) => onPausedChange(event.target.checked)} />
          Pause live updates (pages keep their last figures; use Refresh to update one)
        </label>
        <p className="muted small">
          A page sends its next request only after the previous one has answered, and none while the tab is hidden.
          The interval is remembered in this browser; nothing else is stored.
        </p>
      </section>

      {!authEnabled && (
        <Notice tone="info" title="Authentication is off on this server">
          <p>
            Everyone who can reach it has full access. To require logins, start the server with{' '}
            <code>MINIREDIS_AUTH=on</code> (see docs/security.md).
          </p>
        </Notice>
      )}

      {authEnabled && username !== null && <PasswordForm client={client} username={username} />}
      {authEnabled && isAdmin && connected && (
        <UserManagement client={client} self={username} onSessionChanged={onSessionChanged} />
      )}
    </div>
  );
}

function PasswordForm({ client, username }: { client: ApiClient; username: string }) {
  const [password, setPassword] = useState('');
  const [confirm, setConfirm] = useState('');
  const [busy, setBusy] = useState(false);
  const [message, setMessage] = useState<Message>(undefined);

  async function submit(event: FormEvent) {
    event.preventDefault();
    if (password !== confirm) {
      setMessage({ tone: 'error', text: 'The two passwords differ.' });
      return;
    }
    setBusy(true);
    try {
      await client.updateUser(username, { password });
      setMessage({ tone: 'info', text: 'Password changed.' });
      setPassword('');
      setConfirm('');
    } catch (cause) {
      setMessage({ tone: 'error', text: describeError(cause) });
    } finally {
      setBusy(false);
    }
  }

  return (
    <form className="card settings" onSubmit={(event) => void submit(event)}>
      <h3 className="card__title">Your password</h3>
      <div className="form-row">
        <label className="field">
          <span className="field__label">New password</span>
          <input
            className="input"
            type="password"
            value={password}
            onChange={(event) => setPassword(event.target.value)}
            autoComplete="new-password"
            minLength={8}
            required
          />
        </label>
        <label className="field">
          <span className="field__label">Repeat it</span>
          <input
            className="input"
            type="password"
            value={confirm}
            onChange={(event) => setConfirm(event.target.value)}
            autoComplete="new-password"
            required
          />
        </label>
        <button type="submit" className="button button--accent" disabled={busy || password === ''}>
          Change password
        </button>
      </div>
      {message !== undefined && (
        <p className={message.tone === 'error' ? 'form-error' : 'form-ok'} role="status">
          {message.text}
        </p>
      )}
    </form>
  );
}

function UserManagement({
  client,
  self,
  onSessionChanged,
}: {
  client: ApiClient;
  self: string | null;
  onSessionChanged: () => void;
}) {
  const fetchUsers = useCallback(() => client.users(), [client]);
  const [version, setVersion] = useState(0);
  const users = usePolling(fetchUsers, { enabled: true, version });
  const [message, setMessage] = useState<Message>(undefined);
  const [name, setName] = useState('');
  const [password, setPassword] = useState('');
  const [role, setRole] = useState<Role>('readonly');

  // True if the action succeeded.
  async function act(action: () => Promise<void>, done: string): Promise<boolean> {
    try {
      await action();
      setMessage({ tone: 'info', text: done });
      setVersion((value) => value + 1);
      return true;
    } catch (cause) {
      setMessage({ tone: 'error', text: describeError(cause) });
      return false;
    }
  }

  async function add(event: FormEvent) {
    event.preventDefault();
    // The form keeps what was typed if the server refuses it.
    if (await act(() => client.addUser(name.trim(), password, role), `Added ${name.trim()}.`)) {
      setName('');
      setPassword('');
    }
  }

  function remove(user: UserEntry) {
    if (!window.confirm(`Delete the user "${user.username}"? Their sessions end at once.`)) return;
    void act(() => client.deleteUser(user.username), `Deleted ${user.username}.`);
  }

  return (
    <section className="card settings">
      <h3 className="card__title">Users</h3>
      {users.error !== undefined && <p className="form-error">{users.error}</p>}
      {users.data !== undefined && (
        <table className="kv">
          <thead>
            <tr>
              <th scope="col">User</th>
              <th scope="col">Role</th>
              <th scope="col" className="kv__actions">
                <span className="visually-hidden">Actions</span>
              </th>
            </tr>
          </thead>
          <tbody>
            {users.data.map((user) => (
              <tr key={user.username}>
                <td>
                  <code>{user.username}</code>
                  {user.username === self && <span className="badge">you</span>}
                </td>
                <td>
                  <select
                    className="input input--compact"
                    value={user.role}
                    aria-label={`Role of ${user.username}`}
                    onChange={(event) => {
                      const next = event.target.value as Role;
                      void act(
                        () => client.updateUser(user.username, { role: next }),
                        `${user.username} is now ${ROLE_LABELS[next]}.`,
                      ).then((changed) => {
                        // A changed own role changes what this page may show.
                        if (changed && user.username === self) onSessionChanged();
                      });
                    }}
                  >
                    {ROLES.map((option) => (
                      <option key={option} value={option}>
                        {ROLE_LABELS[option]}
                      </option>
                    ))}
                  </select>
                </td>
                <td className="kv__actions">
                  <button type="button" className="button button--small button--danger" onClick={() => remove(user)}>
                    Delete
                  </button>
                </td>
              </tr>
            ))}
          </tbody>
        </table>
      )}
      <form className="form-row" onSubmit={(event) => void add(event)}>
        <label className="field">
          <span className="field__label">New user</span>
          <input
            className="input"
            value={name}
            onChange={(event) => setName(event.target.value)}
            pattern="[A-Za-z0-9._\-]{1,64}"
            title="1 to 64 letters, digits, dots, underscores or hyphens"
            autoComplete="off"
            required
          />
        </label>
        <label className="field">
          <span className="field__label">Password</span>
          <input
            className="input"
            type="password"
            value={password}
            onChange={(event) => setPassword(event.target.value)}
            autoComplete="new-password"
            minLength={8}
            required
          />
        </label>
        <label className="field">
          <span className="field__label">Role</span>
          <select className="input" value={role} onChange={(event) => setRole(event.target.value as Role)}>
            {ROLES.map((option) => (
              <option key={option} value={option}>
                {ROLE_LABELS[option]}
              </option>
            ))}
          </select>
        </label>
        <button type="submit" className="button button--accent">
          Add user
        </button>
      </form>
      {message !== undefined && (
        <p className={message.tone === 'error' ? 'form-error' : 'form-ok'} role="status">
          {message.text}
        </p>
      )}
      <p className="muted small">
        The server refuses to remove or demote the last administrator. Passwords are stored as Argon2id hashes.
      </p>
    </section>
  );
}
