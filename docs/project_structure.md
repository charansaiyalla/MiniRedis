# Project structure

This tree shows every file tracked in the repository, except the 28 end-to-end scenario files (summarised), the web GUI's source files (summarised here, listed in [web_gui.md](web_gui.md#code-layout-web)) and the `.gitkeep` placeholders. Build directories are generated locally and ignored by Git.

```
MiniRedis/
├── CMakeLists.txt                  Build definition: libraries, apps, service, networking, server, tests, E2E scenarios
├── README.md                       Project entry point
├── Dockerfile                      Container image: MiniRedisServer, MiniRedisTcpServer, MiniRedisClient
├── deploy/
│   ├── docker-compose.cluster.yml  Three-node cluster (plus an optional replica) on one Docker host
│   └── .env.example                The two required secrets, empty (copy to deploy/.env, which Git ignores)
├── .dockerignore                   Keeps the Docker build context to the C++ sources
├── .gitignore                      Ignores build output, IDE files and binaries
├── cmake/
│   └── MiniRedisServerDependencies.cmake   Pinned download of cpp-httplib and nlohmann/json
├── include/                        Public headers, one directory per module
│   ├── cli/CLI.hpp
│   ├── parser/Parser.hpp            CommandType, Command, ParseError, Parser
│   ├── parser/CommandTable.hpp      The 22 commands: name, argument rule, usage, summary
│   ├── processor/CommandProcessor.hpp
│   ├── storage/StorageEngine.hpp    Thread-safe engine: data, versions, TTL, memory limit, LRU
│   ├── storage/ExpiryWorker.hpp     Background thread that removes expired keys
│   ├── storage/MemoryLimit.hpp      Parses MINIREDIS_MAX_MEMORY
│   ├── concurrency/ThreadPool.hpp   Fixed workers, bounded queue, futures, draining shutdown
│   ├── net/
│   │   ├── Socket.hpp              RAII sockets (Winsock 2 / BSD), poll, loopback pair
│   │   ├── LineProtocol.hpp        Request framing and OK/ERR/BYE response frames
│   │   ├── RespProtocol.hpp        RESP2 encoders and incremental decoders
│   │   ├── WireProtocol.hpp        Protocol interface used by TcpServer (line, RESP)
│   │   ├── ConnectionLimiter.hpp   RAII connection slots
│   │   ├── TcpServerConfig.hpp     TCP settings and MINIREDIS_TCP_* variables
│   │   ├── TcpServer.hpp           I/O thread + thread pool TCP server
│   │   └── TcpClient.hpp           Blocking line-protocol client (MiniRedisClient --line, tests, benchmark)
│   ├── client/Client.hpp           RESP client library (timeouts, pipelining, typed helpers)
│   ├── processor/Reply.hpp         Typed command reply and its CLI text rendering
│   ├── config/Config.hpp           Settings table, loader (file, environment, command line), validator, reload
│   ├── security/Security.hpp       Users, roles, Argon2id hashing, login throttle, sessions, TCP guard
│   ├── metrics/Metrics.hpp         Thread-safe counters, gauges, histograms; registry; Prometheus text
│   ├── log/Logger.hpp              Structured, thread-safe logging with file rotation and redaction
│   ├── persistence/
│   │   ├── FileIo.hpp              Files with fsync, atomic replace, directory lock, CRC-32
│   │   ├── Format.hpp              AOF record and snapshot encoding and validation
│   │   └── PersistenceManager.hpp  Recovery, AOF writer, snapshots, write gate, status
│   ├── cluster/
│   │   ├── ClusterTypes.hpp        Node ids, states, endpoints, configuration, bus messages, handshake
│   │   ├── ShardMap.hpp            Hash slots (CRC16, hash tags), slot ranges, versioned shard map
│   │   ├── Membership.hpp          Members and suspicion-based failure detection
│   │   ├── ReplicationLog.hpp      Ordered, bounded replication history with long-poll
│   │   ├── NodeStore.hpp           The node's persistent cluster state (atomic files)
│   │   └── ClusterNode.hpp         A cluster node: router and write gate for the service, CLUSTER commands, status
│   └── server/
│       ├── MiniRedisService.hpp    Front end to one engine for concurrent requests (no network code)
│       ├── ServerConfig.hpp        Server settings from environment variables
│       ├── Health.hpp              Component health probes and HealthMonitor
│       ├── ShutdownSignal.hpp      Signal handling that only sets a flag
│       └── HttpServer.hpp          JSON HTTP API (implementation hides cpp-httplib)
├── src/                            Implementation, mirroring include/
│   ├── cli/CLI.cpp
│   ├── parser/Parser.cpp
│   ├── parser/CommandTable.cpp
│   ├── processor/CommandProcessor.cpp
│   ├── storage/StorageEngine.cpp
│   ├── storage/ExpiryWorker.cpp
│   ├── storage/MemoryLimit.cpp
│   ├── concurrency/ThreadPool.cpp
│   ├── net/                        Socket, LineProtocol, RespProtocol, WireProtocol, ConnectionLimiter, TcpServerConfig, TcpServer, TcpClient (.cpp)
│   ├── client/Client.cpp           RESP client library
│   ├── processor/Reply.cpp
│   ├── config/Config.cpp
│   ├── security/Security.cpp
│   ├── metrics/Metrics.cpp
│   ├── log/Logger.cpp
│   ├── persistence/                FileIo, Format, PersistenceManager (.cpp)
│   ├── cluster/                    ClusterTypes, ShardMap, Membership, ReplicationLog, NodeStore, ClusterNode (.cpp);
│   │                               Replication.cpp and Sharding.cpp (parts of ClusterNode); ClusterNodeImpl.hpp (internals)
│   ├── server/
│   │   ├── MiniRedisService.cpp
│   │   ├── ProcessMemory.cpp       OS process memory (Windows / Linux)
│   │   ├── ServerConfig.cpp
│   │   ├── Health.cpp
│   │   ├── ShutdownSignal.cpp
│   │   └── HttpServer.cpp          Routes, JSON, CORS, error responses
│   ├── main.cpp                    Composition root of the MiniRedis executable
│   ├── server_main.cpp             Composition root of MiniRedisServer (HTTP + TCP, one database)
│   ├── tcp_server_main.cpp         Composition root of MiniRedisTcpServer (TCP only)
│   └── client_main.cpp             MiniRedisClient, the interactive TCP client (RESP, or --line)
├── tests/
│   ├── cli/CLITest.cpp             CLI unit tests (in-memory streams)
│   ├── parser/ParserTest.cpp       Parser unit tests
│   ├── processor/CommandProcessorTest.cpp
│   ├── storage/StorageEngineTest.cpp
│   ├── concurrency/ConcurrencyTest.cpp   Many threads sharing one engine; the expiry worker
│   ├── concurrency/ThreadPoolTest.cpp    The thread pool
│   ├── net/
│   │   ├── LineProtocolTest.cpp    Framing, encoding/decoding, limiter, TCP configuration (no sockets)
│   │   └── TcpServerTest.cpp       Real TCP server and clients on loopback ports
│   ├── server/
│   │   ├── ServiceTest.cpp         Service layer and configuration (no network)
│   │   ├── HttpApiTest.cpp         Real HTTP server on a loopback port (server option only)
│   │   └── HttpSecurityTest.cpp    Sessions, CSRF, roles, throttling, headers (server option only)
│   ├── security/SecurityTest.cpp   Roles, hashing, users file, throttle, sessions, TCP logins
│   ├── metrics/MetricsTest.cpp     Concurrency, percentiles, Prometheus format, service and TCP series
│   ├── config/ConfigTest.cpp       File syntax, precedence, validation, --print-config, reload
│   ├── persistence/PersistenceTest.cpp  Formats, recovery cases, disk-full injection, crash-restart of the executables
│   ├── cluster/
│   │   ├── ClusterUnitTest.cpp     Types, messages, slots, shard map, membership, replication log, node store
│   │   └── ClusterProcessTest.cpp  Real multi-process clusters: membership, replication, failover, sharding, crashes
│   ├── support/                    Test harness, child-process helper
│   ├── stress/StressTest.cpp       Large and long workloads
│   └── e2e/
│       ├── RunScenario.cmake       Runs the real executable and compares output
│       └── scenarios/              14 scenarios: <name>.in + <name>.expected
├── benchmarks/
│   ├── CMakeLists.txt              The nine benchmark targets
│   ├── Benchmark.cpp               Benchmark harness (not part of CTest)
│   ├── ConcurrencyBenchmark.cpp    Lock cost and multithreaded throughput (not part of CTest)
│   ├── ThreadPoolBenchmark.cpp     Thread pool overhead, scaling, queue pressure
│   ├── TcpBenchmark.cpp            TCP connection time, latency percentiles, throughput, saturation
│   ├── RespBenchmark.cpp           RESP codec throughput; RESP versus line protocol over loopback
│   ├── SoakBenchmark.cpp           Long mixed load: memory, latency and errors over time
│   ├── PersistenceBenchmark.cpp    Cost of each AOF sync policy; snapshot and recovery time
│   ├── MetricsBenchmark.cpp        Cost of metrics: primitives, commands on versus off, scrapes
│   └── ClusterBenchmark.cpp        Single node vs cluster vs shards vs replicas; replication, sync, migration
├── web/                            Web GUI: React + TypeScript + Vite (see docs/web_gui.md)
│   ├── package.json, package-lock.json, tsconfig.json, vite.config.ts, index.html
│   ├── .env.example                VITE_API_BASE_URL
│   ├── .gitignore                  node_modules/, dist/, local .env files
│   ├── public/favicon.svg
│   └── src/                        api/, hooks/, lib/, components/, App.tsx, main.tsx, styles.css
└── docs/                           Documentation (see below)
    └── benchmark_results/          Baseline, comparison, Step 2, Steps 3–5, thread pool and TCP reports
```

