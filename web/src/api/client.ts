// The only module that talks to the MiniRedisServer HTTP API.
//
// Every value shown in the GUI comes from a call made here, so the browser
// never holds its own copy of the database: the C++ engine on the server is
// the single source of truth. See docs/api.md for the API contract.
//
// Authentication (docs/security.md): the session lives in an HttpOnly cookie
// that this code can neither read nor store, so every request is sent with
// credentials: 'include'. The CSRF token from the login or session answer is
// kept in memory only (never localStorage) and sent as X-CSRF-Token on
// POST, PUT and DELETE. A reload asks GET /api/session for it again.
//
// The fetch function is injectable so the client can be tested without a
// browser or a server (see client.test.ts).

import { type ClusterResponse, parseClusterResponse } from './cluster.ts';

export type CommandResponse =
  | { status: 'success'; output: string }
  | { status: 'error'; error: string }
  | { status: 'exit'; output: string };

export interface KeyEntry {
  key: string;
  value: string; // possibly cut to valueLimit bytes (see valueTruncated)
  valueBytes: number;
  valueTruncated: boolean;
  ttlMs: number | null; // remaining time to live; null = no TTL
}

export interface KeysResponse {
  total: number; // keys in the store
  matched: number; // keys matching the filter
  returned: number;
  limit: number;
  truncated: boolean; // more matching keys after this page
  nextCursor: string | null; // pass as `after` for the next page
  entries: KeyEntry[];
}

export interface KeysQuery {
  after?: string;
  match?: string; // glob: * ? and \ escapes
  limit?: number;
  valueLimit?: number;
}

export interface PersistenceStats {
  enabled: boolean;
  healthy?: boolean;
  fsync?: string;
  aofBytesSinceSnapshot?: number;
  lastSnapshotUnixMs?: number | null;
  snapshots?: number;
  snapshotFailures?: number;
}

export interface StatsResponse {
  keys: number;
  dataBytes: number;
  estimatedMemoryBytes: number;
  // The engine's memory limit in bytes of estimated usage; null = no limit.
  maxMemoryBytes: number | null;
  expiringKeys: number; // keys that have a TTL
  expiredKeys: number; // removed because their TTL ran out (since the server started)
  evictedKeys: number; // removed to stay within the memory limit (since the server started)
  processMemoryBytes: number | null;
  persistence?: PersistenceStats;
}

export type HealthState = 'ok' | 'degraded' | 'down';

export interface HealthComponent {
  name: string;
  status: HealthState;
  detail: string;
}

export interface HealthResponse {
  status: HealthState;
  uptimeSeconds: number;
  components: HealthComponent[];
}

export type Role = 'readonly' | 'readwrite' | 'admin';

export interface Session {
  authEnabled: boolean;
  authenticated: boolean;
  username: string | null;
  role: Role | null;
}

export interface HistogramSummary {
  count: number;
  sumSeconds: number;
  avgMicros: number;
  minMicros: number;
  maxMicros: number;
  p50Micros: number;
  p95Micros: number;
  p99Micros: number;
  boundsMicros: number[]; // bucket upper bounds; one fewer than counts
  counts: number[]; // per bucket, not cumulative
}

export interface MetricSeries {
  labels: Record<string, string>;
  value?: number;
  histogram?: HistogramSummary;
}

export interface MetricFamily {
  type: 'counter' | 'gauge' | 'histogram';
  help: string;
  series: MetricSeries[];
}

export interface MetricsResponse {
  timestampMs: number;
  commandLatency: HistogramSummary | null;
  metrics: Record<string, MetricFamily>;
}

export interface InfoSetting {
  key: string;
  value: string;
  source: string;
  description: string;
  reloadable: boolean;
}

export interface InfoResponse {
  service: string;
  version: string;
  compiler: string;
  platform: string;
  buildType: string;
  uptimeSeconds: number;
  status: HealthState;
  components: HealthComponent[];
  http: { host: string; port: number; rateLimitPerSecond: number; secureCookies: boolean; allowedOrigins: string[] };
  listeners: string[];
  authEnabled: boolean;
  metricsEnabled: boolean;
  persistenceEnabled: boolean;
  commands: number;
  configuration: InfoSetting[] | null; // administrators only
}

