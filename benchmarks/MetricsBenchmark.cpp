// Cost of the metrics (docs/metrics.md, docs/benchmark_results/metrics.md).
//
//   miniredis_metrics_bench [operations-per-thread]
//
// 1. Primitives: steady_clock::now(), Counter::inc(), Histogram::observe().
// 2. Commands through MiniRedisService (the path every network request
//    takes), metrics on versus off, 1 and 8 threads, a GET/SET mix. Runs
//    alternate on and off several times; the median of each is reported.
// 3. Collection: renderPrometheus() and collect() of the service's registry.
//
// Network I/O is not included: it would hide the difference.

#include "metrics/Metrics.hpp"
#include "server/MiniRedisService.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

double nanosPerOp(Clock::duration elapsed, std::size_t operations)
{
    return std::chrono::duration<double, std::nano>(elapsed).count() / double(operations);
}

double median(std::vector<double> values)
{
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

void primitives()
{
    constexpr std::size_t kOps = 20'000'000;
    std::printf("== Primitives (1 thread, %zu operations each)\n", kOps);

    auto start = Clock::now();
    Clock::rep sink = 0;
    for (std::size_t i = 0; i < kOps; ++i) {
        sink += Clock::now().time_since_epoch().count();
    }
    const double clockNs = nanosPerOp(Clock::now() - start, kOps);

    miniredis::metrics::Counter counter;
    start = Clock::now();
    for (std::size_t i = 0; i < kOps; ++i) {
        counter.inc();
    }
    const double counterNs = nanosPerOp(Clock::now() - start, kOps);

    miniredis::metrics::Histogram histogram;
    start = Clock::now();
    for (std::size_t i = 0; i < kOps; ++i) {
        histogram.observe(std::chrono::nanoseconds(200 + (i & 1023)));
    }
    const double observeNs = nanosPerOp(Clock::now() - start, kOps);

    std::printf("  steady_clock::now()   %6.1f ns\n", clockNs);
    std::printf("  Counter::inc()        %6.1f ns\n", counterNs);
    std::printf("  Histogram::observe()  %6.1f ns\n", observeNs);
    if (sink == 42 && counter.value() == 0) {
        std::printf("(unreachable)\n"); // keeps the loops from being optimised away
    }

    // Contended: 8 threads on one histogram (the worst case: every command
    // of every connection observes the same one).
    constexpr std::size_t kThreads = 8;
    constexpr std::size_t kPerThread = 2'000'000;
    miniredis::metrics::Histogram shared;
    std::vector<std::thread> threads;
    start = Clock::now();
    for (std::size_t t = 0; t < kThreads; ++t) {
        threads.emplace_back([&shared, t] {
            for (std::size_t i = 0; i < kPerThread; ++i) {
                shared.observe(std::chrono::nanoseconds(200 + ((i + t) & 1023)));
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    const auto elapsed = Clock::now() - start;
    std::printf("  Histogram::observe(), 8 threads on one histogram: %.1f ns per observation (wall time / total)\n\n",
                nanosPerOp(elapsed, kThreads * kPerThread));
}

// Runs `threads` x `perThread` commands (3 GET : 1 SET on 1000 keys).
double commandsPerSecond(miniredis::server::MiniRedisService& service, std::size_t threads, std::size_t perThread)
{
    std::atomic<bool> go{false};
    std::vector<std::thread> workers;
    for (std::size_t t = 0; t < threads; ++t) {
        workers.emplace_back([&, t] {
            while (!go.load()) {
                std::this_thread::yield();
            }
            for (std::size_t i = 0; i < perThread; ++i) {
                const std::string key = "key:" + std::to_string((i * 7 + t) % 1000);
                if (i % 4 == 0) {
                    (void)service.executeArguments({"SET", key, "value-value-value"});
                } else {
                    (void)service.executeArguments({"GET", key});
                }
            }
        });
    }
    const auto start = Clock::now();
    go = true;
    for (auto& worker : workers) {
        worker.join();
    }
    const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
    return double(threads * perThread) / seconds;
}

void commands(std::size_t perThread)
{
    std::printf("== Commands through MiniRedisService (3 GET : 1 SET, %zu per thread, median of 5)\n", perThread);
    std::printf("  %-8s %16s %16s %12s %14s\n", "threads", "metrics off", "metrics on", "change", "per command");
    for (const std::size_t threads : {std::size_t{1}, std::size_t{8}}) {
        miniredis::server::MiniRedisService service;
        for (int i = 0; i < 1000; ++i) {
            (void)service.executeArguments({"SET", "key:" + std::to_string(i), "value-value-value"});
        }
        (void)commandsPerSecond(service, threads, perThread / 4); // warm-up
        std::vector<double> off;
        std::vector<double> on;
        for (int round = 0; round < 5; ++round) {
            service.metrics().setEnabled(false);
            off.push_back(commandsPerSecond(service, threads, perThread));
            service.metrics().setEnabled(true);
            on.push_back(commandsPerSecond(service, threads, perThread));
        }
        const double offRate = median(off);
        const double onRate = median(on);
        // Extra wall time per command, as seen by the whole process.
        const double extraNs = 1e9 / onRate - 1e9 / offRate;
        std::printf("  %-8zu %12.0f op/s %12.0f op/s %+11.1f%% %+11.1f ns\n", threads, offRate, onRate,
                    (onRate / offRate - 1.0) * 100.0, extraNs);
    }
    std::printf("\n");
}

void collection()
{
    miniredis::server::MiniRedisService service;
    for (int i = 0; i < 10000; ++i) {
        (void)service.executeArguments({"SET", "k" + std::to_string(i), "v"});
    }
    constexpr int kRounds = 200;
    auto start = Clock::now();
    std::size_t bytes = 0;
    for (int i = 0; i < kRounds; ++i) {
        bytes = service.metrics().renderPrometheus().size();
    }
    const double renderUs = std::chrono::duration<double, std::micro>(Clock::now() - start).count() / kRounds;
    start = Clock::now();
    std::size_t families = 0;
    for (int i = 0; i < kRounds; ++i) {
        families = service.metrics().collect().size();
    }
    const double collectUs = std::chrono::duration<double, std::micro>(Clock::now() - start).count() / kRounds;
    std::printf("== Collection (service registry: %zu families, 10,000 keys)\n", families);
    std::printf("  collect()           %8.1f us\n", collectUs);
    std::printf("  renderPrometheus()  %8.1f us  (%zu bytes)\n", renderUs, bytes);
}

} // namespace

int main(int argc, char** argv)
{
    const std::size_t perThread = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 400000;
    if (perThread == 0) {
        std::fprintf(stderr, "usage: miniredis_metrics_bench [operations-per-thread]\n");
        return 2;
    }
    primitives();
    commands(perThread);
    collection();
    return 0;
}
