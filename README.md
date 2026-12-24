# MiniRedis

An educational, Redis-inspired in-memory key-value store written from scratch in C++20. It is designed to demonstrate clean architecture, systematic testing and evidence-based performance work.

## Status

The core is complete and tested. The 22 commands below are implemented in an interactive command-line program, covered by automated tests and benchmarked. Keys can expire (**TTL**), an optional **memory limit** evicts least recently used keys, and the storage engine is **thread-safe**. A **TCP server** serves the database to many clients at once over a simple line protocol and over **RESP** (a binary-safe Redis protocol subset with a C++ client library), with commands executed on a **thread pool**. A **web GUI** reuses the same engine through a small HTTP server: a dashboard, a browser-based CLI console, a key browser, monitoring charts, server information and settings, with logins and roles. Optional **persistence** (an append-only file with a choice of sync policies, atomic snapshots that compact it, and recovery that detects damaged files) keeps the data across restarts and crashes. An experimental **cluster** mode connects several servers: membership with heartbeat-based failure detection, primary/replica **replication** with manual failover, and **sharding** over 16384 hash slots with controlled slot migration. It has no consensus protocol, and its guarantees are documented precisely. MiniRedis is a learning project, not a Redis replacement. Redis clients can connect to the RESP port but only MiniRedis' own commands work.

## Features

- In-memory string keys and values, backed by `std::unordered_map`.
- Interactive prompt; also accepts piped or redirected input.
- Case-insensitive command names, case-sensitive keys and values.
- Values may contain spaces, and may be empty.
- Key expiry: `SET key value EX seconds`, `EXPIRE`, `TTL`, `PERSIST`; expired keys are removed lazily, on writes and by a background thread.
- Optional memory limit (`MINIREDIS_MAX_MEMORY`) with LRU eviction and memory counters in `INFO`.
- A thread-safe storage engine (one mutex per engine), tested with up to 100 concurrent threads.
- A TCP server (`MiniRedisTcpServer`) and client (`MiniRedisClient`). Port 6380 speaks a line protocol (one command per line, length-prefixed responses). Port 6381 speaks a RESP2 subset: binary-safe values, typed replies (integers, nulls, arrays) and pipelining, with a C++ client library (`miniredis_client`) that has timeouts and no unsafe retries. See [docs/protocol.md](docs/protocol.md). One I/O thread handles every connection with `poll`/`WSAPoll`; a bounded `ThreadPool` runs the commands. It supports pipelining, a connection limit, a maximum line length and an optional idle timeout. See [docs/networking.md](docs/networking.md).
- Reliability: both servers shut down gracefully on Ctrl+C, SIGTERM (`docker stop`) or console close. Signal handlers only set a flag, and every thread is joined. `GET /api/health` reports the process, HTTP, database (engine lock actually taken), expiry worker and TCP servers separately. Structured, thread-safe logging goes to standard error (`MINIREDIS_LOG_LEVEL`). See [docs/reliability.md](docs/reliability.md).
- One configuration system for the CLI and both servers: command-line options, `MINIREDIS_*` environment variables and an INI-style file (`--config`; see `miniredis.conf.example`), with the precedence command line > environment > file > default. Every value is validated at start-up, including port conflicts and writable directories; every problem is reported at once, and each message names the file and line or the flag it came from. `--print-config` shows each value and its source. Logging and the memory limit reload on `SIGHUP`, or when the file is saved (Windows). Logs can go to a size-rotated file, have five levels including `FATAL`, carry thread IDs, and have secrets redacted. See [docs/configuration.md](docs/configuration.md).
- Optional authentication for both servers (`MINIREDIS_AUTH=on`):
  - users with Argon2id password hashes (libsodium) and the roles `readonly`, `readwrite` and `admin`, with default deny;
  - `AUTH`/`WHOAMI`/`LOGOUT` and user commands over TCP and RESP;
  - HTTP logins with `HttpOnly; SameSite=Strict` session cookies and CSRF tokens;
  - failed-login lockouts, a per-client HTTP rate limit and hardening headers.

  There is no built-in TLS. See [docs/security.md](docs/security.md).
