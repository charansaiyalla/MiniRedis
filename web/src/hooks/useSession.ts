import { useCallback, useEffect, useState } from 'react';

import { describeError, type ApiClient, type Role, type Session } from '../api/client.ts';

export interface SessionState {
  // loading: asking the server; ready: `session` is known; unreachable: the
  // server did not answer (the app shows the connection notice).
  status: 'loading' | 'ready' | 'unreachable';
  session: Session | undefined;
  // Shown on the login form: the session ended while the page was open.
  expired: boolean;
  error: string | undefined;
  // The role to apply in the UI; null = authentication off (all allowed).
  role: Role | null;
  // True when the user must log in before seeing anything.
  needsLogin: boolean;
  login: (username: string, password: string) => Promise<void>;
  logout: () => Promise<void>;
  refresh: () => void;
}

// Who is logged in. The session itself is an HttpOnly cookie the page cannot
// read; this asks the server (GET /api/session) and follows 401 answers.
export function useSession(client: ApiClient): SessionState {
  const [status, setStatus] = useState<SessionState['status']>('loading');
  const [session, setSession] = useState<Session | undefined>(undefined);
  const [expired, setExpired] = useState(false);
  const [error, setError] = useState<string | undefined>(undefined);

  const refresh = useCallback(() => {
    client
      .session()
      .then((value) => {
        setSession(value);
        setStatus('ready');
        setError(undefined);
      })
      .catch((cause: unknown) => {
        setStatus('unreachable');
        setError(describeError(cause));
      });
  }, [client]);

  useEffect(() => {
    refresh();
  }, [refresh]);

  // A failed session request is retried while the page stays open: one
  // failure (a rate limit, a timeout) must not leave the page waiting for
  // a reload.
  useEffect(() => {
    if (status !== 'unreachable') return undefined;
    const timer = setTimeout(refresh, 3000);
    return () => clearTimeout(timer);
  }, [status, error, refresh]);

  // Another tab logged in again (the client noticed a replaced session):
  // show who is logged in now.
  useEffect(() => client.onSessionChanged(refresh), [client, refresh]);

  // A 401 from any request: the session expired or was ended elsewhere.
  useEffect(
    () =>
      client.onUnauthorized(() => {
        setSession((previous) => {
          if (previous?.authEnabled === true && previous.authenticated) setExpired(true);
          return previous === undefined
            ? previous
            : { ...previous, authenticated: false, username: null, role: null };
        });
      }),
    [client],
  );

  const login = useCallback(
    async (username: string, password: string) => {
      const value = await client.login(username, password);
      setSession(value);
      setStatus('ready');
      setExpired(false);
    },
    [client],
  );

  const logout = useCallback(async () => {
    try {
      await client.logout();
    } finally {
      setExpired(false);
      setSession((previous) =>
        previous === undefined ? previous : { ...previous, authenticated: false, username: null, role: null },
      );
    }
  }, [client]);

  const authEnabled = session?.authEnabled === true;
  return {
    status,
    session,
    expired,
    error,
    role: authEnabled ? (session?.role ?? null) : null,
    needsLogin: status === 'ready' && authEnabled && session?.authenticated !== true,
    login,
    logout,
    refresh,
  };
}
