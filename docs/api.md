# HTTP API reference

`MiniRedisServer` puts the MiniRedis engine behind a small JSON-over-HTTP API, used by the [web GUI](web_gui.md). The same process also serves the same database over TCP, with a line protocol ([networking.md](networking.md)) and RESP ([protocol.md](protocol.md)); a key written through one is immediately visible through the others.

- Base URL (local default): `http://127.0.0.1:8080`
- Request and response bodies are UTF-8 JSON (`Content-Type: application/json`).
- Every response, errors included, has a JSON body.
- Authentication is **off by default**: anyone who can reach the server can then read and change all data. With `MINIREDIS_AUTH=on`, every route except `/api/health`, `/api/session`, `/api/login` and `/api/logout` needs a session cookie, and writes also need a CSRF token. See [Security endpoints](#security-endpoints) and [security.md](security.md).

| Method and path | Purpose |
| --- | --- |
| `GET /api/health` | Health of each component (process, HTTP, database, expiry, TCP servers) |
| `POST /api/command` | Run one MiniRedis command |
| `GET /api/keys` | List stored entries, sorted by key |
| `GET /api/stats` | Key count and memory figures |

## How a command is executed

`POST /api/command` takes one command line, exactly as you would type it at the native CLI's `miniredis>` prompt. The server passes it through the same `Parser` and `CommandProcessor` as the CLI, against one shared `StorageEngine`:

```text
HTTP request -> HttpServer -> MiniRedisService -> Parser -> CommandProcessor -> StorageEngine
TCP line     -> TcpServer -> ThreadPool worker -> MiniRedisService -> ...   (same service, same engine)
TCP RESP     -> TcpServer -> ThreadPool worker -> MiniRedisService -> ...   (same service, same engine)
```

So the syntax, the results and every error message are identical to the native CLI, including `SET ... EX`, `EXPIRE`, `TTL`, `PERSIST` and the out-of-memory error. [commands.md](commands.md) describes the commands.

Requests from HTTP and TCP clients may run at the same time. Each command is atomic, because it is a single call into the engine, which has one lock. Concurrent commands therefore behave as if they ran one after another in some order. A background thread in the service removes expired keys; it uses the engine's own lock, so it never interferes with a request.

## GET /api/health

Response `200` when the overall status is `ok` or `degraded`, `503` when it is `down`:

```json
{
  "status": "ok",
  "service": "MiniRedis",
  "uptimeSeconds": 42,
  "components": [
    {"name": "process",  "status": "ok", "detail": "running; 8 MiB resident"},
    {"name": "http",     "status": "ok", "detail": "serving requests"},
    {"name": "database", "status": "ok", "detail": "0 entries; lock acquired in 0 ms"},
    {"name": "expiry",   "status": "ok", "detail": "14 sweeps, 0 failed; last 79 ms ago"},
    {"name": "persistence", "status": "ok", "detail": "aof segment 3, fsync everysec, 1840 bytes since last snapshot"},
    {"name": "tcp",      "status": "ok", "detail": "port 6380; 0/1024 connections; 0/1024 queued batches; 16 workers"},
    {"name": "resp",     "status": "ok", "detail": "port 6381; 0/1024 connections; 0/1024 queued batches; 16 workers"}
  ]
}
```

`status` is the worst component status. The database component takes the engine's lock (with a 500 ms limit) instead of assuming that a running process means a working database. `tcp` and `resp` appear only when those servers are enabled. `persistence` appears only when persistence is on. It is `down` when a disk failure has made the server refuse write commands, and `degraded` when the last snapshot failed (the append-only file still holds every change; [persistence.md](persistence.md#8-operation)). What each state means: [reliability.md](reliability.md#4-health-checks). The fields `status` and `service` are unchanged from earlier versions.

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

Returns one page of stored entries, sorted by key (byte order). With authentication on, any role may call it.

| Query parameter | Meaning | Default |
| --- | --- | --- |
| `after` | Only keys greater than this one: the `nextCursor` of the previous page | from the first key |
| `match` | Glob filter: `*` any characters, `?` one character, `\` escapes the next (at most 256 bytes) | all keys |
| `limit` | Entries per page, 1 to the server's listing limit (1000) | 1000 |
| `valueLimit` | Cut each value to this many bytes, on a UTF-8 character boundary (1 to 1 MiB) | whole values |

```json
GET /api/keys?match=user:*&limit=2&valueLimit=64
{
  "entries": [
    {"key": "user:1", "value": "Alice", "valueBytes": 5, "valueTruncated": false, "ttlMs": 541000},
    {"key": "user:2", "value": "Bob", "valueBytes": 3, "valueTruncated": false, "ttlMs": null}
  ],
  "limit": 2,
  "matched": 3,
  "nextCursor": "user:2",
  "returned": 2,
  "total": 124,
  "truncated": true
}
```

- `total` counts all keys in the store, and `matched` the keys matching `match`. `returned` is the number of entries in this response.
- `truncated` is `true` when more matching keys follow. `nextCursor` (otherwise `null`) is the `after` for the next page. Pages are stateless: the server keeps no cursor, and keys added or removed between requests are simply seen or not seen, never repeated.
- `valueBytes` is the full size of the value. `valueTruncated` says it was cut to `valueLimit`. `ttlMs` is the remaining time to live, or `null`.
- A page is built in one pass under the engine's lock, so it is consistent at one moment. It costs O(keys × log limit) time, and only the returned values are copied. Listing does not change the LRU order.
- Without parameters the answer is the first 1000 keys with whole values, as before; the added fields do not break older clients.
- A bad parameter answers `400`, for example `Query parameter 'limit' must be a number from 1 to 1000.`

## GET /api/info

What the server is and how it is set up, for the GUI's Server Info page. Any role may call it.

```json
{
  "service": "MiniRedis", "version": "1.0.0", "status": "ok",
  "compiler": "GCC 16.2.0", "platform": "Windows", "buildType": "Release",
  "uptimeSeconds": 190, "commands": 21,
  "components": [{"name": "database", "status": "ok", "detail": "124 entries; lock acquired in 0 ms"}],
  "http": {"host": "127.0.0.1", "port": 8080, "rateLimitPerSecond": 50, "secureCookies": false,
           "allowedOrigins": ["http://localhost:5173"]},
  "listeners": ["line protocol 127.0.0.1:6380", "RESP 127.0.0.1:6379"],
  "authEnabled": true, "metricsEnabled": true, "persistenceEnabled": true,
  "configuration": [{"key": "tcp.port", "value": "6380", "source": "default",
                     "description": "...", "reloadable": false}]
}
```

`configuration` lists every setting the server uses, with secrets shown as `***`. It is `null` unless the caller is an administrator, or authentication is off.

## GET /api/cluster

This node's view of the cluster, for the GUI's Cluster page ([cluster.md](cluster.md)). Any role may call it. Without clustering it answers `{"enabled": false}`.

```json
{
  "enabled": true, "name": "miniredis", "self": "18c308a5…", "state": "healthy", "health": "ok",
  "problems": [],
  "members": [{"id": "18c308a5…", "self": true, "state": "healthy", "role": "primary",
               "bus": "127.0.0.1:27601", "clientHost": "127.0.0.1", "respPort": 27611, "tcpPort": 27621,
               "httpPort": 8090, "epoch": 0, "group": "18c308a5…", "primaryId": "", "replOffset": 19,
               "fenced": false, "synced": false, "mapVersion": 1, "startedUnixMs": 1797946100000,
               "lastHeardMsAgo": 0, "failures": 0, "lastError": ""}],
  "replication": {"role": "primary", "epoch": 0, "fenced": false, "fenceReason": "",
                  "replId": "942602ea…", "offset": 19, "backlogFirstOffset": 1, "backlogBytes": 1146,
                  "minReplicas": 0,
                  "replicas": [{"id": "d5e7a3da…", "address": "127.0.0.1:27603", "ackedOffset": 19,
                                "lagRecords": 0, "lastSeenMsAgo": 262, "online": true, "fullSync": false}],
                  "primaryAddress": "", "primaryId": "", "linkState": "stopped", "synced": false,
                  "primaryOffset": 0, "lagRecords": 0, "lagMs": -1, "syncBytesDone": 0, "syncBytesTotal": 0,
                  "fullSyncs": 0, "partialSyncs": 0, "lastError": "",
                  "coordination": {"coordinated": false, "voters": 0, "quorum": 0, "voter": false,
                                   "leaseMs": 0, "writeLease": "", "leaseMsLeft": 0, "leaseConfirmedBy": 0}},
  "shards": {"version": 1, "hash": "563f1566", "slotsAssigned": 16384, "slotCount": 16384,
             "conflict": false, "conflictDetail": "",
             "ranges": [{"first": 0, "last": 8191, "owner": "18c308a5…"}]},
  "migrations": [{"id": "9533566f52ca", "ranges": "0-99", "source": "18c308a5…", "target": "7a21870d…",
                  "phase": "done", "keysTotal": 0, "keysCopied": 0, "bytesCopied": 0, "error": "",
                  "startedUnixMs": 1797946140000, "finishedUnixMs": 1797946140100}],
  "counters": {"forwarded": 0, "forwardFailures": 0, "crossSlot": 0, "staleRoutes": 0, "routingErrors": 0,
               "heartbeatsSent": 184, "heartbeatFailures": 0, "busAuthFailures": 0, "busProtocolErrors": 0,
               "fullSyncs": 1, "partialSyncs": 0, "promotions": 0, "demotions": 0, "ackTimeouts": 0,
               "migrationsDone": 0, "migrationsFailed": 0, "keysMigrated": 0, "votesGranted": 0,
               "votesRefused": 0, "leaseLosses": 0}
}
```

Node ids are 40 hex digits (shortened here). `lastHeardMsAgo` is `-1` for a member never heard from; `lagMs` is `-1` when unknown. The cluster secret never appears. Administrative actions are not separate endpoints: the GUI sends the `CLUSTER` commands through `POST /api/command`, where the admin role is required for them.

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

The `persistence` object is `{"enabled": false}` unless persistence is on. With persistence on, it looks like this:

```json
"persistence": {"enabled":true,"healthy":true,"failure":"","fsync":"everysec","aofSegment":3,
  "aofBytesSinceSnapshot":1840,"lastSequence":52,"writtenSequence":52,"syncedSequence":50,
  "lastSyncUnixMs":1766400000000,"lastSnapshotUnixMs":1766399990000,"lastSnapshotBytes":4210,
  "lastSnapshotMs":3,"snapshots":2,"snapshotFailures":0,"recoveredKeys":27,"recoveryMs":4}
```

| Field | Meaning |
| --- | --- |
| `lastSequence` | Number of the last write record appended |
| `writtenSequence` | Last record handed to the operating system: it survives a crash of the process |
| `syncedSequence` | Last record forced to disk: it survives a power cut. `0` with `fsync` `no` |
| `lastSyncUnixMs`, `lastSnapshotUnixMs` | Times in Unix milliseconds, or `null` |
| `healthy`, `failure` | `false` and the reason after a disk failure; write commands are then refused |

The difference between these sequence numbers shows how far durability lags behind the acknowledged writes. See [persistence.md](persistence.md#3-durability-what-an-acknowledgement-means).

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
| `421` | The server listens on a loopback address and the request's `Host` names neither a loopback host (`localhost`, `127.x.x.x`, `[::1]`) nor the host of an allowed origin: a guard against DNS rebinding ([security.md](security.md#8-hardening-of-the-http-api)). Not applied when the server listens on another address. |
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

Persistence is configured with `MINIREDIS_PERSISTENCE`, `MINIREDIS_DATA_DIR`, `MINIREDIS_AOF_FSYNC`, `MINIREDIS_SNAPSHOT_INTERVAL`, `MINIREDIS_AOF_REWRITE_SIZE` and `MINIREDIS_AOF_TRUNCATE_CORRUPT` ([persistence.md](persistence.md#7-configuration)). With persistence on, the stored data is recovered before the server listens. A recovery that finds a corrupt file, or data larger than the memory limit, stops the start-up with a message.

An invalid `PORT`, an empty `MINIREDIS_HOST` or an invalid `MINIREDIS_MAX_MEMORY` stops the server at startup with a message. The server prints the limit in use at startup (`Memory limit: 4096 bytes (estimated usage, LRU eviction)`).

The TCP server inside `MiniRedisServer` is configured with the `MINIREDIS_TCP_*` variables ([networking.md](networking.md#3-configuration)). By default it listens on `127.0.0.1:6380`, even when `MINIREDIS_HOST` is `0.0.0.0`. `MINIREDIS_TCP_ENABLED=0` turns it off. The RESP server listens on `127.0.0.1:6381` (`MINIREDIS_RESP_*`, [protocol.md](protocol.md#5-configuration)); `MINIREDIS_RESP_ENABLED=0` turns it off. An invalid TCP or RESP setting, or a port that cannot be bound, also stops the server at startup. Stopping a TCP server never stops the HTTP API.

## Metrics endpoints

| Endpoint | Answer |
|---|---|
| `GET /metrics` | All metrics in the Prometheus text format (`text/plain; version=0.0.4`) |
| `GET /api/metrics` | The same as JSON, with each histogram summarised as count, average, minimum, maximum, P50, P95 and P99 in microseconds; `commandLatency` holds the overall command latency |

With authentication on, both need a session; `/metrics` can instead require a bearer token (`MINIREDIS_METRICS_TOKEN`). Both answer `404` when `MINIREDIS_METRICS=off`. The formats, every metric and the access rules are in [metrics.md](metrics.md).

## Security endpoints

Present in every build. With authentication off, `/api/session` reports `authEnabled: false` and the other endpoints answer 400 `Authentication is not enabled on this server.`

| Method and path | Who | Body | Success |
| --- | --- | --- | --- |
| `GET /api/session` | anyone | none | `{"authEnabled", "authenticated", "username", "role", "csrfToken"}` |
| `POST /api/login` | anyone | `{"username", "password"}` | 200, the same object, and the `mr_session` cookie (`HttpOnly; SameSite=Strict`) |
| `POST /api/logout` | anyone | none | 200; the session ends and the cookie is cleared |
| `GET /api/users` | admin | none | `{"users": [{"username", "role"}]}` (no hashes) |
| `POST /api/users` | admin | `{"username", "password", "role"}` | 201 `{"username", "role"}` |
| `PUT /api/users/<name>` | admin; or the user, for their own password | `{"role"?, "password"?}` | 200 `{"username", "role"}` |
| `DELETE /api/users/<name>` | admin | none | 200; that user's sessions end |

Rules for every other route when authentication is on:
- Send the cookie: with `fetch(url, {credentials: "include"})` from the GUI, or `curl -b`.
- `POST`, `PUT` and `DELETE` also need `X-CSRF-Token: <csrfToken>`, taken from the login or session answer.
- The required role follows the command: `GET /api/keys`, `GET /api/stats` and read commands need any role. Write commands need `readwrite`; `CLEAR`, `FLUSHDB` and `/api/users` need `admin` ([security.md](security.md#3-users-and-roles)).

| Status | Meaning |
| --- | --- |
| 401 | Not logged in, or the session expired |
| 403 | Wrong or missing CSRF token, role too low, or a write from an origin not in `MINIREDIS_ALLOWED_ORIGINS` |
| 429 | Too many requests (`MINIREDIS_HTTP_RATE_LIMIT`, default 50 per second per client), or too many failed logins; `Retry-After` says when to retry |

Every response carries hardening headers (`X-Content-Type-Options`, `X-Frame-Options`, `Content-Security-Policy`, `Referrer-Policy`, `Cache-Control: no-store`). There is no TLS: serve the API through HTTPS (a proxy, or Render) and set `MINIREDIS_SECURE_COOKIES=on`. With authentication off, on a public URL, **anyone can read every value and run `CLEAR`**; see [deployment.md](deployment.md#security-of-a-public-deployment).

## Security

The API is protected by optional authentication, roles, CSRF tokens, an origin check on writes, rate limiting and hardening headers, as described above and in [security.md](security.md). It has no TLS of its own.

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
