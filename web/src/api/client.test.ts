// Unit tests for the API client, run with Node's built-in test runner
// (npm test). fetch is replaced by a fake, so no server is needed.

import assert from 'node:assert/strict';
import { describe, it } from 'node:test';

import { ApiError, createApiClient, normalizeBaseUrl, type FetchFunction } from './client.ts';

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
    const client = createApiClient('http://server', fakeFetch(200, listing));
    assert.deepEqual(await client.keys(), listing);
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
    await assert.rejects(createApiClient('http://server', fakeFetch(200, { status: 'down' })).health());
  });
});
