# Limitations and future scope

This document separates **what MiniRedis does not do today** from **work that could be done later**. Nothing in the "Future scope" section is implemented.

## Current limitations

These limitations apply to the code as it is now.

### Data and durability
- **Volatile data.** All data is held in process memory and is lost when the program exits, crashes or is killed. There is no persistence of any kind: no snapshot, no append-only log, no export or import.
- **Strings only.** Keys and values are strings. There are no lists, hashes or sets. `INCR` and `DECR` treat a string as a signed 64-bit decimal integer for one operation and store the result as text; there are no other numeric operations (no `INCRBY`, no floating point).
- **TTLs have one-second resolution and are not persisted.** `EXPIRE` and `SET ... EX` take whole seconds (1 s to 100 years); there is no `PEXPIRE`, `EXPIREAT` or millisecond TTL, although the engine stores deadlines with full clock precision. TTLs are measured on a monotonic clock, so they cannot survive a restart even if persistence were added later without converting them.
- **Memory is limited only by an estimate.** `MINIREDIS_MAX_MEMORY` limits `estimated_memory_bytes`, a model of libstdc++'s container layout (map nodes, LRU list nodes, expiry-index nodes, long-string buffers and the bucket array). It does not include allocator overhead, fragmentation or the rest of the process, so the real process uses more. With another standard library or a debug build (`_GLIBCXX_DEBUG`) the real layout differs from the model.
- **The bucket array counts toward the limit and never shrinks.** Deleting keys or `CLEAR` keeps the hash table's buckets, so after a store has held many keys, a small limit can no longer be met; writes are then refused. Choose a limit well above the bucket array of the largest expected key count (8 bytes per bucket).
- **One eviction policy: LRU.** There is no LFU, random or volatile-only policy, and no `noeviction` mode other than not setting a limit. Eviction is exact LRU over a list, not Redis's sampled approximation.
- **MSET is all-or-nothing for the memory limit, not for allocation failures.** If the system itself runs out of memory (`std::bad_alloc`) part-way through a large MSET, the pairs already written stay.
- **The limit is fixed at start-up.** It is read from the environment when the program starts; no command changes it (the engine API `setMaxMemory` can).
- **Memory is not returned after deletion.** Freed entries stay with the process heap for reuse, and `CLEAR` keeps the hash table's bucket array. The memory footprint follows the peak size ([performance.md](performance.md#8-memory-observations)).

