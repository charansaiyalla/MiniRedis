# Benchmark harness (Phase 14). Measurement only: deliberately not registered
# with CTest, and it contains no timing assertions. See docs/benchmark_plan.md.
#
#   cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release
#   cmake --build build-release --target miniredis_bench
#   build-release/benchmarks/miniredis_bench --exe build-release/MiniRedis.exe

add_executable(
    miniredis_bench
    Benchmark.cpp
)

target_link_libraries(miniredis_bench PRIVATE miniredis_core miniredis_warnings)

# Recorded in the benchmark output so results always state their build type.
target_compile_definitions(miniredis_bench PRIVATE MINIREDIS_BENCH_BUILD_TYPE="$<CONFIG>")

if(WIN32)
    # GetProcessMemoryInfo, used for the process memory measurements.
    target_link_libraries(miniredis_bench PRIVATE psapi)
endif()

# Step 5: cost of the engine's lock and multithreaded throughput.
add_executable(
    miniredis_concurrency_bench
    ConcurrencyBenchmark.cpp
)
target_link_libraries(miniredis_concurrency_bench PRIVATE miniredis_core miniredis_warnings)

# ThreadPool: task overhead, scaling and queue pressure.
add_executable(
    miniredis_threadpool_bench
    ThreadPoolBenchmark.cpp
)
target_link_libraries(miniredis_threadpool_bench PRIVATE miniredis_core miniredis_warnings)

# TCP server: connection set-up, latency percentiles, throughput, saturation.
add_executable(
    miniredis_tcp_bench
    TcpBenchmark.cpp
)
target_link_libraries(miniredis_tcp_bench PRIVATE miniredis_net miniredis_warnings)
