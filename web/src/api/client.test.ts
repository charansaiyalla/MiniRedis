// Unit tests for the API client, run with Node's built-in test runner
// (npm test). fetch is replaced by a fake, so no server is needed.

import assert from 'node:assert/strict';
import { describe, it } from 'node:test';

import {
  ApiError,
  CLUSTER_ADMIN_TIMEOUT_MS,
  commandTimeoutMs,
  createApiClient,
  DEFAULT_TIMEOUT_MS,
  isUnauthorized,
  keysPath,
  normalizeBaseUrl,
  parseInfoResponse,
  parseMetricsResponse,
  type FetchFunction,
} from './client.ts';

interface Call {
  url: string;
  init: RequestInit | undefined;
}

function fakeFetch(status: number, body: unknown, calls: Call[] = []): FetchFunction {
  return async (url, init) => {
    calls.push({ url, init });
    const text = typeof body === 'string' ? body : JSON.stringify(body);
    return new Response(text, { status, headers: { 'Content-Type': 'application/json' } });
  };
}

describe('normalizeBaseUrl', () => {
  it('removes trailing slashes and whitespace', () => {
    assert.equal(normalizeBaseUrl(' http://localhost:8080/ '), 'http://localhost:8080');
    assert.equal(normalizeBaseUrl('https://api.example.com//'), 'https://api.example.com');
  });
});

describe('command', () => {
  it('posts the command line as JSON and returns a success result', async () => {
    const calls: Call[] = [];
    const client = createApiClient('http://server/', fakeFetch(200, { status: 'success', output: 'OK' }, calls));
    assert.deepEqual(await client.command('SET username Charan'), { status: 'success', output: 'OK' });
    assert.equal(calls.length, 1);
    assert.equal(calls[0]?.url, 'http://server/api/command');
    assert.equal(calls[0]?.init?.method, 'POST');
    assert.equal(calls[0]?.init?.body, JSON.stringify({ command: 'SET username Charan' }));
  });

  it('returns engine errors as results, not exceptions', async () => {
    const client = createApiClient('http://server', fakeFetch(200, { status: 'error', error: "Unknown command 'FOO'." }));
    assert.deepEqual(await client.command('FOO'), { status: 'error', error: "Unknown command 'FOO'." });
  });

  it('keeps empty output (an empty stored value)', async () => {
    const client = createApiClient('http://server', fakeFetch(200, { status: 'success', output: '' }));
    assert.deepEqual(await client.command('GET empty'), { status: 'success', output: '' });
  });

  it('returns EXIT as its own status', async () => {
    const client = createApiClient('http://server', fakeFetch(200, { status: 'exit', output: 'Exiting MiniRedis.' }));
    assert.deepEqual(await client.command('EXIT'), { status: 'exit', output: 'Exiting MiniRedis.' });
  });

  it("raises the server's message for a rejected request", async () => {
    const client = createApiClient(
      'http://server',
      fakeFetch(400, { status: 'error', error: 'The command must be a single line.' }),
    );
    await assert.rejects(client.command('x'), (error: unknown) => {
      assert.ok(error instanceof ApiError);
      assert.equal(error.kind, 'http');
      assert.equal(error.httpStatus, 400);
      assert.equal(error.message, 'The command must be a single line.');
      return true;
    });
  });

  it('rejects a response of the wrong shape', async () => {
    const client = createApiClient('http://server', fakeFetch(200, { status: 'success' }));
    await assert.rejects(client.command('SIZE'), (error: unknown) => error instanceof ApiError && error.kind === 'invalid-response');
  });

  it('rejects a non-JSON response', async () => {
    const client = createApiClient('http://server', fakeFetch(502, '<html>Bad gateway</html>'));
    await assert.rejects(client.command('SIZE'), (error: unknown) => error instanceof ApiError && error.kind === 'invalid-response');
  });
});

describe('timeouts', () => {
  it('gives blocking cluster administration commands longer', () => {
    assert.equal(commandTimeoutMs('CLUSTER PROMOTE FORCE'), CLUSTER_ADMIN_TIMEOUT_MS);
    assert.equal(commandTimeoutMs('  cluster migrate 0-9 abc'), CLUSTER_ADMIN_TIMEOUT_MS);
    assert.equal(commandTimeoutMs('CLUSTER REBALANCE'), CLUSTER_ADMIN_TIMEOUT_MS);
    assert.equal(commandTimeoutMs('CLUSTER INFO'), DEFAULT_TIMEOUT_MS);
    assert.equal(commandTimeoutMs('SET a 1'), DEFAULT_TIMEOUT_MS);
  });

  it('times out a response whose body never arrives', async () => {
    const fetchImpl: FetchFunction = async (_url, init) => {
      const signal = init?.signal;
      const stream = new ReadableStream<Uint8Array>({
        start(controller) {
          controller.enqueue(new TextEncoder().encode('{"status":'));
          signal?.addEventListener('abort', () => controller.error(new Error('aborted')));
        },
      });
      return new Response(stream, { status: 200 });
    };
    const client = createApiClient('http://server', fetchImpl, 50);
    await assert.rejects(client.stats(), (error: unknown) => error instanceof ApiError && error.kind === 'timeout');
  });
});

