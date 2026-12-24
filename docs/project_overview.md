# Project overview

## What MiniRedis is

MiniRedis is a small, single-process, in-memory key-value store written from scratch in C++20. You start the `MiniRedis` executable and type commands such as `SET name Alice` and `GET name` at a `miniredis> ` prompt. The program stores string values under string keys in memory and answers each command on the next line.

It is an educational project. The aim is not to compete with Redis, but to show, in a codebase small enough to read in an afternoon, how a storage engine and a command interface can be designed, tested and measured with professional engineering practices.

## Why it was created

The project exists to practise and demonstrate:

- systems programming in modern C++ (value semantics, RAII, the standard library, strict warnings);
- a clean modular architecture with clear responsibilities and dependency direction;
- systematic testing (unit, end-to-end and stress tests);
- evidence-based performance work: measure first, then optimise only what the measurements justify;
- professional Git and documentation habits.

## The problem it demonstrates

Even a "simple" database has several distinct concerns:
- reading and echoing user input;
- turning text into a structured, validated command;
- deciding what the command means and producing a result;
- storing the data.

MiniRedis keeps each concern in its own module (CLI, Parser, CommandProcessor, StorageEngine). It shows how they can be connected without any module knowing more than it needs to. See [architecture.md](architecture.md).

## In-memory key-value stores

A key-value store maps unique keys to values, like a dictionary. An *in-memory* store keeps all data in RAM instead of on disk:

- **Why it is useful:**
  - Reads and writes avoid disk I/O entirely, so they take nanoseconds to microseconds rather than milliseconds.
  - That makes in-memory stores a common choice for caches, session data, counters, and temporary state shared between parts of a system.
- **The trade-off:**
  - RAM is limited and more expensive than disk.
  - Unless the store also writes its data somewhere durable, everything is lost when the process stops.

By default MiniRedis keeps its data only as long as the process. With `MINIREDIS_PERSISTENCE=on`, it also writes every change to an append-only file and takes periodic snapshots, so the data survives restarts and crashes ([persistence.md](persistence.md)).

## How MiniRedis relates to Redis