export interface UserEntry {
  username: string;
  role: Role;
}

export type ApiErrorKind = 'network' | 'timeout' | 'http' | 'invalid-response';

// Raised when a request could not be completed. Errors reported by the
// engine itself (unknown command, wrong arguments...) are NOT ApiErrors: they
// arrive as a normal CommandResponse with status "error".
export class ApiError extends Error {
  readonly kind: ApiErrorKind;
  readonly httpStatus: number | undefined;

  constructor(kind: ApiErrorKind, message: string, httpStatus?: number) {
    super(message);
    this.name = 'ApiError';
    this.kind = kind;
    this.httpStatus = httpStatus;
  }
}

// True for "log in first" (no session, or it expired).
export function isUnauthorized(error: unknown): boolean {
  return error instanceof ApiError && error.httpStatus === 401;
}

export interface ApiClient {
  readonly baseUrl: string;
  health(): Promise<HealthResponse>;
  command(commandLine: string): Promise<CommandResponse>;
  keys(query?: KeysQuery): Promise<KeysResponse>;
  stats(): Promise<StatsResponse>;
  metrics(): Promise<MetricsResponse>;
  info(): Promise<InfoResponse>;
  cluster(): Promise<ClusterResponse>;
  session(): Promise<Session>;
  login(username: string, password: string): Promise<Session>;
  logout(): Promise<void>;
  users(): Promise<UserEntry[]>;
  addUser(username: string, password: string, role: Role): Promise<void>;
  updateUser(username: string, change: { role?: Role; password?: string }): Promise<void>;
  deleteUser(username: string): Promise<void>;
  // Called with every 401 (the session ended): the app shows the login.
  onUnauthorized(listener: () => void): () => void;
  // Called when a request found that the session changed under this page
  // (another tab logged in again): the app asks who is logged in now.
  onSessionChanged(listener: () => void): () => void;
}

export type FetchFunction = (input: string, init?: RequestInit) => Promise<Response>;

export const DEFAULT_TIMEOUT_MS = 10_000;
// CLUSTER PROMOTE, MIGRATE, REBALANCE and SETUP block on the server while
// voters are asked, leases run out and data is copied: they get longer, so
// the page does not report a failure the server is still completing.
export const CLUSTER_ADMIN_TIMEOUT_MS = 120_000;

export function commandTimeoutMs(commandLine: string, base: number = DEFAULT_TIMEOUT_MS): number {
  const words = commandLine.trim().split(/\s+/).map((word) => word.toUpperCase());
  const blocking = words[0] === 'CLUSTER' && ['PROMOTE', 'MIGRATE', 'REBALANCE', 'SETUP'].includes(words[1] ?? '');
  return blocking ? Math.max(base, CLUSTER_ADMIN_TIMEOUT_MS) : base;
}

export function normalizeBaseUrl(url: string): string {
  return url.trim().replace(/\/+$/, '');
}

// --- Response validation ---------------------------------------------------------

type JsonObject = Record<string, unknown>;

function isObject(value: unknown): value is JsonObject {
  return typeof value === 'object' && value !== null && !Array.isArray(value);
}

function isCount(value: unknown): value is number {
  return typeof value === 'number' && Number.isInteger(value) && value >= 0;
}

function isNumber(value: unknown): value is number {
  return typeof value === 'number' && Number.isFinite(value);
}

function isRole(value: unknown): value is Role {
  return value === 'readonly' || value === 'readwrite' || value === 'admin';
}

function isHealthState(value: unknown): value is HealthState {
  return value === 'ok' || value === 'degraded' || value === 'down';
}

const encoder = new TextEncoder();

export function parseCommandResponse(body: unknown): CommandResponse | undefined {
  if (!isObject(body)) return undefined;
  if ((body.status === 'success' || body.status === 'exit') && typeof body.output === 'string') {
    return { status: body.status, output: body.output };
  }
  if (body.status === 'error' && typeof body.error === 'string') {
    return { status: 'error', error: body.error };
  }
  return undefined;
}