## Directories

| Path | Purpose |
|---|---|
| `include/` | Public interface of each module. Code includes headers relative to this directory, e.g. `#include "parser/Parser.hpp"`; the `miniredis_core` target exports it as a public include directory. |
| `src/` | One `.cpp` per module, compiled into the static libraries `miniredis_core` (modules, expiry worker, thread pool), `miniredis_service` and `miniredis_net` (networking), plus one `*main.cpp` per executable. Module-internal helpers live in unnamed namespaces here, not in the headers. |
| `include/<module>/`, `src/<module>/` | `cli` (interactive loop), `parser` (text → `Command`), `processor` (executes commands), `storage` (the key-value store), `concurrency` (thread pool), `net` (sockets, line protocol, TCP server and client), `server` (service layer and HTTP API for the web GUI), `cluster` (membership, replication, sharding), plus `client`, `config`, `security`, `metrics`, `log` and `persistence`. Each module uses the namespace `miniredis::<module>`. |
| `cmake/` | CMake helpers. Currently only the pinned download of the HTTP server's header-only libraries, used when `MINIREDIS_BUILD_SERVER` is `ON`. |
| `web/` | The web GUI, a separate Node.js project. It talks to `MiniRedisServer` only through the HTTP API. |
| `tests/<module>/` | One standalone unit-test executable per module, registered with CTest. |
| `tests/stress/` | Correctness at scale. It prints timings but asserts none. |
| `tests/e2e/` | End-to-end tests of the built executable: a CMake script runner and the scenario files. |
| `benchmarks/` | The performance harness, built only when `MINIREDIS_BUILD_BENCHMARKS` is `ON` (the default) and never run by CTest. |
| `docs/` | All detailed documentation. |
| `docs/assets/screenshots/` | Screenshots of the web GUI used in `README.md`, captured from a running cluster. |
| `docs/benchmark_results/` | Recorded benchmark output and before/after comparisons from Phase 14, the Step 2 memory re-measurement and the Steps 3–5 lock, TTL and LRU measurements. |