### Command language
- **Keys cannot contain whitespace** when typed at the prompt, because they are whitespace-delimited tokens. (`StorageEngine` itself accepts such keys.)
- **Values cannot contain line breaks**, because one line is one command. There is no quoting or escaping syntax.
- **`(nil)` is ambiguous in `GET` output.** A missing key and a key whose value is the literal text `(nil)` print the same. `EXISTS` tells them apart.
- **21 commands only.** There is no listing or iteration over keys in the CLI, no pattern matching, and no transactions. `MSET` and `MGET` handle several keys in one command, but there is no `MULTI`/`EXEC` or `WATCH`.
- **`MSET` values are single tokens.** They cannot contain whitespace or be empty, because there is no quoting syntax. `SET` stores such values one key at a time.
- **A `SET` value ending in `EX <word>` is read as the TTL option** ([commands.md](commands.md#set)). Storing such a value needs an explicit `EX seconds` after it.
- **Replies are plain text, not Redis replies.** For example, `MGET` prints numbered lines, and a value that is literally `(nil)` looks like a missing key there too.
- **Entry versions are internal.** Every write updates a per-entry version number, but no command shows or uses it yet. Versions are lost on exit with the data.
- **`QUIT` and `EXIT` are the same in the CLI.** The CLI serves one session, so ending the session ends the program. The HTTP and TCP servers distinguish them from stopping (they stop for neither; over TCP, both close only that client's connection).

### Architecture and access
- **No Redis protocol.** The native CLI reads standard input. `MiniRedisServer` speaks a small JSON-over-HTTP API ([api.md](api.md)) for the web GUI. The TCP servers speak MiniRedis's own line protocol ([networking.md](networking.md)). None of them speaks RESP, so Redis clients and `redis-cli` cannot be used.
- **One process, one database.** The CLI, `MiniRedisTcpServer` and `MiniRedisServer` are separate programs with separate databases. Within `MiniRedisServer`, all HTTP and TCP clients share one database. There is no replication, clustering or sharding.
- **One lock, no parallelism.** `StorageEngine` is thread-safe through a single mutex held by every public method, so operations from different threads never run at the same time, and throughput does not grow with more threads ([benchmark_results/step3_5.md](benchmark_results/step3_5.md)). The lock costs about 15–20% on single-threaded reads. `MiniRedisService` has no lock of its own: this relies on every command being exactly one engine call.
- **TCP server scaling.**
  - One I/O thread does all socket work, which caps throughput at about 50–85k requests/s on the test machine.
  - `poll`/`WSAPoll` scans every open connection on each wake-up. With about 1000 open connections, throughput for the busy ones fell about 8× ([benchmark_results/thread_pool_and_tcp.md](benchmark_results/thread_pool_and_tcp.md)).
  - A connection's pipelined commands run one batch at a time.
  - Every command crosses threads twice, which costs far more than the command itself.
- **TCP protocol limits.**
  - Request lines are limited (1 MiB by default), and a longer line closes the connection.
  - There is no TLS and no authentication: the TCP port gives anyone who can reach it full access, so it listens on 127.0.0.1 by default.
  - There is no per-client rate limit; only the connection limit, the idle timeout and the per-connection output bound.
  - A `TcpServer` cannot be restarted; a new one must be created.
  - `MiniRedisServer` (HTTP plus TCP) has no signal handling. Ctrl+C or SIGTERM ends it at once, without the TCP shutdown sequence (no `BYE`, unanswered requests lost); in Docker, `docker stop` falls back to killing it after its timeout. Only `MiniRedisTcpServer` shuts down gracefully on a signal.
  - Without an idle timeout (the default), a client that stops reading its responses keeps its connection slot until it disconnects or the server stops. Its memory stays bounded (1 MiB plus one batch of responses).
  - `MINIREDIS_TCP_MAX_CONNECTIONS` is not checked against the operating system's file-descriptor limit. Above that limit, `accept()` fails: the server backs off for 100 ms at a time, and the extra clients wait in the backlog without receiving the "server busy" error.
  - During shutdown, unsent responses get about one second.
- **TCP on Linux and macOS is unverified here.** The POSIX socket code has not been compiled in this environment; only the Windows build was tested ([networking.md](networking.md#5-how-the-server-works)).
- **The time source is called while the lock is held.** A custom time source passed to `StorageEngine` must be fast and must not call back into the same engine. The default (`steady_clock::now`) meets this.
- **Concurrency is tested, not proven.** The concurrency tests check results under many threads; ThreadSanitizer was not available, so the absence of data races is not machine-verified ([testing.md](testing.md#concurrency-tests)).
- **No authentication or authorisation.** Whoever runs the CLI has full access to its data. Anyone who can reach the HTTP server or the TCP port can read everything and run `CLEAR`, so a public deployment exposes a shared, unauthenticated database ([deployment.md](deployment.md#security-of-a-public-deployment)). CORS limits which *websites* may call the API from a browser. It is not access control.
- **Little configuration.** The CLI has no options and reads one environment variable (`MINIREDIS_MAX_MEMORY`). The HTTP server reads four (`MINIREDIS_HOST`, `PORT`, `MINIREDIS_ALLOWED_ORIGINS`, `MINIREDIS_MAX_MEMORY`), and the TCP servers read the `MINIREDIS_TCP_*` variables ([networking.md](networking.md#3-configuration)). There is no configuration file. The background expiry interval (100 ms), the TCP task queue capacity, the batch size (64 lines) and the per-connection output bound (1 MiB) are fixed.
- **Key listing is capped.** `GET /api/keys` and the Key Browser return at most 1000 entries, the first in key order. There is no paging or search.
- **Memory figure is an estimate.** The GUI's "Memory Used" and the `estimated_memory_bytes` line of `INFO` are a model of the engine's heap use, labelled as an estimate. Only the process memory figure is measured, and it covers the whole server process.
- **No logging** beyond the replies written to standard output (the servers print their settings at start-up, and an error if the TCP I/O loop fails).

### Verification
- The project was built and tested only with GCC 16.2 on Windows (MSYS2/MinGW-w64). Other compilers and platforms are expected to work but are unverified.
- ThreadSanitizer, AddressSanitizer, LeakSanitizer and Valgrind were not available in this environment ([testing.md](testing.md#instrumented-validation-and-its-limits)).
- Performance figures come from a single laptop ([performance.md](performance.md#12-measurement-limitations)).

## Future scope

These are **possible future improvements, not implemented features.** They are listed roughly from the simplest to the most involved. TTL, LRU eviction and engine thread safety, listed here before, are now implemented (Steps 3–5), as are a thread pool and a TCP server, and the removal of the service-layer mutex.

| Area | Possible work | Notes |
|---|---|---|
| More TTL commands | `PEXPIRE`, `PTTL`, `EXPIREAT`, `SET ... PX` | The engine already stores deadlines with full precision |
| Memory limit refinements | A command to change the limit at run time, other eviction policies, shrinking the bucket array after many deletions | The engine API `setMaxMemory` already exists |
| Persistence: snapshots | Save the whole store to a file and load it at startup | Needs a file format, and handling of partial writes |
| Persistence: append-only file | Log each write command and replay the log at startup | Needs fsync policy decisions and log compaction |
| Logging | Optional diagnostic logging to a file or stderr | Must not change stdout, which the E2E tests compare |
| Configuration | Command-line options or a config file (limits, file paths) | Would use the composition root in `main.cpp` |
| Scalable TCP I/O | `epoll` (Linux) or I/O completion ports (Windows) instead of `poll`; several I/O threads, each with its own connections; running trivial commands on the I/O thread | `poll` is O(open connections) per wake-up; one I/O thread is the measured throughput ceiling |
| TLS and authentication for TCP | Encrypted connections, an `AUTH` command | Needed before the TCP port is exposed beyond a trusted network |
| Finer-grained concurrency | Lock striping or a concurrent map instead of the engine's single mutex | Only worth it with measured contention. A readers–writer lock would not help much: reads also update LRU order and may remove expired keys, so they write |
| ThreadSanitizer | Run the concurrency tests under TSan on Linux (GCC or Clang) | Not available in the MinGW toolchain used here |
| Authentication and per-user databases | API keys or logins, and one database per user or session for the web GUI | Needed before any public deployment holds real data |
| Key listing | Paging, prefix search and a server-side count per page in `GET /api/keys` | The current listing stops at 1000 entries |
| Redis protocol | RESP parsing and encoding for compatibility with Redis clients | Could reuse the TCP server with a different framer and encoder, and the same service layer |
| More commands and types | e.g. key listing, `INCRBY`, lists, quoted values for `MSET` | Each needs a command-table row, processor and storage changes, plus tests |
| Use entry versions | Show versions (e.g. an `OBJECT VERSION`-style command) or build optimistic `WATCH`-style checks on them | The engine already maintains them |
| Benchmarking | CI runs, Linux measurements, comparison with Redis, ASan/LSan/TSan builds on Linux | Would improve confidence in performance and memory safety |
| API refinements | Make the `CLI` constructor take `const Parser&`, consistent with how it stores the parser | A small public API change, deliberately not made in the documentation phase |