// Accepts the paged format and, for older servers, the plain one (no
// matched / nextCursor / valueBytes / ttlMs).
export function parseKeysResponse(body: unknown): KeysResponse | undefined {
  if (!isObject(body) || !isCount(body.total) || !isCount(body.returned) || !isCount(body.limit)) {
    return undefined;
  }
  if (typeof body.truncated !== 'boolean' || !Array.isArray(body.entries)) return undefined;
  const entries: KeyEntry[] = [];
  for (const entry of body.entries) {
    if (!isObject(entry) || typeof entry.key !== 'string' || typeof entry.value !== 'string') {
      return undefined;
    }
    const valueBytes = entry.valueBytes === undefined ? encoder.encode(entry.value).length : entry.valueBytes;
    const ttlMs = entry.ttlMs === undefined ? null : entry.ttlMs;
    if (!isCount(valueBytes) || (ttlMs !== null && !isCount(ttlMs))) return undefined;
    entries.push({
      key: entry.key,
      value: entry.value,
      valueBytes,
      valueTruncated: entry.valueTruncated === true,
      ttlMs,
    });
  }
  const matched = body.matched === undefined ? body.total : body.matched;
  const nextCursor = body.nextCursor === undefined ? null : body.nextCursor;
  if (!isCount(matched) || (nextCursor !== null && typeof nextCursor !== 'string')) return undefined;
  return {
    total: body.total,
    matched,
    returned: body.returned,
    limit: body.limit,
    truncated: body.truncated,
    nextCursor,
    entries,
  };
}

function parsePersistence(value: unknown): PersistenceStats | undefined {
  if (!isObject(value) || typeof value.enabled !== 'boolean') return undefined;
  const out: PersistenceStats = { enabled: value.enabled };
  if (typeof value.healthy === 'boolean') out.healthy = value.healthy;
  if (typeof value.fsync === 'string') out.fsync = value.fsync;
  if (isCount(value.aofBytesSinceSnapshot)) out.aofBytesSinceSnapshot = value.aofBytesSinceSnapshot;
  if (value.lastSnapshotUnixMs === null || isCount(value.lastSnapshotUnixMs)) {
    out.lastSnapshotUnixMs = value.lastSnapshotUnixMs;
  }
  if (isCount(value.snapshots)) out.snapshots = value.snapshots;
  if (isCount(value.snapshotFailures)) out.snapshotFailures = value.snapshotFailures;
  return out;
}

export function parseStatsResponse(body: unknown): StatsResponse | undefined {
  if (!isObject(body) || !isCount(body.keys) || !isCount(body.dataBytes) || !isCount(body.estimatedMemoryBytes)) {
    return undefined;
  }
  if (!isCount(body.expiringKeys) || !isCount(body.expiredKeys) || !isCount(body.evictedKeys)) return undefined;
  const maxMemory = body.maxMemoryBytes;
  if (maxMemory !== null && !isCount(maxMemory)) return undefined;
  const processMemory = body.processMemoryBytes;
  if (processMemory !== null && !isCount(processMemory)) return undefined;
  const stats: StatsResponse = {
    keys: body.keys,
    dataBytes: body.dataBytes,
    estimatedMemoryBytes: body.estimatedMemoryBytes,
    maxMemoryBytes: maxMemory,
    expiringKeys: body.expiringKeys,
    expiredKeys: body.expiredKeys,
    evictedKeys: body.evictedKeys,
    processMemoryBytes: processMemory,
  };
  const persistence = parsePersistence(body.persistence);
  if (persistence !== undefined) stats.persistence = persistence;
  return stats;
}

function parseComponents(value: unknown): HealthComponent[] | undefined {
  if (!Array.isArray(value)) return [];
  const out: HealthComponent[] = [];
  for (const item of value) {
    if (!isObject(item) || typeof item.name !== 'string' || !isHealthState(item.status)) return undefined;
    out.push({ name: item.name, status: item.status, detail: typeof item.detail === 'string' ? item.detail : '' });
  }
  return out;
}

export function parseHealthResponse(body: unknown): HealthResponse | undefined {
  if (!isObject(body) || !isHealthState(body.status)) return undefined;
  const components = parseComponents(body.components);
  if (components === undefined) return undefined;
  return {
    status: body.status,
    uptimeSeconds: isNumber(body.uptimeSeconds) ? body.uptimeSeconds : 0,
    components,
  };
}