Several directories also contain an empty `.gitkeep` file: the four module directories under `include/` and `src/`, the four unit-test directories under `tests/`, and `docs/`. These are left over from the initial project skeleton, when the directories were still empty.

## Top-level files

| File | Purpose |
|---|---|
| `CMakeLists.txt` | Sets C++20; defines `miniredis_warnings` (shared warning flags), `miniredis_core`, `MiniRedis`, `miniredis_service`, `miniredis_net` (linked with `ws2_32` on Windows), `MiniRedisTcpServer`, `MiniRedisClient`, the test executables and the fourteen E2E tests; with `MINIREDIS_BUILD_SERVER=ON` also `miniredis_http`, `MiniRedisServer` and `http_api_tests`; adds `benchmarks/` when the benchmark option is enabled. |
| `Dockerfile`, `.dockerignore` | Two-stage Ubuntu image that builds and tests the servers and runs them as an unprivileged user ([deployment.md](deployment.md)). |
| `deploy/` | Docker Compose file for a three-node cluster and its environment template ([deployment.md](deployment.md#docker-compose-cluster)). |
| `README.md` | Overview and quick start, with links into `docs/`. |
| `.gitignore` | Ignores `build/`, `build-*/`, `cmake-build-*/`, `out/`, CMake/CTest output, editor folders, and compiled files (`*.exe`, `*.o`, `*.a`, `*.dll`, …). |

## Documentation files

| File | Content |
|---|---|
| [project_overview.md](project_overview.md) | What MiniRedis is, scope, relation to Redis |
| [architecture.md](architecture.md) | Layers, command flow, diagrams, design principles |
| [networking.md](networking.md) | Thread pool, TCP line protocol, server design, client, configuration |
| [protocol.md](protocol.md) | RESP wire format, replies, limits, client library, `MiniRedisClient` |
| [reliability.md](reliability.md) | Lifecycle, graceful shutdown, health checks, logging, error isolation, backpressure |
| [modules.md](modules.md) | Per-module API and behaviour reference |
| [commands.md](commands.md) | Command syntax and exact output |
| [web_gui.md](web_gui.md) | The web GUI: sections, state, code layout, local use |
| [api.md](api.md) | HTTP API reference |
| [cluster.md](cluster.md), [replication.md](replication.md), [sharding.md](sharding.md) | Cluster, replication and sharding |
| [troubleshooting.md](troubleshooting.md) | Errors and symptoms with causes and fixes |
| [deployment.md](deployment.md) | Docker Compose cluster; deploying the frontend (Vercel) and backend (Render, Docker) |
| [build_and_installation.md](build_and_installation.md) | Prerequisites, build, run, troubleshooting |
| [testing.md](testing.md) | Test suite and how to run it |
| [performance.md](performance.md) | Summary of the performance work |
| [design_decisions.md](design_decisions.md) | Decisions and trade-offs |
| [limitations_and_future_scope.md](limitations_and_future_scope.md) | Current limitations; possible future work |
| [project_structure.md](project_structure.md) | This file |
| [documentation_plan.md](documentation_plan.md) | Phase 15 documentation audit and plan |
| [performance_metrics.md](performance_metrics.md), [benchmark_plan.md](benchmark_plan.md), [performance_analysis.md](performance_analysis.md), [bottleneck_analysis.md](bottleneck_analysis.md) | Detailed Phase 14 performance documents |
| [benchmark_results/baseline.md](benchmark_results/baseline.md), [benchmark_results/comparison.md](benchmark_results/comparison.md), [benchmark_results/step2_memory.md](benchmark_results/step2_memory.md), [benchmark_results/step3_5.md](benchmark_results/step3_5.md), [benchmark_results/thread_pool_and_tcp.md](benchmark_results/thread_pool_and_tcp.md), and the other files in `benchmark_results/` (RESP, reliability, metrics, persistence, cluster) | Recorded benchmark results |

## Generated directories (not in Git)

| Directory | Created by |
|---|---|
| `build/` | `cmake -S . -B build -G Ninja` (Debug) |
| `build-release/` | `cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release` |
| `build/e2e/` | E2E tests: the input fed to the program, and the actual output of failed scenarios |
| `build/Testing/` | CTest logs |
| `build-server/` | `cmake -S . -B build-server -G Ninja -DMINIREDIS_BUILD_SERVER=ON`; the downloaded libraries are in `build-server/_deps/` |
| `web/node_modules/` | `npm ci` in `web/` |
| `web/dist/` | `npm run build` in `web/` |
