# Project structure

This tree shows every file tracked in the repository, except the 24 end-to-end scenario files (summarised), the web GUI's source files (summarised here, listed in [web_gui.md](web_gui.md#code-layout-web)) and the `.gitkeep` placeholders. Build directories are generated locally and ignored by Git.

```
MiniRedis/
├── CMakeLists.txt                  Build definition: library, app, service, server, tests, E2E scenarios
├── README.md                       Project entry point
├── Dockerfile                      Container image for MiniRedisServer (Render)
├── .dockerignore                   Keeps the Docker build context to the C++ sources
├── .gitignore                      Ignores build output, IDE files and binaries
├── cmake/
│   └── MiniRedisServerDependencies.cmake   Pinned download of cpp-httplib and nlohmann/json
├── include/                        Public headers, one directory per module
│   ├── cli/CLI.hpp
│   ├── parser/Parser.hpp            CommandType, Command, ParseError, Parser
│   ├── parser/CommandTable.hpp      The 18 commands: name, argument rule, usage, summary
│   ├── processor/CommandProcessor.hpp
│   ├── storage/StorageEngine.hpp
│   └── server/
│       ├── MiniRedisService.hpp    Thread-safe front end to one engine (no HTTP)
│       ├── ServerConfig.hpp        Server settings from environment variables
│       └── HttpServer.hpp          JSON HTTP API (implementation hides cpp-httplib)
├── src/                            Implementation, mirroring include/
│   ├── cli/CLI.cpp
│   ├── parser/Parser.cpp
│   ├── parser/CommandTable.cpp
│   ├── processor/CommandProcessor.cpp
│   ├── storage/StorageEngine.cpp
│   ├── server/
│   │   ├── MiniRedisService.cpp
│   │   ├── ProcessMemory.cpp       OS process memory (Windows / Linux)
│   │   ├── ServerConfig.cpp
│   │   └── HttpServer.cpp          Routes, JSON, CORS, error responses
│   ├── main.cpp                    Composition root of the MiniRedis executable
│   └── server_main.cpp             Composition root of the MiniRedisServer executable
├── tests/
│   ├── cli/CLITest.cpp             CLI unit tests (in-memory streams)
│   ├── parser/ParserTest.cpp       Parser unit tests
│   ├── processor/CommandProcessorTest.cpp
│   ├── storage/StorageEngineTest.cpp
│   ├── server/
│   │   ├── ServiceTest.cpp         Service layer and configuration (no network)
│   │   └── HttpApiTest.cpp         Real HTTP server on a loopback port (server option only)
│   ├── stress/StressTest.cpp       Large and long workloads
│   └── e2e/
│       ├── RunScenario.cmake       Runs the real executable and compares output
│       └── scenarios/              10 scenarios: <name>.in + <name>.expected
├── benchmarks/
│   ├── CMakeLists.txt              miniredis_bench target
│   └── Benchmark.cpp               Benchmark harness (not part of CTest)
├── web/                            Web GUI: React + TypeScript + Vite (see docs/web_gui.md)
│   ├── package.json, package-lock.json, tsconfig.json, vite.config.ts, index.html
│   ├── .env.example                VITE_API_BASE_URL
│   ├── .gitignore                  node_modules/, dist/, local .env files
│   ├── public/favicon.svg
│   └── src/                        api/, hooks/, lib/, components/, App.tsx, main.tsx, styles.css
└── docs/                           Documentation (see below)
    └── benchmark_results/          Baseline and comparison reports
```

## Directories

| Path | Purpose |
|---|---|
| `include/` | Public interface of each module. Code includes headers relative to this directory, e.g. `#include "parser/Parser.hpp"`; the `miniredis_core` target exports it as a public include directory. |
| `src/` | One `.cpp` per module, compiled into the static library `miniredis_core`, plus `main.cpp` for the `MiniRedis` executable. Module-internal helpers live in unnamed namespaces here, not in the headers. |
| `include/<module>/`, `src/<module>/` | `cli` (interactive loop), `parser` (text → `Command`), `processor` (executes commands), `storage` (the key-value store), `server` (service layer and HTTP API for the web GUI). Each module uses the namespace `miniredis::<module>`. |
| `cmake/` | CMake helpers. Currently only the pinned download of the HTTP server's header-only libraries, used when `MINIREDIS_BUILD_SERVER` is `ON`. |
| `web/` | The web GUI, a separate Node.js project. It talks to `MiniRedisServer` only through the HTTP API. |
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
| `CMakeLists.txt` | Sets C++20; defines `miniredis_warnings` (shared warning flags), `miniredis_core`, `MiniRedis`, `miniredis_service`, the test executables and the twelve E2E tests; with `MINIREDIS_BUILD_SERVER=ON` also `miniredis_http`, `MiniRedisServer` and `http_api_tests`; adds `benchmarks/` when the benchmark option is enabled. |
| `Dockerfile`, `.dockerignore` | Two-stage Ubuntu image that builds and tests `MiniRedisServer` and runs it as an unprivileged user ([deployment.md](deployment.md)). |
| `README.md` | Overview and quick start, with links into `docs/`. |
| `.gitignore` | Ignores `build/`, `build-*/`, `cmake-build-*/`, `out/`, CMake/CTest output, editor folders, and compiled files (`*.exe`, `*.o`, `*.a`, `*.dll`, …). |

## Documentation files

| File | Content |
|---|---|
| [project_overview.md](project_overview.md) | What MiniRedis is, scope, relation to Redis |
| [architecture.md](architecture.md) | Layers, command flow, diagrams, design principles |
| [modules.md](modules.md) | Per-module API and behaviour reference |
| [commands.md](commands.md) | Command syntax and exact output |
| [web_gui.md](web_gui.md) | The web GUI: sections, state, code layout, local use |
| [api.md](api.md) | HTTP API reference |
| [deployment.md](deployment.md) | Deploying the frontend (Vercel) and backend (Render, Docker) |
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
| `build-server/` | `cmake -S . -B build-server -G Ninja -DMINIREDIS_BUILD_SERVER=ON`; the downloaded libraries are in `build-server/_deps/` |
| `web/node_modules/` | `npm ci` in `web/` |
| `web/dist/` | `npm run build` in `web/` |
