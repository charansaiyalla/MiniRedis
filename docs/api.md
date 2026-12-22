# HTTP API reference

`MiniRedisServer` puts the MiniRedis engine behind a small JSON-over-HTTP API, used by the [web GUI](web_gui.md). It is not the Redis protocol (RESP): Redis clients and `redis-cli` cannot talk to it. The same process also serves the same database over TCP, with a line protocol ([networking.md](networking.md)); a key written through one is immediately visible through the other.

- Base URL (local default): `http://127.0.0.1:8080`
- Request and response bodies are UTF-8 JSON (`Content-Type: application/json`).
- Every response, errors included, has a JSON body.
- There is **no authentication**. Anyone who can reach the server can read and change all data. See [Security](#security).

| Method and path | Purpose |
| --- | --- |
| `GET /api/health` | Is the server running? |
| `POST /api/command` | Run one MiniRedis command |
| `GET /api/keys` | List stored entries, sorted by key |
| `GET /api/stats` | Key count and memory figures |

## How a command is executed

`POST /api/command` takes one command line, exactly as you would type it at the native CLI's `miniredis>` prompt. The server passes it through the same `Parser` and `CommandProcessor` as the CLI, against one shared `StorageEngine`:

```text
HTTP request -> HttpServer -> MiniRedisService -> Parser -> CommandProcessor -> StorageEngine
TCP line     -> TcpServer -> ThreadPool worker -> MiniRedisService -> ...   (same service, same engine)
```

So the syntax, the results and every error message are identical to the native CLI, including `SET ... EX`, `EXPIRE`, `TTL`, `PERSIST` and the out-of-memory error. [commands.md](commands.md) describes the commands.

Requests from HTTP and TCP clients may run at the same time. Each command is atomic, because it is a single call into the engine, which has one lock. Concurrent commands therefore behave as if they ran one after another in some order. A background thread in the service removes expired keys; it uses the engine's own lock, so it never interferes with a request.

## GET /api/health

Response `200`:

```json
{"service":"MiniRedis","status":"ok"}
```

## POST /api/command

Request:

```json
{"command": "SET username Charan"}
```

A response of `200` means the command reached the engine. The `status` field then says how the command itself went:

| `status` | Other field | Meaning | CLI equivalent |
| --- | --- | --- | --- |
| `success` | `output` | The command ran | The printed reply |
| `error` | `error` | The engine rejected the command | `Error: <error>` |
| `exit` | `output` | The command was `EXIT` or `QUIT` | `Exiting MiniRedis.` or `Session closed.` |

Examples (real responses):

```text
{"command":"SET username Charan"}  ->  {"output":"OK","status":"success"}
{"command":"GET username"}         ->  {"output":"Charan","status":"success"}
{"command":"GET missing"}          ->  {"output":"(nil)","status":"success"}
{"command":"BOGUS"}                ->  {"error":"Unknown command 'BOGUS'. Type HELP for a list of commands.","status":"error"}
{"command":"EXIT"}                 ->  {"output":"Exiting MiniRedis.","status":"exit"}
{"command":"QUIT"}                 ->  {"output":"Session closed.","status":"exit"}
{"command":"MGET username missing"} ->  {"output":"1) Charan\n2) (nil)","status":"success"}
{"command":"INCR visits"}          ->  {"output":"1","status":"success"}
```

Notes:

- **EXIT and QUIT do not stop the server.** The server is shared by every client, so both only report `"status":"exit"`. The web console shows the message and stays open.
- Multi-line replies (`MGET`, `INFO`, `COMMANDS`, `HELP`) are one `output` string with `\n` between lines.
- Every command in [commands.md](commands.md) is accepted, including `MSET`, `MGET`, `INCR`, `DECR`, `DBSIZE`, `FLUSHDB`, `PING`, `INFO` and `COMMANDS`.
- An empty value is stored and returned as `""`. For example, `{"command":"SET empty "}` followed by `GET empty` returns `"output":""`.
- Values keep their spaces exactly as sent, as in the CLI: everything after the single separator following the key is the value.
- `(nil)` is ambiguous, as in the CLI: a missing key and a stored value `(nil)` look the same. Use `EXISTS` to tell them apart.

### Rejected requests

These requests never reach the engine:

| Status | When | Example body |
| --- | --- | --- |
| `400` | The body is not valid JSON | `{"error":"Request body must be valid JSON.","status":"error"}` |
| `400` | The body is not an object with a string `command` | `{"error":"Request body must be a JSON object with a string field \"command\".","status":"error"}` |
| `400` | `command` contains a line break (`\r` or `\n`) | `{"error":"The command must be a single line.","status":"error"}` |
| `413` | The body is larger than 1 MiB | `{"error":"Request body too large.","status":"error"}` |

Line breaks are rejected because one request is one CLI line. The CLI can never produce a value that contains a line break.

## GET /api/keys

Returns stored entries, sorted by key (byte order), with their values:

```json
{
  "entries": [
    {"key": "city", "value": "Hyderabad"},
    {"key": "empty", "value": ""},
    {"key": "username", "value": "Charan"}
  ],
  "limit": 1000,
  "returned": 3,
  "total": 3,
  "truncated": false
}
```

- `total` is the number of keys in the store. `returned` is the number of entries in this response.
- At most `limit` (1000) entries are returned: the first ones in key order. If there are more keys, `truncated` is `true`. Other keys can still be read with `GET key`.
- The listing is a copy taken under the lock, so it is consistent at one moment in time.

## GET /api/stats

Response from a server started with `MINIREDIS_MAX_MEMORY=4kb`, holding 27 keys, one of them with a TTL:

```json
{"dataBytes":79,"estimatedMemoryBytes":3952,"evictedKeys":0,"expiredKeys":0,"expiringKeys":1,"keys":27,"maxMemoryBytes":4096,"processMemoryBytes":8069120}
```

| Field | Exact or estimate | Meaning |
| --- | --- | --- |
| `keys` | Exact | Number of stored keys (same as `SIZE`); expired keys are never counted |
| `dataBytes` | Exact | Sum of the lengths of all keys and values, in bytes |
| `estimatedMemoryBytes` | **Estimate** | Modelled heap use of the engine (see below); the figure the memory limit applies to |
| `maxMemoryBytes` | Exact | The memory limit from `MINIREDIS_MAX_MEMORY`, or `null` if there is none |
| `expiringKeys` | Exact | Number of keys that have a TTL |
| `expiredKeys` | Exact | Keys removed because their TTL ran out, since the server started |
| `evictedKeys` | Exact | Keys evicted to stay within the memory limit, since the server started |
| `processMemoryBytes` | OS reported | Memory of the whole server process: working set on Windows, VmRSS on Linux. `null` where unavailable |

All engine figures come from one `StorageEngine::stats()` call, so they describe the same moment.

`estimatedMemoryBytes` is computed by the engine as a running total. It counts:

- one hash node per entry (the key, the entry's value, version, TTL position and LRU position, a next pointer and a cached hash);
- one LRU list node per entry, and one expiry-index node per key with a TTL;
- a separate heap block for each key or value too long for the small-string buffer (its length + 1);
- the bucket array.

It does not include allocator bookkeeping, alignment padding or memory the heap keeps after a deletion, and the node layout follows libstdc++. It is a model, not a measurement, which is why the GUI labels it "Estimated". `processMemoryBytes` is a real measurement, but of the whole process, including the HTTP server and its threads.

## Other responses

| Status | When |
| --- | --- |
| `404` | Unknown path: `{"error":"Not found.","status":"error"}` |
| `405` | Known path with the wrong method, with an `Allow` header (e.g. `GET /api/command` → `Allow: POST, OPTIONS`): `{"error":"Method not allowed.","status":"error"}` |
| `500` | Unexpected server failure: `{"error":"Internal server error.","status":"error"}` |

## CORS

Browsers only allow a page to read API responses if the server allows the page's origin. The allowlist comes from `MINIREDIS_ALLOWED_ORIGINS`. The default is `http://localhost:5173,http://127.0.0.1:5173`, the Vite dev server.

- A request whose `Origin` is in the list gets `Access-Control-Allow-Origin: <that origin>` and `Vary: Origin`.
- A preflight (`OPTIONS`) from an allowed origin gets `204` with `Access-Control-Allow-Methods: GET, POST, OPTIONS` and `Access-Control-Allow-Headers: Content-Type`. One from any other origin gets `403`.
- Requests without an `Origin` header, such as curl or server-to-server calls, are answered normally. **CORS is a browser rule, not access control.**
- `*` allows every origin. Avoid it unless the server is meant to be public.

## Configuration

| Variable | Default | Meaning |
| --- | --- | --- |
| `MINIREDIS_HOST` | `127.0.0.1` | Listen address. Use `0.0.0.0` in a container |
| `PORT` | `8080` | Listen port, 0–65535. Render sets this automatically |
| `MINIREDIS_ALLOWED_ORIGINS` | `http://localhost:5173,http://127.0.0.1:5173` | Comma-separated browser origins, without a trailing slash |
| `MINIREDIS_MAX_MEMORY` | unset (no limit) | Memory limit for the engine's estimated usage: bytes, or a number with `kb`, `mb` or `gb` (1024-based). `0` or empty means no limit. Over the limit, least recently used keys are evicted |

An invalid `PORT`, an empty `MINIREDIS_HOST` or an invalid `MINIREDIS_MAX_MEMORY` stops the server at startup with a message. The server prints the limit in use at startup (`Memory limit: 4096 bytes (estimated usage, LRU eviction)`).

The TCP server inside `MiniRedisServer` is configured with the `MINIREDIS_TCP_*` variables ([networking.md](networking.md#3-configuration)). By default it listens on `127.0.0.1:6380`, even when `MINIREDIS_HOST` is `0.0.0.0`. `MINIREDIS_TCP_ENABLED=0` turns it off. An invalid TCP setting, or a TCP port that cannot be bound, also stops the server at startup. Stopping the TCP server never stops the HTTP API.

## Security

The API has no authentication, authorization, rate limiting or TLS of its own. On a public URL, **anyone can read every value and run `CLEAR`**. All visitors share one database. Do not store anything private. [deployment.md](deployment.md#security-of-a-public-deployment) has the details.

## Try it with curl

```bash
curl http://127.0.0.1:8080/api/health
curl -X POST -H "Content-Type: application/json" -d '{"command":"SET username Charan"}' http://127.0.0.1:8080/api/command
curl http://127.0.0.1:8080/api/keys
curl http://127.0.0.1:8080/api/stats
```

In PowerShell, use `Invoke-RestMethod`:

```powershell
Invoke-RestMethod -Method Post -Uri http://127.0.0.1:8080/api/command -ContentType 'application/json' -Body '{"command":"GET username"}'
```
