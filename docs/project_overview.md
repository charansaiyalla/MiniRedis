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

MiniRedis has no persistence: its data lives only as long as the process.

## How MiniRedis relates to Redis

[Redis](https://redis.io/) is a widely used in-memory data store. MiniRedis borrows its basic idea and the names of a few commands (`SET`, `GET`, `EXISTS`), and prints `(nil)` for a missing key, as `redis-cli` does. Beyond that the two are different programs:

| | Redis | MiniRedis |
|---|---|---|
| Access | Network server (TCP, RESP protocol), many clients | Local interactive program reading standard input |
| Data types | Strings, lists, hashes, sets, sorted sets, streams, … | Strings only |
| Persistence | RDB snapshots, append-only file | None |
| Expiry and eviction | TTL, LRU/LFU eviction policies | None |
| Scale | Replication, clustering | Single process |
| Command set | Hundreds of commands | 18: `SET`, `GET`, `DELETE`, `EXISTS`, `MSET`, `MGET`, `INCR`, `DECR`, `SIZE`, `DBSIZE`, `CLEAR`, `FLUSHDB`, `PING`, `INFO`, `COMMANDS`, `HELP`, `QUIT`, `EXIT` |

Some MiniRedis commands also differ from the Redis command of a similar name. For example, Redis uses `DEL` where MiniRedis uses `DELETE`; a MiniRedis `SET` value is the rest of the line rather than a quoted argument; `MGET` prints numbered plain-text lines; and `PING` takes no message. `DBSIZE` and `FLUSHDB` are accepted as the Redis names for `SIZE` and `CLEAR`. **MiniRedis is not a Redis replacement and is not compatible with Redis clients.**

## What MiniRedis supports

- 18 commands ([commands.md](commands.md)): single-key `SET`, `GET`, `DELETE`, `EXISTS`; multi-key `MSET`, `MGET`; 64-bit counters `INCR`, `DECR`; `SIZE`/`DBSIZE`, `CLEAR`/`FLUSHDB`; `PING`, `INFO`, `COMMANDS`, `HELP`; and `QUIT`, `EXIT`.
- An internal version number on every entry, updated by each write (not yet shown by any command).
- Case-insensitive command names; case-sensitive keys and values.
- Values that contain spaces, and empty values.
- Clear error messages for unknown commands and wrong arguments, after which the session continues.
- Windows (CRLF) and Unix (LF) line endings, and end-of-file as a clean way to stop.
- Piped or redirected input, so scripts of commands can be run non-interactively.

## What MiniRedis does not support

The following are not supported: persistence, networking or the Redis protocol, data types other than strings, key expiry (TTL), eviction (LRU), authentication, multi-threading or concurrent clients, replication and clustering. [limitations_and_future_scope.md](limitations_and_future_scope.md) lists these limitations and separates them clearly from possible future work.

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
- Building a benchmark harness, interpreting noisy measurements, and choosing optimisations from evidence.

## Where to go next

| Want to… | Read |
|---|---|
| Build and run it | [build_and_installation.md](build_and_installation.md) |
| Use the commands | [commands.md](commands.md) |
| Understand the design | [architecture.md](architecture.md), [modules.md](modules.md), [design_decisions.md](design_decisions.md) |
| Run or extend the tests | [testing.md](testing.md) |
| See performance results | [performance.md](performance.md) |
| Find your way around the repository | [project_structure.md](project_structure.md) |
