import { useCallback, useEffect, useRef, useState } from 'react';

import type { ApiClient } from '../api/client.ts';

export type ConnectionState = 'checking' | 'connected' | 'disconnected';

export interface Connection {
  state: ConnectionState;
  lastChecked: Date | undefined;
  checkNow: () => void;
}

// Polls GET /api/health so the header always shows whether the server is
// reachable. A request in flight is never overlapped by the next poll.
export function useConnection(client: ApiClient, intervalMs = 5000): Connection {
  const [state, setState] = useState<ConnectionState>('checking');
  const [lastChecked, setLastChecked] = useState<Date | undefined>(undefined);
  const inFlight = useRef(false);
  const mounted = useRef(true);

  const check = useCallback(async () => {
    if (inFlight.current) return;
    inFlight.current = true;
    try {
      await client.health();
      if (mounted.current) setState('connected');
    } catch {
      if (mounted.current) setState('disconnected');
    } finally {
      inFlight.current = false;
      if (mounted.current) setLastChecked(new Date());
    }
  }, [client]);

  useEffect(() => {
    mounted.current = true;
    void check();
    const timer = setInterval(() => void check(), intervalMs);
    return () => {
      mounted.current = false;
      clearInterval(timer);
    };
  }, [check, intervalMs]);

  const checkNow = useCallback(() => void check(), [check]);
  return { state, lastChecked, checkNow };
}
