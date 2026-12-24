# Reliability: lifecycle, shutdown, health and logging

This document describes how the MiniRedis servers start, run and stop; how they report their health; what they log; and how failures are contained. It applies to `MiniRedisTcpServer` and `MiniRedisServer`. The native CLI (`MiniRedis`) is an interactive program; it ends on `EXIT`, on end of input or on Ctrl+C.

1. [Components and their lifetimes](#1-components-and-their-lifetimes)
2. [Start-up](#2-start-up)
3. [Graceful shutdown](#3-graceful-shutdown)
4. [Health checks](#4-health-checks)
5. [Logging](#5-logging)
6. [Error isolation](#6-error-isolation)
7. [Resource limits and backpressure](#7-resource-limits-and-backpressure)
8. [Tests](#8-tests)
9. [Measurements](#9-measurements)

## 1. Components and their lifetimes

| Component | Threads | Owned by | Started | Stopped |
|---|---|---|---|---|
| `StorageEngine` (the database) | none | `MiniRedisService` | when the service is constructed | destroyed last |
| `ExpiryWorker` | 1 (`std::jthread`) | `MiniRedisService` | in its constructor | in its destructor (stop request, then join) |
| `TcpServer` (line, RESP) | 1 I/O thread + a `ThreadPool` | `main` | `start()` | `stop()` or the destructor |
| `ThreadPool` | N workers | its `TcpServer` | in `TcpServer::start()` | `shutdown()`: runs accepted tasks, joins the workers |
| `HttpServer` | cpp-httplib's pool | `main` (`MiniRedisServer`) | `listen()` | `stop()` |
| Connections, sockets | none | the `TcpServer`'s I/O thread | on accept | on close, error, timeout or shutdown; RAII sockets and connection slots |
| Shutdown watcher | 1 (`MiniRedisServer` only) | `main` | before `listen()` | joined after `listen()` returns |

Every thread is joined; none is detached. C++ destroys objects in the reverse order of declaration, and both programs declare the service first. So the database outlives every server that refers to it, on every path, including early returns and exceptions.

## 2. Start-up

1. Signal handlers are installed first, so a signal during start-up is not lost.
2. All configuration is read and validated: `MINIREDIS_LOG_LEVEL`, `MINIREDIS_TCP_*`, `MINIREDIS_RESP_*`, `MINIREDIS_MAX_MEMORY` and, for `MiniRedisServer`, `PORT`, `MINIREDIS_HOST` and `MINIREDIS_ALLOWED_ORIGINS`. An invalid value exits with status 1 and a message naming the variable, before anything listens.
3. The service (database and expiry worker) is created. With persistence on, the data directory is locked and the stored data is recovered first ([persistence.md](persistence.md#6-recovery)). A corrupt file or an over-limit data set exits with status 1 and a message.
4. The line server, then the RESP server, then (for `MiniRedisServer`) the HTTP server bind their ports. A port that cannot be bound exits with status 1. Servers that had already started are stopped cleanly on the way out.
5. The programs print their addresses and log `INFO [main] … started`.

## 3. Graceful shutdown

**Triggers.** Ctrl+C (SIGINT), Ctrl+Break (SIGBREAK, Windows), SIGTERM (`docker stop`, `kill`, systemd) and, on Windows, closing the console window, logging off or shutting down.

**Safe signal handling** (`include/server/ShutdownSignal.hpp`). A signal handler may only do async-signal-safe things, so MiniRedis's handler stores the signal number in a lock-free atomic and returns. Nothing else happens in signal context: no lock, no allocation, no I/O, no logging.
- In `MiniRedisTcpServer`, the main thread waits for the flag.
- In `MiniRedisServer`, the main thread is inside `HttpServer::listen()`, so a watcher thread waits for the flag and calls `HttpServer::stop()`.

On Windows, console events arrive on a system thread, and closing the console window ends the process soon after the handler returns. That handler waits (up to about 4.5 s, inside the 5 s Windows allows) until `main` reports that its shutdown is complete.

**Sequence.**

| Step | `MiniRedisServer` | `MiniRedisTcpServer` |
|---|---|---|
| 1 | The watcher sees the flag and logs `Shutdown requested (SIGTERM)`. It calls `HttpServer::stop()`; requests in progress finish, and `listen()` returns | The main thread sees the flag and logs it |
| 2 | RESP server `stop()` | RESP server `stop()` |
| 3 | Line server `stop()` | Line server `stop()` |
| 4 | Persistence is closed (when enabled): final snapshot, then the AOF is flushed, synced and closed | same |
| 5 | The service is destroyed: the expiry worker is stopped and joined, then the engine goes | same |
| 6 | `Shutdown complete`, exit status 0 | same |

`TcpServer::stop()` stops accepting. It then runs every batch already handed to the thread pool, sends each client the closing message (`BYE Server shutting down` on the line protocol, `-ERR Server shutting down` on RESP), flushes output for up to about one second, and closes. See [networking.md](networking.md#7-shutdown).

If a server's I/O loop fails on its own, the program logs an `ERROR` and performs the same sequence, then exits with status 1. A second Ctrl+C during shutdown is ignored: the first reason is kept, and the handler stays installed.

**`docker stop`.** The container runs `MiniRedisServer` as PID 1 (the exec form of `CMD`), so it receives SIGTERM directly and shuts down as above, well within Docker's 10-second grace period. This was run: `docker stop` ended a single container in about a second with exit code 0, and every node of the Compose cluster likewise, after writing its final snapshot ([testing.md](testing.md#linux-and-docker)). SIGTERM is also tested in-process with `raise(SIGTERM)`, and a real signal is delivered to the real executable with Ctrl+Break in the tests ([§8](#8-tests)).

## 4. Health checks

`GET /api/health` ([api.md](api.md#get-apihealth)) reports each component separately. "The process is alive" never stands in for "the database works".

| Component | Ok | Degraded | Down |
|---|---|---|---|
| `process` | always, with resident memory | — | — |
| `http` | answering (this response) | — | — (no response at all) |
| `database` | the engine's lock was taken and the entries counted | taking the lock took over a quarter of the 500 ms timeout | the lock could not be taken within 500 ms (a command is stuck or very slow) |
| `expiry` | a sweep completed recently | no sweep for 10 intervals (at least 2 s) | the thread has ended |
| `tcp`, `resp` | running | 90% of connection slots or of the task queue in use | not running (stopped, or its I/O loop failed) |

The overall `status` is the worst component's: `ok`, `degraded` or `down`. `ok` and `degraded` answer HTTP 200, `down` answers 503, so load balancers and container health checks can act on the status code.

The database probe never blocks the health check. It calls `StorageEngine::tryProbe`, which retries `try_lock` for at most the timeout, so it reports a stuck engine instead of getting stuck itself. The expiry worker records a heartbeat (time of the last completed sweep, number of sweeps and failures).

## 5. Logging

`include/log/Logger.hpp` is one process-wide, thread-safe logger. It writes one line per record to standard error and, optionally, to a rotated log file:

```
2026-12-22T10:04:39.077Z INFO [main] (thread 1) Shutdown requested (SIGBREAK)
2026-12-22T10:04:39.077Z INFO [tcp/resp] (thread 1) Stopping: 1 connections open
2026-12-22T10:04:22.769Z WARNING [tcp/resp] (thread 2) Connection limit reached (8 connections); refusing clients
2026-12-22T10:04:21.700Z ERROR [tcp/resp] (thread 5) Command handler failed: injected failure
```

- **Format:** UTC timestamp with milliseconds, severity, component, thread, message.
- **Levels:** `DEBUG`, `INFO`, `WARNING`, `ERROR` and `FATAL`. The threshold comes from `log.level` / `MINIREDIS_LOG_LEVEL` (default `info`). An invalid value stops the program at start-up.
- **Files and more:** the log file, rotation, redaction of secrets, and changing these while running are described in [configuration.md](configuration.md#6-logging).

| Component | Records |
|---|---|
| `main` | started, shutdown requested (with the signal), unexpected server stop, shutdown complete; FATAL for a start-up failure |
| `config` | configuration file used, warnings (unknown variables, keys for other programs), reloads applied or rejected, restart-only changes |
| `persistence` | recovery summary and repairs (WARNING), snapshots, AOF write failures (ERROR) |
| `log` | the log file could not be opened, written or rotated (ERROR, to standard error) |
| `tcp/line`, `tcp/resp` | stopping and stopped (with counts); I/O loop failure (ERROR); handler exception (ERROR); connection limit reached and `accept()` failing (WARNING, at most once per 10 s with a count of suppressed repeats); protocol errors and idle timeouts per connection (DEBUG) |
| `http` | a request handler threw (ERROR: method and path only) |
| `expiry` | a sweep failed (ERROR) |

**What is never logged:** keys, values, command arguments and request bodies. They may be binary or sensitive, and logging them on the command path would cost throughput. Client-supplied text that must appear, such as an HTTP path, goes through `log::printable()`, which truncates it to 64 bytes and escapes control and non-ASCII bytes. A message cannot contain a line break, so one record cannot forge another.

**Cost:** nothing is logged per successful command. A record below the threshold costs one relaxed atomic load. Records are written under a mutex, so lines never interleave. A sink that throws (for example, a full disk) is contained: logging never takes the server down.

Standard output is unchanged: the start-up banner and `Stopping...` are still printed there, so scripts that read them keep working.

## 6. Error isolation

| Failure | Effect |
|---|---|
| A TCP command handler throws | That request gets `ERR Internal error: …`; the session continues; logged |
| A batch cannot even report back (out of memory) | That session ends; others continue |
| An HTTP handler throws | That request gets `500 {"error":"Internal server error."}`; the server continues; logged |
| An expiry sweep throws | Counted, logged; the next sweep runs as usual. Expired keys stay invisible meanwhile (lazy expiry) |
| A health probe throws | That component is reported `down` with the reason; the other probes still run |
| A logging sink throws | Swallowed by the logger |
| Malformed or oversized input on one connection | That connection gets an error and is closed; others are unaffected |
| A client vanishes mid-request or mid-reply | That connection is dropped; its slot is freed (RAII) |
| A TCP I/O loop fails | Logged; the program shuts down cleanly with status 1 rather than running half-broken |

## 7. Resource limits and backpressure

| Resource | Limit | When reached |
|---|---|---|
| Connections | `MINIREDIS_TCP_MAX_CONNECTIONS` per server (1024) | New clients get a busy error and are closed |
| Request size | line 1 MiB, RESP 8 MiB | Error, connection closed |
| Response size | 64 MiB | The reply is replaced by an error |
| Unanswered input per connection | the request limit plus 64 KiB | The server stops reading that client until it catches up |
| Unread output per connection | 1 MiB | The server stops reading that client (and running its commands) until it reads its replies |
| Task queue | 1024 batches per server | Connections wait with their requests unread; the I/O thread is never blocked; health reports `degraded` at 90% |
| Idle clients | `MINIREDIS_TCP_IDLE_TIMEOUT` (off by default) | Disconnected, including clients that stop reading |
| Database memory | `MINIREDIS_MAX_MEMORY` | LRU eviction |
| HTTP request body | 1 MiB | 413 |

## 8. Tests

`Lifecycle` (`tests/server/LifecycleTest.cpp`, 16 tests; 17 in the server build):
- **Signals:** `raise(SIGTERM)` and `raise(SIGINT)` only set the flag; the first reason is kept; the handler re-arms; `waitFor` ends on a signal or on its condition.
- **Health:**
  - the worst state wins, and a throwing probe reports `down`;
  - the database probe reports a held engine lock within its timeout: a call is blocked inside the engine's time source, which runs under the lock;
  - the expiry heartbeat advances and stops;
  - the TCP probe is down before start and after stop, and degraded when every connection slot is taken.
- **Restart:** a new server binds the port of a stopped one and serves the same database; `stop()` is idempotent and safe before `start()`.
- **Fault injection:**
  - a throwing handler is isolated, and the error is logged;
  - with the only worker blocked, the I/O thread still accepts, reads and answers protocol errors;
  - a full task queue holds requests back without loss or reordering;
  - a client sending one byte every 5 ms does not slow others;
  - a client that never reads is dropped by the idle timeout;
  - 300 connections that vanish (silently, mid-request or after a command) leave no connection behind.
- **Real executables:**
  - `MiniRedisTcpServer` (and `MiniRedisServer` in the server build) is started as a child process and sent a real Ctrl+Break. Its clients receive the shutdown message, the log shows `Shutdown requested (SIGBREAK)` and `Shutdown complete`, and it exits with status 0.
  - A killed server makes its client fail promptly with `ConnectionError`, not hang.

`Logger` (`tests/log/LoggerTest.cpp`, 8 tests):
- the record format, and line breaks removed from messages;
- thresholds and per-level counts;
- 8 threads × 1000 records with no interleaving;
- a throwing sink is contained;
- `printable()`, and parsing and configuring the level.

## 9. Measurements

Release build, 16 hardware threads, Windows 11, loopback. Details: [benchmark_results/reliability.md](benchmark_results/reliability.md).

- **Soak, 30 s:** 16 clients (half RESP, half line protocol) ran a mixed workload, with a 17th thread opening a connection, sending `PING` and closing, as fast as it could.
  - 1.38M commands, about 46k commands/s;
  - latency average 349 µs, P95 780 µs, P99 1.28 ms;
  - 6,053 short connections, **0 client errors**, 0 connections left open;
  - process memory 72.8 MiB at peak and 72.6 MiB at the end for 8,700 keys of up to 4 KiB: stable, no growth.
- **Compared with the last commit:** both builds ran the TCP benchmark back to back, twice. Single-client latency is unchanged (P50 about 42 µs). Multi-client throughput varies by up to 30% between runs of the *same* build (8 clients: 44.7k, then 32.9k ops/s for the old build; 29.5k and 34.4k for the new). The difference is within that noise, so no regression or improvement can be claimed.
