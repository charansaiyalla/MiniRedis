# Design decisions and trade-offs

This document explains the main technical decisions visible in the code, and what each one gains and costs. Where alternatives are mentioned, they are alternatives that are reasonable in principle. Only the Phase 14 alternatives were actually measured, and those measurements are linked.

## Language and build

### C++20
- **Decision:** the project is written in standard C++20, without compiler extensions (`CMAKE_CXX_STANDARD 20`, `CMAKE_CXX_EXTENSIONS OFF`).
- **Reason:** learning modern C++ systems programming is a goal of the project. The code relies on C++20 features:
  - defaulted `operator==` on `Command` and `ParseError`;
  - `std::unordered_map::contains`;
  - `std::string::ends_with` and `std::format` (benchmark only).

  It also uses the C++17 vocabulary types `std::string_view`, `std::optional` and `std::variant`.
- **Benefits:** expressive code with value semantics and no manual memory management; widely supported by current compilers.
- **Limitations:** older compilers cannot build the project.

### CMake
- **Decision:** CMake (3.20 or newer) describes the build. The code is split into a static library and the executables that link it.
- **Reason:** CMake is the de facto standard for C++ projects. It integrates testing (CTest) and can generate build files for any platform.
- **Benefits:**
  - The application, tests and benchmark all link the same `miniredis_core` library.
  - Shared warning flags come from one INTERFACE target.
  - `compile_commands.json` is generated for tooling.
- **Limitations:** CMake has its own language to learn. Some settings, such as the C++ standard, are fixed in `CMakeLists.txt` rather than configurable.

### Ninja
- **Decision:** the documented workflow uses the Ninja generator.
- **Reason:** fast incremental builds, and simple to install on Windows (MSYS2) and Linux.
- **Benefits:** quick rebuilds; single-configuration builds with an explicit `CMAKE_BUILD_TYPE`.
- **Limitations:** an extra tool to install. Nothing in the project requires Ninja; other generators should work but have not been tested.

