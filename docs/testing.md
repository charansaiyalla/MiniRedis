# Testing

MiniRedis has **197 automated C++ tests** in **18 CTest entries**. Building with `-DMINIREDIS_BUILD_SERVER=ON` adds a 19th entry, for **212** in total. The web GUI has **19** more TypeScript tests. All C++ tests pass in the Debug and strict Release configurations, with zero compiler warnings. No external test framework is used.

| Kind | CTest entries | Tests | Purpose |
|---|---|---:|---|
| Unit tests | `StorageEngine`, `Parser`, `CommandProcessor`, `CLI` | 164 | Correctness of each module in isolation |
| Service tests | `Service` | 12 | The server's thread-safe engine front end and its configuration, with no network |
| Stress tests | `Stress` | 9 | Correctness under large and long workloads |
| End-to-end tests | `E2E.a_basic_operations` … `E2E.l_step2_errors` | 12 | The real `MiniRedis` executable, run with scripted input |
| **Total (default build)** | **18** | **197** | |
| HTTP API tests (server option) | `HttpApi` | 15 | The real HTTP server on a loopback port |
| **Total (server build)** | **19** | **212** | |
| Web GUI unit tests | `npm test` in `web/` (not CTest) | 19 | API client, formatting and write-command detection |

Performance benchmarks are **not** tests. They live in a separate executable that is not registered with CTest, and no test makes timing assertions (see [performance.md](performance.md)).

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
- **Assert exact strings.** Output strings are user-visible behaviour, so the tests compare them exactly.

## Test framework

Each test file is a standalone program with a minimal built-in harness:
- `CHECK(condition)` and `CHECK_THROWS_AS(expression, exception)` macros record failures with file and line.
- `main` runs a table of named test functions and prints `[PASS] name` or `[FAIL] name` for each.
- A summary line `N/M tests passed` follows, and the program exits non-zero if anything failed.
- An unexpected exception counts as a failure of that test, and the run continues.

CTest only looks at the exit code. Each CTest entry has a 60-second timeout, so a test that hangs fails instead of blocking the run.

## Unit tests

| File | CTest entry / executable | Tests | What is covered |
|---|---|---:|---|
| `tests/storage/StorageEngineTest.cpp` | `StorageEngine` / `storage_engine_tests` | 47 | set/get/remove/exists/size/clear; overwrite; missing keys; empty values; empty-key rejection (`std::invalid_argument`, state unchanged); case sensitivity; spaces, special characters and embedded NUL in keys and values; very long data; independent instances; `get` returns an independent copy; randomised comparison with a reference model; `entries()` (empty store, every pair once, independent copies, after delete and clear); `memoryEstimate()` follows the stored data; **Step 2:** entry versions (first write, every write, reads unchanged, never reused, failed writes use none, independent stores); `incrementBy` (increment, decrement, missing key, accepted and rejected integer formats, 64-bit overflow and underflow, empty key, model comparison); `setMany` (insert and update, last duplicate wins, a bad key rejects the whole batch, empty and large batches) |
| `tests/parser/ParserTest.cpp` | `Parser` / `parser_tests` | 47 | Every command; argument-count errors and their exact messages; unknown commands; case-insensitive names; case-sensitive arguments; leading, multiple and trailing whitespace; tabs and other whitespace; verbatim `SET` values, including empty ones; `\r` when called directly; NUL bytes; very long input; keys named like commands; malformed input never throws; **Step 2:** every new command with valid and invalid argument counts and exact messages; MGET order and duplicates; MSET pairs, odd counts and values with spaces; whitespace and case for new names; the SET rule unchanged; keys named like new commands; near-miss names (`PONG`, `INCRBY`, `FLUSHALL`, `COMMAND`); 10,000-key MGET and MSET; command-table consistency (every enumerator has one row, unique names, usage lines parse) |
| `tests/processor/CommandProcessorTest.cpp` | `CommandProcessor` / `command_processor_tests` | 47 | Each command's result status and exact message; `(nil)`; empty values; HELP text; EXIT status; invalid argument counts for every command; empty keys rejected without exceptions; invalid enum value; argument count checked before the key; storage shared through the injected engine; **Step 2:** PING; INCR/DECR (update, missing keys, invalid values leave value and version unchanged, 64-bit limits, argument checks); MGET numbered lines, order, empty versus missing, 5,000 keys; MSET (versions, last duplicate wins, invalid input writes nothing); DBSIZE; FLUSHDB; exact INFO output; COMMANDS; HELP lists every table row; QUIT status and message; the full Parser → Processor path |
| `tests/cli/CLITest.cpp` | `CLI` / `cli_tests` | 23 | Banner and prompt; command sequences; error display; blank lines; EXIT stops reading further input; EOF; CRLF input and CRLF edge cases; **prompt flushed before every read** (via a stream buffer that records flushes); an already-failed input stream; only the injected streams are used; HELP printed verbatim; recovery after repeated errors; **Step 2:** HELP shows every command; QUIT stops reading further input; a session using every new command |

## Server and web GUI tests

