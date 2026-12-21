# Third-party headers for the HTTP server (only used when
# MINIREDIS_BUILD_SERVER is ON). Both are single-header, MIT-licensed
# libraries, downloaded once at configure time and verified against a pinned
# SHA-256 hash, so every build uses exactly the same code.
#
#   cpp-httplib  https://github.com/yhirose/cpp-httplib  (HTTP server/client)
#   nlohmann/json https://github.com/nlohmann/json        (JSON)
#
# Offline builds: put the two files at the paths below (inside the build
# directory) before configuring; a file that already matches its hash is not
# downloaded again.

set(MINIREDIS_HTTPLIB_VERSION "0.72.0")
set(MINIREDIS_HTTPLIB_SHA256 "f80415b523826eba32ce12cbcea998e90b0af70074216335baa1b61c677e5ed6")
set(MINIREDIS_JSON_VERSION "3.12.0")
set(MINIREDIS_JSON_SHA256 "aaf127c04cb31c406e5b04a63f1ae89369fccde6d8fa7cdda1ed4f32dfc5de63")

set(MINIREDIS_DEPS_DIR "${PROJECT_BINARY_DIR}/_deps")
set(httplib_header "${MINIREDIS_DEPS_DIR}/httplib/include/httplib.h")
set(json_header "${MINIREDIS_DEPS_DIR}/json/include/nlohmann/json.hpp")

function(miniredis_download_header url destination sha256)
    file(DOWNLOAD "${url}" "${destination}"
        EXPECTED_HASH SHA256=${sha256}
        TLS_VERIFY ON
        STATUS status)
    list(GET status 0 code)
    if(NOT code EQUAL 0)
        list(GET status 1 message)
        message(FATAL_ERROR
            "Could not download ${url}: ${message}\n"
            "Place the file at ${destination} manually for an offline build.")
    endif()
endfunction()

miniredis_download_header(
    "https://raw.githubusercontent.com/yhirose/cpp-httplib/v${MINIREDIS_HTTPLIB_VERSION}/httplib.h"
    "${httplib_header}" "${MINIREDIS_HTTPLIB_SHA256}")
miniredis_download_header(
    "https://github.com/nlohmann/json/releases/download/v${MINIREDIS_JSON_VERSION}/json.hpp"
    "${json_header}" "${MINIREDIS_JSON_SHA256}")

# Header-only targets. SYSTEM: warnings from third-party code are not
# reported, so the project's strict warning flags stay meaningful.
add_library(miniredis_httplib INTERFACE)
target_include_directories(miniredis_httplib SYSTEM INTERFACE "${MINIREDIS_DEPS_DIR}/httplib/include")
find_package(Threads REQUIRED)
target_link_libraries(miniredis_httplib INTERFACE Threads::Threads)
if(WIN32)
    # cpp-httplib uses Windows 8+ APIs; MinGW defaults to an older target.
    # Its README lists MinGW as "neither supported nor tested"; it builds and
    # passes this project's tests with GCC/MinGW-w64 when targeting Windows 10.
    # NOGDI keeps the Windows headers from declaring the GDI API, whose ERROR
    # macro would break miniredis::processor::CommandStatus::ERROR (the GDI
    # header is reached through wincrypt.h, so WIN32_LEAN_AND_MEAN alone is not
    # enough). NOMINMAX keeps the min/max macros from breaking std::min/max.
    target_compile_definitions(
        miniredis_httplib INTERFACE _WIN32_WINNT=0x0A00 WIN32_LEAN_AND_MEAN NOMINMAX NOGDI
    )
    target_link_libraries(miniredis_httplib INTERFACE ws2_32)
endif()

add_library(miniredis_json INTERFACE)
target_include_directories(miniredis_json SYSTEM INTERFACE "${MINIREDIS_DEPS_DIR}/json/include")
