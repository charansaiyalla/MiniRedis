// The only module that talks to the MiniRedisServer HTTP API.
//
// Every value shown in the GUI comes from a call made here, so the browser
// never holds its own copy of the database: the C++ engine on the server is
// the single source of truth. See docs/api.md for the API contract.
//
// The fetch function is injectable so the client can be tested without a
// browser or a server (see client.test.ts).

export type CommandResponse =
  | { status: 'success'; output: string }
  | { status: 'error'; error: string }
  | { status: 'exit'; output: string };

export interface KeyEntry {
  key: string;
  value: string;
}

export interface KeysResponse {
  total: number;
  returned: number;
  limit: number;
  truncated: boolean;
  entries: KeyEntry[];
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

export interface ApiClient {
  readonly baseUrl: string;
  health(): Promise<void>;
  command(commandLine: string): Promise<CommandResponse>;
  keys(): Promise<KeysResponse>;
  stats(): Promise<StatsResponse>;
}

export type FetchFunction = (input: string, init?: RequestInit) => Promise<Response>;

export const DEFAULT_TIMEOUT_MS = 10_000;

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
    entries.push({ key: entry.key, value: entry.value });
  }
  return { total: body.total, returned: body.returned, limit: body.limit, truncated: body.truncated, entries };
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
  return {
    keys: body.keys,
    dataBytes: body.dataBytes,
    estimatedMemoryBytes: body.estimatedMemoryBytes,
    maxMemoryBytes: maxMemory,
    expiringKeys: body.expiringKeys,
    expiredKeys: body.expiredKeys,
    evictedKeys: body.evictedKeys,
    processMemoryBytes: processMemory,
  };
}

// --- Client ---------------------------------------------------------------------------

export function createApiClient(
  baseUrl: string,
  fetchImpl: FetchFunction = (input, init) => fetch(input, init),
  timeoutMs: number = DEFAULT_TIMEOUT_MS,
): ApiClient {
  const root = normalizeBaseUrl(baseUrl);

  async function request(path: string, init: RequestInit = {}): Promise<unknown> {
    const controller = new AbortController();
    const timer = setTimeout(() => controller.abort(), timeoutMs);
    let response: Response;
    try {
      response = await fetchImpl(`${root}${path}`, { ...init, signal: controller.signal });
    } catch (cause) {
      if (controller.signal.aborted) {
        throw new ApiError('timeout', `The MiniRedis server did not answer within ${timeoutMs / 1000} s.`);
      }
      const detail = cause instanceof Error ? ` (${cause.message})` : '';
      throw new ApiError('network', `Could not reach the MiniRedis server at ${root}${detail}.`);
    } finally {
      clearTimeout(timer);
    }

    let body: unknown;
    try {
      body = await response.json();
    } catch {
      throw new ApiError(
        'invalid-response',
        `Unexpected response from ${root}${path} (HTTP ${response.status}, not JSON).`,
        response.status,
      );
    }
    if (!response.ok) {
      // The server explains rejected requests as {"status":"error","error":"..."}.
      const message = isObject(body) && typeof body.error === 'string' ? body.error : `HTTP ${response.status}`;
      throw new ApiError('http', message, response.status);
    }
    return body;
  }

  function invalid(path: string): ApiError {
    return new ApiError('invalid-response', `Unexpected response format from ${root}${path}.`);
  }

  return {
    baseUrl: root,

    async health() {
      const body = await request('/api/health');
      if (!isObject(body) || body.status !== 'ok') throw invalid('/api/health');
    },

    async command(commandLine: string) {
      const body = await request('/api/command', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ command: commandLine }),
      });
      const parsed = parseCommandResponse(body);
      if (!parsed) throw invalid('/api/command');
      return parsed;
    },

    async keys() {
      const parsed = parseKeysResponse(await request('/api/keys'));
      if (!parsed) throw invalid('/api/keys');
      return parsed;
    },

    async stats() {
      const parsed = parseStatsResponse(await request('/api/stats'));
      if (!parsed) throw invalid('/api/stats');
      return parsed;
    },
  };
}

export function describeError(error: unknown): string {
  if (error instanceof Error) return error.message;
  return String(error);
}
