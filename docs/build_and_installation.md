# Build and installation

MiniRedis is built with CMake. The commands below were verified on Windows 11 with the MSYS2 MinGW-w64 toolchain, using GCC 16.2.0, CMake 4.4.1, Ninja 1.13.2 and Git 2.50. The project uses standard C++20, the standard library and libsodium, so other C++20 compilers and platforms should work. Two workflows have been tested: Windows with MSYS2 GCC, and Linux in an `ubuntu:24.04` container (GCC 13.2) with the steps below, which are the ones the `Dockerfile` runs ([testing.md](testing.md#linux-and-docker)).

There is no install step: the build produces executables that you run from the build directory.

## Prerequisites

| Tool | Required version | Notes |
|---|---|---|
| C++ compiler | C++20 support | GCC is used for development. `CMakeLists.txt` also contains MSVC warning flags, but MSVC builds have not been tested. |
| CMake | 3.20 or newer | `cmake_minimum_required(VERSION 3.20)` |
| Ninja | any recent version | The documented workflow uses `-G Ninja`. Other CMake generators should also work but have not been tested. |
| Git | any | To clone the repository |
| libsodium | 1.0.18 or newer | Password hashing (Argon2id) and secure random numbers for authentication ([security.md](security.md#11-why-libsodium)). MSYS2: `pacman -S mingw-w64-x86_64-libsodium`; Debian/Ubuntu: `apt install libsodium-dev`; macOS: `brew install libsodium`. CMake stops with these instructions if it is missing. |

libsodium is the only required third-party library. The tests and benchmarks need nothing else. The optional HTTP server downloads two header-only libraries (see below).

**Windows (MSYS2).** Install MSYS2, then in an MSYS2 terminal:

```
pacman -S mingw-w64-x86_64-gcc mingw-w64-x86_64-cmake mingw-w64-x86_64-ninja mingw-w64-x86_64-libsodium
```

Add `C:\msys64\mingw64\bin` to your `PATH`, so that `g++`, `cmake` and `ninja` are found and the built programs can load the GCC runtime DLLs. For the current PowerShell session only:

```powershell
$env:Path = "C:\msys64\mingw64\bin;" + $env:Path
```

Check the tools:

```powershell
g++ --version
cmake --version
ninja --version
```

**Linux (Debian/Ubuntu; tested in an Ubuntu 24.04 container).** The same packages the `Dockerfile` installs:

```bash
sudo apt-get install -y g++ cmake ninja-build git libsodium-dev
git clone https://github.com/charansaiyalla/MiniRedis.git && cd MiniRedis
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
./build/MiniRedisTcpServer            # Ctrl+C stops it gracefully
```

GCC 11 or newer (Ubuntu 22.04+) is needed for C++20. The POSIX code paths (sockets, signals, `fsync`, file locks, process control in the tests) were built and every test passed on Linux, including the E2E transcript tests, the multi-process cluster tests, and ThreadSanitizer and AddressSanitizer builds ([testing.md](testing.md#linux-and-docker)).

**Docker.** `docker build -t miniredis:local .` builds the image (the build runs the tests); see [deployment.md](deployment.md) for a single container and for the three-node Compose cluster. Both were run with Docker Desktop. Compiling uses 4 jobs (`--build-arg BUILD_JOBS=8` for more on a builder with more memory).

## Getting the source

```powershell
git clone https://github.com/charansaiyalla/MiniRedis.git
cd MiniRedis
```

## Configuring

The project is configured into a separate build directory. With a single-configuration generator such as Ninja, `CMakeLists.txt` uses **Debug** if no build type is given.

Debug build (directory `build`):

```powershell
cmake -S . -B build -G Ninja
```

Release build (directory `build-release`, used for benchmarking):

```powershell
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release
```

`build/` and `build-*/` directories are ignored by Git.

### CMake options and settings

| Setting | Default | Effect |
|---|---|---|
| `CMAKE_BUILD_TYPE` | `Debug` (set by the project when empty) | `Debug`: no optimisation, with debug info. `Release`: `-O3 -DNDEBUG` with GCC. |
| `MINIREDIS_BUILD_BENCHMARKS` | `ON` | Builds the `miniredis_bench`, `miniredis_concurrency_bench`, `miniredis_threadpool_bench` and `miniredis_tcp_bench` executables from `benchmarks/`. Turn it off with `-DMINIREDIS_BUILD_BENCHMARKS=OFF` to skip it. It is never part of the test suite. |
| `MINIREDIS_BUILD_SERVER` | `OFF` | Builds `MiniRedisServer`, the HTTP API for the web GUI, and its `HttpApi` test. Configuring downloads two header-only libraries, so it needs internet access the first time. See [Web GUI and HTTP server](#web-gui-and-http-server). |

The C++ standard is fixed in `CMakeLists.txt` (C++20, required, without compiler extensions). It cannot be changed from the command line. Every target compiles with `-Wall -Wextra -Wpedantic` (or `/W4 /permissive-` with MSVC), through the `miniredis_warnings` interface target. `compile_commands.json` is generated in the build directory for editors and tools.

## Building

Build everything (library, application, tests and, by default, the benchmark):

```powershell
cmake --build build
```

Build individual targets:

| Target | Output |
|---|---|
| `miniredis_core` | Static library with the CLI, Parser, CommandProcessor, StorageEngine, ExpiryWorker, memory-limit parsing and the ThreadPool; links the platform thread library |
| `MiniRedis` | The application, `build/MiniRedis.exe` |
| `storage_engine_tests`, `parser_tests`, `command_processor_tests`, `cli_tests`, `concurrency_tests`, `thread_pool_tests`, `stress_tests` | Test executables in `build/` |
| `miniredis_bench`, `miniredis_concurrency_bench`, `miniredis_threadpool_bench`, `miniredis_tcp_bench` | Benchmark executables in `build/benchmarks/` (only when `MINIREDIS_BUILD_BENCHMARKS` is `ON`) |
| `miniredis_service`, `service_tests` | Service layer used by the servers, and its tests (always built; no third-party code) |
| `miniredis_net`, `line_protocol_tests`, `tcp_server_tests`, `resp_protocol_tests` | Sockets, line protocol, RESP codec, TCP server and client, and their tests (always built; no third-party code; links `ws2_32` on Windows) |
| `miniredis_client`, `resp_server_tests` | The RESP client library and its tests against a real server |
| `MiniRedisTcpServer`, `MiniRedisClient` | The TCP server (line protocol and RESP) and the interactive TCP client |
| `MiniRedisServer`, `http_api_tests` | HTTP server (which also runs the TCP server) and its API tests (only when `MINIREDIS_BUILD_SERVER` is `ON`) |

```powershell
cmake --build build --target MiniRedis
cmake --build build-release --target miniredis_bench
```

## Running

```powershell
.\build\MiniRedis.exe

# With a memory limit (bytes, or kb/mb/gb; unset or 0 = no limit):
$env:MINIREDIS_MAX_MEMORY = "64mb"; .\build\MiniRedis.exe
Remove-Item Env:MINIREDIS_MAX_MEMORY
```

Expected startup output:

```
MiniRedis - In-Memory Key-Value Store
Type HELP for available commands.
miniredis> 
```

Type commands at the prompt (see [commands.md](commands.md)). The program ends on `EXIT` or at end of input (Ctrl+Z then Enter on Windows, Ctrl+D on Unix-like systems). You can also redirect input from a file:

```powershell
Get-Content commands.txt | .\build\MiniRedis.exe
```

### TCP server and client

```powershell
# Terminal 1: serve one database: line protocol on 127.0.0.1:6380, RESP on 127.0.0.1:6381 (Ctrl+C stops it)
.\build\MiniRedisTcpServer.exe

# Terminal 2: interactive client over RESP (optional arguments: [--line] host port)
.\build\MiniRedisClient.exe
```

The server prints its address, worker count and connection limit at startup. Settings come from `MINIREDIS_TCP_HOST`, `MINIREDIS_TCP_PORT`, `MINIREDIS_TCP_WORKERS`, `MINIREDIS_TCP_MAX_CONNECTIONS`, `MINIREDIS_TCP_MAX_LINE`, `MINIREDIS_TCP_IDLE_TIMEOUT`, `MINIREDIS_RESP_PORT` and `MINIREDIS_MAX_MEMORY`; see [networking.md](networking.md#3-configuration) and [protocol.md](protocol.md#5-configuration). If the port is in use, the server exits with an error naming it. Choose another with `$env:MINIREDIS_TCP_PORT = "7000"`.

## Running tests and benchmarks

Tests:

```powershell
ctest --test-dir build --output-on-failure
```

Benchmarks (Release build):

```powershell
.\build-release\benchmarks\miniredis_bench.exe --exe build-release\MiniRedis.exe
.\build-release\benchmarks\miniredis_threadpool_bench.exe
.\build-release\benchmarks\miniredis_tcp_bench.exe
```

Details are in [testing.md](testing.md) and [performance.md](performance.md).

## Web GUI and HTTP server

The web GUI needs two programs: `MiniRedisServer` (C++) and the frontend in `web/` (Node.js).

### Backend: MiniRedisServer

```powershell
cmake -S . -B build-server -G Ninja -DMINIREDIS_BUILD_SERVER=ON
cmake --build build-server
.\build-server\MiniRedisServer.exe
```

Expected output (the worker count depends on the machine):

```
TCP line protocol on 127.0.0.1:6380 (16 worker threads, at most 1024 connections)
RESP protocol on 127.0.0.1:6381 (16 worker threads, at most 1024 connections)
MiniRedisServer listening on http://127.0.0.1:8080
Allowed browser origins: http://localhost:5173 http://127.0.0.1:5173
Memory limit: none
Persistence: off (data is kept in memory only and lost when the server stops; MINIREDIS_PERSISTENCE=on keeps it)
Press Ctrl+C to stop.
```

The HTTP API and the TCP port serve the same database: a key set with `MiniRedisClient` appears in the web GUI, and the reverse. Press Ctrl+C to stop it. Settings come from environment variables; see [api.md](api.md#configuration) and, for TCP, [networking.md](networking.md#3-configuration). If port 6380 or 6381 is taken, the server exits with an error naming it; set `MINIREDIS_TCP_PORT` / `MINIREDIS_RESP_PORT` to another port, or `MINIREDIS_TCP_ENABLED=0` / `MINIREDIS_RESP_ENABLED=0`. In PowerShell:

```powershell
$env:PORT = "9000"; .\build-server\MiniRedisServer.exe
```

About the two libraries:

- Configuring with the option downloads [cpp-httplib](https://github.com/yhirose/cpp-httplib) 0.72.0 and [nlohmann/json](https://github.com/nlohmann/json) 3.12.0 into `build-server/_deps/`. Each file is checked against a pinned SHA-256 hash. The pins are in `cmake/MiniRedisServerDependencies.cmake`. For an offline build, place the two files at the paths named there.
- Both are compiled as system headers, so the project's strict warning flags apply only to MiniRedis code.
- cpp-httplib's README lists MinGW as "neither supported nor tested". With MinGW-w64 GCC 16.2, the project builds it with `_WIN32_WINNT=0x0A00` (Windows 10 APIs), `NOGDI`, `WIN32_LEAN_AND_MEAN` and `NOMINMAX`, and links `ws2_32`. `NOGDI` is needed because the Windows GDI header defines an `ERROR` macro that would clash with `CommandStatus::ERROR`. All API tests pass with this setup.
- On Linux, the Dockerfile builds the server with Ubuntu 24.04's GCC 13.2; that build and its tests pass (run with Docker Desktop on the development machine).

### Frontend: web/

Requires Node.js 22.18 or newer (verified with 22.20) and npm.

```powershell
cd web
npm ci          # exact versions from package-lock.json
npm run dev     # http://localhost:5173
```

Other scripts:
- `npm run build`: strict type-check, then a production build in `web/dist/`;
- `npm test`: unit tests;
- `npm run typecheck`: the type-check alone.

The API address is read from `VITE_API_BASE_URL` (see `web/.env.example`) and defaults to `http://localhost:8080`. More: [web_gui.md](web_gui.md). Deployment: [deployment.md](deployment.md).

## Troubleshooting

| Problem | Cause and fix |
|---|---|
| `'g++' is not recognized` or CMake reports `No CMAKE_CXX_COMPILER could be found` | The compiler is not on `PATH`. Add `C:\msys64\mingw64\bin`, or install a C++20 compiler. If a configure attempt failed, delete the build directory, because CMake caches the compiler it found. |
| `'cmake' is not recognized` | Install CMake 3.20+ (e.g. through MSYS2 as above) and add it to `PATH`. |
| `CMake was unable to find a build program corresponding to "Ninja"` | Install Ninja and add it to `PATH`, or choose another generator, e.g. `-G "MinGW Makefiles"` (untested). |
| `CMake 3.20 or higher is required` | Upgrade CMake. |
| Configuration errors after switching compiler or generator | Delete the build directory (`Remove-Item -Recurse -Force build`) and configure again. |
| `MiniRedis.exe` exits immediately without output, or Windows reports that `libstdc++-6.dll` or `libgcc_s_seh-1.dll` was not found | GCC (MinGW) builds link the C++ runtime dynamically, so these DLLs must be found at run time. Add `C:\msys64\mingw64\bin` to `PATH` in the shell where you run the program. Copying the DLLs next to the executable also works. |
| A test fails | Run `ctest --test-dir build --output-on-failure` to see the failing checks. For an E2E test, the actual output is saved as `build/e2e/<scenario>.actual`. See [testing.md](testing.md#inspecting-results). |
| Benchmark numbers look very slow | Make sure you are running the Release build. The benchmark prints the build type, and flags it when `NDEBUG` is not defined. |