export function parseSession(body: unknown): Session | undefined {
  if (!isObject(body) || typeof body.authEnabled !== 'boolean') return undefined;
  const authenticated = body.authenticated === true;
  const username = typeof body.username === 'string' && body.username !== '' ? body.username : null;
  const role = isRole(body.role) ? body.role : null;
  return { authEnabled: body.authEnabled, authenticated, username, role };
}

const HISTOGRAM_FIELDS = [
  'count',
  'sumSeconds',
  'avgMicros',
  'minMicros',
  'maxMicros',
  'p50Micros',
  'p95Micros',
  'p99Micros',
] as const;

function parseHistogram(value: unknown): HistogramSummary | undefined {
  if (!isObject(value)) return undefined;
  const numbers: Partial<Record<(typeof HISTOGRAM_FIELDS)[number], number>> = {};
  for (const field of HISTOGRAM_FIELDS) {
    const item = value[field];
    if (!isNumber(item)) return undefined;
    numbers[field] = item;
  }
  const bounds: unknown[] = Array.isArray(value.boundsMicros) ? value.boundsMicros : [];
  const counts: unknown[] = Array.isArray(value.counts) ? value.counts : [];
  const boundsMicros = bounds.filter(isNumber);
  const bucketCounts = counts.filter(isCount);
  if (boundsMicros.length !== bounds.length || bucketCounts.length !== counts.length) return undefined;
  return {
    count: numbers.count ?? 0,
    sumSeconds: numbers.sumSeconds ?? 0,
    avgMicros: numbers.avgMicros ?? 0,
    minMicros: numbers.minMicros ?? 0,
    maxMicros: numbers.maxMicros ?? 0,
    p50Micros: numbers.p50Micros ?? 0,
    p95Micros: numbers.p95Micros ?? 0,
    p99Micros: numbers.p99Micros ?? 0,
    boundsMicros,
    counts: bucketCounts,
  };
}

export function parseMetricsResponse(body: unknown): MetricsResponse | undefined {
  if (!isObject(body) || !isNumber(body.timestampMs) || !isObject(body.metrics)) return undefined;
  const metrics: Record<string, MetricFamily> = {};
  for (const [name, family] of Object.entries(body.metrics)) {
    if (!isObject(family) || !Array.isArray(family.series)) return undefined;
    if (family.type !== 'counter' && family.type !== 'gauge' && family.type !== 'histogram') return undefined;
    const series: MetricSeries[] = [];
    for (const item of family.series) {
      if (!isObject(item) || !isObject(item.labels)) return undefined;
      const labels: Record<string, string> = {};
      for (const [key, value] of Object.entries(item.labels)) {
        if (typeof value !== 'string') return undefined;
        labels[key] = value;
      }
      const entry: MetricSeries = { labels };
      if (isNumber(item.value)) entry.value = item.value;
      if (item.histogram !== undefined) {
        const histogram = parseHistogram(item.histogram);
        if (histogram === undefined) return undefined;
        entry.histogram = histogram;
      }
      series.push(entry);
    }
    metrics[name] = { type: family.type, help: typeof family.help === 'string' ? family.help : '', series };
  }
  let commandLatency: HistogramSummary | null = null;
  if (body.commandLatency !== null && body.commandLatency !== undefined) {
    const latency = parseHistogram(body.commandLatency);
    if (latency === undefined) return undefined;
    commandLatency = latency;
  }
  return { timestampMs: body.timestampMs, commandLatency, metrics };
}

function strings(value: unknown): string[] {
  return Array.isArray(value) ? value.filter((item): item is string => typeof item === 'string') : [];
}

