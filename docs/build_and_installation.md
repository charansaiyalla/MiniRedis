# Build and installation

MiniRedis is built with CMake. The commands below were verified on Windows 11 with the MSYS2 MinGW-w64 toolchain, using GCC 16.2.0, CMake 4.4.1, Ninja 1.13.2 and Git 2.50. The project uses only standard C++20 and the standard library, so other C++20 compilers and platforms should work. Only the Windows/GCC workflow has been tested, however.

There is no install step: the build produces executables that you run from the build directory.

## Prerequisites

| Tool | Required version | Notes |
|---|---|---|
| C++ compiler | C++20 support | GCC is used for development. `CMakeLists.txt` also contains MSVC warning flags, but MSVC builds have not been tested. |
| CMake | 3.20 or newer | `cmake_minimum_required(VERSION 3.20)` |
| Ninja | any recent version | The documented workflow uses `-G Ninja`. Other CMake generators should also work but have not been tested. |
| Git | any | To clone the repository |

No third-party libraries are needed; the tests and benchmarks have no external dependencies either.

**Windows (MSYS2).** Install MSYS2, then in an MSYS2 terminal:

```
pacman -S mingw-w64-x86_64-gcc mingw-w64-x86_64-cmake mingw-w64-x86_64-ninja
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
| `MINIREDIS_BUILD_BENCHMARKS` | `ON` | Builds the `miniredis_bench` executable from `benchmarks/`. Turn it off with `-DMINIREDIS_BUILD_BENCHMARKS=OFF` to skip it. It is never part of the test suite. |

The C++ standard is fixed in `CMakeLists.txt` (C++20, required, without compiler extensions). It cannot be changed from the command line. Every target compiles with `-Wall -Wextra -Wpedantic` (or `/W4 /permissive-` with MSVC), through the `miniredis_warnings` interface target. `compile_commands.json` is generated in the build directory for editors and tools.

## Building

Build everything (library, application, tests and, by default, the benchmark):

```powershell
cmake --build build
```

Build individual targets:

| Target | Output |
|---|---|
| `miniredis_core` | Static library with the CLI, Parser, CommandProcessor and StorageEngine |
| `MiniRedis` | The application, `build/MiniRedis.exe` |
| `storage_engine_tests`, `parser_tests`, `command_processor_tests`, `cli_tests`, `stress_tests` | Test executables in `build/` |
| `miniredis_bench` | Benchmark executable, `build/benchmarks/miniredis_bench.exe` (only when `MINIREDIS_BUILD_BENCHMARKS` is `ON`) |

```powershell
cmake --build build --target MiniRedis
cmake --build build-release --target miniredis_bench
```

## Running

```powershell
.\build\MiniRedis.exe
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

## Running tests and benchmarks

Tests:

```powershell
ctest --test-dir build --output-on-failure
```

Benchmarks (Release build):

```powershell
.\build-release\benchmarks\miniredis_bench.exe --exe build-release\MiniRedis.exe
```

Details are in [testing.md](testing.md) and [performance.md](performance.md).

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