- Metrics for commands (counts, errors, latency with P50/P95/P99), the database, connections and bytes, the thread pools, HTTP, logins and persistence. They are served as Prometheus text at `GET /metrics` and as JSON at `GET /api/metrics`, and both are protected when authentication is on. The overhead is measured, not assumed. See [docs/metrics.md](docs/metrics.md).
- Optional persistence (`MINIREDIS_PERSISTENCE=on`) for the CLI and both servers: every write goes to an append-only file, synced per write (`always`), once a second (`everysec`, the default) or left to the OS (`no`). Snapshots are written to a temporary file and atomically renamed, then the log they cover is deleted. Recovery checks every record's checksum, cuts off a write torn by a crash, and refuses to start on real corruption rather than silently losing data. A failed disk write is never acknowledged as success. See [docs/persistence.md](docs/persistence.md).
- Experimental clustering (`MINIREDIS_CLUSTER=on`) for both servers:
  - a separate cluster bus with a versioned message format, mutual HMAC-SHA-256 authentication, timeouts and reconnects; [docs/cluster.md](docs/cluster.md);
  - membership with persistent node ids, explicit node states, suspicion-based failure detection and write fencing on restart or in a minority partition;
  - primary/replica replication with an ordered, checksummed log, full and incremental synchronisation, an optional acknowledgement policy (`min_replicas`), and manual promotion coordinated by a majority of configured voters (one owner per epoch, write leases that stop a replaced primary). [docs/replication.md](docs/replication.md) states the consistency guarantees;
  - sharding over 16384 CRC16 hash slots with hash tags, the same routing for the CLI, TCP, RESP and HTTP, `CROSSSLOT` for multi-key commands across shards, a versioned shard map with stale-route and conflict detection, and slot migration that survives a crash of either side; [docs/sharding.md](docs/sharding.md);
  - `CLUSTER` commands, `GET /api/cluster`, a Cluster page in the GUI, cluster metrics, and a Docker Compose file for a three-node cluster.