describe('network failures', () => {
  it('reports an unreachable server', async () => {
    const failing: FetchFunction = async () => {
      throw new TypeError('Failed to fetch');
    };
    const client = createApiClient('http://localhost:8080', failing);
    await assert.rejects(client.health(), (error: unknown) => {
      assert.ok(error instanceof ApiError);
      assert.equal(error.kind, 'network');
      assert.match(error.message, /Could not reach the MiniRedis server at http:\/\/localhost:8080/);
      return true;
    });
  });

  it('times out a request that never answers', async () => {
    const hanging: FetchFunction = (_url, init) =>
      new Promise((_resolve, reject) => {
        init?.signal?.addEventListener('abort', () => reject(new DOMException('aborted', 'AbortError')));
      });
    const client = createApiClient('http://server', hanging, 20);
    await assert.rejects(client.stats(), (error: unknown) => error instanceof ApiError && error.kind === 'timeout');
  });
});

describe('keys and stats', () => {
  it('parses a key listing', async () => {
    const listing = {
      total: 2,
      returned: 2,
      limit: 1000,
      truncated: false,
      entries: [
        { key: 'city', value: 'Hyderabad' },
        { key: 'empty', value: '' },
      ],
    };
    const calls: Call[] = [];
    const client = createApiClient('http://server', fakeFetch(200, listing, calls));
    // An older server: the paging fields get their defaults.
    assert.deepEqual(await client.keys(), {
      ...listing,
      matched: 2,
      nextCursor: null,
      entries: [
        { key: 'city', value: 'Hyderabad', valueBytes: 9, valueTruncated: false, ttlMs: null },
        { key: 'empty', value: '', valueBytes: 0, valueTruncated: false, ttlMs: null },
      ],
    });
    assert.equal(calls[0]?.url, 'http://server/api/keys');
  });

  it('rejects an entry with a non-string value', async () => {
    const listing = { total: 1, returned: 1, limit: 1000, truncated: false, entries: [{ key: 'a', value: 1 }] };
    const client = createApiClient('http://server', fakeFetch(200, listing));
    await assert.rejects(client.keys(), (error: unknown) => error instanceof ApiError);
  });

  it('parses statistics, with or without process memory', async () => {
    const stats = {
      keys: 3,
      dataBytes: 40,
      estimatedMemoryBytes: 400,
      maxMemoryBytes: null,
      expiringKeys: 1,
      expiredKeys: 2,
      evictedKeys: 0,
      processMemoryBytes: null,
    };
    const client = createApiClient('http://server', fakeFetch(200, stats));
    assert.deepEqual(await client.stats(), stats);
    const withMemory = { ...stats, processMemoryBytes: 7_000_000 };
    assert.deepEqual(await createApiClient('http://server', fakeFetch(200, withMemory)).stats(), withMemory);
    const withLimit = { ...stats, maxMemoryBytes: 1_048_576, evictedKeys: 12 };
    assert.deepEqual(await createApiClient('http://server', fakeFetch(200, withLimit)).stats(), withLimit);
  });

  it('rejects statistics with missing or invalid TTL and memory-limit fields', async () => {
    const stats = {
      keys: 3,
      dataBytes: 40,
      estimatedMemoryBytes: 400,
      maxMemoryBytes: null,
      expiringKeys: 1,
      expiredKeys: 2,
      evictedKeys: 0,
      processMemoryBytes: null,
    };
    const { evictedKeys: _omitted, ...missing } = stats;
    for (const bad of [missing, { ...stats, maxMemoryBytes: -1 }, { ...stats, expiredKeys: 'many' }]) {
      const client = createApiClient('http://server', fakeFetch(200, bad));
      await assert.rejects(client.stats(), (error: unknown) => error instanceof ApiError);
    }
  });

  it('accepts a healthy server and rejects anything else', async () => {
    await createApiClient('http://server', fakeFetch(200, { status: 'ok' })).health();
    await createApiClient('http://server', fakeFetch(200, { status: 'degraded' })).health();
    await assert.rejects(createApiClient('http://server', fakeFetch(200, { status: 'down' })).health());
    await assert.rejects(createApiClient('http://server', fakeFetch(503, { status: 'down' })).health());
  });
});