[Redis](https://redis.io/) is a widely used in-memory data store. MiniRedis borrows its basic idea and the names of a few commands (`SET`, `GET`, `EXISTS`), and prints `(nil)` for a missing key, as `redis-cli` does. Beyond that the two are different programs:

| | Redis | MiniRedis |
|---|---|---|
| Access | Network server (TCP, RESP protocol), many clients | Local interactive program reading standard input; TCP servers speaking a RESP2 subset and their own line protocol; a JSON HTTP API with a web GUI |
| Data types | Strings, lists, hashes, sets, sorted sets, streams, … | Strings only |
| Persistence | RDB snapshots, append-only file | Optional: checksummed append-only file and atomic snapshots |
| Expiry and eviction | TTL with second and millisecond commands; several eviction policies (approximate LRU/LFU, random, volatile) | TTL in whole seconds (`EXPIRE`, `TTL`, `PERSIST`, `SET ... EX`); exact LRU eviction under an optional estimated-memory limit |
| Concurrency | Single-threaded command execution with I/O threads | A thread-safe engine with one mutex; a background expiry thread; for TCP, one I/O thread plus a worker thread pool |
| Scale | Replication, Sentinel and Redis Cluster (automatic failover, client redirects) | Single process, or an experimental cluster: replication with manual failover, 16384 hash slots with server-side forwarding, no consensus |
| Command set | Hundreds of commands | 22: `CLUSTER`, `SET`, `GET`, `DELETE`, `EXISTS`, `MSET`, `MGET`, `INCR`, `DECR`, `EXPIRE`, `TTL`, `PERSIST`, `SIZE`, `DBSIZE`, `CLEAR`, `FLUSHDB`, `PING`, `INFO`, `COMMANDS`, `HELP`, `QUIT`, `EXIT` |

Some MiniRedis commands also differ from the Redis command of a similar name. For example, Redis uses `DEL` where MiniRedis uses `DELETE`; a MiniRedis `SET` value is the rest of the line rather than a quoted argument; `MGET` prints numbered plain-text lines; and `PING` takes no message. `DBSIZE` and `FLUSHDB` are accepted as the Redis names for `SIZE` and `CLEAR`. **MiniRedis is not a Redis replacement.** Redis clients can connect to its RESP port and send MiniRedis' own commands, but most Redis tools expect commands MiniRedis does not have, and Redis cluster clients do not work with its cluster.

## What MiniRedis supports

- 22 commands ([commands.md](commands.md)), including `CLUSTER` for cluster status and administration: single-key `SET`, `GET`, `DELETE`, `EXISTS`; multi-key `MSET`, `MGET`; 64-bit counters `INCR`, `DECR`; expiry `EXPIRE`, `TTL`, `PERSIST` and `SET key value EX seconds`; `SIZE`/`DBSIZE`, `CLEAR`/`FLUSHDB`; `PING`, `INFO`, `COMMANDS`, `HELP`; and `QUIT`, `EXIT`.
- Key expiry on a monotonic clock, with lazy, write-time and background removal.
- An optional memory limit (`MINIREDIS_MAX_MEMORY`) on the engine's estimated memory, with least-recently-used eviction and counters in `INFO`.
- A thread-safe storage engine, so the background expiry thread and the HTTP and TCP servers' threads can share it.
- A TCP server for many simultaneous clients (`MiniRedisTcpServer`, or built into `MiniRedisServer` next to the HTTP API, sharing its database), with a line protocol, pipelining, a connection limit, a request size limit, an optional idle timeout and graceful shutdown (on a signal, only in `MiniRedisTcpServer`); plus `MiniRedisClient`. Commands run on a reusable `ThreadPool` ([networking.md](networking.md)).
- An internal version number on every entry, updated by each write (not yet shown by any command).
- Case-insensitive command names; case-sensitive keys and values.
- Values that contain spaces, and empty values.
- Clear error messages for unknown commands and wrong arguments, after which the session continues.
- Windows (CRLF) and Unix (LF) line endings, and end-of-file as a clean way to stop.
- Piped or redirected input, so scripts of commands can be run non-interactively.
- RESP2 (a subset) with a C++ client library, optional authentication with roles, metrics, optional persistence, a configuration system, and a web GUI ([README](../README.md#features)).
- An experimental cluster: membership with failure detection, replication with manual failover, and sharding with slot migration ([cluster.md](cluster.md)).

## What MiniRedis does not support

The following are not supported: the full Redis protocol and command set (only a RESP2 subset with MiniRedis' own commands), data types other than strings, millisecond TTL commands, eviction policies other than LRU, parallel command execution (one lock serialises the engine), built-in TLS, consensus-based or automatic failover, and Redis cluster client redirects. [limitations_and_future_scope.md](limitations_and_future_scope.md) lists these limitations and separates them clearly from possible future work.

## Project goals

- Implement a correct, well-structured key-value store with a small command language.
- Keep modules independent and testable in isolation.
- Cover behaviour with automated tests, including edge cases and end-to-end runs of the real program.
- Measure performance with a reproducible method and document the results honestly.
- Leave the codebase in a state another developer can build, understand and extend without help.

## Learning objectives

- Designing layered C++ code with clear ownership and lifetimes (references injected from a single composition root).
- Using standard-library vocabulary types well: `std::unordered_map`, `std::optional`, `std::variant`, `std::string_view`, `enum class`.
- Separating parsing, execution and storage, and modelling errors as values rather than exceptions where errors are expected.
- Writing tests that need no external framework, plus end-to-end tests driven by CMake/CTest.
- Concurrency and networking with the standard library and system sockets: a thread pool with futures and backpressure, non-blocking sockets with `poll`, framing a byte stream, and RAII for threads, sockets and connection slots.
- Building a benchmark harness, interpreting noisy measurements, and choosing optimisations from evidence.

## Where to go next

| Want to… | Read |
|---|---|
| Build and run it | [build_and_installation.md](build_and_installation.md) |
| Use the commands | [commands.md](commands.md) |
| Understand the design | [architecture.md](architecture.md), [modules.md](modules.md), [design_decisions.md](design_decisions.md) |
| Connect over TCP | [networking.md](networking.md) |
| Run or extend the tests | [testing.md](testing.md) |
| See performance results | [performance.md](performance.md) |
| Find your way around the repository | [project_structure.md](project_structure.md) |