- Clear error messages, after which the session continues normally.
- Handles LF and CRLF line endings and end of input.
- Layered design: CLI → Parser → CommandProcessor → StorageEngine.
- Unit, concurrency, stress, security and end-to-end tests.
- A separate benchmark harness and documented performance analysis.
- Optional web GUI (React + TypeScript) and JSON HTTP API (`MiniRedisServer`) on top of the same engine; `MiniRedisServer` also serves TCP clients from the same database. See [Web GUI](#web-gui).

## Supported commands

| Command | Result |
|---|---|
| `SET key value [EX seconds]` | Stores the value (the rest of the line) and prints `OK`; `EX` also sets a TTL |
| `GET key` | Prints the value, or `(nil)` if the key is missing |
| `DELETE key` | Prints `1` if the key was removed, `0` if it was missing |
| `EXISTS key` | Prints `1` or `0` |
| `MSET key value [key value ...]` | Stores several pairs (single-word values) and prints `OK` |
| `MGET key [key ...]` | Prints one numbered line per key: `1) value` or `2) (nil)` |
| `INCR key` / `DECR key` | Adds or subtracts 1 from a 64-bit integer value (a missing key counts as 0) and prints the result |
| `EXPIRE key seconds` | Sets a TTL; prints `1`, or `0` if the key is missing |
| `TTL key` | Prints the seconds left (rounded up), `-1` if the key has no TTL, `-2` if it is missing |
| `PERSIST key` | Removes the TTL; prints `1` if one was removed, otherwise `0` |
| `SIZE` / `DBSIZE` | Prints the number of keys |
| `CLEAR` / `FLUSHDB` | Removes all keys and prints `OK` |
| `PING` | Prints `PONG` |
| `INFO` | Prints name, version, key counts, expiry and eviction counters, data size, estimated memory and the memory limit |
| `COMMANDS` | Lists the syntax of every command |
| `HELP` | Lists the commands with descriptions |
| `QUIT` | Prints `Session closed.` and ends the session (in the CLI: quits; over TCP: closes only that connection) |
| `EXIT` | Prints `Exiting MiniRedis.` and quits |
| `CLUSTER subcommand [arg ...]` | Cluster status and administration (`CLUSTER HELP` lists the subcommands); answers `cluster_enabled:0` without clustering. See [docs/cluster.md](docs/cluster.md#cluster-commands) |

Every stored entry also carries an internal version number that each write updates. It is groundwork for later features and is not shown by any command yet.

Exact syntax, parsing rules and error messages are in [docs/commands.md](docs/commands.md).

To limit memory, set `MINIREDIS_MAX_MEMORY` before starting the program (bytes, or `kb`/`mb`/`gb`; unset or `0` means no limit). The limit applies to the engine's **estimated** memory use; when a write would exceed it, expired keys are removed first and then the least recently used keys are evicted:

```powershell
$env:MINIREDIS_MAX_MEMORY = "64mb"; .\build\MiniRedis.exe
```

## Architecture

```mermaid
flowchart LR
    User(["User"]) --> CLI["CLI"]
    CLI --> Parser["Parser"]
    CLI --> Processor["CommandProcessor"]
    Processor --> Storage["StorageEngine"]
```

The **CLI** reads a line and passes it to the **Parser**, which returns a structured `Command` or a `ParseError`. The **CommandProcessor** executes the command against the **StorageEngine**, which owns the data, its TTLs, memory accounting and LRU order, and returns a `CommandResult` for the CLI to print. An **ExpiryWorker** thread removes expired keys in the background. `src/main.cpp` creates these objects and connects them. See [docs/architecture.md](docs/architecture.md).

The servers put a **MiniRedisService** (parser, processor and engine, with no lock of its own) in front of one engine. The **HttpServer** and the **TcpServer** both call it; the TcpServer's I/O thread hands each connection's lines to **ThreadPool** workers:

```mermaid
flowchart LR
    Browser(["Web GUI"]) --> HTTP["HttpServer"]
    Clients(["TCP clients"]) --> TCP["TcpServer<br/>(I/O thread)"]
    TCP --> Pool["ThreadPool"]
    HTTP --> Service["MiniRedisService"]
    Pool --> Service
    Service --> Storage["StorageEngine"]
```

## Technology stack

- C++20 and the C++ standard library; libsodium for password hashing and secure random numbers (the one required third-party library)
- Optional HTTP server: [cpp-httplib](https://github.com/yhirose/cpp-httplib) 0.72.0 and [nlohmann/json](https://github.com/nlohmann/json) 3.12.0 (header-only, MIT, pinned by SHA-256, downloaded only with `-DMINIREDIS_BUILD_SERVER=ON`)
- Web GUI: React 19, TypeScript 7, Vite 8 (Node.js 22.18 or newer)
- CMake 3.20+ with CTest
- Ninja
- GCC: developed and tested with GCC 16.2 (MSYS2 MinGW-w64) on Windows
- Git and GitHub

## Repository structure

```
include/      Public headers: cli/, parser/, processor/, storage/, concurrency/, net/, server/
src/          Module implementations and the entry points: main.cpp (CLI), server_main.cpp (HTTP + TCP),
              tcp_server_main.cpp (TCP only), client_main.cpp (TCP client)
tests/        Unit tests per module, concurrency/, net/, server/, stress/, e2e/ (end-to-end scenarios)
benchmarks/   Benchmark harness (separate from the tests)
cmake/        Download of the HTTP server's two header-only libraries
web/          Web GUI (React + TypeScript + Vite)
docs/         Detailed documentation and benchmark results
Dockerfile    Container image for MiniRedisServer (for Render)
```

Details: [docs/project_structure.md](docs/project_structure.md).

## Prerequisites

A C++20 compiler, CMake 3.20 or newer, Ninja, Git and libsodium (MSYS2: `pacman -S mingw-w64-x86_64-libsodium`; Debian/Ubuntu: `apt install libsodium-dev`). On Windows with MSYS2, add `C:\msys64\mingw64\bin` to `PATH`, so the compiler is found and the built programs can load the GCC runtime DLLs. Details and troubleshooting: [docs/build_and_installation.md](docs/build_and_installation.md).

## Build

```powershell
git clone https://github.com/charansaiyalla/MiniRedis.git
cd MiniRedis
cmake -S . -B build -G Ninja
cmake --build build
```

This produces a Debug build of the application, the tests and the benchmark. Pass `-DMINIREDIS_BUILD_BENCHMARKS=OFF` to skip the benchmark.

## Run

```powershell
.\build\MiniRedis.exe
```

To serve the database over TCP instead, start the server and connect with the client from a second terminal (RESP on `127.0.0.1:6381`; `--line` uses the line protocol on `127.0.0.1:6380`):

```powershell
.\build\MiniRedisTcpServer.exe
```

```powershell
.\build\MiniRedisClient.exe
```

To keep the data across restarts, set `MINIREDIS_PERSISTENCE=on` before starting the CLI or a server (files go to `.\data`; see [docs/persistence.md](docs/persistence.md)):

```powershell
$env:MINIREDIS_PERSISTENCE = "on"; .\build\MiniRedisTcpServer.exe
```

To start a cluster of three nodes, a primary with replicas or a sharded cluster, see [docs/cluster.md](docs/cluster.md#examples), [docs/replication.md](docs/replication.md#example-a-primary-with-two-replicas) and [docs/sharding.md](docs/sharding.md#example-a-three-node-sharded-cluster); with Docker, [docs/deployment.md](docs/deployment.md#docker-compose-cluster).

The client accepts the same commands as the CLI; `QUIT` ends only its own session. Settings (`MINIREDIS_TCP_PORT`, `MINIREDIS_RESP_PORT`, `MINIREDIS_TCP_WORKERS`, `MINIREDIS_TCP_MAX_CONNECTIONS` and more) and the protocols are described in [docs/networking.md](docs/networking.md) and [docs/protocol.md](docs/protocol.md).

## Protocols

| Port (default) | Protocol | Program |
|---|---|---|
| `127.0.0.1:6380` | Line protocol: one command per line, length-prefixed replies; refuses HTTP requests | `MiniRedisTcpServer`, `MiniRedisServer` |
| `127.0.0.1:6381` | RESP2 subset: binary-safe arrays of bulk strings, typed replies, pipelining | `MiniRedisTcpServer`, `MiniRedisServer` |
| `127.0.0.1:8080` | JSON HTTP API for the web GUI (`POST /api/command` and more) | `MiniRedisServer` |
| bus port (cluster only) | Cluster bus: authenticated, versioned messages between nodes | both servers with `MINIREDIS_CLUSTER=on` |

All of them run the same commands through the same parser, processor and routing. See [docs/protocol.md](docs/protocol.md), [docs/networking.md](docs/networking.md) and [docs/api.md](docs/api.md).

## Configuration

Every setting can come from a command-line option, a `MINIREDIS_*` environment variable or an INI-style file (`--config miniredis.conf`; see `miniredis.conf.example`), with the precedence command line > environment > file > default. Every value is validated at start-up, and `--print-config` shows each value and where it came from. Reference: [docs/configuration.md](docs/configuration.md).

## Authentication

Off by default. With `MINIREDIS_AUTH=on`, every client must log in: `AUTH user password` over TCP and RESP, `POST /api/login` over HTTP (an `HttpOnly` session cookie plus a CSRF token). Users have one of three roles (`readonly`, `readwrite`, `admin`) and Argon2id password hashes. The first administrator is created from `MINIREDIS_ADMIN_PASSWORD` on the first start; there is no default password. Changing a password ends that user's other sessions and connections. **There is no TLS**: use a TLS proxy or an SSH tunnel for anything beyond loopback. See [docs/security.md](docs/security.md).

```powershell
$env:MINIREDIS_AUTH = "on"; $env:MINIREDIS_ADMIN_PASSWORD = "<choose one>"; .\build\MiniRedisTcpServer.exe
```

## Persistence

Off by default. With `MINIREDIS_PERSISTENCE=on`, every write is appended to an append-only file before it is acknowledged, synced per write (`MINIREDIS_AOF_FSYNC=always`), once a second (`everysec`, the default) or by the OS (`no`); snapshots compact the log; recovery verifies every record's checksum, drops a write torn by a crash, and refuses to start on real corruption. A failed disk write is never acknowledged. See [docs/persistence.md](docs/persistence.md).

## Cluster: replication, coordination and failover

With `MINIREDIS_CLUSTER=on` and a shared `MINIREDIS_CLUSTER_SECRET`, servers form a cluster over a separate bus port ([docs/cluster.md](docs/cluster.md)):

- **Replication.** A replica (`MINIREDIS_CLUSTER_ROLE=replica`, `MINIREDIS_REPLICA_OF=<primary bus address>`) receives an ordered, checksummed log of the primary's writes; it synchronises fully or incrementally after a restart. Replication is asynchronous unless `MINIREDIS_MIN_REPLICAS` makes each write wait for acknowledgements. See [docs/replication.md](docs/replication.md).
- **Coordination.** With a static list of voters (`MINIREDIS_CLUSTER_VOTERS`, an odd number of node ids, the same on every node), a majority decides which node owns each replication group: a voter promises each epoch to one node only and records it on disk first, and a primary may write only while a majority confirms its **write lease**. Every write is checked against the lease at one **commit point**, under the storage engine's lock before anything changes: a write refused there changes nothing; a write that passes it is applied, journaled and replicated as one step. See [docs/replication.md](docs/replication.md#coordinated-promotion).
- **Failover is manual.** `CLUSTER PROMOTE` on a replica asks the voters for a new epoch. It refuses when the primary is still reachable (`FORCE` overrides that and waits for the old lease to run out), and when the replica is behind a more complete copy (`ACCEPT-DATA-LOSS` overrides that and reports the lower bound of what is lost). Without voters it needs `UNCOORDINATED`, which makes the administrator responsible for stopping the old primary. The GUI's Cluster page asks for confirmation and spells out each override's risk.
- **What this is not.** There is no consensus protocol (no Raft or Paxos), no automatic failover and no replicated log agreed by a majority. The ownership guarantee rests on stated assumptions: monotonic clocks that run at about the same rate, no paused or migrated virtual machines, durable voter disks, and a trusted network for the bus (authenticated, not encrypted). See [Limitations](#limitations).

## Sharding

After `CLUSTER SETUP`, the key space is split into 16384 CRC16 hash slots spread over the primaries. Every node accepts every command and forwards it to the owner of the key's slot; `{hash tags}` keep related keys together, and multi-key commands across owners get `CROSSSLOT`. `CLUSTER MIGRATE` moves slots between primaries: the target confirms a durable copy before the source commits, the commit is the installation of a new shard map version, and the source deletes its keys only after that. A crash at any point either keeps the slots on the source or completes the move (tested at each step). `CLUSTER REBALANCE` evens out the slots one migration at a time. See [docs/sharding.md](docs/sharding.md).

## Docker

The `Dockerfile` builds `MiniRedisServer` with the HTTP API, and `deploy/docker-compose.cluster.yml` starts a three-node cluster with an optional replica, an internal network for the cluster bus, named volumes and health checks. Both were built and run with Docker Desktop on the development machine: the image builds and passes its tests, a container shuts down cleanly on `docker stop`, and the Compose cluster was taken through setup, routing, restarts, a kill and a manual failover (a first run found and fixed a start-up error in the Compose file). The whole test suite also passes on Linux in an Ubuntu container, under ThreadSanitizer and under AddressSanitizer with no report. See [docs/deployment.md](docs/deployment.md#docker-compose-cluster).

## Example session

```
MiniRedis - In-Memory Key-Value Store
Type HELP for available commands.
miniredis> SET user:1 Alice Smith
OK
miniredis> GET user:1
Alice Smith
miniredis> EXISTS user:2
0
miniredis> SIZE
1
miniredis> DELETE user:1
1
miniredis> GET user:1
(nil)
miniredis> FOO
Error: Unknown command 'FOO'. Type HELP for a list of commands.
miniredis> EXIT
Exiting MiniRedis.
```

## Run the tests

```powershell
ctest --test-dir build --output-on-failure
```

There are 34 CTest entries covering 522 tests:
- 221 unit tests across the four modules, including the write commit point (every write refused without a change when ownership is lost, also for a writer already waiting for the engine lock and under concurrent writers);
- 15 service-layer tests, 16 concurrency tests and 19 thread pool tests;
- 20 line protocol, 38 TCP server, 23 RESP codec and 22 RESP server tests (real loopback sockets for the servers);
- 12 logger, 14 configuration, 20 security and 7 metrics tests;
- 16 lifecycle and 25 persistence tests, which also run the real executables, kill them and restart them;
- 18 cluster unit tests and 13 multi-process cluster tests, which start real server processes, crash, freeze and restart them during replication, failover and slot migration, race two promotions against each other, bring a replaced primary back while its successor is frozen, suspend a majority of voters, delete or damage a voter's state, halt a migration at each point of its commit, refuse to promote a replica that is behind, and check the data on every node;
- 9 stress tests;
- 14 end-to-end scenarios that run the real executable.

With `-DMINIREDIS_BUILD_SERVER=ON`, the HTTP API (21) and HTTP security (16) entries and two server-only lifecycle and persistence tests are added: 561 tests in 36 entries. The web GUI has 58 more (`npm test` in `web/`). All C++ tests pass on Windows in Debug, Release, a Release build with strict warnings as errors, an UndefinedBehaviorSanitizer build and a build with the standard library debug checks, each from a fresh build directory, with zero compiler warnings. On Linux (Ubuntu 24.04 container, GCC 13.2) all 36 entries pass in Release, under ThreadSanitizer and under AddressSanitizer + LeakSanitizer + UBSan, with no sanitizer report. See [docs/testing.md](docs/testing.md).

## Web GUI

A browser front end for the same engine. `MiniRedisServer` runs the engine behind a JSON HTTP API; the React app calls it. Every value shown comes from the server, and the browser keeps no copy of the database.

- **Dashboard:** keys, memory (estimates labelled as such), the memory limit, TTL, expiry and eviction counts, commands executed, P99 latency, connections and persistence health.
- **CLI Console:** a `miniredis>` prompt on the real engine, with the CLI's exact output, command autocomplete and usage hints, history, and copy buttons.
- **Key Browser:** server-side pages with a glob or substring filter, value previews, sizes and TTLs, and delete.
- **Monitoring:** commands per second, interval latency P50/P95/P99, network and thread-pool figures, and charts.
- **Server Info:** version, build, listeners, component health and, for administrators, the effective configuration.
- **Settings:** refresh interval and pause, password change, and user management for administrators.
- With authentication on: a login page, an `HttpOnly` session cookie plus a CSRF token held in memory, and a UI that follows the user's role. Live pages never overlap requests, pause on request or while hidden, and flag stale data.

```powershell
# Terminal 1: build and start the API server (http://127.0.0.1:8080)
cmake -S . -B build-server -G Ninja -DMINIREDIS_BUILD_SERVER=ON
cmake --build build-server
.\build-server\MiniRedisServer.exe

# Terminal 2: start the GUI (http://localhost:5173)
cd web
npm ci
npm run dev
```

Authentication is **off by default**: anyone who can reach the server can then read and change all data. All clients share one database, which is lost when the server stops unless persistence is on. Before exposing it, turn on authentication (`MINIREDIS_AUTH=on`, with `MINIREDIS_ADMIN_PASSWORD` for the first start) and put TLS in front of it ([docs/security.md](docs/security.md)).

Details:
- [docs/web_gui.md](docs/web_gui.md): the GUI;
- [docs/api.md](docs/api.md): the HTTP API;
- [docs/deployment.md](docs/deployment.md): deployment on Vercel and Render.

## Run the benchmarks

Benchmarks must be built in Release mode:

```powershell
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-release
.\build-release\benchmarks\miniredis_bench.exe --exe build-release\MiniRedis.exe
```

Options:
- `--quick` runs a short smoke test.
- `--only <section>` runs one section: `basic`, `size_clear`, `profiles`, `patterns`, `layers`, `memory` or `executable`.
- `--reps N` sets the number of repetitions.

Three more programs (no options):
- `miniredis_concurrency_bench`: the cost of the engine's lock, and multithreaded throughput ([docs/benchmark_results/step3_5.md](docs/benchmark_results/step3_5.md));
- `miniredis_threadpool_bench`: task overhead, scaling with workers, queue pressure;
- `miniredis_tcp_bench`: connection set-up, latency percentiles, throughput with more clients and workers, saturation ([docs/benchmark_results/thread_pool_and_tcp.md](docs/benchmark_results/thread_pool_and_tcp.md));
- `miniredis_persistence_bench`: the cost of each AOF sync policy, snapshot and recovery time ([docs/benchmark_results/persistence.md](docs/benchmark_results/persistence.md));
- `miniredis_cluster_bench --server build-release\MiniRedisTcpServer.exe`: single node vs a cluster, three shards and a replica; replication lag, initial sync and slot migration ([docs/benchmark_results/cluster.md](docs/benchmark_results/cluster.md)).

## Performance highlights

All figures were measured on a single machine (Intel i5-13500H laptop, Windows 11, GCC 16.2, Release build). Results vary by about ±10–20% between runs, and other hardware will differ.

- Storage operations take tens of nanoseconds at 1,000 keys (for example, `GET` ≈ 24 ns), and about 140–610 ns at 1,000,000 keys, where cache misses dominate. `SIZE` takes about 1 ns.
- Memory use is about 160 bytes per entry for short keys and values (re-measured after Steps 3–5: about 110 bytes before, plus 48 bytes of TTL and LRU bookkeeping), plus the size of any key or value longer than 15 characters.
- **Steps 3–5 cost:** TTL checks and LRU bookkeeping make single-threaded `GET` about 2.7× slower than in Step 2, and the engine lock costs a further 15–20%. With one lock per engine, throughput does not grow with more threads. The nanosecond figures above predate these steps. Details: [docs/benchmark_results/step3_5.md](docs/benchmark_results/step3_5.md).
- **TCP:** one client doing request/response gets about 27k commands/s (about 37 µs each over loopback); pipelining 100 commands raises that to about 1.15M `GET`s/s. Many clients together reach about 50–85k commands/s, where the single I/O thread is the limit. With 1000 idle connections open, `poll()` costs throughput (about 8k/s for 8 busy clients). Details: [docs/benchmark_results/thread_pool_and_tcp.md](docs/benchmark_results/thread_pool_and_tcp.md).
- **Cluster** (median of three runs, all nodes on one laptop): forwarding to another shard roughly halves single-client throughput (about 10.4k vs 21.6k SETs/s) and forwarded pipelines run command by command; asynchronous replication cut single-client writes to about 8.1k/s; a replica stayed within a few hundred records under about 30k writes/s; slot migration moved about 50,000 small keys in 0.3–0.6 s. The replication log's checksum was made 4.3–5.9× faster. Details: [docs/benchmark_results/cluster.md](docs/benchmark_results/cluster.md).
- Phase 14 optimisations:
  - Removed duplicate copies of large `SET` and `GET` values in the parser and processor.
  - Configured the console streams for faster I/O. With piped input, the program processes commands 26–31% faster: about 3 µs instead of 4.2 µs per command. This speeds up application I/O only, not the storage engine itself.

Summary and methodology: [docs/performance.md](docs/performance.md).

## Design decisions

The project uses a layered design with constructor injection from a single composition root (`main.cpp`). Other decisions:
- standard-library types throughout: `std::optional` for missing values, `std::variant` for parse results, `enum class` for command types;
- RAII with no manual memory management;
- errors returned as values rather than thrown;
- a thread-safe engine with one mutex: every public `StorageEngine` method locks it, so compound operations (INCR, MSET, MGET, eviction) are atomic. Simple and verifiable, at the cost of no parallelism;
- for TCP, one I/O thread with non-blocking sockets plus a bounded thread pool, instead of a thread per connection: idle clients cost no thread, and each connection has at most one batch of commands running, so its responses stay in order;
- persistence through the engine's journal hook: each write operation's changes are recorded as one AOF record under the engine lock, so the log order is the order of effect; a write gate in the processor refuses writes after a disk failure and, with `always`, holds each reply until its record is synced.

Reasons and trade-offs: [docs/design_decisions.md](docs/design_decisions.md).

## Limitations

MiniRedis does not have:
- persistence unless enabled (it is off by default); snapshots copy the data in memory first, so they briefly need about twice the memory;
- production-grade distribution: the cluster has no general consensus protocol (failure detection is suspicion and failover is manual; exclusive primaries need configured voters and rely on similar clock rates, hosts that are not paused or live-migrated as virtual machines, and durable voter disks, and without voters fencing narrows but does not close the window for two primaries), reads are not leased (a replaced primary may serve stale reads until it steps down), replication is asynchronous unless `min_replicas` is set, the cluster bus is authenticated but neither encrypted nor integrity-protected (authentication is not transport security), the voter list can only be changed offline, keyless commands such as `DBSIZE` and `FLUSHDB` act on one node, and writes to slots being migrated pause (`TRYAGAIN`);
- Only a RESP2 subset: no inline commands, no RESP3, and only MiniRedis' own commands, so most Redis tools are of limited use;
- built-in TLS or per-user databases: authentication and roles are optional and off by default, all users share one database, and encryption needs a proxy (the servers listen on 127.0.0.1 by default);
- parallel command execution: the engine has one lock, so threads take turns;
- TCP scaling beyond about a thousand connections: `poll()` scans every connection on each wake-up, and one I/O thread does all socket work;
- eviction policies other than LRU, or a limit on real (OS-reported) memory: the limit applies to an estimate;
- data types other than strings.

Keys typed at the prompt cannot contain spaces. See [docs/limitations_and_future_scope.md](docs/limitations_and_future_scope.md).

## Implemented, tested and unsupported

| Area | Implemented | How it is tested | Not supported / not tested |
|---|---|---|---|
| Storage engine, commands, TTL, LRU | Yes | Unit, concurrency, stress and end-to-end tests | Data types other than strings |
| Line protocol, RESP2 subset, HTTP API | Yes | Real loopback sockets and HTTP requests | RESP3, inline commands, Redis' own commands |
| Authentication and roles | Yes | Unit tests and real TCP, RESP and HTTP logins | TLS, per-key permissions, MFA |
| Persistence (AOF, snapshots, recovery) | Yes | Format tests, injected disk failures, kill-and-restart of the real programs | Disk-full during replication or migration |
| Replication and manual failover | Yes | Multi-process tests with crashes, restarts and frozen processes (Windows and Linux, loopback); a manual failover in the Compose cluster | Real networks, one-way partitions |
| Coordinated promotion (voters, epochs, leases, write commit point) | Yes | Unit tests of votes and leases; multi-process races, a frozen stale primary, minority partitions, voter restarts, lost or damaged voter state; storage tests of the commit point under concurrent writers | Consensus, automatic failover, online voter changes, clock drift, host sleep and VM pauses |
| Sharding and slot migration | Yes | Multi-process routing, crashes during copying, a halt at each step of the commit | Client redirects (`MOVED`/`ASK`), Redis cluster clients |
| Web GUI | Yes | 58 unit tests, type check, production build, manual runs against a live coordinated cluster | Automated browser end-to-end tests |
| Docker image and Compose cluster | Yes | Built and run once with Docker Desktop: health checks, routing, restarts, SIGKILL recovery, manual failover, graceful stop | Real container platforms, long runs |
| Platforms | Windows 11 (GCC 16.2, MSYS2); Linux (GCC 13.2, Ubuntu 24.04 container) | Five Windows build configurations; Linux Release, ThreadSanitizer and AddressSanitizer + UBSan builds | macOS, Clang, MSVC, Linux on real hardware |

## Future scope

Possible next steps, none of them implemented: consensus-based failover (Raft), TLS for clients and the cluster bus, client-side redirects (`MOVED`) instead of server-side forwarding, copy-on-write snapshots, per-user databases, `epoll`/IOCP for the TCP server, and finer-grained locking. Details: [docs/limitations_and_future_scope.md](docs/limitations_and_future_scope.md#future-scope).

## Documentation

| Document | Content |
|---|---|
| [Project overview](docs/project_overview.md) | Purpose, scope, relation to Redis |
| [Architecture](docs/architecture.md) | Layers, command flow, diagrams |
| [Modules](docs/modules.md) | API and behaviour of each module |
| [Commands](docs/commands.md) | Command reference with exact output |
| [Web GUI](docs/web_gui.md) | The seven pages, login and roles, live updates, where state lives |
| [HTTP API](docs/api.md) | Endpoints, JSON formats, errors, CORS, configuration |
| [Thread pool and TCP networking](docs/networking.md) | Line protocol, TCP server design, client, configuration, limits |
| [Security](docs/security.md) | Authentication, roles, users, sessions, CSRF, throttling, hardening, TLS |
| [Metrics](docs/metrics.md) | `/metrics` (Prometheus) and `/api/metrics`, metric reference, percentiles, measured overhead |
| [Configuration and logging](docs/configuration.md) | Settings, configuration file, precedence, validation, reload, log files and rotation |
| [Persistence](docs/persistence.md) | Append-only file, sync policies and durability, snapshots, recovery, configuration |
| [Cluster](docs/cluster.md) | Nodes, cluster bus, membership, failure detection, fencing, CLUSTER commands, examples |
| [Replication](docs/replication.md) | Configuration, synchronisation, consistency guarantees, acknowledgements, failover |
| [Sharding](docs/sharding.md) | Hash slots, routing, CROSSSLOT, shard map, migration, rebalancing |
| [Deployment](docs/deployment.md) | Docker Compose cluster, Vercel (frontend), Render with Docker (backend), security notes |
| [Troubleshooting](docs/troubleshooting.md) | Errors and symptoms, with causes and fixes |
| [Build and installation](docs/build_and_installation.md) | Setup, build options, troubleshooting |
| [Testing](docs/testing.md) | Test suite and how to run it |
| [Performance](docs/performance.md) | Benchmark summary, with links to detailed reports |
| [Design decisions](docs/design_decisions.md) | Decisions and trade-offs |
| [Limitations and future scope](docs/limitations_and_future_scope.md) | What is not supported; possible future work |
| [Project structure](docs/project_structure.md) | Repository layout |
