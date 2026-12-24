import { useCallback, useEffect, useRef, useState } from 'react';

import { describeError } from '../api/client.ts';

export interface Polled<T> {
  data: T | undefined;
  error: string | undefined;
  loading: boolean;
  updatedAt: Date | undefined;
  // The data shown is older than it should be: the last request failed, or
  // no answer came for more than twice the interval.
  stale: boolean;
  reload: () => void;
}

export interface PollingOptions {
  enabled: boolean; // e.g. connected and logged in
  intervalMs?: number | undefined; // undefined: load once (and on version / reload)
  paused?: boolean; // the user paused live updates
  version?: number; // a change loads at once (the data changed)
  onError?: (() => void) | undefined;
}

// Loads a resource and keeps it fresh.
//
// - Never overlapping: at most one request is in flight. The next poll is
//   scheduled only after the previous answer (or failure); a reload asked
//   for while a request runs starts when it ends. A slow server is never
//   sent a queue of requests, and an old answer never overwrites a newer one.
// - Stops while the user pauses updates or the tab is hidden, and resumes
//   with an immediate request.
// - The result is a display snapshot only, dropped on unmount.
export function usePolling<T>(fetcher: () => Promise<T>, options: PollingOptions): Polled<T> {
  const { enabled, intervalMs, paused = false, version = 0, onError } = options;
  const [data, setData] = useState<T | undefined>(undefined);
  const [error, setError] = useState<string | undefined>(undefined);
  const [loading, setLoading] = useState(false);
  const [updatedAt, setUpdatedAt] = useState<Date | undefined>(undefined);
  const [now, setNow] = useState(() => Date.now());
  const [hidden, setHidden] = useState(() => typeof document !== 'undefined' && document.hidden);

  const live = enabled && !paused && !hidden && intervalMs !== undefined;

  // The loop reads the latest options through refs, so it never runs with
  // stale ones.
  const fetcherRef = useRef(fetcher);
  fetcherRef.current = fetcher;
  const onErrorRef = useRef(onError);
  onErrorRef.current = onError;
  const liveRef = useRef(live);
  liveRef.current = live;
  const intervalRef = useRef(intervalMs);
  intervalRef.current = intervalMs;
  const enabledRef = useRef(enabled);
  enabledRef.current = enabled;

  const mounted = useRef(true);
  const inFlight = useRef(false);
  const again = useRef(false); // a request was asked for while one ran
  const timer = useRef<ReturnType<typeof setTimeout> | undefined>(undefined);
  // Answers of requests started before the last fetcher change are dropped.
  const epoch = useRef(0);

  const request = useCallback(async () => {
    clearTimeout(timer.current);
    if (!mounted.current || !enabledRef.current) return;
    if (inFlight.current) {
      again.current = true;
      return;
    }
    inFlight.current = true;
    const myEpoch = epoch.current;
    setLoading(true);
    try {
      const result = await fetcherRef.current();
      if (mounted.current && myEpoch === epoch.current) {
        setData(result);
        setError(undefined);
        setUpdatedAt(new Date());
        setNow(Date.now());
      }
    } catch (cause) {
      if (mounted.current && myEpoch === epoch.current) {
        setError(describeError(cause));
        onErrorRef.current?.();
      }
    } finally {
      inFlight.current = false;
      if (mounted.current) {
        setLoading(false);
        if (again.current || myEpoch !== epoch.current) {
          again.current = false;
          void request();
        } else if (liveRef.current && intervalRef.current !== undefined) {
          timer.current = setTimeout(() => void request(), intervalRef.current);
        }
      }
    }
  }, []);

  useEffect(() => {
    mounted.current = true;
    const onVisibility = () => setHidden(document.hidden);
    document.addEventListener('visibilitychange', onVisibility);
    return () => {
      mounted.current = false;
      clearTimeout(timer.current);
      document.removeEventListener('visibilitychange', onVisibility);
    };
  }, []);

  // A clock for the stale indicator.
  useEffect(() => {
    if (intervalMs === undefined) return undefined;
    const tick = setInterval(() => setNow(Date.now()), 1000);
    return () => clearInterval(tick);
  }, [intervalMs]);

  // Another resource (fetcher), new data (version), or polling (re)started:
  // load now.
  useEffect(() => {
    epoch.current += 1;
  }, [fetcher]);
  useEffect(() => {
    if (!enabled) return;
    void request();
  }, [request, fetcher, enabled, version]);
  // Pausing stops the schedule; resuming loads at once.
  const wasLive = useRef(live);
  useEffect(() => {
    if (live && !wasLive.current) void request();
    if (!live) clearTimeout(timer.current);
    wasLive.current = live;
  }, [request, live]);

  // Data kept from before a disconnection (polling disabled) is stale too.
  const stale =
    data !== undefined &&
    (!enabled ||
      error !== undefined ||
      (live && updatedAt !== undefined && intervalMs !== undefined && now - updatedAt.getTime() > 2 * intervalMs + 1000));

  return { data, error, loading, updatedAt, stale, reload: request };
}
