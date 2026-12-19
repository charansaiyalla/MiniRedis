# Project structure

This tree shows every file tracked in the repository, except the 20 end-to-end scenario files (summarised) and the `.gitkeep` placeholders. Build directories are generated locally and ignored by Git.

```
MiniRedis/
├── CMakeLists.txt                  Build definition: library, app, tests, E2E scenarios
├── README.md                       Project entry point
├── .gitignore                      Ignores build output, IDE files and binaries
├── include/                        Public headers, one directory per module
│   ├── cli/CLI.hpp
│   ├── parser/Parser.hpp
│   ├── processor/CommandProcessor.hpp
│   └── storage/StorageEngine.hpp
├── src/                            Implementation, mirroring include/
│   ├── cli/CLI.cpp
│   ├── parser/Parser.cpp
│   ├── processor/CommandProcessor.cpp
│   ├── storage/StorageEngine.cpp
│   └── main.cpp                    Composition root of the MiniRedis executable
├── tests/
│   ├── cli/CLITest.cpp             CLI unit tests (in-memory streams)
│   ├── parser/ParserTest.cpp       Parser unit tests
│   ├── processor/CommandProcessorTest.cpp
│   ├── storage/StorageEngineTest.cpp
│   ├── stress/StressTest.cpp       Large and long workloads
│   └── e2e/
│       ├── RunScenario.cmake       Runs the real executable and compares output
│       └── scenarios/              10 scenarios: <name>.in + <name>.expected
├── benchmarks/
│   ├── CMakeLists.txt              miniredis_bench target
│   └── Benchmark.cpp               Benchmark harness (not part of CTest)
└── docs/                           Documentation (see below)
    └── benchmark_results/          Baseline and comparison reports
```

## Directories

| Path | Purpose |
|---|---|
| `include/` | Public interface of each module. Code includes headers relative to this directory, e.g. `#include "parser/Parser.hpp"`; the `miniredis_core` target exports it as a public include directory. |
| `src/` | One `.cpp` per module, compiled into the static library `miniredis_core`, plus `main.cpp` for the `MiniRedis` executable. Module-internal helpers live in unnamed namespaces here, not in the headers. |
| `include/<module>/`, `src/<module>/` | `cli` (interactive loop), `parser` (text → `Command`), `processor` (executes commands), `storage` (the key-value store). Each module uses the namespace `miniredis::<module>`. |
| `tests/<module>/` | One standalone unit-test executable per module, registered with CTest. |
| `tests/stress/` | Correctness at scale. It prints timings but asserts none. |
| `tests/e2e/` | End-to-end tests of the built executable: a CMake script runner and the scenario files. |
| `benchmarks/` | The performance harness, built only when `MINIREDIS_BUILD_BENCHMARKS` is `ON` (the default) and never run by CTest. |
| `docs/` | All detailed documentation. |
| `docs/benchmark_results/` | Recorded benchmark output and before/after comparisons from Phase 14. |

Several directories also contain an empty `.gitkeep` file: the four module directories under `include/` and `src/`, the four unit-test directories under `tests/`, and `docs/`. These are left over from the initial project skeleton, when the directories were still empty.

## Top-level files

| File | Purpose |
|---|---|
| `CMakeLists.txt` | Sets C++20; defines `miniredis_warnings` (shared warning flags), `miniredis_core`, `MiniRedis`, the five test executables and the ten E2E tests; adds `benchmarks/` when the benchmark option is enabled. |
| `README.md` | Overview and quick start, with links into `docs/`. |
| `.gitignore` | Ignores `build/`, `build-*/`, `cmake-build-*/`, `out/`, CMake/CTest output, editor folders, and compiled files (`*.exe`, `*.o`, `*.a`, `*.dll`, …). |

## Documentation files

| File | Content |
|---|---|
| [project_overview.md](project_overview.md) | What MiniRedis is, scope, relation to Redis |
| [architecture.md](architecture.md) | Layers, command flow, diagrams, design principles |
| [modules.md](modules.md) | Per-module API and behaviour reference |
| [commands.md](commands.md) | Command syntax and exact output |
| [build_and_installation.md](build_and_installation.md) | Prerequisites, build, run, troubleshooting |
| [testing.md](testing.md) | Test suite and how to run it |
| [performance.md](performance.md) | Summary of the performance work |
| [design_decisions.md](design_decisions.md) | Decisions and trade-offs |
| [limitations_and_future_scope.md](limitations_and_future_scope.md) | Current limitations; possible future work |
| [project_structure.md](project_structure.md) | This file |
| [documentation_plan.md](documentation_plan.md) | Phase 15 documentation audit and plan |
| [performance_metrics.md](performance_metrics.md), [benchmark_plan.md](benchmark_plan.md), [performance_analysis.md](performance_analysis.md), [bottleneck_analysis.md](bottleneck_analysis.md) | Detailed Phase 14 performance documents |
| [benchmark_results/baseline.md](benchmark_results/baseline.md), [benchmark_results/comparison.md](benchmark_results/comparison.md) | Recorded benchmark results |

## Generated directories (not in Git)

| Directory | Created by |
|---|---|
| `build/` | `cmake -S . -B build -G Ninja` (Debug) |
| `build-release/` | `cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release` |
| `build/e2e/` | E2E tests: the input fed to the program, and the actual output of failed scenarios |
| `build/Testing/` | CTest logs |
