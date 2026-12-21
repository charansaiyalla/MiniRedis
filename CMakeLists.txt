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
# Shared compiler warnings
# ---------------------------------------------------------------------------
# Linked PRIVATE by every target so all of them get the same warning flags.
add_library(miniredis_warnings INTERFACE)

if(MSVC)
    target_compile_options(miniredis_warnings INTERFACE /W4 /permissive-)
else()
    target_compile_options(miniredis_warnings INTERFACE -Wall -Wextra -Wpedantic)
endif()

# ---------------------------------------------------------------------------
# Core library
# ---------------------------------------------------------------------------
# All module code lives here so the application and the tests link against
# the same compiled implementation. Add new module sources to this list.
add_library(
    miniredis_core STATIC
    src/cli/CLI.cpp
    src/parser/CommandTable.cpp
    src/parser/Parser.cpp
    src/processor/CommandProcessor.cpp
    src/storage/StorageEngine.cpp
)

target_include_directories(miniredis_core PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(miniredis_core PRIVATE miniredis_warnings)
# Reported by the INFO command; taken from project(VERSION ...).
target_compile_definitions(miniredis_core PRIVATE MINIREDIS_VERSION="${PROJECT_VERSION}")

# ---------------------------------------------------------------------------
# Application
# ---------------------------------------------------------------------------
add_executable(
    MiniRedis
    src/main.cpp
)

target_link_libraries(MiniRedis PRIVATE miniredis_core miniredis_warnings)

# ---------------------------------------------------------------------------
# Service layer (always built; no third-party dependencies)
# ---------------------------------------------------------------------------
# Thread-safe front end to one engine (MiniRedisService), server settings and
# process memory queries. Used by the HTTP server; tested without a network.
add_library(
    miniredis_service STATIC
    src/server/MiniRedisService.cpp
    src/server/ProcessMemory.cpp
    src/server/ServerConfig.cpp
)

target_link_libraries(miniredis_service PUBLIC miniredis_core PRIVATE miniredis_warnings)
if(WIN32)
    # GetProcessMemoryInfo
    target_link_libraries(miniredis_service PRIVATE psapi)
endif()

# ---------------------------------------------------------------------------
# HTTP server for the web GUI (optional; downloads two header-only libraries)
# ---------------------------------------------------------------------------
# OFF by default so the CLI, tests and benchmarks keep building offline with
# no third-party code. Enable with -DMINIREDIS_BUILD_SERVER=ON.
option(MINIREDIS_BUILD_SERVER "Build the MiniRedisServer HTTP API (downloads cpp-httplib and nlohmann/json)" OFF)
if(MINIREDIS_BUILD_SERVER)
    include(cmake/MiniRedisServerDependencies.cmake)

    add_library(miniredis_http STATIC src/server/HttpServer.cpp)
    target_link_libraries(
        miniredis_http
        PUBLIC miniredis_service
        PRIVATE miniredis_httplib miniredis_json miniredis_warnings
    )

    add_executable(MiniRedisServer src/server_main.cpp)
    target_link_libraries(MiniRedisServer PRIVATE miniredis_http miniredis_warnings)
endif()

# ---------------------------------------------------------------------------
# Benchmarks
# ---------------------------------------------------------------------------
# Measurement harness, kept separate from production code and not part of
# CTest. Build it in Release for meaningful numbers (see benchmarks/).
option(MINIREDIS_BUILD_BENCHMARKS "Build the miniredis_bench executable" ON)
if(MINIREDIS_BUILD_BENCHMARKS)
    add_subdirectory(benchmarks)
endif()

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
# GoogleTest is not configured yet; tests are standalone executables that
# exit non-zero on failure. Run them with: ctest --test-dir build
enable_testing()

add_executable(
    storage_engine_tests
    tests/storage/StorageEngineTest.cpp
)

target_link_libraries(storage_engine_tests PRIVATE miniredis_core miniredis_warnings)

add_test(NAME StorageEngine COMMAND storage_engine_tests)

add_executable(
    parser_tests
    tests/parser/ParserTest.cpp
)

target_link_libraries(parser_tests PRIVATE miniredis_core miniredis_warnings)

add_test(NAME Parser COMMAND parser_tests)

add_executable(
    command_processor_tests
    tests/processor/CommandProcessorTest.cpp
)

target_link_libraries(command_processor_tests PRIVATE miniredis_core miniredis_warnings)
# The INFO test compares against the same project version the library reports.
target_compile_definitions(command_processor_tests PRIVATE MINIREDIS_TEST_VERSION="${PROJECT_VERSION}")

add_test(NAME CommandProcessor COMMAND command_processor_tests)

add_executable(
    cli_tests
    tests/cli/CLITest.cpp
)

target_link_libraries(cli_tests PRIVATE miniredis_core miniredis_warnings)

add_test(NAME CLI COMMAND cli_tests)

add_executable(
    stress_tests
    tests/stress/StressTest.cpp
)

target_link_libraries(stress_tests PRIVATE miniredis_core miniredis_warnings)

add_test(NAME Stress COMMAND stress_tests)

add_executable(
    service_tests
    tests/server/ServiceTest.cpp
)

target_link_libraries(service_tests PRIVATE miniredis_service miniredis_warnings)

add_test(NAME Service COMMAND service_tests)
list(APPEND MINIREDIS_TESTS Service)

if(MINIREDIS_BUILD_SERVER)
    # Starts the real HTTP server in-process on a free loopback port and
    # talks to it with an HTTP client.
    add_executable(
        http_api_tests
        tests/server/HttpApiTest.cpp
    )

    target_link_libraries(
        http_api_tests
        PRIVATE miniredis_http miniredis_httplib miniredis_json miniredis_warnings
    )

    add_test(NAME HttpApi COMMAND http_api_tests)
    list(APPEND MINIREDIS_TESTS HttpApi)
endif()

# End-to-end scenarios: run the real MiniRedis executable with scripted input
# and compare its stdout with an expected transcript (see RunScenario.cmake).
set(MINIREDIS_E2E_SCENARIOS
    a_basic_operations
    b_overwrite
    c_empty_value
    d_error_handling
    e_case_sensitivity
    f_multiple_operations
    g_eof
    h_exit_termination
    i_crlf_line_endings
    j_error_recovery
    k_step2_commands
    l_step2_errors
)

foreach(scenario IN LISTS MINIREDIS_E2E_SCENARIOS)
    set(crlf OFF)
    if(scenario STREQUAL "i_crlf_line_endings")
        set(crlf ON)
    endif()
    add_test(
        NAME E2E.${scenario}
        COMMAND ${CMAKE_COMMAND}
            -DEXE=$<TARGET_FILE:MiniRedis>
            -DSCENARIO=${PROJECT_SOURCE_DIR}/tests/e2e/scenarios/${scenario}
            -DWORK_DIR=${PROJECT_BINARY_DIR}/e2e
            -DCRLF=${crlf}
            -P ${PROJECT_SOURCE_DIR}/tests/e2e/RunScenario.cmake
    )
    list(APPEND MINIREDIS_TESTS E2E.${scenario})
endforeach()

# CTest's default timeout is effectively unlimited, so a regression that made
# the CLI loop forever would hang the whole run. Fail such a test instead.
set_tests_properties(
    StorageEngine Parser CommandProcessor CLI Stress ${MINIREDIS_TESTS}
    PROPERTIES TIMEOUT 60
)
