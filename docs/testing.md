# Testing

MiniRedis has **482 automated C++ tests** in **32 CTest entries**. Building with `-DMINIREDIS_BUILD_SERVER=ON` adds the `HttpApi` and `HttpSecurity` entries (and one more test each to `Lifecycle` and `Persistence`), for **517** tests in **34** entries. The web GUI has **49** more TypeScript tests. All C++ tests pass in the Debug, Release and strict Release configurations, with zero compiler warnings. No external test framework is used.

| Kind | CTest entries | Tests | Purpose |
|---|---|---:|---|
| Unit tests | `StorageEngine`, `Parser`, `CommandProcessor`, `CLI` | 217 | Correctness of each module in isolation |
| Service tests | `Service` | 15 | The servers' engine front end (including concurrent use without a lock) and its configuration, with no network |
| Concurrency tests | `Concurrency` | 16 | The thread-safe `StorageEngine` and the expiry worker under many threads (Step 5) |
| Thread pool tests | `ThreadPool` | 18 | `ThreadPool`: results, exceptions, concurrency, shutdown, backpressure |
| Line protocol tests | `LineProtocol` | 20 | Request framing, response encoding and decoding, connection limiter, TCP configuration; no sockets |
| TCP server tests | `TcpServer` | 37 | The real TCP server and client over loopback sockets |
| RESP codec tests | `RespProtocol` | 22 | RESP encoders and decoders, fragmentation, limits, malformed input; no sockets |
| RESP server tests | `RespServer` | 22 | The RESP server and the client library over loopback sockets |
| Logger tests | `Logger` | 12 | Record format (with thread), levels including FATAL, concurrency, sanitising, redaction of secrets, file rotation, fallback when the file cannot be written |
| Configuration tests | `Config` | 14 | File syntax and errors with line numbers, precedence, command-line errors, validation with the origin of each bad value, port conflicts, directory checks, `--print-config`, runtime reload ([configuration.md](configuration.md)) |
| Lifecycle tests | `Lifecycle` | 16 (17 in the server build) | Signals, health, restart, fault injection, graceful shutdown of the real executables ([reliability.md](reliability.md#8-tests)) |
| Persistence tests | `Persistence` | 23 (24 in the server build) | AOF and snapshot formats, every recovery case, the write gate, injected disk-full failures, snapshots under concurrent writes, kill-and-restart of the real executables ([persistence.md](persistence.md#9-tests-and-measurements)) |
| Security tests | `Security` | 20 | Command classification (default deny), the role matrix, Argon2id hashing, tokens, the users file (hashes only, atomic saves, malformed lines, last-admin rules), the login throttle, session expiry and revocation, the first administrator, uniform login errors, the TCP guard, RESP and line-protocol logins over real connections, and passwords never logged ([security.md](security.md)) |
| Metrics tests | `Metrics` | 7 | Counters, gauges and histograms (buckets, quantiles, min/max), concurrent updates from many threads, registry naming rules and removal, the Prometheus text format, switching metrics off, and command, byte and connection metrics from a real RESP server ([metrics.md](metrics.md)) |
| Stress tests | `Stress` | 9 | Correctness under large and long workloads |
| End-to-end tests | `E2E.a_basic_operations` … `E2E.n_memory_limit` | 14 | The real `MiniRedis` executable, run with scripted input |
| **Total (default build)** | **32** | **482** | |
| HTTP API tests (server option) | `HttpApi` | 19 | The real HTTP server on a loopback port, including paged key listing, `/api/info` and the metrics endpoints |
| HTTP security tests (server option) | `HttpSecurity` | 14 | Everything except health needs a login; metrics need a login or the bearer token; configuration in `/api/info` only for administrators; cookie attributes; identical answers for wrong passwords and unknown users; CSRF tokens; roles; user management; logout; writes from foreign origins; hardening headers; login throttling; the rate limit and `Secure` cookies |
| **Total (server build)** | **34** | **517** | |
| Web GUI unit tests | `npm test` in `web/` (not CTest) | 49 | API client (sessions, CSRF, 401 handling, paging, metrics and info parsing), autocomplete and roles, history, filters, rates and window percentiles, axis rounding, formatting |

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
| `tests/server/HttpApiTest.cpp` | `HttpApi` / `http_api_tests` (only with `MINIREDIS_BUILD_SERVER=ON`) | 19 | Starts the real `HttpServer` on a free loopback port and uses an HTTP client. Covers health; SET/GET; DELETE/EXISTS; SIZE/CLEAR; HELP/EXIT, with the server still running after EXIT; the engine's exact error messages; malformed JSON, missing or non-string `command`, line breaks, an oversized body (413), unknown route (404) and wrong method (405 with `Allow`); empty keys and values; 32 KiB and Unicode values; key enumeration, including truncation; statistics; state shared between clients; 8 threads × 50 requests in parallel; CORS headers, allowed and refused preflight; **Step 2:** QUIT answered with `"status":"exit"` while the server keeps running; the new commands and an MSET error over HTTP; **Step 3–4:** TTL commands over HTTP and the new `/api/stats` fields; `/metrics` and `/api/metrics`; `/api/keys` pages (26 keys in pages of 5, filters, value limits, bad parameters); `/api/info` |
| `web/src/api/client.test.ts` | `npm test` | 24 | The frontend API client, using a fake `fetch`: request format, engine errors returned as results, empty output, EXIT, server-rejected requests, wrong or non-JSON responses, unreachable server, timeout, key listing and statistics parsing, including the memory-limit and TTL counters and rejection of invalid ones |
| `web/src/lib/format.test.ts` | `npm test` | 8 | Byte, count, percentage, microsecond, rate, duration and TTL formatting |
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

These tests check **results** (no lost, torn or duplicated writes, no crash or deadlock), not the absence of data races. **ThreadSanitizer was not run:** this MinGW toolchain has no `libtsan`, no Clang is installed, and Docker was not available. As a check that the tests can catch missing locking, the lock was removed temporarily from `incrementBy` and then from `setMany`: the tests reported lost updates and torn batches (followed by a crash or hang) each time, and passed again once the lock was restored. Running them under TSan on Linux is recommended.

The GUI itself was checked by hand in a browser against the real server; the scenarios are listed in [web_gui.md](web_gui.md#verification-performed).

## Thread pool and networking tests

The design under test is described in [networking.md](networking.md).

**`tests/concurrency/ThreadPoolTest.cpp`** (`ThreadPool` / `thread_pool_tests`, 18 tests). Concurrency is proven with synchronisation, not with sleeps. For example, a task waiting on a `std::latch` can only finish if the other tasks counting it down run at the same time. Every wait has a 10-second deadline, so a broken pool fails instead of hanging. Covered:
- construction and validation (zero workers, zero capacity); an explicit worker count (distinct thread ids); the default worker count;
- many tasks; results; `void` tasks; arguments, including move-only types, `std::ref` and function pointers;
- exceptions reaching `future::get()` while the worker survives;
- 8 threads × 500 concurrent submissions, each task run exactly once;
- 4 workers proven to run tasks concurrently (peak of exactly 4);
- shutdown with an empty queue and with queued tasks (all run); submission after shutdown (`ThreadPoolStopped`);
- repeated and concurrent shutdown; shutdown racing with submissions (every accepted task runs, every other is rejected);
- the bounded queue: `submit` blocks and `trySubmit` refuses when full, and both resume when space frees;
- workers joined on destruction (a thread-local probe confirms every worker thread has exited);
- `shutdown()` from inside a task is refused with `std::logic_error`, and the pool still accepts and runs tasks afterwards.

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
- ThreadSanitizer (unavailable here, as noted above).
- The POSIX socket code: only the Windows build has been compiled and tested. The Docker image builds and runs these tests on Linux.
- `MiniRedisClient` and `MiniRedisTcpServer` themselves are thin wrappers around the tested `TcpClient` and `TcpServer`. They were checked by hand: a piped session, data kept between client sessions, QUIT.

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
| Debug | `cmake -S . -B build -G Ninja` | 32/32 pass, 0 warnings (34/34 with `-DMINIREDIS_BUILD_SERVER=ON`) |
| Release | `-DCMAKE_BUILD_TYPE=Release` | 32/32 pass, 0 warnings |
| Strict Release | Release with the extra flags below | 34/34 pass, 0 warnings (server option on) |
| UndefinedBehaviorSanitizer | Debug with `-O1 -fsanitize=undefined -fsanitize-undefined-trap-on-error -fno-sanitize-recover=all` (MinGW has no UBSan runtime, so any finding traps) | 32/32 pass, 0 warnings |
| Standard library debug checks | Debug with `-D_GLIBCXX_DEBUG -D_GLIBCXX_DEBUG_PEDANTIC -D_GLIBCXX_ASSERTIONS` | 32/32 pass, 0 warnings |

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

## Instrumented validation and its limits

These checks are not part of the regular build. They were run manually with GCC 16.2 on Windows:

| Check | Result |
|---|---|
| UndefinedBehaviorSanitizer in trap mode (`-fsanitize=undefined -fsanitize-undefined-trap-on-error`; the UBSan runtime library is not available in this toolchain, so violations trap instead of reporting) | All tests pass, including the concurrency, thread pool and TCP tests (24/24, re-run after the networking work) |
| libstdc++ debug mode (`-D_GLIBCXX_DEBUG -D_GLIBCXX_DEBUG_PEDANTIC`: checked iterators and containers) | All tests pass (24/24), including the E2E scenarios with memory figures (see "Layout-dependent figures") |
| Concurrency, service and stress entries repeated 25 times (`ctest --repeat until-fail:25`) | All passed |
| `ThreadPool`, `LineProtocol`, `TcpServer` and `Service` repeated 20 times in the strict Release build (`--repeat until-fail:20`) | All passed |
| `_FORTIFY_SOURCE=3` and compiling as C++23 (Phase 13) | All tests pass |

**Not available**, and therefore **not run**: ThreadSanitizer, AddressSanitizer and LeakSanitizer (`libasan` is not provided by this MinGW toolchain), Valgrind and Dr. Memory, Clang and MSVC builds. Memory safety therefore relies on the debug-mode checks above, on the absence of manual memory management in production code, and on a Phase 13 check that memory use does not grow over repeated fill/clear cycles. Running ASan/LSan on Linux would be a worthwhile addition.
