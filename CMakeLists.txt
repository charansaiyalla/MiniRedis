cmake_minimum_required(VERSION 3.20)

project(
    MiniRedis
    VERSION 1.0.0
    DESCRIPTION "Educational Redis-like in-memory database"
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Generate compile_commands.json for editors / clang tooling (git-ignored).
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Single-config generators (Ninja, Makefiles) default to an empty build type,
# which means no debug info and no optimisation. Default to Debug instead.
if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

# ---------------------------------------------------------------------------
# Application
# ---------------------------------------------------------------------------
# When module sources (src/cli, src/parser, src/processor, src/storage) are
# added, move them into a library target (e.g. miniredis_core) that both this
# executable and the test executable link against. main.cpp stays here.
add_executable(
    MiniRedis
    src/main.cpp
)

target_include_directories(MiniRedis PRIVATE ${PROJECT_SOURCE_DIR}/include)

if(MSVC)
    target_compile_options(MiniRedis PRIVATE /W4 /permissive-)
else()
    target_compile_options(MiniRedis PRIVATE -Wall -Wextra -Wpedantic)
endif()

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
# GoogleTest is not configured yet. When it is added (e.g. via FetchContent),
# call enable_testing() and add_subdirectory(tests) here.
