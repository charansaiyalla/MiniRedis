# Limitations and future scope

This document separates **what MiniRedis does not do today** from **work that could be done later**. Nothing in the "Future scope" section is implemented.

## Current limitations

These limitations apply to the code as it is now.

### Data and durability
- **Volatile data.** All data is held in process memory and is lost when the program exits, crashes or is killed. There is no persistence of any kind: no snapshot, no append-only log, no export or import.
- **Strings only.** Keys and values are strings. There are no lists, hashes, sets, counters or numeric operations.
- **No expiry (TTL)** and **no eviction (LRU or otherwise).** Data stays until it is deleted or cleared. There is no memory limit, so the store grows until the process runs out of memory.
- **Memory is not returned after deletion.** Freed entries stay with the process heap for reuse, and `CLEAR` keeps the hash table's bucket array. The memory footprint follows the peak size ([performance.md](performance.md#8-memory-observations)).

### Command language
- **Keys cannot contain whitespace** when typed at the prompt, because they are whitespace-delimited tokens. (`StorageEngine` itself accepts such keys.)
- **Values cannot contain line breaks**, because one line is one command. There is no quoting or escaping syntax.
- **`(nil)` is ambiguous in `GET` output.** A missing key and a key whose value is the literal text `(nil)` print the same. `EXISTS` tells them apart.
- **Eight commands only.** There is no listing or iteration over keys, no pattern matching, and no multi-key, atomic or transaction commands.

### Architecture and access
- **No networking.** MiniRedis reads standard input and writes standard output. It does not listen on a port, does not speak the Redis protocol (RESP), and cannot be used with Redis clients or `redis-cli`.
- **One client, one process.** There are no concurrent clients, replication, clustering or sharding.
- **Not thread-safe.** `StorageEngine`, `CommandProcessor` and `CLI` must be used from one thread at a time.
- **No authentication or authorisation.** Whoever runs the process has full access to its data.
- **No configuration.** There are no command-line options, configuration file or environment variables.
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
| Thread safety | Synchronised access to `StorageEngine` | Needed before any multi-client server |
| Networking | A TCP server front end that reuses Parser, CommandProcessor and StorageEngine | The layered design keeps those independent of the CLI |
| Redis protocol | RESP parsing and encoding for compatibility with Redis clients | A separate parser for the network front end |
| More commands and types | e.g. key listing, counters, lists | Each needs parser, processor and storage changes, plus tests |
| Benchmarking | CI runs, Linux measurements, comparison with Redis, ASan/LSan builds on Linux | Would improve confidence in performance and memory safety |
| API refinements | Make the `CLI` constructor take `const Parser&`, consistent with how it stores the parser | A small public API change, deliberately not made in the documentation phase |
