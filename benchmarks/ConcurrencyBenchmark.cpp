// Locking cost and multithreaded throughput of StorageEngine (Step 5).
// Measurement only: not registered with CTest, no timing assertions. See
// docs/performance.md for how it was run and what the numbers mean.
//
//   cmake --build build-release --target miniredis_concurrency_bench
//   build-release/benchmarks/miniredis_concurrency_bench [--single-only]
//
// Single-threaded sections use only set/get/incrementBy, which exist in every
// version of the engine, so the same file can be compiled against an older
// engine (with MINIREDIS_BENCH_SINGLE_ONLY defined, since an engine without
// a lock must not be shared between threads) to compare before and after.
// Every figure is the median of kRuns runs.

#include "storage/StorageEngine.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#ifndef MINIREDIS_BENCH_SINGLE_ONLY
#include <latch>
#endif

using miniredis::storage::StorageEngine;
using Clock = std::chrono::steady_clock;

namespace {

constexpr int kRuns = 5;
constexpr int kOps = 400'000;

std::vector<std::string> makeKeys(int count, const std::string& prefix)
{
    std::vector<std::string> keys;
    keys.reserve(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) {
        keys.push_back(prefix + std::to_string(i));
    }
    return keys;
}

template <typename F> double medianOpsPerSecond(long long opsPerRun, F run)
{
    std::vector<double> rates;
    for (int r = 0; r < kRuns; ++r) {
        const auto start = Clock::now();
        run();
        const std::chrono::duration<double> elapsed = Clock::now() - start;
        rates.push_back(static_cast<double>(opsPerRun) / elapsed.count());
    }
    std::sort(rates.begin(), rates.end());
    return rates[rates.size() / 2];
}

void report(const std::string& name, double opsPerSecond)
{
    std::cout << std::left << std::setw(44) << name << std::right << std::setw(14) << std::fixed
              << std::setprecision(0) << opsPerSecond << " ops/s\n";
}

void singleThreaded()
{
    const auto keys = makeKeys(kOps, "key:");
    report("1 thread  SET (new keys)", medianOpsPerSecond(kOps, [&] {
               StorageEngine store;
               for (const auto& key : keys) {
                   store.set(key, "value");
               }
           }));
    StorageEngine filled;
    for (const auto& key : keys) {
        filled.set(key, "value");
    }
    report("1 thread  GET (hits)", medianOpsPerSecond(kOps, [&] {
               std::size_t found = 0;
               for (const auto& key : keys) {
                   found += filled.get(key).has_value() ? 1U : 0U;
               }
               if (found != keys.size()) {
                   std::cerr << "unexpected miss\n";
               }
           }));
    report("1 thread  INCR (one key)", medianOpsPerSecond(kOps, [&] {
               StorageEngine store;
               for (int i = 0; i < kOps; ++i) {
                   (void)store.incrementBy("counter", 1);
               }
           }));
}

#ifndef MINIREDIS_BENCH_SINGLE_ONLY

template <typename Body> void runThreads(int threads, Body body)
{
    std::latch start(threads);
    std::vector<std::thread> pool;
    for (int t = 0; t < threads; ++t) {
        pool.emplace_back([&, t] {
            start.arrive_and_wait();
            body(t);
        });
    }
    for (auto& thread : pool) {
        thread.join();
    }
}

void multiThreaded(int threads)
{
    const int perThread = kOps / threads;
    std::vector<std::vector<std::string>> keys;
    for (int t = 0; t < threads; ++t) {
        keys.push_back(makeKeys(perThread, "t" + std::to_string(t) + ":"));
    }
    const long long total = static_cast<long long>(perThread) * threads;
    const std::string n = std::to_string(threads) + " threads ";
    report(n + "SET (different keys)", medianOpsPerSecond(total, [&] {
               StorageEngine store;
               runThreads(threads, [&](int t) {
                   for (const auto& key : keys[static_cast<std::size_t>(t)]) {
                       store.set(key, "value");
                   }
               });
           }));
    report(n + "SET (same key)", medianOpsPerSecond(total, [&] {
               StorageEngine store;
               runThreads(threads, [&](int) {
                   for (int i = 0; i < perThread; ++i) {
                       store.set("shared", "value");
                   }
               });
           }));
    report(n + "INCR (same key)", medianOpsPerSecond(total, [&] {
               StorageEngine store;
               runThreads(threads, [&](int) {
                   for (int i = 0; i < perThread; ++i) {
                       (void)store.incrementBy("counter", 1);
                   }
               });
               if (store.get("counter") != std::to_string(total)) {
                   std::cerr << "lost update!\n";
               }
           }));
}

#endif

} // namespace

int main(int argc, char** argv)
{
    const bool singleOnly = argc > 1 && std::strcmp(argv[1], "--single-only") == 0;
    std::cout << "StorageEngine concurrency benchmark: " << kOps << " operations per run, median of " << kRuns
              << " runs, hardware threads: " << std::thread::hardware_concurrency() << "\n\n";
    singleThreaded();
#ifndef MINIREDIS_BENCH_SINGLE_ONLY
    if (!singleOnly) {
        for (const int threads : {2, 4, 8}) {
            multiThreaded(threads);
        }
    }
#else
    (void)singleOnly;
#endif
    return 0;
}
