# Testing

MiniRedis has **125 automated tests** in **15 CTest entries**. All of them pass in the Debug and strict Release configurations, with zero compiler warnings. No external test framework is used.

| Kind | CTest entries | Tests | Purpose |
|---|---|---:|---|
| Unit tests | `StorageEngine`, `Parser`, `CommandProcessor`, `CLI` | 106 | Correctness of each module in isolation |
| Stress tests | `Stress` | 9 | Correctness under large and long workloads |
| End-to-end tests | `E2E.a_basic_operations` … `E2E.j_error_recovery` | 10 | The real `MiniRedis` executable, run with scripted input |
| **Total** | **15** | **125** | |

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
| `tests/storage/StorageEngineTest.cpp` | `StorageEngine` / `storage_engine_tests` | 24 | set/get/remove/exists/size/clear; overwrite; missing keys; empty values; empty-key rejection (`std::invalid_argument`, state unchanged); case sensitivity; spaces, special characters and embedded NUL in keys and values; very long data; independent instances; `get` returns an independent copy; randomised comparison with a reference model |
| `tests/parser/ParserTest.cpp` | `Parser` / `parser_tests` | 34 | Every command; argument-count errors and their exact messages; unknown commands; case-insensitive names; case-sensitive arguments; leading, multiple and trailing whitespace; tabs and other whitespace; verbatim `SET` values, including empty ones; `\r` when called directly; NUL bytes; very long input; keys named like commands; malformed input never throws |
| `tests/processor/CommandProcessorTest.cpp` | `CommandProcessor` / `command_processor_tests` | 27 | Each command's result status and exact message; `(nil)`; empty values; HELP text; EXIT status; invalid argument counts for every command; empty keys rejected without exceptions; invalid enum value; argument count checked before the key; storage shared through the injected engine |
| `tests/cli/CLITest.cpp` | `CLI` / `cli_tests` | 21 | Banner and prompt; command sequences; error display; blank lines; EXIT stops reading further input; EOF; CRLF input and CRLF edge cases; **prompt flushed before every read** (via a stream buffer that records flushes); an already-failed input stream; only the injected streams are used; HELP printed verbatim; recovery after repeated errors |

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

**Known limitation.** On Windows, the MinGW C runtime opens stdin in text mode, so CRLF is already converted to LF before MiniRedis sees it. `i_crlf_line_endings` therefore passes on Windows even without the CLI's `\r` stripping. The stripping itself is covered by the in-memory CLI tests.

## Regression testing

Every bug fix or behaviour change should come with a test. The whole suite runs in a few seconds (`ctest`), so it can be run after every change. In Phase 14, every optimisation was checked against the full suite in both configurations before it was accepted.

## Running the tests

Configure and build (see [build_and_installation.md](build_and_installation.md)), then:

```powershell
# All 15 entries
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

- `ctest` prints one line per entry and a summary, such as `100% tests passed out of 15`. Use `-V` for the full output of every entry.
- With `--output-on-failure`, a failing unit test prints the failed `CHECK` with file and line. A failing E2E test prints the expected and actual transcripts.
- The log of the last run is in `build/Testing/Temporary/LastTest.log`.

## Build configurations and warnings

| Configuration | How | Status |
|---|---|---|
| Debug | `cmake -S . -B build -G Ninja` | 15/15 pass, 0 warnings |
| Release | `-DCMAKE_BUILD_TYPE=Release` | 15/15 pass, 0 warnings |
| Strict Release | Release with the extra flags below | 15/15 pass, 0 warnings |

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
