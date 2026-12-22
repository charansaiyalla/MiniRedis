# Limitations and future scope

This document separates **what MiniRedis does not do today** from **work that could be done later**. Nothing in the "Future scope" section is implemented.

## Current limitations

These limitations apply to the code as it is now.

### Data and durability
- **Persistence is optional and off by default.** Without `MINIREDIS_PERSISTENCE=on`, data is lost when the program exits, crashes or is killed. With it, the limits in [persistence.md](persistence.md#10-limitations) apply:
  - a snapshot copies the data first, so it briefly needs about twice the memory (no `fork()`/copy-on-write);
  - after a disk failure, writes stay refused until a restart;
  - there is no export or import format and no replication;
  - `everysec` (the default) can lose about the last second of acknowledged writes if the machine crashes.
- **Strings only.** Keys and values are strings. There are no lists, hashes or sets. `INCR` and `DECR` treat a string as a signed 64-bit decimal integer for one operation and store the result as text; there are no other numeric operations (no `INCRBY`, no floating point).
- **TTLs have one-second resolution.** `EXPIRE` and `SET ... EX` take whole seconds (1 s to 100 years); there is no `PEXPIRE`, `EXPIREAT` or millisecond TTL, although the engine stores deadlines with full clock precision. TTLs run on a monotonic clock while the program runs. Persistence converts them to absolute wall-clock times, so a change of the system clock while the server is down moves the expiries with it.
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
- **Entry versions are internal.** Every write updates a per-entry version number, but no command shows or uses it yet. With persistence, versions survive a restart; without it, they are lost on exit with the data.
- **`QUIT` and `EXIT` are the same in the CLI.** The CLI serves one session, so ending the session ends the program. The HTTP and TCP servers distinguish them from stopping (they stop for neither; over TCP, both close only that client's connection).

### Architecture and access
- **Only a RESP2 subset.** The TCP servers speak MiniRedis's own line protocol ([networking.md](networking.md)) and a RESP2 subset ([protocol.md](protocol.md)): requests must be arrays of bulk strings (no inline commands), there is no RESP3, and only MiniRedis' own commands exist, so most Redis tools are of limited use. The HTTP API is JSON ([api.md](api.md)).
- **One process, one database.** The CLI, `MiniRedisTcpServer` and `MiniRedisServer` are separate programs with separate databases. Within `MiniRedisServer`, all HTTP and TCP clients share one database. There is no replication, clustering or sharding.
- **One lock, no parallelism.** `StorageEngine` is thread-safe through a single mutex held by every public method, so operations from different threads never run at the same time, and throughput does not grow with more threads ([benchmark_results/step3_5.md](benchmark_results/step3_5.md)). The lock costs about 15–20% on single-threaded reads. `MiniRedisService` has no lock of its own: this relies on every command being exactly one engine call.
- **TCP server scaling.**
  - One I/O thread does all socket work, which caps throughput at about 50–85k requests/s on the test machine.
  - `poll`/`WSAPoll` scans every open connection on each wake-up. With about 1000 open connections, throughput for the busy ones fell about 8× ([benchmark_results/thread_pool_and_tcp.md](benchmark_results/thread_pool_and_tcp.md)).
  - A connection's pipelined commands run one batch at a time.
  - Every command crosses threads twice, which costs far more than the command itself.
- **TCP protocol limits.**
  - Request lines are limited (1 MiB by default), and a longer line closes the connection.
  - There is no TLS, and authentication is optional (off by default). Without it, the TCP port gives anyone who can reach it full access, so it listens on 127.0.0.1 by default ([security.md](security.md)).
  - There is no per-client rate limit for commands; only the connection limit, the idle timeout, the per-connection output bound and the login throttle.
  - A `TcpServer` cannot be restarted; a new one must be created.
  - Graceful shutdown on `docker stop` (SIGTERM to PID 1) uses the same tested code as Ctrl+Break, but was not run inside a container here: Docker was not running on the development machine ([reliability.md](reliability.md#3-graceful-shutdown)).
  - Without an idle timeout (the default), a client that stops reading its responses keeps its connection slot until it disconnects or the server stops. Its memory stays bounded (1 MiB plus one batch of responses).
  - `MINIREDIS_TCP_MAX_CONNECTIONS` is not checked against the operating system's file-descriptor limit. Above that limit, `accept()` fails: the server backs off for 100 ms at a time, and the extra clients wait in the backlog without receiving the "server busy" error.
  - During shutdown, unsent responses get about one second.
- **TCP on Linux and macOS is unverified here.** The POSIX socket code has not been compiled in this environment; only the Windows build was tested ([networking.md](networking.md#5-how-the-server-works)).
- **The time source is called while the lock is held.** A custom time source passed to `StorageEngine` must be fast and must not call back into the same engine. The default (`steady_clock::now`) meets this.
- **Concurrency is tested, not proven.** The concurrency tests check results under many threads; ThreadSanitizer was not available, so the absence of data races is not machine-verified ([testing.md](testing.md#concurrency-tests)).
- **Security is basic** ([security.md](security.md#12-limitations)):
  - authentication is optional and off by default;
  - there is no TLS: terminate it at a proxy;
  - all users share one database, with no per-key permissions;
  - browser sessions are kept in memory, so a restart logs everyone out;
  - behind a proxy, the rate limit and the address throttle see only the proxy's address;
  - the local CLI never authenticates. CORS limits which *websites* may call the API from a browser; it is not access control.
- **Some limits are fixed.** Configuration covers ports, workers, limits, persistence, logging and security ([configuration.md](configuration.md)). The background expiry interval (100 ms), the TCP task queue capacity, the batch size (64 lines) and the per-connection output bound (1 MiB) are still fixed in code.
- **Key listing is capped.** `GET /api/keys` and the Key Browser return at most 1000 entries, the first in key order. There is no paging or search.
- **Memory figure is an estimate.** The GUI's "Memory Used" and the `estimated_memory_bytes` line of `INFO` are a model of the engine's heap use, labelled as an estimate. Only the process memory figure is measured, and it covers the whole server process.
- **Basic logging only.** The servers log lifecycle events and errors to standard error, with a level threshold ([reliability.md](reliability.md#5-logging)). There is no log file, no rotation and no per-command access log.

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
| Copy-on-write snapshots | Snapshot without copying the whole store first (Redis uses `fork()`) | Needs a versioned or immutable data structure, since Windows has no `fork()` |
| Replication | Stream the AOF records to a replica | Needs a protocol, catch-up from a snapshot, and failover rules |
| Log files | Logging to a file with rotation | Standard-error logging with levels exists ([reliability.md](reliability.md#5-logging)) |

| Scalable TCP I/O | `epoll` (Linux) or I/O completion ports (Windows) instead of `poll`; several I/O threads, each with its own connections; running trivial commands on the I/O thread | `poll` is O(open connections) per wake-up; one I/O thread is the measured throughput ceiling |
| Built-in TLS | TLS for HTTP and RESP (OpenSSL), with certificate reloading | Authentication exists; without TLS, passwords cross the network in clear text unless a proxy encrypts them |
| Finer-grained concurrency | Lock striping or a concurrent map instead of the engine's single mutex | Only worth it with measured contention. A readers–writer lock would not help much: reads also update LRU order and may remove expired keys, so they write |
| ThreadSanitizer | Run the concurrency tests under TSan on Linux (GCC or Clang) | Not available in the MinGW toolchain used here |
| Per-user databases and key permissions | One database per user, or key-prefix permissions per role | All users currently share one database |
| Key listing | Paging, prefix search and a server-side count per page in `GET /api/keys` | The current listing stops at 1000 entries |
| Fuller Redis protocol | Inline commands, RESP3, more Redis commands | The RESP2 subset ([protocol.md](protocol.md)) covers MiniRedis' own commands only |
| More commands and types | e.g. key listing, `INCRBY`, lists, quoted values for `MSET` | Each needs a command-table row, processor and storage changes, plus tests |
| Use entry versions | Show versions (e.g. an `OBJECT VERSION`-style command) or build optimistic `WATCH`-style checks on them | The engine already maintains them |
| Benchmarking | CI runs, Linux measurements, comparison with Redis, ASan/LSan/TSan builds on Linux | Would improve confidence in performance and memory safety |
| API refinements | Make the `CLI` constructor take `const Parser&`, consistent with how it stores the parser | A small public API change, deliberately not made in the documentation phase |
