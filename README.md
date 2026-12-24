# MiniRedis

**A C++20 distributed in-memory key-value database.**

[![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus&logoColor=white)](docs/build_and_installation.md)
[![CMake 3.20+](https://img.shields.io/badge/CMake-3.20%2B-064F8C?logo=cmake&logoColor=white)](CMakeLists.txt)
[![Version 1.0.0](https://img.shields.io/badge/version-1.0.0-f97316)](CMakeLists.txt)
[![Platforms: Windows and Linux](https://img.shields.io/badge/platforms-Windows%20%7C%20Linux-444444)](docs/testing.md#linux-and-docker)

An educational distributed key-value database built from scratch in C++20, featuring persistence, replication, coordinated promotion, sharding and a web-based management interface.

The storage engine, TCP server, wire protocols, persistence, replication log, voting and slot migration are all implemented in this repository. The guarantees are written down together with the assumptions they need, and the cluster tests crash, freeze and restart real server processes.

**[Quick start](#quick-start)** · **[Architecture](#architecture)** · **[Limitations](#limitations)** · **[Documentation](#documentation)**

> **Version 1.0.0, a learning project.** The single-node database is complete and tested. Clustering is experimental. MiniRedis is not intended for production use: read [Limitations](#limitations) first.

![The MiniRedis dashboard: keys, memory, TTLs, commands executed, latency, connections and persistence health](docs/assets/screenshots/dashboard.png)

## Screenshots

Captured from a live three-node cluster (two primaries and one replica, on loopback) under a small synthetic workload. The figures show the interface at work; they are not benchmarks.

| CLI Console | Key Browser |
|---|---|
| [![CLI Console running SET, GET, TTL, MSET, MGET and CLUSTER commands](docs/assets/screenshots/cli-console.png)](docs/assets/screenshots/cli-console.png) | [![Key Browser listing keys with value previews, sizes and TTLs](docs/assets/screenshots/key-browser.png)](docs/assets/screenshots/key-browser.png) |
| Commands run on the server's engine, with the native CLI's output. | Server-side paging and filters, value previews, sizes and TTLs. |

| Monitoring | Cluster |
|---|---|
| [![Monitoring page with throughput and P99 latency charts](docs/assets/screenshots/monitoring.png)](docs/assets/screenshots/monitoring.png) | [![Cluster page with three healthy nodes, replication state, write lease and hash slots](docs/assets/screenshots/cluster.png)](docs/assets/screenshots/cluster.png) |
| Rates and latency percentiles for each polling interval. | Three nodes, the replica's lag, the write lease and slot ownership. |

## Architecture

### System overview

Every front end uses the same parser, command processor and storage engine.

```mermaid
flowchart TB
    Term(["Terminal"]) --> CLI["CLI<br/>standalone program"]
    GUI(["React GUI<br/>JSON over HTTP"]) --> HTTP["HTTP Server"]
    RC(["RESP client<br/>RESP2 subset"]) --> TCP["TCP Server<br/>one I/O thread"]
    LC(["Line client<br/>text commands"]) --> TCP
    TCP --> Pool["Thread Pool<br/>bounded queue"]
    HTTP --> Service["MiniRedisService"]
    Pool --> Service
    CLI --> Parser
    Service --> Parser

    subgraph Core["Core"]
        Parser["Parser"] --> Proc["Command Processor"]
        Proc --> Engine["Storage Engine<br/>one lock, TTL, LRU"]
        Expiry["Expiry Worker<br/>every 100 ms"] --> Engine
        Engine --> Persist["Persistence Manager<br/>journal and snapshots"]
    end

    Persist --> Disk[("Disk")]
```

- The **CLI** is a separate program with its own database. The **HTTP and TCP servers** in one `MiniRedisServer` process share a single database.
- The **TCP server** uses one I/O thread for every connection. Each connection has at most one batch running on the thread pool, so its replies stay in order.
- The **storage engine** has one lock, and each command is one engine call. Commands are therefore atomic, but never run in parallel.
- Replies return along the same path. Persistence and clustering attach through narrow interfaces and are off by default.

### Distributed cluster

An example with three nodes: two primaries that share the key space, and one replica. This is the topology in the screenshots. Each node is also a voter, and every node exchanges heartbeats with every other.

```mermaid
flowchart TB
    Client(["Client<br/>may connect to any node"]) --> A

    subgraph Bus["Cluster bus"]
        A["<b>Node A: primary</b><br/>slots 0-8191"]
        B["<b>Node B: primary</b><br/>slots 8192-16383"]
        C["<b>Node C: replica of A</b><br/>owns no slots"]
        V{{"Voters on A, B and C<br/>a majority is 2 of 3"}}
        A <-- "forwarded commands,<br/>heartbeats, shard map" --> B
        A == "ordered<br/>replication log" ==> C
        A -- "renew<br/>write lease" --> V
        B -- "renew<br/>write lease" --> V
        C -. "ask for a new epoch,<br/>only on a manual<br/>CLUSTER PROMOTE" .-> V
    end
```

- **Routing.** A key's slot is `CRC16(key) mod 16384`. Any node accepts any command and forwards it to the slot's owner, so clients need no cluster support. Multi-key commands across owners are refused with `CROSSSLOT`.
- **Replication.** A primary streams its writes in order. It is asynchronous unless `MINIREDIS_MIN_REPLICAS` makes each write wait for acknowledgements.
- **Write leases.** With voters configured, a primary may write only while a majority confirms that it still owns its epoch.
- **Promotion is manual.** A replica never promotes itself. An administrator runs `CLUSTER PROMOTE`; the voters then grant a new, higher epoch to at most one node, and the new primary starts only after the old lease has expired.

### Write and persistence path

The cluster steps apply only when clustering is on, and the journal only when persistence is on.

```mermaid
flowchart TB
    Req(["Write command"]) --> Route("Does this node own<br/>the key's slot?")
    Route -- "no" --> Fwd["Forward to the owner,<br/>return its reply"]
    Route -- "yes" --> Gate("Is the disk healthy,<br/>the node not fenced, and<br/>enough replicas in sync?")
    Gate -- "yes" --> Commit("<b>Take the engine lock</b><br/>Commit point: is write<br/>ownership still held?")
    Commit -- "yes" --> Apply["<b>Under the same lock</b><br/>1. Apply to memory<br/>2. Journal one record<br/>3. Append to the<br/>replication log"]
    Gate -- "no" --> Refused["Refused,<br/>nothing changed"]
    Commit -- "no" --> Refused
    Apply --> Wait("<b>Lock released</b><br/>Wait for fsync and replicas,<br/>if configured")
    Wait -- "confirmed" --> OK(["OK"])
    Wait -- "failed or timed out" --> Unknown["Error: applied here,<br/>but not confirmed"]
```

- Ownership is checked under the same lock that applies the change. A primary that lost its lease refuses the write before anything changes, even if the request had been waiting for the lock.
- One command is one record, so the append-only file and the replicas see writes in the order they took effect.
- What a reply promises depends on the sync policy. With `always`, `OK` means that the record is on disk. With `everysec` (the default) and `no`, it means that the record is queued. After a disk failure, every later write is refused until the server is restarted.

More detail: [architecture](docs/architecture.md), [persistence](docs/persistence.md), [replication](docs/replication.md) and [sharding](docs/sharding.md).

## Features

**Storage engine**

- String keys and values with 22 commands, including `SET`, `GET`, `MSET`, `MGET`, `INCR`, `EXPIRE` and `TTL`.
- Expiration on access, on writes and by a background worker.
- An optional memory limit with exact LRU eviction, based on an estimate of the engine's memory use.
- Thread safety through one engine lock; multi-key commands are atomic.

**Networking**

- A line protocol that is easy to use by hand, and a binary-safe RESP2 subset with typed replies. Both support pipelining.
- A C++ client library with timeouts and no unsafe automatic retries.
- A JSON HTTP API, and Prometheus metrics at `/metrics`.
- Limits on connections, request size and buffered output.

**Reliability**

- An append-only file with three sync policies (`always`, `everysec`, `no`) and atomic snapshots that compact it.
- Recovery that verifies every checksum, drops a write torn by a crash, and refuses to start on real corruption.
- Graceful shutdown on Ctrl+C and `SIGTERM`, and health checks for each component.
- Structured, rotating logs with secrets redacted.
- Configuration from flags, environment or file, all validated at start-up.

**Security** (off by default)

- Argon2id password hashes, and three roles: `readonly`, `readwrite` and `admin`.
- HTTP sessions in `HttpOnly; SameSite=Strict` cookies, with CSRF tokens.
- Login throttling and a per-client HTTP rate limit.

**Distributed systems** (experimental)

- Membership with persistent node ids, heartbeats and suspicion-based failure detection.
- Primary/replica replication with full and incremental synchronisation.
- Manual promotion coordinated by a majority vote, with durable epochs and write leases.
- 16384 hash slots, hash tags, and controlled slot migration that survives a crash of either side.

**Management GUI**

- Dashboard, CLI Console, Key Browser, Monitoring, Cluster management, Server Information and Settings.
- Controls that follow the user's role. Live data is marked stale when the server stops answering.

<details>
<summary><strong>Command reference (22 commands)</strong></summary>

| Command | Result |
|---|---|
| `SET key value [EX seconds]` | Stores the value (the rest of the line) and prints `OK`; `EX` also sets a TTL |
| `GET key` | Prints the value, or `(nil)` if the key is missing |
| `DELETE key` | Prints `1` if the key was removed, `0` if it was missing |
| `EXISTS key` | Prints `1` or `0` |
| `MSET key value [key value ...]` | Stores several pairs (single-word values) and prints `OK` |
| `MGET key [key ...]` | Prints one numbered line per key: `1) value` or `2) (nil)` |
| `INCR key` / `DECR key` | Adds or subtracts 1 from a 64-bit integer value (a missing key counts as 0) |
| `EXPIRE key seconds` | Sets a TTL; prints `1`, or `0` if the key is missing |
| `TTL key` | Prints the seconds left, `-1` if the key has no TTL, `-2` if it is missing |
| `PERSIST key` | Removes the TTL; prints `1` if one was removed, otherwise `0` |
| `SIZE` / `DBSIZE` | Prints the number of keys |
| `CLEAR` / `FLUSHDB` | Removes all keys and prints `OK` |
| `PING` | Prints `PONG` |
| `INFO` | Prints version, key counts, expiry and eviction counters, and memory figures |
| `COMMANDS` / `HELP` | Lists the commands |
| `QUIT` / `EXIT` | Ends the session (over TCP: closes only that connection) |
| `CLUSTER subcommand [arg ...]` | Cluster status and administration; `CLUSTER HELP` lists the subcommands |

Exact syntax, parsing rules and error messages: [docs/commands.md](docs/commands.md).

</details>

## Technology stack

| Area | Technology | Notes |
|---|---|---|
| Language | C++20 | Built with GCC 16.2 on Windows (MSYS2) and GCC 13.2 on Ubuntu 24.04 |
| Build | CMake 3.20+, Ninja | Tests run through CTest |
| Cryptography | libsodium 1.0.18+ | Argon2id, HMAC and random numbers; the only required library |
| HTTP server | cpp-httplib 0.72.0 | Optional; pinned by SHA-256 |
| JSON | nlohmann/json 3.12.0 | Optional; pinned by SHA-256 |
| Web GUI | React 19, TypeScript 7, Vite 8 | Charts are plain SVG, with no UI or chart library |
| JavaScript runtime | Node.js 22.18+ | For the GUI's build and tests |
| Containers | Docker, Docker Compose | One image and a three-node cluster file |

The tests use no external test framework.

## Quick start

### 1. Prerequisites

You need a C++20 compiler, CMake 3.20+, Ninja, Git and libsodium. The GUI also needs Node.js 22.18+.

**Windows:** install [MSYS2](https://www.msys2.org/), then run this in its MinGW 64-bit shell. Add `C:\msys64\mingw64\bin` to your `PATH`: the built programs load their runtime DLLs from there.

```bash
pacman -S mingw-w64-x86_64-gcc mingw-w64-x86_64-cmake mingw-w64-x86_64-ninja mingw-w64-x86_64-libsodium
```

**Debian or Ubuntu:**

```bash
sudo apt-get install -y g++ cmake ninja-build git libsodium-dev
```

### 2. Clone and build

The commands from here on are for PowerShell. On Linux, use `./build/MiniRedis` instead of `.\build\MiniRedis.exe`, and `export NAME=value` instead of `$env:NAME = "value"`.

```powershell
git clone https://github.com/charansaiyalla/MiniRedis.git
cd MiniRedis
cmake -S . -B build -G Ninja
cmake --build build
```

This is a Debug build with the tests and benchmarks. Add `-DCMAKE_BUILD_TYPE=Release` for an optimised build, or `-DMINIREDIS_BUILD_BENCHMARKS=OFF` to skip the benchmarks. If something goes wrong, see [build and installation](docs/build_and_installation.md).

### 3. Run the CLI

```powershell
.\build\MiniRedis.exe
```

```text
MiniRedis - In-Memory Key-Value Store
Type HELP for available commands.
miniredis> SET user:1 Alice Smith
OK
miniredis> GET user:1
Alice Smith
miniredis> EXPIRE user:1 60
1
miniredis> EXIT
Exiting MiniRedis.
```

### 4. Run the TCP server and client

Start the server in one terminal and the client in another. The client uses RESP on port 6381; add `--line` for the line protocol on port 6380.

```powershell
.\build\MiniRedisTcpServer.exe
```

```powershell
.\build\MiniRedisClient.exe
```

### 5. Run the web GUI

The HTTP server is a build option that downloads its two header-only libraries. If the TCP server from step 4 is still running, stop it first: `MiniRedisServer` uses the same TCP ports.

```powershell
cmake -S . -B build-server -G Ninja -DMINIREDIS_BUILD_SERVER=ON
cmake --build build-server
.\build-server\MiniRedisServer.exe
```

In a second terminal, start the frontend and open <http://localhost:5173>:

```powershell
cd web
npm ci
npm run dev
```

### 6. Run the tests

```powershell
ctest --test-dir build --output-on-failure
```

```powershell
cd web
npm run typecheck
npm test
```

### Ports and common settings

| Default address | Protocol | Program |
|---|---|---|
| `127.0.0.1:6380` | Line protocol | `MiniRedisTcpServer`, `MiniRedisServer` |
| `127.0.0.1:6381` | RESP2 subset | `MiniRedisTcpServer`, `MiniRedisServer` |
| `127.0.0.1:8080` | JSON HTTP API | `MiniRedisServer` |
| `127.0.0.1:16381` | Cluster bus | Both servers, with clustering on |

| Variable | Default | Effect |
|---|---|---|
| `MINIREDIS_PERSISTENCE` | `off` | `on` keeps data across restarts, in `.\data` |
| `MINIREDIS_AOF_FSYNC` | `everysec` | When the log is synced: `always`, `everysec` or `no` |
| `MINIREDIS_MAX_MEMORY` | no limit | For example `64mb`; evicts least recently used keys above it |
| `MINIREDIS_AUTH` | `off` | `on` requires a login; needs `MINIREDIS_ADMIN_PASSWORD` on the first start, as there is no default password |
| `MINIREDIS_CLUSTER` | `off` | `on` joins a cluster; needs `MINIREDIS_CLUSTER_SECRET` |

For example:

```powershell
$env:MINIREDIS_PERSISTENCE = "on"; $env:MINIREDIS_MAX_MEMORY = "64mb"; .\build\MiniRedisTcpServer.exe
```

Settings can also come from command-line options or a file (`--config`, see [`miniredis.conf.example`](miniredis.conf.example)). Command line wins over environment, then file, then default. `--print-config` shows every value and where it came from. Full reference: [configuration](docs/configuration.md).

> **Before exposing a server beyond loopback,** turn on authentication and put a TLS proxy in front. Without authentication, anyone who can reach a port can read and change all data. See [security](docs/security.md).

## Distributed deployment

[`deploy/docker-compose.cluster.yml`](deploy/docker-compose.cluster.yml) starts three primaries on one Docker host, with an optional replica. First copy `deploy/.env.example` to `deploy/.env` and set both secrets; Compose refuses to start without them.

```powershell
docker compose -f deploy/docker-compose.cluster.yml --env-file deploy/.env up -d --build
docker compose -f deploy/docker-compose.cluster.yml --env-file deploy/.env ps
```

When every node is `healthy`, assign the hash slots once with `CLUSTER SETUP`. The [deployment guide](docs/deployment.md#docker-compose-cluster) has the exact command, and shows how to add the replica.

```powershell
docker compose -f deploy/docker-compose.cluster.yml --env-file deploy/.env down
```

| Aspect | Setup |
|---|---|
| Cluster traffic | On an internal network with no route to the host or the internet |
| Client ports | Published on the host's loopback interface only |
| Authentication | On for every node, with no default secrets |
| Data | One named volume per node, kept by `down` and deleted by `down -v` |
| Health checks | `GET /api/health` on node 1, the RESP port on the others |
| Shutdown | `SIGTERM`, a final snapshot, then exit code 0 |

This file configures no voters, so its promotions are not coordinated: see [setting up voters](docs/replication.md#setting-it-up). To run a cluster without Docker, follow the [three-node example](docs/cluster.md#a-three-node-cluster).

## Testing and validation

A CTest entry is one test program or scenario, and most entries contain many tests. The server build includes everything in the default build, so the rows below must not be added together.

| Suite | CTest entries | Tests |
|---|---:|---:|
| Default build | 34 | 522 |
| Server build (`-DMINIREDIS_BUILD_SERVER=ON`) | 36 | 561 |
| Web GUI (`npm test`, not part of CTest) | – | 58 |

Both C++ totals include 14 end-to-end scenarios that run the real CLI program.

| Validation | Platform | Result |
|---|---|---|
| Debug, Release and strict-warning (`-Werror`) builds | Windows 11, GCC 16.2 | All entries pass, 0 warnings |
| UBSan in trap mode; standard library debug checks | Windows 11, GCC 16.2 | 34 of 34 entries pass in each |
| Release build | Ubuntu 24.04 container, GCC 13.2 | 36 of 36 entries pass, 0 warnings |
| AddressSanitizer, LeakSanitizer and UBSan | Ubuntu 24.04 container | 36 of 36 entries pass, no reports |
| ThreadSanitizer | Ubuntu 24.04 container | 36 of 36 entries pass, no races reported |
| Type check, unit tests and production build of the GUI | Node.js 22 | Pass |
| Docker Compose cluster, one manual run | Docker Desktop | Routing, restart, `SIGKILL` recovery, manual failover and clean stop all worked |

The 13 **multi-process cluster tests** start real servers and then break them. They race two promotions, freeze a primary while it is replaced, suspend a majority of the voters, damage a voter's state, and halt a slot migration at each step of its commit. They then check the data on every node.

Not covered: real networks between nodes, long runs, macOS, Clang and MSVC, and automated browser tests. The full breakdown is in [testing](docs/testing.md).

## Performance

Measured over loopback on one laptop (Intel i5-13500H, 13.7 GB RAM, Windows 11, GCC 16.2, Release build, persistence off). Clients and all nodes shared the same cores. Values are medians of three runs, in operations per second.

| Workload | Single node | 3 shards | Primary + replica (async) |
|---|---:|---:|---:|
| `SET` 64 B, 1 client | 21,640 | 10,428 | 8,100 |
| `GET`, 1 client | 22,419 | 10,602 | 14,619 |
| `SET` 64 B, 8 clients | 55,757 | 27,108 | 28,381 |
| `SET`, pipelined ×100, 1 client | 645,528 | 22,321 | 355,596 |

- **The network dominates.** A request/response costs about 40 µs, almost all of it system calls and thread hand-offs. Pipelining removes most of that.
- **Sharding is slower here, not faster.** Most commands need an extra hop, forwarded pipelines run one command at a time, and the nodes compete for the same cores. Scaling across machines was not measured.
- **Runs vary widely.** The single-client `SET` figure ranged from 15,406 to 22,589. In a separate alternating comparison, asynchronous replication kept 72–78% of a one-node cluster's `SET` throughput.
- **Write leases cost little:** 0.99–1.00 of the throughput without them, and 0.96 for pipelined writes.

These numbers compare designs on one machine and say nothing about production capacity. Method, ranges and more results: [performance summary](docs/performance.md) and [cluster benchmarks](docs/benchmark_results/cluster.md). To run the benchmarks yourself, see [running tests and benchmarks](docs/build_and_installation.md#running-tests-and-benchmarks).

## Limitations

**Distribution**

- **No consensus protocol.** There is no Raft or Paxos. A majority of voters decides only who owns a replication group; the data itself is not agreed by a quorum.
- **No automatic failover.** An administrator must promote a replica. Until then, writes to the failed primary's keys are refused.
- **Failover can lose writes.** Replication is asynchronous by default. Even with `min_replicas`, a write that timed out may exist only on the old primary.
- **Reads can be stale.** Reads are not leased, so a replaced primary may serve old data until it steps down. Replicas can lag by design.
- **Write leases rest on assumptions.** Nodes' clocks must run at about the same rate, hosts must not be paused, restored or live-migrated as virtual machines, and voters must keep their state on disk. Host sleep and clock drift were not tested.
- **Without voters, two primaries are possible.** Fencing narrows that window but does not close it.
- **Losing a majority of voters stops writes.** The voter list can be changed only while the voters are stopped.
- **Some operations are local or pause.** `DBSIZE` and `FLUSHDB` act on one node only, and writes to slots being migrated get `TRYAGAIN`.

**Security**

- **No built-in TLS.** Use a proxy for client traffic. The cluster bus is authenticated, but neither encrypted nor integrity-protected, so it needs a private network.
- Authentication is off by default, and all users share one database with no per-key permissions.

**Protocol and data**

- **A RESP2 subset, not Redis compatibility.** There are no inline commands, RESP3 or `MOVED`/`ASK` redirects, and only MiniRedis' own commands exist. Most Redis tools and all Redis cluster clients will not work.
- Strings are the only data type, and there are no transactions.
- Persistence is off by default. With the default `everysec` policy, a machine crash can lose about the last second of acknowledged writes, and a process crash the last few milliseconds. Only `always` avoids both.

**Scalability**

- One engine lock means that commands never run in parallel, and more threads do not add throughput.
- One I/O thread and `poll()` serve all connections; throughput drops with about a thousand of them open.
- A snapshot briefly needs about twice the memory of the data. The memory limit applies to an estimate, not to what the operating system reports.

The complete list, with possible future work: [limitations and future scope](docs/limitations_and_future_scope.md).

## Documentation

| Start here | |
|---|---|
| [Project overview](docs/project_overview.md) | Purpose, scope and relation to Redis |
| [Build and installation](docs/build_and_installation.md) | Toolchains, build options, setup problems |
| [Commands](docs/commands.md) | Exact syntax, output and errors |
| [Configuration](docs/configuration.md) | Every setting, precedence, reload, logging |
| [Troubleshooting](docs/troubleshooting.md) | Symptoms, causes and fixes |

| Internals | |
|---|---|
| [Architecture](docs/architecture.md) | Layers, command flow, diagrams |
| [Modules](docs/modules.md) | API and behaviour of each module |
| [Design decisions](docs/design_decisions.md) | Choices and their trade-offs |
| [Persistence](docs/persistence.md) | File formats, durability, recovery |
| [Reliability](docs/reliability.md) | Shutdown, health checks, failure handling |

| Interfaces | |
|---|---|
| [Networking](docs/networking.md) | TCP server, line protocol, limits |
| [RESP protocol](docs/protocol.md) | The supported subset, replies, error codes |
| [HTTP API](docs/api.md) | Endpoints, JSON formats, errors |
| [Web GUI](docs/web_gui.md) | Pages, roles, live updates |
| [Security](docs/security.md) | Users, sessions, CSRF, throttling, TLS advice |
| [Metrics](docs/metrics.md) | Prometheus and JSON metrics |

| Distribution and operations | |
|---|---|
| [Cluster](docs/cluster.md) | Nodes, bus, membership, fencing, `CLUSTER` commands |
| [Replication](docs/replication.md) | Consistency guarantees, promotion, leases |
| [Sharding](docs/sharding.md) | Routing, shard map, slot migration |
| [Deployment](docs/deployment.md) | Docker Compose, and hosting the GUI |

| Evidence | |
|---|---|
| [Testing](docs/testing.md) | Every suite, sanitizer runs, what is not covered |
| [Performance](docs/performance.md) | Method, results, bottlenecks |
| [Limitations and future scope](docs/limitations_and_future_scope.md) | What is missing, and why |

## Project structure

```text
include/, src/   C++ headers and sources, one folder per module, plus the program entry points
tests/           Unit, concurrency, network, security, persistence, cluster, stress and end-to-end tests
benchmarks/      Benchmark programs, separate from the tests
web/             Web GUI (React, TypeScript, Vite)
deploy/          Docker Compose cluster and its example settings
docs/            Documentation, benchmark reports and screenshots
cmake/           Pinned download of the HTTP server's two libraries
Dockerfile       Container image with both servers and the client
```

Details: [project structure](docs/project_structure.md).

## What this project demonstrates

- **Systems programming:** non-blocking sockets, bounded thread pools, signal-safe shutdown, and one code base for Windows and Linux.
- **Storage:** ordered journaling, checksummed formats, atomic file replacement and crash recovery.
- **Distributed systems:** replication logs, epochs, majority votes, leases, fencing and resumable data movement, with their limits stated.
- **Engineering practice:** fault-injection tests, three sanitizer configurations, measured trade-offs, and documentation of what does not work as well as what does.
