# Testing

MiniRedis has **522 automated C++ tests** in **34 CTest entries**. Building with `-DMINIREDIS_BUILD_SERVER=ON` adds the `HttpApi` and `HttpSecurity` entries (and one more test each to `Lifecycle` and `Persistence`), for **561** tests in **36** entries. The web GUI has **58** more TypeScript tests. All C++ tests pass in the five configurations listed under [Build configurations and warnings](#build-configurations-and-warnings), each built from an empty directory, with zero compiler warnings. No external test framework is used.

| Kind | CTest entries | Tests | Purpose |
|---|---|---:|---|
| Unit tests | `StorageEngine`, `Parser`, `CommandProcessor`, `CLI` | 221 | Correctness of each module in isolation |
| Service tests | `Service` | 15 | The servers' engine front end (including concurrent use without a lock) and its configuration, with no network |
| Concurrency tests | `Concurrency` | 16 | The thread-safe `StorageEngine` and the expiry worker under many threads (Step 5) |
| Thread pool tests | `ThreadPool` | 19 | `ThreadPool`: results, exceptions, concurrency, shutdown, backpressure |
| Line protocol tests | `LineProtocol` | 20 | Request framing, response encoding and decoding, connection limiter, TCP configuration; no sockets |
| TCP server tests | `TcpServer` | 38 | The real TCP server and client over loopback sockets |
| RESP codec tests | `RespProtocol` | 23 | RESP encoders and decoders, fragmentation, limits, malformed input; no sockets |
| RESP server tests | `RespServer` | 22 | The RESP server and the client library over loopback sockets |
| Logger tests | `Logger` | 12 | Record format (with thread), levels including FATAL, concurrency, sanitising, redaction of secrets, file rotation, fallback when the file cannot be written |
| Configuration tests | `Config` | 14 | File syntax and errors with line numbers, precedence, command-line errors, validation with the origin of each bad value, port conflicts, directory checks, `--print-config`, runtime reload ([configuration.md](configuration.md)) |
| Lifecycle tests | `Lifecycle` | 16 (17 in the server build) | Signals, health, restart, fault injection, graceful shutdown of the real executables ([reliability.md](reliability.md#8-tests)) |
| Persistence tests | `Persistence` | 25 (26 in the server build) | The CRC-32 against the published test vectors, binary and 1 MiB inputs (whole and in pieces) and a bytewise reference at every alignment, AOF and snapshot formats, every recovery case, the write gate, injected disk-full failures, snapshots under concurrent writes, kill-and-restart of the real executables ([persistence.md](persistence.md#9-tests-and-measurements)) |
| Security tests | `Security` | 20 | Command classification (default deny), the role matrix, Argon2id hashing, tokens, the users file (hashes only, atomic saves, malformed lines, last-admin rules), the login throttle, session expiry and revocation, the first administrator, uniform login errors, the TCP guard, RESP and line-protocol logins over real connections, and passwords never logged ([security.md](security.md)) |
| Metrics tests | `Metrics` | 7 | Counters, gauges and histograms (buckets, quantiles, min/max), concurrent updates from many threads, registry naming rules and removal, the Prometheus text format, switching metrics off, and command, byte and connection metrics from a real RESP server ([metrics.md](metrics.md)) |
| Stress tests | `Stress` | 9 | Correctness under large and long workloads |
| Cluster unit tests | `ClusterUnit` | 18 | Node ids and states, configuration, bus messages and handshake, hash slots, shard map, membership, replication log, node store, promotion votes and write leases ([Cluster tests](#cluster-tests)) |
| Cluster process tests | `ClusterProcess` | 13 | Real multi-process clusters: membership, replication and failover, refusal to promote a lagging replica, simultaneous promotions, a stale primary, voters in a minority partition, restarted, or with lost or damaged state, an interrupted promotion, a restarted old primary (lease and fence), the acknowledgement policy, sharding, crashes during migration, a halt at each point of a migration's commit, malformed bus messages and shard map conflicts ([Cluster tests](#cluster-tests)) |
| End-to-end tests | `E2E.a_basic_operations` … `E2E.n_memory_limit` | 14 | The real `MiniRedis` executable, run with scripted input |
| **Total (default build)** | **34** | **522** | |
| HTTP API tests (server option) | `HttpApi` | 21 | The real HTTP server on a loopback port, including paged key listing, `/api/info` and the metrics endpoints |
| HTTP security tests (server option) | `HttpSecurity` | 16 | Everything except health needs a login; metrics need a login or the bearer token; configuration in `/api/info` only for administrators; cookie attributes; identical answers for wrong passwords and unknown users; CSRF tokens; roles; user management; logout; writes from foreign origins; hardening headers; login throttling; the rate limit and `Secure` cookies; `/api/cluster` needs a login, and the administrative `CLUSTER` subcommands need the admin role |
| **Total (server build)** | **36** | **561** | |
| Web GUI unit tests | `npm test` in `web/` (not CTest) | 58 | API client (sessions, CSRF, 401 handling, paging, metrics, info and cluster parsing, promotion coordination), autocomplete and roles, history, filters, rates and window percentiles, axis rounding, formatting |

Performance benchmarks are **not** tests. They live in separate executables that are not registered with CTest, and no test makes timing assertions (see [performance.md](performance.md)). The few time limits in the TCP tests are generous safety bounds (for example, "served within 5 s") that keep a broken server from hanging the run.

## Testing strategy

- **Test each layer on its own.**
  - The StorageEngine and Parser tests need nothing else.
  - The CommandProcessor tests use a real `StorageEngine`; it is small, deterministic and has no I/O, so it needs no mock.
  - The CLI tests inject `std::istringstream`/`std::ostringstream`, so the whole read–parse–execute–print loop runs in memory.
- **Then test the real program.** The E2E tests run the built executable as a separate process with redirected stdin. They compare its complete stdout, exact exit code and empty stderr with expected transcripts. This also covers `main.cpp` and the standard-stream configuration.
- **Cover edge cases deliberately:**
  - empty values, case sensitivity and whitespace rules;
  - CRLF input, EOF, already-failed streams and embedded NUL bytes;
  - very long keys and values, wrong argument counts, and enumeration values outside the enum.
- **Check behaviour against a reference model.** Randomised operation sequences are run against both the `StorageEngine` and a separate `std::map`, and the results are compared.
- **Control time instead of waiting for it.** `StorageEngine` takes an optional time source. TTL tests pass a manual clock and move it forward, so expiry is tested exactly (including the boundary instant) without `sleep`.
- **Check internal consistency.** `StorageEngine::verifyIntegrity()` recomputes the memory totals, expiry index and LRU list from scratch and compares them with the running values; memory and concurrency tests call it after random workloads.
- **Assert exact strings.** Output strings are user-visible behaviour, so the tests compare them exactly.

## Test framework

Each test file is a standalone program with a minimal built-in harness:
- `CHECK(condition)` and `CHECK_THROWS_AS(expression, exception)` macros record failures with file and line.
- `main` runs a table of named test functions and prints `[PASS] name` or `[FAIL] name` for each.
- A summary line `N/M tests passed` follows, and the program exits non-zero if anything failed.
- An unexpected exception counts as a failure of that test, and the run continues.

CTest only looks at the exit code. Each CTest entry has a 60-second timeout, so a test that hangs (for example a deadlock in the concurrency tests) fails instead of blocking the run.

## Unit tests

| File | CTest entry / executable | Tests | What is covered |
|---|---|---:|---|
| `tests/storage/StorageEngineTest.cpp` | `StorageEngine` / `storage_engine_tests` | 83 | set/get/remove/exists/size/clear; overwrite; missing keys; empty values; empty-key rejection (`std::invalid_argument`, state unchanged); case sensitivity; spaces, special characters and embedded NUL in keys and values; very long data; independent instances; `get` returns an independent copy; randomised comparison with a reference model; `entries()` (empty store, every pair once, independent copies, after delete and clear); `memoryEstimate()` follows the stored data; **Step 2:** entry versions (first write, every write, reads unchanged, never reused, failed writes use none, independent stores); `incrementBy` (increment, decrement, missing key, accepted and rejected integer formats, 64-bit overflow and underflow, empty key, model comparison); `setMany` (insert and update, last duplicate wins, a bad key rejects the whole batch, empty and large batches); **Step 3:** `set` with a TTL, `expire`, `ttl`, `persist` with a manual clock; expiry exactly at the deadline; expired keys invisible to every read and to size/entries/stats; lazy removal counted once; `removeExpired` batches; which writes keep or clear a TTL; versions unchanged by EXPIRE/PERSIST; invalid TTLs (zero, negative, above 100 years) change nothing; **Step 4:** memory totals after every kind of write; LRU order (reads and writes refresh, EXISTS/TTL do not); eviction of the least recently used keys; expired keys reclaimed before live keys are evicted; a write larger than the limit refused with nothing changed; MSET all-or-nothing under the limit; lowering the limit evicts at once; counters; random operations under a 6,000-byte limit with `verifyIntegrity`; no successful write leaves usage above the limit, even when it grows the bucket array (limits from 40 to 4,000 bytes); `MINIREDIS_MAX_MEMORY` parsing (units, zero, invalid text); glob patterns (`*`, `?`, escapes); `scan` pages (cursor, filter, limit, value cut on a UTF-8 boundary, TTL, LRU order untouched) |
| `tests/parser/ParserTest.cpp` | `Parser` / `parser_tests` | 53 | Every command; argument-count errors and their exact messages; unknown commands; case-insensitive names; case-sensitive arguments; leading, multiple and trailing whitespace; tabs and other whitespace; verbatim `SET` values, including empty ones; `\r` when called directly; NUL bytes; very long input; keys named like commands; malformed input never throws; **Step 2:** every new command with valid and invalid argument counts and exact messages; MGET order and duplicates; MSET pairs, odd counts and values with spaces; whitespace and case for new names; the SET rule unchanged; keys named like new commands; near-miss names (`PONG`, `INCRBY`, `FLUSHALL`, `COMMAND`); 10,000-key MGET and MSET; command-table consistency (every enumerator has one row, unique names, usage lines parse); **Step 3:** EXPIRE/TTL/PERSIST argument rules; `SET key value EX seconds` (case-insensitive `EX`, a value containing `EX` elsewhere stored verbatim, `SET k EX 10` rejected) |
| `tests/processor/CommandProcessorTest.cpp` | `CommandProcessor` / `command_processor_tests` | 58 | Each command's result status and exact message; `(nil)`; empty values; HELP text; EXIT status; invalid argument counts for every command; empty keys rejected without exceptions; invalid enum value; argument count checked before the key; storage shared through the injected engine; **Step 2:** PING; INCR/DECR (update, missing keys, invalid values leave value and version unchanged, 64-bit limits, argument checks); MGET numbered lines, order, empty versus missing, 5,000 keys; MSET (versions, last duplicate wins, invalid input writes nothing); DBSIZE; FLUSHDB; exact INFO output; COMMANDS; HELP lists every table row; QUIT status and message; the full Parser → Processor path; **Steps 3–4:** SET EX, EXPIRE, TTL (-1/-2), PERSIST replies and invalid TTL messages; unknown SET options; writes over the memory limit refused with the exact message; INFO with a limit and counters; MGET refreshes recency in order |
| `tests/cli/CLITest.cpp` | `CLI` / `cli_tests` | 23 | Banner and prompt; command sequences; error display; blank lines; EXIT stops reading further input; EOF; CRLF input and CRLF edge cases; **prompt flushed before every read** (via a stream buffer that records flushes); an already-failed input stream; only the injected streams are used; HELP printed verbatim; recovery after repeated errors; **Step 2:** HELP shows every command; QUIT stops reading further input; a session using every new command |

## Server and web GUI tests

| File | CTest entry / executable | Tests | What is covered |
|---|---|---:|---|
| `tests/server/ServiceTest.cpp` | `Service` / `service_tests` | 15 | Every command through `MiniRedisService`; 8 threads running INCR on one key, MSET/MGET of a pair and parse errors at once, without a service lock: no lost update, no half-seen MSET; parse errors carry the parser's exact messages; EXIT leaves the service and data intact; empty and spaced values; sorted, limited key listing; statistics; 8 writer threads and 2 reader threads at once with nothing lost; environment configuration (defaults, parsing, invalid `PORT`/host rejected); **Step 2:** QUIT leaves the service intact; the new commands through the service; **Steps 3–4:** TTL commands and a memory limit through the service and its statistics; `MINIREDIS_MAX_MEMORY` configuration |
| `tests/server/HttpApiTest.cpp` | `HttpApi` / `http_api_tests` (only with `MINIREDIS_BUILD_SERVER=ON`) | 21 | Starts the real `HttpServer` on a free loopback port and uses an HTTP client. Covers health; SET/GET; DELETE/EXISTS; SIZE/CLEAR; HELP/EXIT, with the server still running after EXIT; the engine's exact error messages; malformed JSON, missing or non-string `command`, line breaks, an oversized body (413), unknown route (404) and wrong method (405 with `Allow`); empty keys and values; 32 KiB and Unicode values; key enumeration, including truncation; statistics; state shared between clients; 8 threads × 50 requests in parallel; CORS headers, allowed and refused preflight; **Step 2:** QUIT answered with `"status":"exit"` while the server keeps running; the new commands and an MSET error over HTTP; **Step 3–4:** TTL commands over HTTP and the new `/api/stats` fields; `/metrics` and `/api/metrics`; `/api/keys` pages (26 keys in pages of 5, filters, value limits, bad parameters); `/api/info`; `GET /api/cluster` with clustering off and with an in-process one-node cluster (SETUP, routing and KEYSLOT through `/api/command`) |
| `web/src/api/client.test.ts` | `npm test` | 24 | The frontend API client, using a fake `fetch`: request format, engine errors returned as results, empty output, EXIT, server-rejected requests, wrong or non-JSON responses, unreachable server, timeout, key listing and statistics parsing, including the memory-limit and TTL counters and rejection of invalid ones |
| `web/src/lib/format.test.ts` | `npm test` | 8 | Byte, count, percentage, microsecond, rate, duration and TTL formatting |
| `web/src/api/cluster.test.ts` | `npm test` | 4 | `GET /api/cluster` parsing: clustering off, a full status, rejection of malformed answers, slot shares per owner |
| `web/src/lib/commands.test.ts` | `npm test` | 8 | Autocomplete, role checks per command, usage hints, console history, filter text to glob, the stored refresh interval |
| `web/src/lib/metrics.test.ts` | `npm test` | 6 | Reading metric series, rates between readings (a counter reset gives no rate), percentiles from bucket differences, capped at the observed maximum |
| `web/src/lib/chart.test.ts` | `npm test` | 1 | Axis rounding to 1, 2 or 5 × 10ⁿ |
| `web/src/lib/consoleEntries.test.ts` | `npm test` | 2 | Which commands count as writes (SET, MSET, INCR, DECR, DELETE, CLEAR, FLUSHDB, EXPIRE, PERSIST), so the dashboard reloads after them |

## Concurrency tests

`tests/concurrency/ConcurrencyTest.cpp` (`Concurrency` / `concurrency_tests`, 16 tests) shares one `StorageEngine` between many threads. Threads start together on a `std::latch`, exceptions inside threads are caught and reported, and each test runs 5 rounds. Covered:

- writers on different keys and on the same key;
- 100 threads × 1,000 INCR: the final value is 100,000 and the returned values are exactly 1…100,000, so no update was lost or duplicated;
- INCR and DECR together; GET during SET never sees a torn value;
- DELETE/EXISTS, using INCR's result of 1 as an exact count of creations;
- MSET seen whole by `getMany` (atomic MGET) and `entries` snapshots;
- EXPIRE/GET and PERSIST/TTL races with a shared atomic clock;
- active cleanup and the `ExpiryWorker` running alongside operations; worker option validation;
- LRU eviction under a 64 KiB limit; CLEAR and limit changes during operations;
- copying the engine while other threads write.

After each test, `verifyIntegrity()` checks the memory totals, expiry index and LRU list.

These tests check **results** (no lost, torn or duplicated writes, no crash or deadlock), not the absence of data races. **ThreadSanitizer** is not available in the Windows toolchain (no `libtsan`, no Clang); it was run on Linux instead, where every test passed with no race reported ([Linux and Docker](#linux-and-docker)). As a check that the tests can catch missing locking, the lock was removed temporarily from `incrementBy` and then from `setMany`: the tests reported lost updates and torn batches (followed by a crash or hang) each time, and passed again once the lock was restored.

The GUI itself was checked by hand in a browser against the real server; the scenarios are listed in [web_gui.md](web_gui.md#verification-performed).

## Thread pool and networking tests

The design under test is described in [networking.md](networking.md).

**`tests/concurrency/ThreadPoolTest.cpp`** (`ThreadPool` / `thread_pool_tests`, 19 tests). Concurrency is proven with synchronisation, not with sleeps. For example, a task waiting on a `std::latch` can only finish if the other tasks counting it down run at the same time. Every wait has a 10-second deadline, so a broken pool fails instead of hanging. Covered:
- construction and validation (zero workers, zero capacity); an explicit worker count (distinct thread ids); the default worker count;
- many tasks; results; `void` tasks; arguments, including move-only types, `std::ref` and function pointers;
- exceptions reaching `future::get()` while the worker survives;
- 8 threads × 500 concurrent submissions, each task run exactly once;
- 4 workers proven to run tasks concurrently (peak of exactly 4);
- shutdown with an empty queue and with queued tasks (all run); submission after shutdown (`ThreadPoolStopped`);
- repeated and concurrent shutdown; shutdown racing with submissions (every accepted task runs, every other is rejected);
- the bounded queue: `submit` blocks and `trySubmit` refuses when full, and both resume when space frees;
- workers joined on destruction (a thread-local probe confirms every worker thread has exited);
- `shutdown()` from inside a task is refused with `std::logic_error`, and the pool still accepts and runs tasks afterwards;
- `shutdown()` from 400 short-lived threads started after the workers finished is never refused. On Linux a new thread can get a finished worker's id at once; an earlier version of the check compared stored worker ids, and this test (run on Linux) failed against it, while a stray `logic_error` ended the whole process in the concurrent shutdown test.

**`tests/net/LineProtocolTest.cpp`** (`LineProtocol` / `line_protocol_tests`, 20 tests), with no sockets:
- the response encoder;
- the framer: LF and CRLF; only one CR stripped; byte-by-byte input; a CRLF split across reads; blank lines; a partial tail; a line exactly at the limit (with and without CR); an oversized unterminated tail and an oversized complete line, with earlier lines kept; growth across reads; the buffer staying small over 100,000 lines;
- the decoder: several frames, payloads with line breaks fed byte by byte, malformed headers and lengths, a missing terminator, an oversized payload;
- 200 random binary payloads encoded and decoded through random chunking;
- the connection limiter: maximum, release, moved slots, 8 threads never exceeding the limit;
- TCP configuration: defaults, every variable, invalid values.

**`tests/net/TcpServerTest.cpp`** (`TcpServer` / `tcp_server_tests`, 37 tests) runs the real server on ephemeral loopback ports with real clients. Every client read has a 10-second timeout.

| Area | Tests |
|---|---|
| Lifecycle | start/stop (port released); two servers get different ports; binding a port in use fails with `NetworkError`; invalid configuration and an unresolvable host rejected; second `start()` refused; repeated and concurrent `stop()`; `stop()` without `start()`; destructor stops a running server |
| Protocol | commands from one client; **exact bytes** on the wire; LF and CRLF; one CR only; blank lines and other errors keep the session open; multi-line payloads (`MGET`, `INFO`, `HELP`); requests sent in fragments; 1,000 pipelined commands answered in order (several worker batches); a pipeline cut at random points |
| Large data | 900 KiB values; a 3.6 MB `MGET` response read slowly (partial sends) |
| Limits | a line exactly at the limit accepted; oversized lines (terminated, and unterminated) answered with `ERR`, then the connection closed, while earlier lines are still answered and other clients are unaffected; connection limit (`ERR` "Server busy", slot reuse after a disconnect, counters); a refused client that sends data first still receives the error; slots freed after QUIT, close, overflow and half-close; idle timeout (`BYE`) for a quiet client while a busy one stays connected; the idle timeout drops a client that pipelines about 200 MB of responses and never reads; a client slowly reading a large response is not treated as idle |
| Sessions | QUIT and EXIT end only that session, and the server, other clients and data are unaffected; lines after QUIT in the same burst never run; an incomplete command at disconnect is never run; a half-closed client is still answered; 20 clients disconnecting abruptly mid-response |
| Concurrency | 24 clients × 200 SET/GET pairs; 8 clients pipelining 500 INCRs on one key (exact total, each client's replies increasing); the database shared with direct service calls (as the HTTP server makes them); 50 idle connections with 2 workers, all still served; a full worker queue (1 worker, capacity 1, 12 pipelining clients): nothing lost or reordered; a client that never reads: others stay fast, and the server's memory grows by under 64 MB although 200 MB of responses were requested |
| Shutdown | `stop()` sends `BYE` to every connected client and returns promptly; a command already running finishes and its response is sent before `BYE`; stopping TCP leaves the service usable (and so the HTTP API), and a new server serves the same data; a throwing line handler becomes `ERR Internal error: …` |

**Fault injection.** Each of these changes to the server was made temporarily, and the tests caught it; all tests passed again once the code was restored:

| Change | Caught by |
|---|---|
| Allow several batches of one connection in flight at once | the pipeline-splitting and INCR-ordering tests |
| Let `BYE` not close the session | 3 tests (QUIT/EXIT, lines after QUIT, slot release) |
| Disable the connection limit | the connection-limit test |
| Remove the 1 MiB output limit on running a client's commands | the memory check in the never-reading-client test |
| Never drop a closing client that does not read | the idle-timeout never-reading test |
| Close refused connections at once (no linger) | the refused-client test |

The same was done for the pool: draining no queued tasks on shutdown, and an unbounded queue, were each detected.

**Independent review.** The thread pool and networking code were also read by a separate reviewer, without access to these conclusions. The reviewer confirmed the wake-up handshake, per-connection ordering, QUIT handling, framing, thread-pool shutdown and the removal of the service lock. They also found six problems, now fixed:
- a busy loop when an idle timeout was set and a client stopped reading;
- a busy loop when `accept()` itself failed (out of descriptors), now a 100 ms back-off;
- a non-reading client keeping its slot forever, even with an idle timeout;
- refused clients possibly losing the busy error to a connection reset;
- half-closed Windows clients losing output at shutdown;
- a wrong description of the shutdown order.

The first, third and fourth now have the tests above.

**Not covered:**
- ThreadSanitizer on Windows (it ran on Linux: [Linux and Docker](#linux-and-docker)).
- `MiniRedisClient` and `MiniRedisTcpServer` themselves are thin wrappers around the tested `TcpClient` and `TcpServer`. They were checked by hand: a piped session, data kept between client sessions, QUIT.

## Cluster tests

Two CTest entries cover the cluster ([cluster.md](cluster.md), [replication.md](replication.md), [sharding.md](sharding.md)). The process tests start real `MiniRedisTcpServer` processes on loopback, kill them with `TerminateProcess`/`SIGKILL` (a crash: no shutdown code runs) or stop them cleanly, restart them on the same data directory, and check the **actual data** on every node afterwards, not only replies. Each run keeps its nodes' data and logs in its own folder, `miniredis_cluster_<process id>` in the system's temporary directory, so two runs can overlap; the folder is removed when every test passes and kept (and named in the output) when one fails. Nodes are found through the ports in their start-up lines, which the servers print in one piece through the logger, and which the tests parse strictly: a start-up line that something else was written into is reported, never misread.

| File | CTest entry / executable | Tests | What is covered |
|---|---|---:|---|
| `tests/cluster/ClusterUnitTest.cpp` | `ClusterUnit` / `cluster_unit_tests` | 18 | Node ids; the state transition table; endpoints; configuration validation (secret length, roles, timeouts, port clashes); bus messages (version, type, field count, size limits, binary fields); node info encoding; handshake proofs depend on every input; CRC16 hash slots against the reference values and hash tags; slot range syntax; shard map assignment, encoding, hashing and change detection; suspicion-based failure detection with a manual clock; strangers and other cluster names refused; the replication log (order, byte bound, history gaps, long-poll wake-up); the node store's atomic files, known peers and corrupt-file detection; **promotion votes:** for all 8 arrival orders of two candidates at three voters, with the same and with different epochs, exactly one candidate gets a majority; leases block other candidates (`LEASED`), `FORCE` turns that into a promise with the remaining wait, a promised newer epoch refuses old renewals (`SUPERSEDED`), the epoch basis refuses a candidate whose view is stale, a retry is granted again, a restarted voter waits (`RESTARTED`), promises survive encoding and corrupt files are refused, and a race loser's own voter accepts the winner's lease; **write leases:** valid only until the quorum-th most recent confirmation plus the lease, restarted by a new epoch, revoked by a refusal |
| `tests/cluster/ClusterProcessTest.cpp` | `ClusterProcess` / `cluster_process_tests` (600 s timeout) | 13 | **Membership:** three nodes find each other through one seed; a node with the wrong secret is refused; a killed node is detected and rejoins with the same identity. **Replication:** a primary and two replicas; binary-safe values (NUL, CR, LF, 0xFF), deletes and expiry replicated; `READONLY` on replicas; crash and clean restarts; `PROMOTE` refused while the primary is still reachable, then a manual promotion after the primary is killed, with the old primary stepping down when it comes back. **Promotion safety:** a replica stopped while 30 writes reach the other replica, then the primary killed: `PROMOTE` on the lagging replica is refused with its offset, the other replica's offset, the loss (30) and which node to promote; the complete replica is promoted without loss and the lagging one catches up from it; then, with the old primary back as a replica, a second lagging promotion is refused and succeeds only with `ACCEPT-DATA-LOSS`, reporting 20 lost records, and the surviving replica drops exactly those writes. **Simultaneous promotions** (3 voters, 1 s lease): 6 rounds of `PROMOTE FORCE` sent to both replicas at the same moment while the primary is alive; a sampler asks every node 5 times per second and fails if two ever report a valid write lease; exactly one promotion succeeds per round, the loser stays a replica and follows the winner, the old primary refuses writes (`READONLY`) and every node holds the winner's writes and none of a stale primary's. **Stale primary:** the primary process is suspended (`NtSuspendProcess` / `SIGSTOP`) with a write in flight; a replica's `PROMOTE FORCE` is elected by 2 of 3 voters and waits for the old lease to run out; when the old primary resumes, the in-flight write gets `CLUSTERDOWN`, it steps down, and neither that write nor later ones exist on any node. **Interrupted promotion:** a replica is killed right after winning its election; the old primary reports its lease superseded and refuses writes, `CLUSTER SETUP`, and an authenticated `MIGRATEPREPARE`; its first `PROMOTE` names the unfinished promotion, the second reclaims the lease at a higher epoch; the killed replica restarts as a replica. **Restarted old primary**, two deterministic cases: (1) the third voter is a primary of another group; the primary is killed and replaced, its successor is frozen while it restarts, so it reaches a majority (its restart fence lifts) but hears of no newer epoch; about 65 writes over 4 s are all refused by the write lease, none acknowledged, and it steps down once the successor resumes; (2) a replica that follows the successor is reachable when the replaced primary (now the epoch-1 primary, after a second failover) restarts: although 3 of 4 nodes are reachable, the replica reports a newer epoch of the group, so the restart fence stays and all of about 50 writes are refused as fenced; in both cases none of those keys exists on any node afterwards. **Acknowledgement policy:** `min_replicas` refuses writes without replicas (`NOREPLICAS`) and reports, never hides, a missing acknowledgement. **Sharding (3 nodes):** `SETUP`; keys written and read through every node; `CROSSSLOT`; hash tags; a slot migration that keeps every value; a failed owner reported honestly; a restarted owner serving its keys again. **Migration faults:** 20,000 × 4 KiB keys; the target, then the source, killed in the middle of copying; the source keeps serving; the partial copy is discarded once the target is reachable; no key is lost or duplicated (counts on both nodes and sampled values compared); a later migration of the same slots succeeds. **Migration commit:** the source halts (a test-only fault hook, `MINIREDIS_TEST_MIGRATION_HALT`) right after the target confirmed its durable copy, right after the commit was recorded, and right after the new map was installed; after each restart the first two end with the source owning every key and the map unchanged on both nodes, the third with the new map on both nodes, the target owning every key and the source's copy deleted only then; every third value is compared through both nodes. **Voters:** two of three voters suspended: the primary's lease runs out within a lease, 20 writes are all refused and none stored, reads go on, and writes resume when the voters do; a voter killed and restarted while the primary keeps writing with the other two; its `votes.state` deleted (the node refuses to start, naming the file), then replaced by garbage (refused), then restored (it starts and confirms the lease again). **Bus and map faults:** a client command, a wrong version, unauthenticated messages, forwarding of keyless commands, unknown types and a 100 KB field are refused while the node keeps working; two nodes with different shard maps of the same version refuse to route (`CLUSTERDOWN`) until the wrong map is removed |

What the cluster tests do **not** cover: real networks (only loopback), packet loss and partitions other than killed processes, clock skew, long runs, disk-full during replication or migration (disk-full is tested for single-node persistence only), a failover inside a sharded cluster (promotion taking over the old primary's slots is implemented but not covered by a test), clock-rate drift and host suspend (the lease margin is not exercised by a skewed or stopped clock), real network partitions (a frozen process stands in for one, but a partition that delivers messages one way only is not tested), a voter whose whole directory is restored from an old backup (undetectable), changing the voter list, the target-side `MIGRATEDATA`/`MIGRATECHECK` and source-side commit lease checks with a real lease loss in the middle of a migration (the storage commit point that refuses an import is unit-tested), `STALEMAP` retries, `TRYAGAIN` during a migration, `REBALANCE` and `FORGET`, which are covered only by the unit tests of their parts or not at all, and Linux machines other than a Docker VM (the process tests ran on Windows and in an Ubuntu container, see [Linux and Docker](#linux-and-docker); the Docker image's own build step leaves them out).

## Stress tests

`tests/stress/StressTest.cpp` (`Stress` / `stress_tests`, 9 tests) checks correctness at scale. It runs 10,000-key insert/get/exists/delete/clear cycles, 100,000 random mixed operations compared with a reference model, 16 values of 1 MiB, 1,000 keys of about 1 KiB, parsing 100,000 lines, and a CLI session of 20,001 commands. It prints timings for information, but **never asserts on time**, so results do not depend on machine speed.

## End-to-end tests

Each scenario in `tests/e2e/scenarios/` is a pair of files: `<name>.in` (input) and `<name>.expected` (complete expected stdout). `tests/e2e/RunScenario.cmake` runs the real executable in CMake script mode:

1. It normalises line endings in both files to LF. For the scenario `i_crlf_line_endings` only, it then converts the input to CRLF.
2. It runs the `MiniRedis` executable with that input on stdin (30-second timeout).
3. It fails if the exit code is not 0, if anything was written to stderr, or if stdout differs from the expected transcript. Windows' `\r\n` stdout translation is undone first. The comparison is line by line, and the failure message names the first differing line. On failure, the actual output is saved to `<build>/e2e/<name>.actual`.

In an `.expected` file, the token `<<number>>` matches one unsigned integer (digits only); the rest of that line must still match exactly. It is used only for figures that depend on the standard library's container layout: `estimated_memory_bytes`, `memory_usage_percent` (written `<<number>>.<<number>>`) and the estimate in the "Out of memory" error. Everything the implementation does fix stays exact: key counts, `evicted_keys`, `data_bytes`, `max_memory_bytes`, which keys survive and the error wording.

| Scenario | Checks |
|---|---|
| `a_basic_operations` | SET, GET, EXISTS, DELETE, SIZE in a normal session |
| `b_overwrite` | Overwriting a key |
| `c_empty_value` | Storing and reading an empty value |
| `d_error_handling` | Unknown command, argument errors, HELP |
| `e_case_sensitivity` | Case-sensitive keys |
| `f_multiple_operations` | A longer mixed session |
| `g_eof` | End of input without EXIT |
| `h_exit_termination` | Input after EXIT is ignored |
| `i_crlf_line_endings` | Windows line endings |
| `j_error_recovery` | Normal operation after errors |
| `k_step2_commands` | PING, MSET, MGET (with an empty value and a missing key), INCR, DECR, DBSIZE, INFO, COMMANDS, FLUSHDB, then QUIT ends the session (the line after it never runs) |
| `l_step2_errors` | Argument errors for the new commands, INCR/DECR on text, decimals and the 64-bit limits (values unchanged), lower-case `quit` |
| `m_ttl_commands` | SET EX, EXPIRE, TTL, PERSIST, which writes keep or clear a TTL, invalid TTLs (no key actually expires: the test must not depend on time) |
| `n_memory_limit` | Run with `MINIREDIS_MAX_MEMORY=2400` and 500-byte values, so that exactly three keys fit in any supported container layout: LRU eviction, GET refreshing recency (the read key survives), MSET evicting every older key, the INFO counters (`keys`, `evicted_keys`, `data_bytes`, `max_memory_bytes`), and an oversized write refused with nothing changed |

Every E2E test sets `MINIREDIS_MAX_MEMORY` explicitly (empty for all but `n_memory_limit`), so a value in the developer's environment cannot change the results.

**Layout-dependent figures.** The memory estimate is computed from the sizes of the real container nodes, so it differs between standard-library builds: an entry is estimated at 136 bytes plus long-string buffers with release libstdc++, and at 200 bytes with `-D_GLIBCXX_DEBUG`. The E2E scenarios therefore do not fix these figures (see `<<number>>` above). `n_memory_limit` chooses its values and limit so that the eviction outcome is the same in both. The storage unit tests check the estimate through relations that hold in any layout: it grows with value size, it falls when keys are removed, INFO reports the engine's own figure, and usage never exceeds the limit. They pass in both builds.

**Known limitation.** On Windows, the MinGW C runtime opens stdin in text mode, so CRLF is already converted to LF before MiniRedis sees it. `i_crlf_line_endings` therefore passes on Windows even without the CLI's `\r` stripping. The stripping itself is covered by the in-memory CLI tests.

## Regression testing

Every bug fix or behaviour change should come with a test. The whole suite runs in a few seconds (`ctest`), so it can be run after every change. In Phase 14, every optimisation was checked against the full suite in both configurations before it was accepted.

## Running the tests

Configure and build (see [build_and_installation.md](build_and_installation.md)), then:

```powershell
# All entries (24, or 25 with the server option)
ctest --test-dir build --output-on-failure

# List the entries without running them
ctest --test-dir build -N

# Only the end-to-end scenarios, or one entry
ctest --test-dir build -R "^E2E"
ctest --test-dir build -R Parser

# Repeat the threaded suites to look for intermittent failures
ctest --test-dir build -R "ThreadPool|TcpServer|Concurrency|Service" --repeat until-fail:20

# Run a test executable directly, to see every [PASS]/[FAIL] line
.\build\parser_tests.exe
```

### Inspecting results

- `ctest` prints one line per entry and a summary, such as `100% tests passed out of 24`. Use `-V` for the full output of every entry.
- With `--output-on-failure`, a failing unit test prints the failed `CHECK` with file and line. A failing E2E test prints the expected and actual transcripts.
- The log of the last run is in `build/Testing/Temporary/LastTest.log`.

## Build configurations and warnings

| Configuration | How | Status |
|---|---|---|
| Debug | `cmake -S . -B build -G Ninja` | 34/34 pass, 0 warnings (36/36 with `-DMINIREDIS_BUILD_SERVER=ON`) |
| Release | `-DCMAKE_BUILD_TYPE=Release` | 36/36 pass with the server option, 0 warnings |
| Strict Release | Release with the extra flags below | 36/36 pass, 0 warnings (server option on) |
| UndefinedBehaviorSanitizer | Debug with `-O1 -fsanitize=undefined -fsanitize-undefined-trap-on-error -fno-sanitize-recover=all` (MinGW has no UBSan runtime, so any finding traps) | 34/34 pass, 0 warnings |
| Standard library debug checks | Debug with `-D_GLIBCXX_DEBUG -D_GLIBCXX_DEBUG_PEDANTIC -D_GLIBCXX_ASSERTIONS -fstack-protector-strong` | 34/34 pass, 0 warnings |

The final validation configured each of these from an empty build directory, built it and ran every test (GCC 16.2, Windows 11). The strict build first found six warnings in the new cluster code (shadowed names, useless casts, a sign conversion); they were fixed, and every configuration was rebuilt and re-run afterwards. All five were run again after the last code change (including the fixes found on Linux), from a clean export of the repository's files (no build output, no `node_modules`): the three builds with the server option passed 36/36 entries and 547/547 C++ tests each, the other two 34/34 and 508/508, all with 0 warnings (plus the 14 E2E scenarios counted in the totals above). The Release build first failed with the compiler out of memory while the Docker VM was running and the system disk was full; it passed when rebuilt from scratch with 6 compile jobs.

All targets always use `-Wall -Wextra -Wpedantic`. The strict configuration adds:

```
-Wconversion -Wsign-conversion -Wshadow -Wold-style-cast -Wnon-virtual-dtor
-Woverloaded-virtual -Wnull-dereference -Wdouble-promotion -Wformat=2 -Wcast-align
-Wuseless-cast -Wduplicated-cond -Wlogical-op -Werror
```

It can be reproduced with:

```powershell
cmake -S . -B build-strict -G Ninja -DCMAKE_BUILD_TYPE=Release "-DCMAKE_CXX_FLAGS=-Wconversion -Wsign-conversion -Wshadow -Wold-style-cast -Wnon-virtual-dtor -Woverloaded-virtual -Wnull-dereference -Wdouble-promotion -Wformat=2 -Wcast-align -Wuseless-cast -Wduplicated-cond -Wlogical-op -Werror"
cmake --build build-strict
ctest --test-dir build-strict
```

## Linux and Docker

Docker Desktop (Linux engine, WSL 2) became available for the final validation, so the Linux code paths and the container files were run on the same laptop. Environment: an `ubuntu:24.04` container with GCC 13.2, CMake and Ninja from Ubuntu; `/tmp` (where the tests keep their data) on a RAM disk (tmpfs) to spare the nearly full host disk.

| Run | Result |
|---|---|
| Release build with the server option, every CTest entry including E2E and `ClusterProcess` | 36/36 entries pass (547 C++ tests plus 14 E2E scenarios), 0 compiler warnings |
| Race-sensitive suites repeated on Linux | `ThreadPool`, `Lifecycle`, `Persistence`, `RespServer`, `Concurrency` and `StorageEngine` 10/10 each; `TcpServer` 21/21; `ClusterProcess` 3/3 (13/13 scenarios each) |
| ThreadSanitizer (`-O1 -g1 -fsanitize=thread`, Debug, server option) | 36/36 entries, 547/547 tests, **no race reported** by the test programs or by the server processes they start (every process wrote its reports to files; none was written) |
| AddressSanitizer + LeakSanitizer + UndefinedBehaviorSanitizer with its runtime (`-fsanitize=address,undefined -fno-sanitize-recover=undefined`) | 36/36 entries, 547/547 tests, **no report** (no memory error, leak or undefined behaviour) |
| `docker build` of the repository's `Dockerfile` | Builds; the in-image test step passes (21 entries: the Dockerfile leaves out E2E and `ClusterProcess`, which were run separately above); 0 compiler warnings; runtime image 127 MB |
| One container | Healthy (`GET /api/health` 200) about 4 s after start; runs as the unprivileged `miniredis` user; `docker stop` (SIGTERM) shuts it down gracefully in 1 s with exit code 0 |
| Compose cluster (`deploy/docker-compose.cluster.yml` with the `replicas` profile and generated secrets) | All 4 containers healthy in about 6 s; `CLUSTER SETUP` assigned 16384 slots to 3 primaries; 30 keys written through node1 read back correctly through every node and the replica (9 + 13 + 8 keys on the primaries, the replica equal to node1); a write sent to the replica was forwarded; a graceful restart of node2 wrote a final snapshot and recovered its 13 keys; node3 killed with SIGKILL recovered from its AOF (`everysec`) including a write made 2 s before the kill, and lifted its restart fence once 4 of 4 nodes were reachable; node1 stopped, replica1 promoted with `CLUSTER PROMOTE UNCOORDINATED` (epoch 1, 0 records lost) and every key stayed readable; node1 restarted, stepped down to replica of replica1 and resynchronised; `docker compose stop`: every container exited with 0 |

What these runs found, all fixed and re-run:

- **A thread pool bug in this round's own change.** A data-race fix had made `shutdown()` compare the caller with stored worker thread ids. Linux reuses a finished thread's id at once, so a later `shutdown()` from an unrelated thread could be refused with `logic_error`, which ended the process in the concurrent shutdown test. The check now uses a per-thread marker that each worker sets itself; a new test (above) fails against the old check on Linux and passes now.
- **The Compose file could not start.** All nodes shared one `MINIREDIS_CLUSTER_PEERS` list containing their own address, which a node refuses (`lists this node's own address`), so node1 restarted in a loop. Each primary now lists only the other nodes.
- **A compiler warning** (`-Wformat-truncation` in the log timestamp, GCC 13 only): the buffer was enlarged.
- **Three test assumptions that held only on Windows:** the test helper truncated a child's output file after `fork()`, so a test could read the previous run's output (now truncated before the child starts, as on Windows); the connection-churn test expected most short-lived clients to be admitted, while Linux connects so fast that most are refused at the 8-connection limit (the test now checks that they all reached `accept()` and that the limit's worth were admitted); the slow-reader test assumed a 5 MB response outlasts the loopback buffers and used a 300 ms idle timeout, below the 1 s a user can set (the response is now about 43 MB and the timeout 1 s; see the note in [networking.md](networking.md)).
- **The image build** ran out of memory with one compiler job per core in a 7 GB Docker VM; the Dockerfile now uses 4 jobs (`--build-arg BUILD_JOBS=…` to change).

ThreadSanitizer on this kernel needed address-space randomisation turned off for the test processes (`setarch -R`; GCC 13's TSan otherwise stops with "unexpected memory mapping"), which in a container needs `--security-opt seccomp=unconfined`. That was used only for the throwaway test containers.

Not covered on Linux: real disks under the tests (tmpfs; the Compose run used named volumes on the VM's disk), a Linux machine other than this VM, other distributions, Clang, and host sleep with `CLOCK_BOOTTIME` (the stale-primary test suspends processes with `SIGSTOP`, which passed).

## Instrumented validation and its limits

These checks are not part of the regular build. They were run manually with GCC 16.2 on Windows:

| Check | Result |
|---|---|
| UndefinedBehaviorSanitizer in trap mode (`-fsanitize=undefined -fsanitize-undefined-trap-on-error`; the UBSan runtime library is not available in this toolchain, so violations trap instead of reporting) | All tests pass, including the concurrency, TCP and multi-process cluster tests (34/34) |
| libstdc++ debug mode (`-D_GLIBCXX_DEBUG -D_GLIBCXX_DEBUG_PEDANTIC`: checked iterators and containers) | All tests pass (34/34), including the E2E scenarios with memory figures (see "Layout-dependent figures") |
| Concurrency, service and stress entries repeated 25 times (`ctest --repeat until-fail:25`) | All passed |
| `ThreadPool`, `LineProtocol`, `TcpServer` and `Service` repeated 20 times in the strict Release build (`--repeat until-fail:20`) | All passed |
| `_FORTIFY_SOURCE=3` and compiling as C++23 (Phase 13) | All tests pass |

**On Linux** (in Docker, [above](#linux-and-docker)): ThreadSanitizer and AddressSanitizer + LeakSanitizer + UndefinedBehaviorSanitizer ran every test, the multi-process cluster tests included, with no report. **Not run:** Valgrind and Dr. Memory, Clang and MSVC builds, and any sanitizer on Windows (MinGW provides none of their runtimes).