describe('paged keys', () => {
  it('builds the query and parses a page', async () => {
    const calls: Call[] = [];
    const page = {
      total: 30,
      matched: 12,
      returned: 1,
      limit: 1,
      truncated: true,
      nextCursor: 'user:1',
      entries: [{ key: 'user:1', value: 'ab', valueBytes: 500, valueTruncated: true, ttlMs: 9000 }],
    };
    const client = createApiClient('http://server', fakeFetch(200, page, calls));
    assert.deepEqual(await client.keys({ after: 'user:0', match: 'user:*', limit: 1, valueLimit: 2 }), page);
    assert.equal(calls[0]?.url, 'http://server/api/keys?after=user%3A0&match=user%3A*&limit=1&valueLimit=2');
    assert.equal(keysPath({ after: '', match: '' }), '/api/keys');
  });

  it('rejects a malformed cursor or TTL', async () => {
    const base = { total: 1, returned: 1, limit: 5, truncated: false, entries: [{ key: 'a', value: 'b' }] };
    for (const bad of [{ ...base, nextCursor: 5 }, { ...base, entries: [{ key: 'a', value: 'b', ttlMs: -1 }] }]) {
      await assert.rejects(createApiClient('http://server', fakeFetch(200, bad)).keys());
    }
  });
});

describe('sessions and CSRF', () => {
  it('sends cookies with every request', async () => {
    const calls: Call[] = [];
    await createApiClient('http://server', fakeFetch(200, { status: 'ok' }, calls)).health();
    assert.equal(calls[0]?.init?.credentials, 'include');
  });

  it('keeps the CSRF token from the login in memory and sends it on writes only', async () => {
    const calls: Call[] = [];
    const answers: unknown[] = [
      { authEnabled: true, authenticated: true, username: 'ana', role: 'readwrite', csrfToken: 'tok123' },
      { status: 'success', output: 'OK' },
      { keys: 0 },
    ];
    const fetchImpl: FetchFunction = async (url, init) => {
      calls.push({ url, init });
      return new Response(JSON.stringify(answers.shift()), { status: 200 });
    };
    const client = createApiClient('http://server', fetchImpl);
    const session = await client.login('ana', 'secret-password');
    assert.deepEqual(session, { authEnabled: true, authenticated: true, username: 'ana', role: 'readwrite' });
    assert.equal(new Headers(calls[0]?.init?.headers).get('X-CSRF-Token'), null);
    await client.command('SET a 1');
    assert.equal(new Headers(calls[1]?.init?.headers).get('X-CSRF-Token'), 'tok123');
    await assert.rejects(client.stats()); // not a valid stats body, but a GET
    assert.equal(new Headers(calls[2]?.init?.headers).get('X-CSRF-Token'), null);
  });

  it('tells listeners about a 401 and forgets the token', async () => {
    const calls: Call[] = [];
    const answers: Array<[number, unknown]> = [
      [200, { authEnabled: true, authenticated: true, username: 'ana', role: 'admin', csrfToken: 't' }],
      [401, { status: 'error', error: 'Authentication required.' }],
      [200, { status: 'success', output: 'OK' }],
    ];
    const fetchImpl: FetchFunction = async (url, init) => {
      calls.push({ url, init });
      const [status, body] = answers.shift() ?? [500, {}];
      return new Response(JSON.stringify(body), { status });
    };
    const client = createApiClient('http://server', fetchImpl);
    let notified = 0;
    const stop = client.onUnauthorized(() => {
      notified += 1;
    });
    await client.session();
    await assert.rejects(client.stats(), (error: unknown) => isUnauthorized(error));
    assert.equal(notified, 1);
    await client.command('PING');
    assert.equal(new Headers(calls[2]?.init?.headers).get('X-CSRF-Token'), null);
    stop();
  });

  it('recovers from a stale CSRF token once, and reports the changed session', async () => {
    const calls: Call[] = [];
    const answers: Array<[number, unknown]> = [
      [200, { authEnabled: true, authenticated: true, username: 'ana', role: 'admin', csrfToken: 'old' }],
      [403, { status: 'error', error: 'Missing or invalid CSRF token.' }],
      [200, { authEnabled: true, authenticated: true, username: 'bob', role: 'readonly', csrfToken: 'new' }],
      [200, { status: 'success', output: 'OK' }],
    ];
    const fetchImpl: FetchFunction = async (url, init) => {
      calls.push({ url, init });
      const [status, body] = answers.shift() ?? [500, {}];
      return new Response(JSON.stringify(body), { status });
    };
    const client = createApiClient('http://server', fetchImpl);
    let changed = 0;
    client.onSessionChanged(() => {
      changed += 1;
    });
    await client.session();
    const result = await client.command('SET a 1');
    assert.deepEqual(result, { status: 'success', output: 'OK' });
    assert.equal(changed, 1);
    assert.deepEqual(
      calls.map((call) => call.url),
      ['http://server/api/session', 'http://server/api/command', 'http://server/api/session', 'http://server/api/command'],
    );
    assert.equal(new Headers(calls[1]?.init?.headers).get('X-CSRF-Token'), 'old');
    assert.equal(new Headers(calls[3]?.init?.headers).get('X-CSRF-Token'), 'new');
  });

  it('does not retry other 403 answers', async () => {
    const calls: Call[] = [];
    const client = createApiClient('http://server', fakeFetch(403, { status: 'error', error: 'Your role does not allow this.' }, calls));
    await assert.rejects(client.command('SET a 1'), /does not allow/);
    assert.equal(calls.length, 1);
  });

  it('does not treat a wrong password as an expired session', async () => {
    const client = createApiClient(
      'http://server',
      fakeFetch(401, { status: 'error', error: 'Invalid user name or password.' }),
    );
    let notified = 0;
    client.onUnauthorized(() => {
      notified += 1;
    });
    await assert.rejects(client.login('ana', 'wrong'), /Invalid user name or password/);
    assert.equal(notified, 0);
  });

  it('manages users with the right methods and paths', async () => {
    const calls: Call[] = [];
    const client = createApiClient('http://server', fakeFetch(200, { status: 'success' }, calls));
    await client.addUser('bob', 'long-password', 'readonly');
    await client.updateUser('bob', { role: 'admin' });
    await client.deleteUser('bob');
    assert.deepEqual(
      calls.map((call) => `${call.init?.method} ${call.url}`),
      ['POST http://server/api/users', 'PUT http://server/api/users/bob', 'DELETE http://server/api/users/bob'],
    );
    assert.equal(calls[0]?.init?.body, JSON.stringify({ username: 'bob', password: 'long-password', role: 'readonly' }));
  });
});

