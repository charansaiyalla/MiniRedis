# Limitations and future scope

This document separates **what MiniRedis does not do today** from **work that could be done later**. Nothing in the "Future scope" section is implemented.

## Current limitations

These limitations apply to the code as it is now.

### Data and durability
- **Volatile data.** All data is held in process memory and is lost when the program exits, crashes or is killed. There is no persistence of any kind: no snapshot, no append-only log, no export or import.
- **Strings only.** Keys and values are strings. There are no lists, hashes or sets. `INCR` and `DECR` treat a string as a signed 64-bit decimal integer for one operation and store the result as text; there are no other numeric operations (no `INCRBY`, no floating point).
- **No expiry (TTL)** and **no eviction (LRU or otherwise).** Data stays until it is deleted or cleared. There is no memory limit, so the store grows until the process runs out of memory.
- **Memory is not returned after deletion.** Freed entries stay with the process heap for reuse, and `CLEAR` keeps the hash table's bucket array. The memory footprint follows the peak size ([performance.md](performance.md#8-memory-observations)).

### Command language
- **Keys cannot contain whitespace** when typed at the prompt, because they are whitespace-delimited tokens. (`StorageEngine` itself accepts such keys.)
- **Values cannot contain line breaks**, because one line is one command. There is no quoting or escaping syntax.
- **`(nil)` is ambiguous in `GET` output.** A missing key and a key whose value is the literal text `(nil)` print the same. `EXISTS` tells them apart.
- **18 commands only.** There is no listing or iteration over keys in the CLI, no pattern matching, and no transactions. `MSET` and `MGET` handle several keys in one command, but there is no `MULTI`/`EXEC` or `WATCH`.
- **`MSET` values are single tokens.** They cannot contain whitespace or be empty, because there is no quoting syntax. `SET` stores such values one key at a time.
- **Replies are plain text, not Redis replies.** For example, `MGET` prints numbered lines, and a value that is literally `(nil)` looks like a missing key there too.
- **Entry versions are internal.** Every write updates a per-entry version number, but no command shows or uses it yet. Versions are lost on exit with the data.
- **`QUIT` and `EXIT` are the same in the CLI.** The CLI serves one session, so ending the session ends the program. Only the HTTP server distinguishes them from stopping (it stops for neither).

### Architecture and access
- **No Redis protocol.** The native CLI reads standard input. The optional `MiniRedisServer` speaks a small JSON-over-HTTP API ([api.md](api.md)) for the web GUI. Neither speaks RESP, so Redis clients and `redis-cli` cannot be used.
- **One process, one database.** The CLI and the HTTP server are separate programs with separate databases. All HTTP clients share the server's single database. There is no replication, clustering or sharding.
- **The engine is not thread-safe.** `StorageEngine`, `CommandProcessor` and `CLI` must be used from one thread at a time. The HTTP server meets this by sending every request through `MiniRedisService`, which holds one mutex per command. That is simple and correct, but requests never run in parallel.
- **No authentication or authorisation.** Whoever runs the CLI has full access to its data. Anyone who can reach the HTTP server can read everything and run `CLEAR`, so a public deployment exposes a shared, unauthenticated database ([deployment.md](deployment.md#security-of-a-public-deployment)). CORS limits which *websites* may call the API from a browser. It is not access control.
- **Little configuration.** The CLI has no options. The HTTP server reads three environment variables (`MINIREDIS_HOST`, `PORT`, `MINIREDIS_ALLOWED_ORIGINS`). There is no configuration file.
- **Key listing is capped.** `GET /api/keys` and the Key Browser return at most 1000 entries, the first in key order. There is no paging or search.
- **Memory figure is an estimate.** The GUI's "Memory Used" and the `estimated_memory_bytes` line of `INFO` are a model of the hash table's heap use, labelled as an estimate. Only the process memory figure is measured, and it covers the whole server process.
- **No logging** beyond the replies written to standard output.

### Verification
- The project was built and tested only with GCC 16.2 on Windows (MSYS2/MinGW-w64). Other compilers and platforms are expected to work but are unverified.
- AddressSanitizer, LeakSanitizer and Valgrind were not available in this environment ([testing.md](testing.md#instrumented-validation-and-its-limits)).
- Performance figures come from a single laptop ([performance.md](performance.md#12-measurement-limitations)).

## Future scope

These are **possible future improvements, not implemented features.** They are listed roughly from the simplest to the most involved. The project goals in the README mention TTL, LRU eviction and persistence as intended next steps; everything else here is a suggestion.

| Area | Possible work | Notes |
|---|---|---|
| TTL | `EXPIRE key seconds`, `TTL key`; expired keys treated as missing | Needs a clock and lazy or periodic expiry |
| LRU eviction | A configurable memory or entry limit with least-recently-used eviction | Typically a hash map combined with a recency list |
| Persistence: snapshots | Save the whole store to a file and load it at startup | Needs a file format, and handling of partial writes |
| Persistence: append-only file | Log each write command and replay the log at startup | Needs fsync policy decisions and log compaction |
| Logging | Optional diagnostic logging to a file or stderr | Must not change stdout, which the E2E tests compare |
| Configuration | Command-line options or a config file (limits, file paths) | Would use the composition root in `main.cpp` |
| Finer-grained concurrency | Readers–writer locking or a concurrent map instead of the HTTP server's single mutex | Only worth it with measured contention |
| Authentication and per-user databases | API keys or logins, and one database per user or session for the web GUI | Needed before any public deployment holds real data |
| Key listing | Paging, prefix search and a server-side count per page in `GET /api/keys` | The current listing stops at 1000 entries |
| Redis protocol | RESP parsing and encoding over TCP for compatibility with Redis clients | A separate front end next to the HTTP API, reusing the same service layer |
| More commands and types | e.g. key listing, `INCRBY`, lists, quoted values for `MSET` | Each needs a command-table row, processor and storage changes, plus tests |
| Use entry versions | Show versions (e.g. an `OBJECT VERSION`-style command) or build optimistic `WATCH`-style checks on them | The engine already maintains them |
| Benchmarking | CI runs, Linux measurements, comparison with Redis, ASan/LSan builds on Linux | Would improve confidence in performance and memory safety |
| API refinements | Make the `CLI` constructor take `const Parser&`, consistent with how it stores the parser | A small public API change, deliberately not made in the documentation phase |