export function parseInfoResponse(body: unknown): InfoResponse | undefined {
  if (!isObject(body) || typeof body.version !== 'string' || !isObject(body.http)) return undefined;
  const components = parseComponents(body.components);
  if (components === undefined || !isHealthState(body.status)) return undefined;
  let configuration: InfoSetting[] | null = null;
  if (Array.isArray(body.configuration)) {
    configuration = [];
    for (const item of body.configuration) {
      if (!isObject(item) || typeof item.key !== 'string' || typeof item.value !== 'string') return undefined;
      configuration.push({
        key: item.key,
        value: item.value,
        source: typeof item.source === 'string' ? item.source : '',
        description: typeof item.description === 'string' ? item.description : '',
        reloadable: item.reloadable === true,
      });
    }
  }
  const http = body.http;
  const text = (value: unknown) => (typeof value === 'string' ? value : '');
  return {
    service: text(body.service),
    version: body.version,
    compiler: text(body.compiler),
    platform: text(body.platform),
    buildType: text(body.buildType),
    uptimeSeconds: isNumber(body.uptimeSeconds) ? body.uptimeSeconds : 0,
    status: body.status,
    components,
    http: {
      host: text(http.host),
      port: isNumber(http.port) ? http.port : 0,
      rateLimitPerSecond: isNumber(http.rateLimitPerSecond) ? http.rateLimitPerSecond : 0,
      secureCookies: http.secureCookies === true,
      allowedOrigins: strings(http.allowedOrigins),
    },
    listeners: strings(body.listeners),
    authEnabled: body.authEnabled === true,
    metricsEnabled: body.metricsEnabled === true,
    persistenceEnabled: body.persistenceEnabled === true,
    commands: isCount(body.commands) ? body.commands : 0,
    configuration,
  };
}

// The path for GET /api/keys; without parameters, the plain listing.
export function keysPath(query: KeysQuery = {}): string {
  const params = new URLSearchParams();
  if (query.after !== undefined && query.after !== '') params.set('after', query.after);
  if (query.match !== undefined && query.match !== '') params.set('match', query.match);
  if (query.limit !== undefined) params.set('limit', String(query.limit));
  if (query.valueLimit !== undefined) params.set('valueLimit', String(query.valueLimit));
  const text = params.toString();
  return text === '' ? '/api/keys' : `/api/keys?${text}`;
}

// --- Client ---------------------------------------------------------------------------

