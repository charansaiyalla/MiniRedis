# MiniRedis

A production-style educational implementation of an in-memory key-value database inspired by Redis.

## Overview

MiniRedis is built from scratch in Modern C++20 to understand how high-performance storage engines are designed and implemented.

This project focuses on software engineering principles, clean architecture, modular design, testing, and performance rather than simply recreating Redis commands.

## Project Goals

- Learn storage engine internals
- Understand software architecture
- Practice modern C++20
- Build a production-style codebase
- Follow professional Git workflow
- Implement persistence, TTL, and LRU incrementally

## Planned Features

- SET
- GET
- DELETE
- EXISTS
- SIZE
- CLEAR
- HELP
- TTL (Future)
- LRU Eviction (Future)
- Persistence (Future)
- Logging (Future)

## Technologies

- C++20
- CMake (3.20+) with Ninja
- GCC (MinGW-w64 via MSYS2 on Windows)
- Git
- GoogleTest (Later)

## Repository Structure

```
MiniRedis/
│
├── benchmarks/           Performance benchmark harness (not part of the test suite)
├── docs/                 Design notes, performance analysis, benchmark results
├── include/
│   ├── cli/
│   ├── parser/
│   ├── processor/
│   └── storage/
├── src/
│   ├── cli/
│   ├── parser/
│   ├── processor/
│   ├── storage/
│   └── main.cpp
├── tests/
│   ├── cli/
│   ├── e2e/              End-to-end scenarios run against the real executable
│   ├── parser/
│   ├── processor/
│   ├── storage/
│   └── stress/
├── README.md
├── CMakeLists.txt
└── .gitignore
```

## Building

```
cmake -S . -B build -G Ninja
cmake --build build
./build/MiniRedis
```

Run the tests (unit, stress and end-to-end):

```
ctest --test-dir build --output-on-failure
```

## Performance

Benchmarks live in `benchmarks/` and are built as a separate executable, `miniredis_bench`. CTest does not run it. Build it in Release mode for meaningful numbers:

```
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-release
build-release/benchmarks/miniredis_bench --exe build-release/MiniRedis.exe
```

Use `--quick` for a short smoke run and `--only <section>` to run a single section.

These results come from one machine: an Intel i5-13500H laptop running Windows 11, with GCC 16.2 and a Release build. On this machine, results vary by about ±10–20% from run to run, and other hardware will give different numbers. The table shows the median time per storage operation, using 8-byte keys and values accessed in random order:

| Operation | 1,000 keys | 1,000,000 keys |
|---|---:|---:|
| `SET` new key | ≈ 90 ns | ≈ 610 ns |
| `GET` existing key | ≈ 24 ns | ≈ 190 ns |
| `EXISTS` existing key | ≈ 21 ns | ≈ 174 ns |
| `DELETE` existing key | ≈ 55 ns | ≈ 436 ns |
| `SIZE` | ≈ 1 ns | ≈ 1 ns |

The interactive program is limited by console I/O: about 3 µs per command when input is piped from a file. Each entry with short keys and values uses about 100 bytes of memory. A key or value longer than 15 characters adds its own size on top of that.

Details and methodology:
- [Performance metrics](docs/performance_metrics.md) and [benchmark plan](docs/benchmark_plan.md)
- [Baseline results](docs/benchmark_results/baseline.md) and [before/after comparison](docs/benchmark_results/comparison.md)
- [Performance analysis](docs/performance_analysis.md) and [bottleneck analysis](docs/bottleneck_analysis.md)

## Status

🚧 Under Development. The core commands (SET, GET, DELETE, EXISTS, SIZE, CLEAR, HELP and EXIT) work in an interactive command-line program. They are covered by unit, stress and end-to-end tests, and have been benchmarked. TTL, LRU eviction and persistence are planned for later phases.
