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
    src/parser/Parser.cpp
    src/processor/CommandProcessor.cpp
    src/storage/StorageEngine.cpp
)

target_include_directories(miniredis_core PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(miniredis_core PRIVATE miniredis_warnings)

# ---------------------------------------------------------------------------
# Application
# ---------------------------------------------------------------------------
add_executable(
    MiniRedis
    src/main.cpp
)

target_link_libraries(MiniRedis PRIVATE miniredis_core miniredis_warnings)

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
