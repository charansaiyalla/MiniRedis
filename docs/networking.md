# Thread pool and TCP networking

MiniRedis can serve its database over TCP, with two protocols on two ports:

- the **line protocol** (port 6380, described here): one command per line, one length-prefixed response per command;
- **RESP** (port 6381), a binary-safe RESP2 subset with typed replies and pipelining, plus a C++ client library. See [protocol.md](protocol.md).

Several clients can be connected at once, and their commands run on a fixed pool of worker threads. Both protocols use the same `TcpServer` code and serve the same database. Neither has encryption (TLS). Keep the TCP ports on the loopback interface (the default) or on a trusted network.

This document covers:
1. [Programs](#1-programs)
2. [The line protocol](#2-the-line-protocol)
3. [Configuration](#3-configuration)
4. [The thread pool](#4-the-thread-pool)
5. [How the server works](#5-how-the-server-works)
6. [Sessions, limits and errors](#6-sessions-limits-and-errors)
7. [Shutdown](#7-shutdown)
8. [Shared database with the HTTP API](#8-shared-database-with-the-http-api)
9. [Code layout](#9-code-layout)
10. [Performance](#10-performance)

## 1. Programs

| Program | Built | What it does |
|---|---|---|
| `MiniRedisTcpServer` | always (no third-party code) | One database, served over TCP only: line protocol and RESP |
| `MiniRedisServer` | with `-DMINIREDIS_BUILD_SERVER=ON` | One database, served over HTTP (web GUI), the line protocol **and** RESP |
| `MiniRedisClient [--line] [host] [port]` | always | Interactive client. RESP by default (`127.0.0.1 6381`); `--line` uses the line protocol (`127.0.0.1 6380`) |
| `MiniRedis` | always | The native CLI, unchanged: its own, separate in-memory database, no network |

```powershell
# Terminal 1
.\build\MiniRedisTcpServer.exe
# Terminal 2
.\build\MiniRedisClient.exe --line
```

```
Connected to MiniRedis at 127.0.0.1:6380. Type HELP for commands, QUIT to leave.
127.0.0.1:6380> SET user Charan
OK
127.0.0.1:6380> GET user
Charan
127.0.0.1:6380> INCR user
Error: Value is not an integer or is out of range.
127.0.0.1:6380> QUIT
Session closed.
```

The client prints `Error: ` before an `ERR` payload, the same as the CLI. It ends after a `BYE` response (QUIT, EXIT, idle timeout or server shutdown). When standard input is not a terminal it prints no banner or prompt, so it can be scripted:

```powershell
"SET a 1`nINCR a`nGET a" | .\build\MiniRedisClient.exe --line
```

Both servers stop cleanly on Ctrl+C (SIGINT), Ctrl+Break, SIGTERM (`docker stop`) or when the console window is closed, following the shutdown sequence in [§7](#7-shutdown) and [reliability.md](reliability.md#3-graceful-shutdown).

## 2. The line protocol

The protocol is defined in [`include/net/LineProtocol.hpp`](../include/net/LineProtocol.hpp).

**Requests.** One command per line, written exactly as at the CLI prompt (same commands, same parsing rules: [commands.md](commands.md)). A line ends with LF or CRLF; one CR directly before the LF is removed. A line may be at most 1 MiB long by default (`MINIREDIS_TCP_MAX_LINE`), not counting the line break.

**Responses.** Every request line gets exactly one response, in request order:

```
<STATUS> <length>\r\n<payload>\r\n
```

| STATUS | Meaning | Payload |
|---|---|---|
| `OK` | The command ran | Its output, the same text the CLI prints |
| `ERR` | The command failed, or the request was rejected | The error message, without the CLI's `Error: ` prefix |
| `BYE` | The session ends; the server then closes the connection | A farewell message |

`length` is the payload's size in bytes, in decimal. The payload may be empty, and it may contain spaces and line breaks (`INFO`, `MGET`, `HELP` and `COMMANDS` answer with several lines). So a client must read exactly `length` bytes, then the closing CRLF; it must not read the payload line by line.

Examples:

| Request | Response bytes |
|---|---|
| `SET name Charan\n` | `OK 2\r\nOK\r\n` |
| `GET name\r\n` | `OK 6\r\nCharan\r\n` |
| `GET missing\n` | `OK 5\r\n(nil)\r\n` |
| `MGET a b\n` | `OK 13\r\n1) 1\n2) (nil)\r\n` (if only `a` exists, with value `1`) |
| `\n` (blank line) | `ERR 48\r\nEmpty command. Type HELP for a list of commands.\r\n` |
| `QUIT\n` | `BYE 15\r\nSession closed.\r\n`, then the server closes the connection |

Rules:
- **Blank lines are commands.** A blank (or all-space) line gets the CLI's "Empty command" error. Unlike at the CLI prompt, it is not skipped, so that the number of responses always equals the number of request lines.
- **Pipelining.** A client may send many lines without waiting. They are executed in order and answered in order.
- **Fragmentation.** A line may arrive in any number of pieces, and one read may hold many lines; the server buffers until a line is complete.
- **Incomplete last line.** Bytes after the last line break when the client disconnects are discarded: that command is never run.
- **Half-close.** A client may send its commands and then close its sending side (`shutdown`); the server still answers every complete line, then closes.
- **Values with line breaks** cannot be sent: a line break always ends the request.

## 3. Configuration

Both servers read these environment variables at start-up (`MiniRedisServer` also reads its HTTP settings; see [api.md](api.md#configuration)). An invalid value stops the program with an error message.

| Variable | Default | Meaning |
|---|---|---|
| `MINIREDIS_TCP_HOST` | `127.0.0.1` | Listen address. `0.0.0.0` listens on every interface (no authentication: see above) |
| `MINIREDIS_TCP_PORT` | `6380` | Listen port; `0` picks a free port, which the program prints. Not 6379, because the protocol is not Redis' |
| `MINIREDIS_TCP_WORKERS` | `0` | Worker threads, 0–1024; `0` means automatic: the number of hardware threads, at most 64 (4 if unknown) |
| `MINIREDIS_TCP_MAX_CONNECTIONS` | `1024` | Connections open at once, 1–1000000; further clients are refused (see [§6](#6-sessions-limits-and-errors)) |
| `MINIREDIS_TCP_MAX_LINE` | `1mb` | Longest request line: a number of bytes, optionally with `b`, `kb`, `mb` or `gb` (16 bytes to 64 MiB) |
| `MINIREDIS_TCP_IDLE_TIMEOUT` | `0` | Seconds (0–604800) without traffic in either direction before a client is disconnected, including a client that stops reading its responses; `0` means never. A client still reading a long response is not idle while the server is still sending it, but once the rest of the response sits in the operating system's buffers (several MB on Linux loopback), the server cannot see it being read: choose a timeout well above the time your slowest client needs to read its largest response |
| `MINIREDIS_TCP_ENABLED` | `1` | `1`/`0`, `true`/`false`, `on`/`off` or `yes`/`no`. In `MiniRedisServer`, a false value runs it without the line-protocol server. `MiniRedisTcpServer` ignores the setting but still refuses to start if the value is invalid |
| `MINIREDIS_TCP_MAX_RESPONSE` | `64mb` | Largest response, both protocols (1 KiB to 1 GiB). A larger one is replaced by `ERR Response too large (X bytes; limit Y bytes)`; the command itself has run |
| `MINIREDIS_MAX_MEMORY` | unset | The database's memory limit, as for the CLI ([commands.md](commands.md#memory-limit-and-eviction)) |

```powershell
$env:MINIREDIS_TCP_PORT = "7000"; $env:MINIREDIS_TCP_WORKERS = "4"; .\build\MiniRedisTcpServer.exe
```

The code also accepts a task queue capacity (`TcpServerConfig::taskQueueCapacity`, default 1024: batches of commands waiting for a worker). It is not exposed as a variable.

The RESP server takes the same settings, plus `MINIREDIS_RESP_ENABLED`, `MINIREDIS_RESP_HOST`, `MINIREDIS_RESP_PORT` and `MINIREDIS_RESP_MAX_REQUEST` ([protocol.md](protocol.md#5-configuration)). It has its own worker pool and its own connection limit.

## 4. The thread pool

`miniredis::concurrency::ThreadPool` ([`include/concurrency/ThreadPool.hpp`](../include/concurrency/ThreadPool.hpp)) is a general-purpose fixed-size pool. The TCP server uses it to run commands; it does not depend on anything else in MiniRedis.

| Feature | Behaviour |
|---|---|
| Workers | Chosen at construction; the default is `hardware_concurrency()` clamped to 1–64, or 4 if the platform reports 0. Zero workers is rejected |
| Queue | One FIFO queue with a fixed capacity (default 1024 tasks) |
| `submit(f, args...)` | Returns a `std::future` of `f(args...)`'s result. Arguments are copied or moved into the task (`std::ref` to share). **Blocks** while the queue is full (backpressure) |
| `trySubmit(f, args...)` | Same, but returns `std::nullopt` at once when the queue is full |
| Exceptions | A task's exception is stored in its future and rethrown by `get()`; the worker carries on |
| `shutdown()` | Stops accepting tasks, runs every task already accepted (queued ones too), joins the workers. Idempotent and safe from several threads; the destructor calls it |
| After shutdown | `submit` and `trySubmit` throw `ThreadPoolStopped`. A submission racing with shutdown is either accepted (and runs) or rejected, never lost |
| Threads | Never detached; always joined. Idle workers sleep on a condition variable (no busy waiting) |
| Misuse | Calling `shutdown()` from one of the pool's own tasks throws `std::logic_error` (a thread cannot join itself); the pool is left unchanged and keeps running |

**Why a bounded queue?** An unbounded queue never blocks a producer, but a producer faster than the workers then grows memory without limit, and every queued task waits longer. A bounded queue makes the producer wait (`submit`) or lets it decide what to do (`trySubmit`). The cost is that a producer can block, so it must not be one of the pool's own workers while the queue is full. The TCP server avoids this differently: only its I/O thread submits, and it checks for room first, so it never blocks (see [§5](#5-how-the-server-works)).

## 5. How the server works

`miniredis::net::TcpServer` ([`include/net/TcpServer.hpp`](../include/net/TcpServer.hpp)) has two kinds of threads:

```mermaid
flowchart LR
    C1["Client 1"] <--> IO
    C2["Client 2"] <--> IO
    C3["Client n"] <--> IO
    IO["I/O thread<br/>poll / WSAPoll<br/>accept, read, write"] -- "batch of lines" --> Q["ThreadPool queue"]
    Q --> W["Worker threads"]
    W -- "execute()" --> S["MiniRedisService<br/>(one database)"]
    W -- "encoded responses + wake-up byte" --> IO
```

- **One I/O thread** owns the listening socket and every connection. All sockets are non-blocking, and the thread waits for readiness with `poll()` (`WSAPoll()` on Windows). It accepts connections, reads bytes into each connection's line buffer, and writes queued responses. It is the only thread that touches connection state, so connections need no locks.
- **A ThreadPool** runs the commands. When a connection has complete lines and none of its commands are running, the I/O thread takes up to 64 of its lines and submits them as one task. The worker runs each line through the line handler (for MiniRedis, `MiniRedisService::execute`) and encodes the responses. It hands them back through a mutex-protected completion list, then wakes the I/O thread by writing one byte to an internal loopback socket pair. Windows has no pipe that `WSAPoll` accepts, so a socket pair is used on every platform.

Consequences:
- **Order.** A connection has at most one task in flight, so its commands run, and are answered, in the order sent.
- **Parallelism.** Batches of different connections run on different workers at the same time, so parsing and response formatting overlap. The database calls themselves take turns: the engine is thread-safe through one lock (see [design_decisions.md](design_decisions.md)).
- **Idle connections are cheap.** A connected client that sends nothing uses a socket and a few small buffers, but no thread. So the number of clients is not limited by the number of workers: 50 idle clients with 2 workers is tested. The cost: `poll()` checks every connection on every wake-up, which becomes significant with about a thousand connections ([§10](#10-performance)).
- **Backpressure, no drops.**
  - Full task queue: a connection's lines stay buffered and are retried a few milliseconds later.
  - Client that sends but does not read: once 1 MiB of its responses is waiting, the server starts no new batch of its commands and stops reading from it until it reads. Memory per client stays bounded: 1 MiB plus at most one batch of up to 64 responses. Tested: a client pipelining 400 requests for 512 KB values does not make the server buffer 200 MB, and other clients are unaffected. With an idle timeout set, such a client is also disconnected (see [§6](#6-sessions-limits-and-errors)).
- **Partial sends.** The I/O thread writes as much as the socket accepts and keeps the rest for the next writable event. Large responses (a multi-megabyte `MGET`) arrive intact even if the client reads slowly.
- **Portability.** [`include/net/Socket.hpp`](../include/net/Socket.hpp) wraps Winsock 2 and BSD sockets behind one RAII `Socket` class. It covers `WSAStartup`/`WSACleanup` via `NetworkSession`, `getaddrinfo` for IPv4 and IPv6, non-blocking mode and `MSG_NOSIGNAL`/`SO_NOSIGPIPE`, so a closed peer never raises SIGPIPE. Both paths are compiled and tested: Windows (MinGW) and Linux (an Ubuntu 24.04 container, every test passing, also under ThreadSanitizer and AddressSanitizer; [testing.md](testing.md#linux-and-docker)). macOS (`SO_NOSIGPIPE`) is untested.

## 6. Sessions, limits and errors

| Situation | What happens |
|---|---|
| `QUIT` or `EXIT` | `BYE` response, then the server closes **that connection only**. Lines sent after it in the same burst are not run. The server and other clients carry on; data stays |
| Unknown command, wrong arguments, blank line | `ERR` with the CLI's message; the session continues |
| Line longer than the limit | Earlier lines in the same burst are answered first. Then `ERR Request line too long (limit N bytes); closing the connection`, and the connection is closed: the stream cannot be resynchronised safely. This happens as soon as the limit is passed, without waiting for the line break |
| More than `MAX_CONNECTIONS` clients | The new connection receives `ERR Server busy: connection limit reached (N connections)` and is closed. It lingers like any ended session, so the error is not lost even if the client sent data first (up to 64 refused connections at a time; beyond that, they are closed at once, best effort). A slot frees as soon as any connection ends, however it ends |
| The operating system refuses `accept()` (for example, out of file descriptors) | The server stops polling the listener for 100 ms, then retries, instead of spinning. Waiting clients stay in the OS backlog and do not get the busy error. Keep `MAX_CONNECTIONS` below the process's descriptor limit (on Linux often 1024, which the default equals) |
| Idle timeout (if set) | After the timeout with no bytes moving in either direction and no command running: `BYE Idle timeout; closing the connection`. This also applies to a client that has stopped reading its responses. If the `BYE` (or any final response) is still unread after one more timeout, the connection is dropped. A client that keeps reading a long response is not idle |
| Client disconnects | After an orderly close (FIN), its complete lines are still run (their responses are discarded if they cannot be sent) and an incomplete last line is dropped. After a reset or receive error, the connection is dropped at once with any lines not yet started; a batch already running still completes |
| A command handler throws | `ERR Internal error: <reason>`; the session continues |

Each open connection holds a slot from a `ConnectionLimiter`. The slot is an RAII object stored in the connection, so it is freed exactly once whichever way the connection ends: QUIT, close, error, oversized line, idle timeout or shutdown.

When the server ends a session, it sends a FIN after the last response. It then reads and discards input for up to one second before closing. Closing a socket that still has unread input makes the operating system reset the connection, and the client could lose the final `BYE` or `ERR`.

## 7. Shutdown

`TcpServer::stop()` (also called by its destructor, and by both server programs on a shutdown signal) does this:
1. Stops accepting connections.
2. Shuts down the thread pool. Every batch already handed to it, running or queued, is executed, and its responses are queued. Lines still waiting in a connection's buffer are dropped. With the default queue of 1024 batches, a heavily loaded server can therefore still run many commands while it stops.
3. Sends `BYE Server shutting down` to every client still connected.
4. Flushes queued output for at most about one second (best effort; on Windows, a client that has half-closed its side still receives it).
5. Closes every connection, and the I/O thread ends; `stop()` joins it.

`stop()` is idempotent and may be called from any thread except a command handler (a worker): it waits for the workers, so a worker calling it would wait for itself. A `TcpServer` is started once; create a new one to listen again.

## 8. Shared database with the HTTP API

`MiniRedisServer` creates one `MiniRedisService` and gives it to both the HTTP server and the TCP server. A key set from the web console is immediately visible to TCP clients, and the reverse.

The TCP server starts first. If it cannot bind its port, the program exits with an error, unless `MINIREDIS_TCP_ENABLED=0`. When the HTTP server stops, the TCP server is stopped before the database is destroyed. Stopping a `TcpServer` never stops the service or the HTTP server (tested).

`MiniRedisService` has **no lock of its own**:
- the Parser is stateless;
- the CommandProcessor holds only a reference to the engine;
- every command is exactly one call into the thread-safe `StorageEngine`.

So each command is atomic: concurrent `INCR`s lose no update, and `MGET` never sees half of an `MSET`. A test checks this with 8 threads. Before networking, the service took a mutex around every call; removing it lets the HTTP and TCP front ends call it concurrently without a second, redundant lock.

## 9. Code layout

| File | Content |
|---|---|
| `include/concurrency/ThreadPool.hpp`, `src/concurrency/ThreadPool.cpp` | The thread pool |
| `include/net/Socket.hpp`, `src/net/Socket.cpp` | RAII sockets, `NetworkSession`, `pollSockets`, loopback pair; all platform code |
| `include/net/LineProtocol.hpp`, `src/net/LineProtocol.cpp` | `LineFramer` (request side), `encodeResponse`, `ResponseDecoder` (client side); pure, no sockets |
| `include/net/ConnectionLimiter.hpp`, `src/net/ConnectionLimiter.cpp` | Connection slots |
| `include/net/TcpServerConfig.hpp`, `src/net/TcpServerConfig.cpp` | Settings, validation, environment variables |
| `include/net/WireProtocol.hpp`, `src/net/WireProtocol.cpp` | The `WireProtocol` interface (framing, error and closing frames), its line and RESP implementations, `respServiceHandler` |
| `include/net/RespProtocol.hpp`, `src/net/RespProtocol.cpp` | The RESP codec ([protocol.md](protocol.md)) |
| `include/net/TcpServer.hpp`, `src/net/TcpServer.cpp` | The protocol-agnostic server; `serviceLineHandler` connects it to `MiniRedisService` |
| `include/net/TcpClient.hpp`, `src/net/TcpClient.cpp` | Blocking line-protocol client used by `MiniRedisClient --line`, the tests and the benchmark |
| `include/client/Client.hpp`, `src/client/Client.cpp` | The RESP client library (`miniredis_client`) |
| `src/tcp_server_main.cpp`, `src/client_main.cpp` | `MiniRedisTcpServer`, `MiniRedisClient` |

CMake: `ThreadPool.cpp` is part of `miniredis_core`. The networking code is the `miniredis_net` library, which links `miniredis_service`, and `ws2_32` on Windows. Tests:
- `ThreadPool`: 18 tests;
- `LineProtocol`: 20 tests (framer, encoder and decoder, limiter, configuration; no sockets);
- `TcpServer`: 37 tests over real loopback sockets;
- `RespProtocol` and `RespServer`: 22 tests each ([protocol.md](protocol.md#9-code-layout-and-tests)).

See [testing.md](testing.md#thread-pool-and-networking-tests).

## 10. Performance

Measured on the development laptop (16 hardware threads, Windows 11, Release build) over the loopback interface. Details and full tables: [benchmark_results/thread_pool_and_tcp.md](benchmark_results/thread_pool_and_tcp.md).

- One client, request/response: about 37 µs per command (P99 about 84 µs), about 27k commands/s. That is about 180× the cost of calling the service directly (about 0.2 µs); nearly all of it is two system-call round trips and thread hand-offs, not the database.
- Pipelining hides this: with 100 commands per batch, a single client reaches about 1.15M `GET`s per second.
- Many clients: throughput levels off at about 50–85k commands/s. The single I/O thread is the bottleneck: it does all reading, writing and polling. With 8 clients, P99 latency is about 0.23 ms.
- More workers do not help these sub-microsecond commands: with 16 clients, 1 worker gave about 84k/s and 16 workers about 52k/s (more context switching). The pool pays off for expensive commands, and it keeps a slow command from blocking other clients' I/O.
- With 1000 idle connections open, 8 busy clients got about 8k commands/s instead of about 70k, because `poll()` scans every connection on each wake-up. `epoll` (Linux) or I/O completion ports (Windows) would remove this cost; see [limitations_and_future_scope.md](limitations_and_future_scope.md).
- Connection set-up (connect plus first reply): about 0.15 ms median. A refused connection (over the limit) gets its `ERR` in about 0.13 ms.
