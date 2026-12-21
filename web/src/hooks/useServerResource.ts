import { useCallback, useEffect, useRef, useState } from 'react';

import { describeError } from '../api/client.ts';

export interface ServerResource<T> {
  data: T | undefined;
  error: string | undefined;
  loading: boolean;
  updatedAt: Date | undefined;
  reload: () => void;
}

// Loads one API resource (stats, keys) and reloads it whenever `version`
// changes (after a command modified the data, or after reconnecting), when
// reload() is called and, optionally, every `intervalMs`.
//
// The result is only a display snapshot of the server's state; it is never
// used as a database and is dropped when the component unmounts.
export function useServerResource<T>(
  fetcher: () => Promise<T>,
  version: number,
  enabled: boolean,
  intervalMs?: number,
  // Called when a request fails, e.g. so the connection indicator can
  // re-check the server at once instead of at its next poll.
  onError?: () => void,
): ServerResource<T> {
  const onErrorRef = useRef(onError);
  onErrorRef.current = onError;
  const [data, setData] = useState<T | undefined>(undefined);
  const [error, setError] = useState<string | undefined>(undefined);
  const [loading, setLoading] = useState(false);
  const [updatedAt, setUpdatedAt] = useState<Date | undefined>(undefined);
  // Only the newest request may update the state, so a slow old response can
  // never overwrite a newer one.
  const latestRequest = useRef(0);

  const load = useCallback(async () => {
    const requestId = ++latestRequest.current;
    setLoading(true);
    try {
      const result = await fetcher();
      if (requestId !== latestRequest.current) return;
      setData(result);
      setError(undefined);
      setUpdatedAt(new Date());
    } catch (cause) {
      if (requestId !== latestRequest.current) return;
      setError(describeError(cause));
      onErrorRef.current?.();
    } finally {
      if (requestId === latestRequest.current) setLoading(false);
    }
  }, [fetcher]);

  useEffect(() => {
    if (!enabled) return undefined;
    void load();
    if (intervalMs === undefined) return undefined;
    const timer = setInterval(() => void load(), intervalMs);
    return () => clearInterval(timer);
  }, [load, version, enabled, intervalMs]);

  useEffect(
    () => () => {
      // Ignore responses that arrive after unmounting.
      latestRequest.current += 1;
    },
    [],
  );

  return { data, error, loading, updatedAt, reload: () => void load() };
}