### Standard library first; libsodium for cryptography
- **Update (security):** authentication needs password hashing, secure random numbers and constant-time comparison. Writing these is exactly the kind of code a project should not write itself. libsodium (Argon2id) is therefore the one required third-party library. It was chosen over OpenSSL (larger, harder to use safely) and Windows CNG (PBKDF2 only, and Windows only); see [security.md](security.md#11-why-libsodium). Everything else below still holds.
- **Decision:** no other third-party libraries in the product, the tests or the benchmark.
- **Reason:** the project is about understanding what happens underneath. Fewer dependencies also mean nothing to download or keep in version sync, and nothing that could break the build.
- **Benefits:** the project builds from a fresh clone with only a compiler, CMake and Ninja. All code that runs is either the project's own code or the standard library.
- **Limitations:**
  - The tests use a minimal built-in harness instead of a framework such as GoogleTest, so there are no fixtures, parameterised tests or test filtering inside an executable.
  - The benchmark harness is hand-written instead of using Google Benchmark.

## Architecture

### Layered architecture: separate CLI, Parser, CommandProcessor and StorageEngine
- **Decision:** four modules with one responsibility each and dependencies pointing in one direction ([architecture.md](architecture.md)).
- **Reason:** I/O, syntax, command semantics and storage change for different reasons. Keeping them apart allows each to be understood, tested and replaced on its own.
- **Benefits:**
  - The StorageEngine and Parser have no project dependencies and are tested in isolation.
  - The CLI is tested entirely in memory.
  - A different front end (for example a network server) could reuse the Parser, CommandProcessor and StorageEngine unchanged.
- **Limitations:**
  - There are more types and files than a single-file program would need.
  - Some checks are duplicated on purpose: both the parser and the processor validate argument counts.

### Constructor dependency injection with a composition root
- **Decision:** `CommandProcessor` receives a `StorageEngine&`; `CLI` receives the parser, processor and streams. `main.cpp` creates and connects everything.
- **Reason:** objects should not create their own collaborators. Otherwise tests could not substitute string streams or fresh engines.
- **Benefits:** tests inject `std::istringstream`/`std::ostringstream` and their own engines. Object lifetimes are visible in one place.
- **Limitations:**
  - The injected references are non-owning, so callers must keep the referenced objects alive. The headers document this, and `main` declares objects in dependency order.
  - Concrete types are injected rather than interfaces, so substituting a different storage implementation would need a code change. That was not a goal.

## Data structures

### `std::unordered_map<std::string, Entry>` for storage
- **Decision:** the StorageEngine is built around one standard hash map from key to a private `Entry` (the value, its version number, see [Entry versions](#entry-versions), and since Steps 3–4 an optional position in the expiry index and a position in the LRU list).
- **Reason:** a key-value store needs fast lookup by key. The order of keys is never needed, since no command lists or ranges over keys.
- **Benefits:** average O(1) insert, lookup and erase, and a well-tested implementation. `insert_or_assign` and `contains` map directly onto `SET` and `EXISTS`.
- **Limitations** (measured in [performance_analysis.md](performance_analysis.md)):
  - One heap node per entry, plus one LRU list node since Step 4: about 159 bytes for short data (about 100 before Step 2, about 110 before Steps 3–5; [step3_5.md](benchmark_results/step3_5.md#memory-per-entry)).
  - Cache misses at large sizes.
  - Rehash pauses while growing.
  - Memory is not returned after deletion.
- **Alternatives:**
  - `std::map`: ordered, O(log n), more overhead per node.
  - An open-addressing hash table: fewer cache misses, but custom code or a dependency.
  - These were rejected as unnecessary for the project's goals ([bottleneck_analysis.md](bottleneck_analysis.md), candidate 10); they were not benchmarked.

### Entry versions
- **Decision:** each stored entry is a private `Entry` holding the value and a `std::uint64_t version` (plus, since Steps 3–4, TTL and LRU positions). One counter per engine stamps every successful write with the next number (the first write gets 1). Reads and failed writes do not change it, `remove` and `clear` do not reset it, so a number is never reused within an engine.
- **Reason:** later features need to know whether a key changed: optimistic checks in the style of Redis `WATCH`, change tracking, or a future persistence log. Recording it now costs little and is easy to test.
- **Benefits:** a cheap, exact answer to "has this key been written since I last looked?". The rules are covered by unit tests (`StorageEngineTest.cpp`).
- **Limitations:**
  - No command shows or uses versions yet; they are reachable only through `StorageEngine::version()`.
  - The node is 8 bytes larger (88 instead of 80 bytes), which raised the measured overhead for short entries from 102.8 to 110.8 bytes ([performance.md](performance.md#step-2-memory-re-measurement)).
  - Versions are per engine. Without persistence they are lost on exit, like the data; with it they are stored and restored ([persistence.md](persistence.md)).
- **Alternatives:** a timestamp (not unique and not monotonic across clock changes), or a per-key counter (cannot order writes to different keys).

### One command table shared by parser, processor and help
- **Decision:** `src/parser/CommandTable.cpp` lists every command once: name, `CommandType`, argument rule, usage and summary. The parser, the processor's validation, `HELP` and `COMMANDS` all read it.
- **Reason:** before Step 2 the names, argument counts and help text lived in three places that had to be kept in step by hand. With 18 commands (21 since Step 3) that would invite mistakes.
- **Benefits:** HELP and COMMANDS cannot drift from what the parser accepts. A test checks that every `CommandType` has exactly one row and that every usage line parses.
- **Limitations:** execution is still a `switch` in `CommandProcessor::execute`, so a new command needs an enum value, a row and a case. The compiler's `-Wswitch` warning (an error in the strict build) catches a missing case.

### MSET values are single tokens
- **Decision:** `MSET` splits its arguments on whitespace, so its values cannot contain spaces or be empty. `SET` keeps its rule that the rest of the line is the value.
- **Reason:** a line-based syntax without quoting cannot tell where one multi-word value ends and the next key begins. Adding quoting would change how every existing command is parsed.
- **Alternatives:** quoted strings (a larger parser change, possible future work), or the Redis protocol.

### INCR and DECR on text values
- **Decision:** values stay strings. `INCR`/`DECR` parse a strict signed 64-bit decimal (`std::from_chars`, whole string, optional `-`, no `+`, no spaces), check the addition against the limits before doing it, and store the result as text. A missing key counts as 0, as in Redis.
- **Reason:** one value type keeps the engine simple, and checking first avoids signed-overflow undefined behaviour.
- **Benefits:** a failed INCR or DECR changes nothing: not the value, not its version, not the counter.

### `std::vector<std::string>` for command arguments
- **Decision:** `Command::arguments` is a vector holding exactly the command's operands.
- **Reason:** one simple representation works for commands with 0, 1 or 2 arguments, and supports equality comparison in tests.
- **Benefits:** uniform validation (`arguments.size()`), easy to extend to commands with more operands.
- **Limitations:** one small heap allocation per parsed command. This was measured as negligible next to I/O. Replacing the vector would change the public `Command` type ([bottleneck_analysis.md](bottleneck_analysis.md), candidate 6).

### `std::optional<std::string>` for missing values
- **Decision:** `StorageEngine::get` returns `std::nullopt` for a missing key.
- **Reason:** "missing" and "present but empty" must be distinguishable. `std::optional` expresses that in the type without a sentinel value or an out-parameter.
- **Benefits:** an empty stored value (`""`) is never confused with a missing key. The returned value is an independent copy, so it cannot dangle.
- **Limitations:** returning by value copies the string. That is free for short strings (stored inline), but costs an allocation and a copy for values over 15 bytes.

### `std::variant<Command, ParseError>` for parse results
- **Decision:** `Parser::parse` returns either a command or an error, as `ParseResult`.
- **Reason:** invalid input is an expected, ordinary outcome of parsing user text, not an exceptional event.
- **Benefits:** the caller is forced to handle both cases (`std::get_if` in the CLI); there are no exceptions on the normal error path; both alternatives are simple comparable structs that are easy to test.
- **Limitations:** a little more syntax at the call site than a thrown exception would need.

### `enum class` for command types and statuses
- **Decision:** `CommandType` and `CommandStatus` are scoped enumerations.
- **Reason:** a closed set of named values, with no implicit conversion to integers and no name clashes.
- **Benefits:** the `switch` statements handle every enumerator, and the compiler warns (`-Wswitch`) if one is missed. Values outside the enumeration are still handled defensively (`Unknown command type.`).
- **Limitations:** the enumerators `ERROR` and `DELETE` clash with macros defined by `<windows.h>`. Only the benchmark includes that header, and it undefines the macros after including it.

## Engineering decisions

### RAII and no manual memory management
- **Decision:** every resource is owned by a standard container or string. Production code contains no `new`, `delete`, `malloc` or smart pointers.
- **Reason:** correctness by construction. Nothing can leak or be freed twice, including when an exception is thrown.
- **Benefits:** the lifetime rules are simple, and the code is short.
- **Limitations:** no fine control over allocation (see "custom allocators" below).

### TTL: monotonic clock, expiry index, lazy plus active removal (Step 3)
- **Decision:**
  - Deadlines are `std::chrono::steady_clock` time points. The clock is injectable (`StorageEngine(TimeSource)`), so tests control time.
  - A key is expired when `deadline <= now`. Every read checks this, so an expired key is invisible at once, whether or not it has been removed yet.
  - Expiring keys are also kept in an index ordered by deadline (`std::multimap<TimePoint, const std::string*>`); each `Entry` stores its position, so setting, changing and removing a TTL is O(log n) without searching.
  - Removal is **lazy** (a command that finds an expired key removes it), **on writes** (each write removes up to 20 expired keys from the front of the index) and **in the background** (`ExpiryWorker`, a `std::jthread` that calls `removeExpired` in bounded batches every 100 ms).
  - TTLs are whole seconds from 1 to 100 years in commands; `TTL` rounds up so a live key never shows 0. `EXPIRE key 0` and negative values are rejected rather than deleting the key.
  - `SET` and `MSET` clear a TTL, `INCR`/`DECR` keep it; `EXPIRE` and `PERSIST` do not change versions.
- **Reason:** a monotonic clock cannot jump, so wall-clock changes cannot expire keys early. The ordered index makes "find the expired keys" O(k) for k expired keys instead of a scan of the whole table, so active removal is cheap and bounded. Lazy checks alone would leave unused expired keys in memory forever; a background thread alone would let reads see stale keys.
- **Benefits:** exact expiry semantics that are easy to test with a manual clock; bounded work per operation.
- **Limitations:**
  - About 48 bytes more per expiring key (an index node) and 16 bytes more per entry (the optional index position).
  - Whole-store counts (`SIZE`, `INFO`) subtract keys that have expired but are not yet removed, by walking the front of the index: O(k) in the number of such keys.
  - Removing keys in a read means reads modify the store; the engine's members are `mutable` for this, and the lock covers it (see below).
- **Alternatives:** Redis's random sampling of keys with a TTL (cheaper memory, approximate); a timer wheel (more code). Wall-clock time (`system_clock`) was rejected because clock changes would expire keys at the wrong time.

### Memory accounting, a configurable limit and exact LRU eviction (Step 4)
- **Decision:**
  - The engine keeps a running **estimate** of its heap use, updated on every change: per entry the map node, LRU list node, expiry-index node and any heap buffer of a long key or value, plus the bucket array. The node sizes are computed from `sizeof` of the real types with libstdc++'s node layout.
  - A limit (`setMaxMemory`, set by `MINIREDIS_MAX_MEMORY`) applies to that estimate. Before a write, the engine computes what it would add; if that does not fit, it removes expired keys, then evicts least recently used keys (never the keys being written). If the write could not fit even in an otherwise empty store, it throws `MemoryLimitError` before changing anything; the processor turns that into an error reply.
  - Recency is an exact LRU list (`std::list` of key pointers, most recent first); a use moves a key to the front with `splice`, O(1). Successful GET, MGET, SET, MSET, INCR and DECR count as uses; EXISTS, TTL, EXPIRE, PERSIST and failed commands do not.
  - MSET plans the whole batch first (distinct keys, last value wins), so it is all-or-nothing under the limit.
  - Inserting new keys can make the hash table rehash and grow its bucket array, which also counts. Under a limit, the engine therefore grows the table *before* checking (with `reserve`, doubling like the table's own growth), so the check sees the final bucket array and a successful write never leaves usage above the limit. Without a limit, the table grows on its own as before. This was found by the final independent review and is covered by a regression test.
  - `verifyIntegrity()` recomputes every total and cross-checks the map, index and list; tests call it after random workloads.
- **Reason:** a portable, deterministic figure that tests can assert exactly and that does not depend on the allocator or the OS. Exact LRU is simple with a list and matches the specification directly.
- **Benefits:** reproducible eviction behaviour; a refused write never leaves a half-done change.
- **Limitations:** the figure is a model, not a measurement, and is specific to libstdc++ (debug-mode containers are larger); the bucket array counts and never shrinks; LRU bookkeeping costs a second allocation per key and makes every read a write to the list ([step3_5.md](benchmark_results/step3_5.md)).
- **Alternatives:** measuring process memory (non-deterministic, includes everything else); a key-count limit (ignores value sizes); Redis-style approximate LRU by sampling (less memory, harder to test exactly).

### Thread safety: one mutex per engine (Step 5)
- **Decision:** `StorageEngine` owns one `std::mutex`. Every public method takes it with `std::lock_guard` for its whole duration; private helpers assume it is held and never lock. Copy and move lock the source; assignment builds a copy first and then swaps under its own lock, so two engine locks are never held at once.
- **Reason:** every operation, even a read, may change shared state (LRU order, expired-key removal, counters), so a readers–writer lock would rarely allow parallel readers. One lock makes every operation, including compound ones (INCR, MSET, MGET via `getMany`, eviction, `stats`), atomic by construction, and it is easy to review: there is one lock, no lock ordering, and no lock held while calling user code other than the time source.
- **Benefits:** correctness is simple to argue and to test; the expiry thread and HTTP request threads can share one engine safely.
- **Limitations:** no parallelism: threads take turns, and throughput with 2–8 threads is below one thread (about 20–35% lower for SET on different keys, about half for INCR on one key). Uncontended locking costs about 15–20% on single-threaded GET and INCR ([step3_5.md](benchmark_results/step3_5.md)). The time source runs under the lock, so it must be fast and must not call the engine. The `CLI` is single-threaded by nature. When the TCP server was added, `Parser` and `CommandProcessor` were reviewed and documented as safe to call from several threads (no state besides the engine reference). The service's own mutex was then removed; see the next section.
- **Alternatives:** lock striping over several maps (breaks the single global LRU order and whole-store operations); a concurrent hash map (a dependency); a readers–writer lock (see Reason). Rejected until contention is measured to matter.

### A thread pool with a bounded queue
- **Decision:** a fixed number of workers (default: hardware threads, clamped to 1–64, or 4 if unknown) take tasks from one FIFO queue with a fixed capacity (default 1024). `submit` blocks while the queue is full; `trySubmit` returns at once. `shutdown` drains the queue, then joins. Threads are never detached.
- **Reason:** a bounded queue turns overload into backpressure instead of unbounded memory growth. Draining on shutdown means an accepted task always runs, so a caller holding a future is never left waiting forever. One queue with one mutex and two condition variables is easy to reason about and to test.
- **Benefits:** results and exceptions travel through `std::future`; a burst of submissions cannot exhaust memory; shutdown is deterministic.
- **Limitations:** about 0.7 µs per task (allocation, lock, notification), so tiny tasks are faster without the pool. One shared queue lock limits scaling for very short tasks ([thread_pool_and_tcp.md](benchmark_results/thread_pool_and_tcp.md)). A blocking `submit` from inside a task can deadlock when the queue is full, so the TCP server never blocks: it checks for room first.
- **Alternatives:** an unbounded queue (never blocks, but no memory bound); work stealing with per-worker queues (better for tiny tasks, much more complex); `std::async` (no control over thread count).

### TCP: one I/O thread plus the worker pool
- **Decision:** one thread owns every socket, non-blocking, and waits with `poll`/`WSAPoll`. It passes complete request lines, up to 64 per task and at most one task per connection at a time, to the thread pool. Workers return encoded responses through a mutex-protected list and wake the I/O thread through a loopback socket pair.
- **Reason:** a thread per connection would let idle clients exhaust threads and would need a lock on each connection. With one I/O thread, connection state has a single owner and needs no lock. Idle clients cost no thread. One task in flight per connection keeps responses in request order without sequence numbers.
- **Benefits:**
  - `maxConnections` is independent of the worker count.
  - Ordering and pipelining are correct by construction.
  - Backpressure is built in. While a client has 1 MiB of unread responses, the server stops reading from it and starts no new batch of its commands (memory per client: 1 MiB plus one batch). When the worker queue is full, lines wait in the connection's buffer.
- **Limitations:**
  - The single I/O thread caps throughput (about 50–85k requests/s on the test machine).
  - Every request crosses threads twice.
  - `poll` is O(connections) per wake-up, which hurts with about a thousand connections (measured).
  - Commands of one connection never run in parallel.
- **Alternatives:** a thread per connection (simple, but no bound on threads); several I/O threads, each with its own set of connections (higher ceiling, more code); `epoll` (Linux) or IOCP (Windows), which scale with active connections rather than open ones but are platform-specific; running commands on the I/O thread itself (faster for MiniRedis's sub-microsecond commands, but the specification asks for a worker pool, and one slow command would stall every client).

### An own line protocol, not RESP
- **Decision:** a request is one CLI command line. A response is `<STATUS> <length>\r\n<payload>\r\n`, with STATUS `OK`, `ERR` or `BYE`.
- **Reason:** a request can be typed by hand, and the payload is exactly the CLI's output, so every command and error message is reused unchanged. The length prefix makes multi-line payloads (`INFO`, `MGET`) unambiguous. `BYE` lets the client tell a deliberate end of session from a failure.
- **Limitations:** Redis clients and `redis-cli` cannot connect. Values cannot contain line breaks, the same as in the CLI. Lines are limited to 1 MiB by default.
- **Alternatives:** RESP (Redis compatibility, but a different request format and typed replies: a larger change, out of scope); newline-terminated responses (ambiguous for multi-line payloads).

### No lock in the service
- **Decision:** `MiniRedisService` no longer has a mutex.
- **Reason:** each command is parsed by the stateless Parser and executed as exactly one call into the thread-safe `StorageEngine`, so a second lock only serialised parsing and added contention. HTTP and TCP threads now share the service freely.
- **Verification:** a test runs 8 threads doing `INCR` on one key, `MSET`/`MGET` of a pair (checking that no read sees half a write) and parse errors at the same time. There are no lost updates and no torn reads. The existing service concurrency test still passes.
- **Limitation:** this relies on every command being a single engine call. A future command made of several engine calls would need its own engine method (as `MSET`/`MGET` have) or a lock.

### Errors returned as results
- **Decision:**
  - Parsing errors are `ParseError` values.
  - Execution errors are `CommandResult`s with status `ERROR`.
  - Exceptions are used by `StorageEngine` for a programming error (an empty key, an invalid TTL), which the processor prevents by validating input first, and for a write that cannot fit under the memory limit (`MemoryLimitError`), which the processor catches and turns into an error reply.
- **Reason:** bad user input is expected and frequent. Results make every error path explicit and keep the read–eval–print loop free of `try`/`catch`.
- **Benefits:** after any error the session simply continues, and every error message is tested.
- **Limitations:** an unexpected exception, such as running out of memory, is not caught and ends the program.

### No custom memory allocators
- **Decision:** the standard allocator is used everywhere.
- **Reason:** the Phase 14 measurements showed that, for the real program, console I/O costs far more than allocation. The allocations that were wasteful (duplicate copies) were removed directly instead.
- **Benefits:** simpler code, and no allocator bugs.
- **Limitations:**
  - Two heap allocations per stored entry (map node and LRU list node), a third for a key with a TTL, plus one per long key or value.
  - Memory freed by deletions stays in the C runtime heap.
  - A pool or arena allocator could reduce both, but this was not implemented or measured.

### Optional persistence: append-only file plus snapshots
- **Decision:** data lives in memory. When `MINIREDIS_PERSISTENCE=on`, the following also apply:
  - every write is recorded in an append-only file (AOF), as one checksummed record per write operation;
  - snapshots, written to a temporary file and atomically renamed, compact that log;
  - recovery loads the snapshot and replays the log.

  Persistence is off by default. The full design is in [persistence.md](persistence.md).
- **Reasons:**
  - **Both mechanisms are needed.** A snapshot alone loses everything since the last one. A log alone grows without bound and is slow to replay.
  - **Records come from the engine, not the command text.** The engine's journal hook records each operation's *effect* under its lock. AOF order is then exactly the order of effect. `INCR` stores a value, `MSET` stays atomic, and evictions are replayed.
  - **The CRC on every record** separates a write torn by a crash (only ever at the very end, which is safe to cut off) from real corruption (refused, never silently dropped).
  - **Expiry times are stored as wall-clock times**, so TTLs survive a restart.
  - **The write gate** in the processor makes it impossible to report a failed disk write as success.
- **Benefits:**
  - a choice between `always` (nothing acknowledged is ever lost), `everysec` and `no`;
  - recovery covers every crash point, and every crash point is tested;
  - a write costs about 2 µs with `everysec` ([benchmark_results/persistence.md](benchmark_results/persistence.md)).
- **Limitations:**
  - A snapshot copies the data under the lock, which briefly needs double the memory and blocks writes for the copy.
  - After a disk failure, writes are refused until a restart.
- **Alternatives:**
  - Text AOF of the commands, as Redis does: simple, but the replay must re-run the logic, and `INCR` or eviction would need care.
  - `fork()` snapshots: not available on Windows.
  - An embedded database such as SQLite: a dependency, and much less to learn from.

### Console I/O configuration
- **Decision:** `main` disables C stdio synchronisation and unties `std::cin` from `std::cout`, but the CLI keeps flushing the prompt before every read.
- **Reason:** measured: piped command throughput rose by 26–31% with byte-identical output ([comparison.md](benchmark_results/comparison.md#5-console-io-option-b)). Also removing the per-prompt flush would have been faster still (about 6× in a scratch experiment), but it would change interactive behaviour that the tests verify. That option was considered and rejected ([bottleneck_analysis.md](bottleneck_analysis.md), candidate 1).
- **Benefits:** faster scripted use, and no change for interactive use.
- **Limitations:** code added later must not mix C stdio (`printf`, `puts`) with the C++ streams.

## Distribution

### Cluster bus: the existing TCP server and RESP framing, with an HMAC handshake
- **Decision:** nodes talk over a separate port served by another instance of the project's `TcpServer`, with RESP arrays as frames and messages of the form `MRCLUSTER 1 TYPE fields…`. Every connection starts with a mutual HMAC-SHA-256 challenge-response over a shared secret ([security.md](security.md#cluster-bus)).
- **Reasons:** the TCP server, RESP codec and client library are already tested for limits, malformed input, slow peers and shutdown; reusing them avoids a second network stack. A version number in every message lets a future format be refused cleanly. The handshake proves both sides know the secret without sending it, and libsodium was already a dependency.
- **Limitations:** no encryption after the handshake (use a private network); RESP framing is less compact than a binary protocol.
- **Alternatives:** gossip over UDP (as Redis Cluster does): less traffic in large clusters, but a second transport; TLS with client certificates: much stronger, but a large dependency (OpenSSL) and certificate management.

### Failure detection by suspicion, fencing instead of consensus
- **Decision:** each node pings every other node; silence longer than half the failure timeout makes a member Unhealthy, longer than the timeout Unreachable. These states are each node's own opinion. Failover is manual (`CLUSTER PROMOTE`, which refuses a replica that is behind a known copy unless `ACCEPT-DATA-LOSS` is given), protected by epochs and fencing: a restarted primary that knows other nodes, and a primary that cannot reach a majority, refuse writes until the situation is clear.
- **Reasons:** a correct automatic failover needs consensus (Raft or Paxos) for who is primary; anything weaker can produce two primaries that both accept writes. Implementing consensus correctly is a project of its own. Manual failover with explicit fencing keeps the dangerous decision with an operator and is honest about its guarantees ([replication.md](replication.md#consistency-guarantees)).
- **Limitations:** no automatic recovery from a primary failure. Without voters (next decision), a short window in which a cut-off primary still accepts writes before it fences itself.
- **Alternatives:** Raft (future scope); an external coordinator (etcd, ZooKeeper): a heavy dependency for a learning project.

### Promotion ownership: majority votes per epoch and write leases
- **Decision:** a static list of voters (`MINIREDIS_CLUSTER_VOTERS`, the same on every node, checked by a fingerprint) decides who owns each epoch of a replication group. A voter persists a promise before answering and promises an epoch to one node only; a candidate needs a majority. A request names the epoch its candidate last saw, and a voter that promised a newer one to another node refuses it, so promotions started from the same view cannot both win. A primary writes only while a majority confirmed its **write lease** within the last lease period; voters hold a lease 1.5 times as long and refuse to vote for anyone else meanwhile (`FORCE` waits it out instead). Every write is checked against the lease before and after it runs. Without voters, `CLUSTER PROMOTE` requires `UNCOORDINATED`.
- **Reasons:** the two-primaries problem is about *ownership*, not about replicating the data; a single-decree vote per epoch (the core of Paxos' first phase) plus a lease is the smallest mechanism that makes ownership exclusive without depending on any node's local view, and it fits in two bus messages and one small file. A replaced primary that never hears of its successor still stops, because its lease cannot be renewed. Requiring an explicit `UNCOORDINATED` keeps the unsafe mode visible instead of silent.
- **Limitations:** correctness needs similar clock *rates* and durable voter directories; reads are not leased; a stall longer than a lease turns an applied write into a reported failure; a lost majority of voters stops all writes; changing voters needs a restart of every node; leader election stays manual.
- **Alternatives:** full Raft (a replicated log, terms and elections: far larger, and the data path would need rewriting); an external lock service with fencing tokens (etcd, ZooKeeper: an extra system to run); storage-side fencing tokens (clients would have to pass them); no coordination and an operator's promise (the previous behaviour, now opt-in as `UNCOORDINATED`).

### Replication from the engine's mutation stream
- **Decision:** the primary records the engine's mutations (the same groups the AOF records) in an in-memory, byte-bounded log identified by a replication id and offset. Replicas long-poll for records, which doubles as the acknowledgement. When the replica's position is not in the log, it gets a full sync: a snapshot transferred in chunks, verified, then swapped in at once (`StorageEngine::replaceAll`).
- **Reasons:** mutations are deterministic (an `INCR` result, an eviction) where re-running commands is not, and the AOF already proved the format. A pull protocol needs no per-replica threads on the primary and gives backpressure for free. A new replication id after a crash makes a replica that might have diverged resynchronise instead of silently mixing histories.
- **Limitations:** asynchronous by default; `min_replicas` waits for acknowledgements but cannot undo a write that timed out; a full sync holds the snapshot in memory on both sides.

### Sharding: 16384 hash slots, server-side forwarding, a versioned map
- **Decision:** keys map to 16384 slots by CRC16 (with `{hash tags}`), like Redis Cluster. Any node accepts any command and forwards it to the slot's owner with its map version; an owner with a newer map answers `STALEMAP`, and the forwarder updates its map and retries once (only when the first attempt cannot have run). Multi-key commands must stay on one owner (`CROSSSLOT`).
- **Reasons:** slots make migration a matter of moving ranges instead of rehashing everything. Forwarding keeps every existing client working unchanged (the line protocol, RESP, the HTTP API and the GUI) without teaching them redirects. The map version, with a hash to detect two different maps of the same version, makes stale or conflicting routing visible instead of silent.
- **Limitations:** an extra network hop for keys owned elsewhere (measured: [benchmark_results/cluster.md](benchmark_results/cluster.md)); no cross-shard atomicity.
- **Alternatives:** consistent hashing (harder to move precise ranges); client redirects with `MOVED` (fewer hops, but needs cluster-aware clients).

### Slot migration: copy, verify, commit, then clean
- **Decision:** a migration pauses writes to the moving slots (`TRYAGAIN`; reads continue), copies the keys in batches, has the target verify the count and checksum, then publishes a new map version, and only then deletes the source's copy. Each phase is saved, so a crash of either node resumes or aborts it; an abort is retried until the target has discarded its partial copy.
- **Reasons:** the source keeps every key until the target is proven to have it, so no crash can lose data, and an aborted copy cannot leave orphaned keys on the target.
- **Limitations:** writes to the moving slots wait for the migration; one migration at a time per node.