describe('metrics and info', () => {
  const histogram = {
    count: 4,
    sumSeconds: 0.00002,
    avgMicros: 5,
    minMicros: 1,
    maxMicros: 9,
    p50Micros: 4,
    p95Micros: 8,
    p99Micros: 9,
    boundsMicros: [1, 2.5, 5, 10],
    counts: [1, 0, 2, 1, 0],
  };

  it('parses metric families and histograms', () => {
    const parsed = parseMetricsResponse({
      timestampMs: 1000,
      commandLatency: histogram,
      metrics: {
        miniredis_keys: { type: 'gauge', help: 'Keys', series: [{ labels: {}, value: 3 }] },
        miniredis_command_duration_seconds: { type: 'histogram', help: '', series: [{ labels: {}, histogram }] },
      },
    });
    assert.equal(parsed?.metrics.miniredis_keys?.series[0]?.value, 3);
    assert.deepEqual(parsed?.commandLatency, histogram);
    assert.equal(parseMetricsResponse({ timestampMs: 1, commandLatency: null, metrics: { x: { type: 'nope', series: [] } } }), undefined);
    assert.equal(parseMetricsResponse({ timestampMs: 1, commandLatency: { count: 'x' }, metrics: {} }), undefined);
  });

  it('parses server info, with and without the configuration', () => {
    const info = {
      service: 'MiniRedis',
      version: '1.0.0',
      compiler: 'GCC',
      platform: 'Linux',
      buildType: 'Release',
      uptimeSeconds: 5,
      status: 'ok',
      components: [{ name: 'database', status: 'ok', detail: '3 keys' }],
      http: { host: '127.0.0.1', port: 8080, rateLimitPerSecond: 50, secureCookies: false, allowedOrigins: ['http://a'] },
      listeners: ['RESP 127.0.0.1:6379'],
      authEnabled: true,
      metricsEnabled: true,
      persistenceEnabled: false,
      commands: 21,
      configuration: null,
    };
    assert.deepEqual(parseInfoResponse(info), info);
    const withConfig = parseInfoResponse({
      ...info,
      configuration: [{ key: 'tcp.port', value: '6380', source: 'default', description: 'd', reloadable: false }],
    });
    assert.equal(withConfig?.configuration?.[0]?.key, 'tcp.port');
    assert.equal(parseInfoResponse({ ...info, status: 'great' }), undefined);
  });
});