export function createApiClient(
  baseUrl: string,
  fetchImpl: FetchFunction = (input, init) => fetch(input, init),
  timeoutMs: number = DEFAULT_TIMEOUT_MS,
): ApiClient {
  const root = normalizeBaseUrl(baseUrl);
  // In memory only; see the comment at the top of this file.
  let csrfToken = '';
  const unauthorizedListeners = new Set<() => void>();
  const sessionChangedListeners = new Set<() => void>();

  function remember(body: unknown) {
    if (isObject(body) && typeof body.csrfToken === 'string') csrfToken = body.csrfToken;
  }

  async function request(path: string, init: RequestInit = {}, limitMs: number = timeoutMs): Promise<unknown> {
    const method = (init.method ?? 'GET').toUpperCase();
    const first = await send(path, init, method, limitMs);
    // A stale CSRF token (another tab logged in again and replaced the
    // session cookie): fetch the current session's token, tell the app the
    // session changed, and retry once.
    if (first.retryWithNewToken) {
      const session = await send('/api/session', {}, 'GET', timeoutMs);
      if (!(session.body instanceof ApiError)) {
        remember(session.body);
        for (const listener of sessionChangedListeners) listener();
        const second = await send(path, init, method, limitMs);
        if (second.body instanceof ApiError) throw second.body;
        return second.body;
      }
    }
    if (first.body instanceof ApiError) throw first.body;
    return first.body;
  }

  async function send(
    path: string,
    init: RequestInit,
    method: string,
    limitMs: number,
  ): Promise<{ body: unknown; retryWithNewToken: boolean }> {
    const controller = new AbortController();
    // Covers the whole exchange, body included: a response that stalls
    // after its headers cannot hang the page's polling.
    const timer = setTimeout(() => controller.abort(), limitMs);
    const headers = new Headers(init.headers);
    if (method !== 'GET' && csrfToken !== '') headers.set('X-CSRF-Token', csrfToken);
    const timedOut = () => new ApiError('timeout', `The MiniRedis server did not answer within ${limitMs / 1000} s.`);
    try {
      let response: Response;
      try {
        response = await fetchImpl(`${root}${path}`, {
          ...init,
          headers,
          credentials: 'include',
          signal: controller.signal,
        });
      } catch (cause) {
        if (controller.signal.aborted) throw timedOut();
        const detail = cause instanceof Error ? ` (${cause.message})` : '';
        throw new ApiError('network', `Could not reach the MiniRedis server at ${root}${detail}.`);
      }

      let body: unknown;
      try {
        body = await response.json();
      } catch {
        if (controller.signal.aborted) throw timedOut();
        throw new ApiError(
          'invalid-response',
          `Unexpected response from ${root}${path} (HTTP ${response.status}, not JSON).`,
          response.status,
        );
      }
      if (!response.ok) {
        // The server explains rejected requests as {"status":"error","error":"..."}.
        const message = isObject(body) && typeof body.error === 'string' ? body.error : `HTTP ${response.status}`;
        if (response.status === 401 && path !== '/api/login') {
          csrfToken = '';
          for (const listener of unauthorizedListeners) listener();
        }
        const staleToken = response.status === 403 && method !== 'GET' && /CSRF/i.test(message);
        return { body: new ApiError('http', message, response.status), retryWithNewToken: staleToken };
      }
      return { body, retryWithNewToken: false };
    } catch (error) {
      if (error instanceof ApiError) return { body: error, retryWithNewToken: false };
      throw error;
    } finally {
      clearTimeout(timer);
    }
  }

  function invalid(path: string): ApiError {
    return new ApiError('invalid-response', `Unexpected response format from ${root}${path}.`);
  }

  function json(method: string, value: unknown): RequestInit {
    return { method, headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(value) };
  }

  async function parsed<T>(path: string, parse: (body: unknown) => T | undefined, init?: RequestInit): Promise<T> {
    const result = parse(await request(path, init));
    if (result === undefined) throw invalid(path);
    return result;
  }

  return {
    baseUrl: root,

    async health() {
      // "degraded" still serves requests (a queue near its limit, a late
      // expiry sweep); only "down" (answered with HTTP 503) is unusable.
      const health = await parsed('/api/health', parseHealthResponse);
      if (health.status === 'down') throw invalid('/api/health');
      return health;
    },

    command: async (commandLine) => {
      const result = parseCommandResponse(
        await request('/api/command', json('POST', { command: commandLine }), commandTimeoutMs(commandLine, timeoutMs)),
      );
      if (result === undefined) throw invalid('/api/command');
      return result;
    },
    keys: (query) => parsed(keysPath(query), parseKeysResponse),
    stats: () => parsed('/api/stats', parseStatsResponse),
    metrics: () => parsed('/api/metrics', parseMetricsResponse),
    info: () => parsed('/api/info', parseInfoResponse),
    cluster: () => parsed('/api/cluster', parseClusterResponse),

    async session() {
      const body = await request('/api/session');
      remember(body);
      const session = parseSession(body);
      if (!session) throw invalid('/api/session');
      return session;
    },

    async login(username, password) {
      const body = await request('/api/login', json('POST', { username, password }));
      remember(body);
      const session = parseSession(body);
      if (!session) throw invalid('/api/login');
      return session;
    },

    async logout() {
      try {
        await request('/api/logout', { method: 'POST' });
      } finally {
        csrfToken = '';
      }
    },

    async users() {
      const body = await request('/api/users');
      if (!isObject(body) || !Array.isArray(body.users)) throw invalid('/api/users');
      const users: UserEntry[] = [];
      for (const user of body.users) {
        if (!isObject(user) || typeof user.username !== 'string' || !isRole(user.role)) throw invalid('/api/users');
        users.push({ username: user.username, role: user.role });
      }
      return users;
    },

    async addUser(username, password, role) {
      await request('/api/users', json('POST', { username, password, role }));
    },

    async updateUser(username, change) {
      await request(`/api/users/${encodeURIComponent(username)}`, json('PUT', change));
    },

    async deleteUser(username) {
      await request(`/api/users/${encodeURIComponent(username)}`, { method: 'DELETE' });
    },

    onUnauthorized(listener) {
      unauthorizedListeners.add(listener);
      return () => {
        unauthorizedListeners.delete(listener);
      };
    },

    onSessionChanged(listener) {
      sessionChangedListeners.add(listener);
      return () => {
        sessionChangedListeners.delete(listener);
      };
    },
  };
}

export function describeError(error: unknown): string {
  if (error instanceof Error) return error.message;
  return String(error);
}
