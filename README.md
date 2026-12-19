# MiniRedis

An educational, Redis-inspired in-memory key-value store written from scratch in C++20. It is designed to demonstrate clean architecture, systematic testing and evidence-based performance work.

## Status

The core is complete and tested. The eight commands below are implemented in an interactive command-line program, covered by 125 automated tests and benchmarked. TTL, LRU eviction and persistence are **not implemented**; they are possible future work. MiniRedis is a learning project, not a Redis replacement, and it is not compatible with Redis clients.

## Features

- In-memory string keys and values, backed by `std::unordered_map`.
- Interactive prompt; also accepts piped or redirected input.
- Case-insensitive command names, case-sensitive keys and values.
- Values may contain spaces, and may be empty.
- Clear error messages, after which the session continues normally.
- Handles LF and CRLF line endings and end of input.
- Layered design: CLI → Parser → CommandProcessor → StorageEngine.
- Unit, stress and end-to-end tests with no external dependencies.
- A separate benchmark harness and documented performance analysis.

## Supported commands

| Command | Result |
|---|---|
| `SET key value` | Stores the value (the rest of the line) and prints `OK` |
| `GET key` | Prints the value, or `(nil)` if the key is missing |
| `DELETE key` | Prints `1` if the key was removed, `0` if it was missing |
| `EXISTS key` | Prints `1` or `0` |
| `SIZE` | Prints the number of keys |
| `CLEAR` | Removes all keys and prints `OK` |
| `HELP` | Lists the commands |
| `EXIT` | Prints `Exiting MiniRedis.` and quits |

Exact syntax, parsing rules and error messages are in [docs/commands.md](docs/commands.md).

## Architecture

```mermaid
flowchart LR
    User(["User"]) --> CLI["CLI"]
    CLI --> Parser["Parser"]
    CLI --> Processor["CommandProcessor"]
    Processor --> Storage["StorageEngine"]
```

The **CLI** reads a line and passes it to the **Parser**, which returns a structured `Command` or a `ParseError`. The **CommandProcessor** executes the command against the **StorageEngine**, which owns the data, and returns a `CommandResult` for the CLI to print. `src/main.cpp` creates these objects and connects them. See [docs/architecture.md](docs/architecture.md).

## Technology stack

- C++20 and the C++ standard library (no third-party dependencies)
- CMake 3.20+ with CTest
- Ninja
- GCC: developed and tested with GCC 16.2 (MSYS2 MinGW-w64) on Windows
- Git and GitHub

## Repository structure

```
include/      Public headers: cli/, parser/, processor/, storage/
src/          Module implementations and main.cpp
tests/        Unit tests per module, stress/, e2e/ (end-to-end scenarios)
benchmarks/   Benchmark harness (separate from the tests)
docs/         Detailed documentation and benchmark results
```

Details: [docs/project_structure.md](docs/project_structure.md).

## Prerequisites

A C++20 compiler, CMake 3.20 or newer, Ninja, and Git. On Windows with MSYS2, add `C:\msys64\mingw64\bin` to `PATH`, so the compiler is found and the built programs can load the GCC runtime DLLs. Details and troubleshooting: [docs/build_and_installation.md](docs/build_and_installation.md).

## Build

```powershell
git clone https://github.com/charansaiyalla/MiniRedis.git
cd MiniRedis
cmake -S . -B build -G Ninja
cmake --build build
```

This produces a Debug build of the application, the tests and the benchmark. Pass `-DMINIREDIS_BUILD_BENCHMARKS=OFF` to skip the benchmark.

## Run

```powershell
.\build\MiniRedis.exe
```

## Example session

```
MiniRedis - In-Memory Key-Value Store
Type HELP for available commands.
miniredis> SET user:1 Alice Smith
OK
miniredis> GET user:1
Alice Smith
miniredis> EXISTS user:2
0
miniredis> SIZE
1
miniredis> DELETE user:1
1
miniredis> GET user:1
(nil)
miniredis> FOO
Error: Unknown command 'FOO'. Type HELP for a list of commands.
miniredis> EXIT
Exiting MiniRedis.
```

## Run the tests

```powershell
ctest --test-dir build --output-on-failure
```

There are 15 CTest entries covering 125 tests:
- 106 unit tests across the four modules;
- 9 stress tests;
- 10 end-to-end scenarios that run the real executable.

All pass in Debug and in a Release build with strict warnings as errors. See [docs/testing.md](docs/testing.md).

## Run the benchmarks

Benchmarks must be built in Release mode:

```powershell
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-release
.\build-release\benchmarks\miniredis_bench.exe --exe build-release\MiniRedis.exe
```

Options:
- `--quick` runs a short smoke test.
- `--only <section>` runs one section: `basic`, `size_clear`, `profiles`, `patterns`, `layers`, `memory` or `executable`.
- `--reps N` sets the number of repetitions.

## Performance highlights

All figures were measured on a single machine (Intel i5-13500H laptop, Windows 11, GCC 16.2, Release build). Results vary by about ±10–20% between runs, and other hardware will differ.

- Storage operations take tens of nanoseconds at 1,000 keys (for example, `GET` ≈ 24 ns), and about 140–610 ns at 1,000,000 keys, where cache misses dominate. `SIZE` takes about 1 ns.
- Memory use is about 100 bytes per entry for short keys and values, plus the size of any key or value longer than 15 characters.
- Phase 14 optimisations:
  - Removed duplicate copies of large `SET` and `GET` values in the parser and processor.
  - Configured the console streams for faster I/O. With piped input, the program processes commands 26–31% faster: about 3 µs instead of 4.2 µs per command. This speeds up application I/O only, not the storage engine itself.

Summary and methodology: [docs/performance.md](docs/performance.md).

## Design decisions

The project uses a layered design with constructor injection from a single composition root (`main.cpp`). Other decisions:
- standard-library types throughout: `std::optional` for missing values, `std::variant` for parse results, `enum class` for command types;
- RAII with no manual memory management;
- errors returned as values rather than thrown;
- single-threaded and volatile by design.

Reasons and trade-offs: [docs/design_decisions.md](docs/design_decisions.md).

## Limitations

MiniRedis does not have:
- persistence (data is lost on exit);
- networking or Redis protocol support;
- concurrency or thread safety;
- TTL or eviction;
- authentication;
- data types other than strings.

Keys typed at the prompt cannot contain spaces. See [docs/limitations_and_future_scope.md](docs/limitations_and_future_scope.md).

## Future scope

Possible next steps, none of them implemented: TTL, LRU eviction, persistence (snapshots or an append-only file), logging, configuration, thread safety, and a network front end with Redis protocol support. Details: [docs/limitations_and_future_scope.md](docs/limitations_and_future_scope.md#future-scope).

## Documentation

| Document | Content |
|---|---|
| [Project overview](docs/project_overview.md) | Purpose, scope, relation to Redis |
| [Architecture](docs/architecture.md) | Layers, command flow, diagrams |
| [Modules](docs/modules.md) | API and behaviour of each module |
| [Commands](docs/commands.md) | Command reference with exact output |
| [Build and installation](docs/build_and_installation.md) | Setup, build options, troubleshooting |
| [Testing](docs/testing.md) | Test suite and how to run it |
| [Performance](docs/performance.md) | Benchmark summary, with links to detailed reports |
| [Design decisions](docs/design_decisions.md) | Decisions and trade-offs |
| [Limitations and future scope](docs/limitations_and_future_scope.md) | What is not supported; possible future work |
| [Project structure](docs/project_structure.md) | Repository layout |