| File | CTest entry / executable | Tests | What is covered |
|---|---|---:|---|
| `tests/server/ServiceTest.cpp` | `Service` / `service_tests` | 12 | Every command through `MiniRedisService`; parse errors carry the parser's exact messages; EXIT leaves the service and data intact; empty and spaced values; sorted, limited key listing; statistics; 8 writer threads and 2 reader threads at once with nothing lost; environment configuration (defaults, parsing, invalid `PORT`/host rejected); **Step 2:** QUIT leaves the service intact; the new commands through the service |
| `tests/server/HttpApiTest.cpp` | `HttpApi` / `http_api_tests` (only with `MINIREDIS_BUILD_SERVER=ON`) | 15 | Starts the real `HttpServer` on a free loopback port and uses an HTTP client. Covers health; SET/GET; DELETE/EXISTS; SIZE/CLEAR; HELP/EXIT, with the server still running after EXIT; the engine's exact error messages; malformed JSON, missing or non-string `command`, line breaks, an oversized body (413), unknown route (404) and wrong method (405 with `Allow`); empty keys and values; 32 KiB and Unicode values; key enumeration, including truncation; statistics; state shared between clients; 8 threads × 50 requests in parallel; CORS headers, allowed and refused preflight; **Step 2:** QUIT answered with `"status":"exit"` while the server keeps running; the new commands and an MSET error over HTTP |
| `web/src/api/client.test.ts` | `npm test` | 13 | The frontend API client, using a fake `fetch`: request format, engine errors returned as results, empty output, EXIT, server-rejected requests, wrong or non-JSON responses, unreachable server, timeout, key listing and statistics parsing |
| `web/src/lib/format.test.ts` | `npm test` | 4 | Byte and count formatting |
| `web/src/lib/consoleEntries.test.ts` | `npm test` | 2 | Which commands count as writes (SET, MSET, INCR, DECR, DELETE, CLEAR, FLUSHDB), so the dashboard reloads after them |

ThreadSanitizer is not available with MinGW, so the concurrency tests check results (no lost or corrupted writes), not the absence of data races. The design avoids races by holding one mutex in `MiniRedisService` for every engine access.

The GUI itself was checked by hand in a browser against the real server; the scenarios are listed in [web_gui.md](web_gui.md#verification-performed).

## Stress tests

`tests/stress/StressTest.cpp` (`Stress` / `stress_tests`, 9 tests) checks correctness at scale. It runs 10,000-key insert/get/exists/delete/clear cycles, 100,000 random mixed operations compared with a reference model, 16 values of 1 MiB, 1,000 keys of about 1 KiB, parsing 100,000 lines, and a CLI session of 20,001 commands. It prints timings for information, but **never asserts on time**, so results do not depend on machine speed.

## End-to-end tests

Each scenario in `tests/e2e/scenarios/` is a pair of files: `<name>.in` (input) and `<name>.expected` (complete expected stdout). `tests/e2e/RunScenario.cmake` runs the real executable in CMake script mode:

1. It normalises line endings in both files to LF. For the scenario `i_crlf_line_endings` only, it then converts the input to CRLF.
2. It runs the `MiniRedis` executable with that input on stdin (30-second timeout).
3. It fails if the exit code is not 0, if anything was written to stderr, or if stdout differs from the expected transcript. Windows' `\r\n` stdout translation is undone first. On failure, the actual output is saved to `<build>/e2e/<name>.actual`.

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

**Known limitation.** On Windows, the MinGW C runtime opens stdin in text mode, so CRLF is already converted to LF before MiniRedis sees it. `i_crlf_line_endings` therefore passes on Windows even without the CLI's `\r` stripping. The stripping itself is covered by the in-memory CLI tests.

## Regression testing

Every bug fix or behaviour change should come with a test. The whole suite runs in a few seconds (`ctest`), so it can be run after every change. In Phase 14, every optimisation was checked against the full suite in both configurations before it was accepted.

## Running the tests

Configure and build (see [build_and_installation.md](build_and_installation.md)), then:

```powershell
# All entries (18, or 19 with the server option)
ctest --test-dir build --output-on-failure

# List the entries without running them
ctest --test-dir build -N

# Only the end-to-end scenarios, or one entry
ctest --test-dir build -R "^E2E"
ctest --test-dir build -R Parser

# Run a test executable directly, to see every [PASS]/[FAIL] line
.\build\parser_tests.exe
```

### Inspecting results

- `ctest` prints one line per entry and a summary, such as `100% tests passed out of 18`. Use `-V` for the full output of every entry.
- With `--output-on-failure`, a failing unit test prints the failed `CHECK` with file and line. A failing E2E test prints the expected and actual transcripts.
- The log of the last run is in `build/Testing/Temporary/LastTest.log`.

## Build configurations and warnings

| Configuration | How | Status |
|---|---|---|
| Debug | `cmake -S . -B build -G Ninja` | 18/18 pass, 0 warnings (19/19 with `-DMINIREDIS_BUILD_SERVER=ON`) |
| Release | `-DCMAKE_BUILD_TYPE=Release` | 18/18 pass, 0 warnings |
| Strict Release | Release with the extra flags below | 19/19 pass, 0 warnings (server option on) |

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
| UndefinedBehaviorSanitizer in trap mode (`-fsanitize=undefined -fsanitize-undefined-trap-on-error`; the UBSan runtime library is not available in this toolchain, so violations trap instead of reporting) | All unit and stress tests pass |
| libstdc++ debug mode (`-D_GLIBCXX_DEBUG -D_GLIBCXX_DEBUG_PEDANTIC`: checked iterators and containers) | All unit and stress tests pass |
| `_FORTIFY_SOURCE=3` and compiling as C++23 (Phase 13) | All tests pass |

**Not available**, and therefore **not run**: AddressSanitizer and LeakSanitizer (`libasan` is not provided by this MinGW toolchain), Valgrind and Dr. Memory, Clang and MSVC builds. Memory safety therefore relies on the debug-mode checks above, on the absence of manual memory management in production code, and on a Phase 13 check that memory use does not grow over repeated fill/clear cycles. Running ASan/LSan on Linux would be a worthwhile addition.
