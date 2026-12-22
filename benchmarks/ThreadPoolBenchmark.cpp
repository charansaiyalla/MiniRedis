// ThreadPool measurements: task overhead, scaling with worker count, and
// behaviour when the bounded queue is under pressure. Measurement only: not
// registered with CTest, no timing assertions. Every figure is the median of
// kRuns runs. See docs/benchmark_results/thread_pool_and_tcp.md.
//
//   cmake --build build-release --target miniredis_threadpool_bench
//   build-release/benchmarks/miniredis_threadpool_bench

#include "concurrency/ThreadPool.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <iomanip>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

using miniredis::concurrency::ThreadPool;
using Clock = std::chrono::steady_clock;

namespace {

constexpr int kRuns = 5;
constexpr int kEmptyTasks = 200'000;
constexpr int kSmallTasks = 20'000;
constexpr int kLargeTasks = 2'000;
// Rounds of arithmetic per task; the direct-call rows report what one task of
// each size costs on the measuring machine.
constexpr int kSmallRounds = 4'000;
constexpr int kLargeRounds = 80'000;

std::atomic<std::uint64_t> g_sink{0};

template <typename F> double median(F run)
{
    std::vector<double> values;
    for (int r = 0; r < kRuns; ++r) {
        values.push_back(run());
    }
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

double secondsSince(Clock::time_point start)
{
    return std::chrono::duration<double>(Clock::now() - start).count();
}

// Work the optimiser cannot remove (the result feeds g_sink).
std::uint64_t cpuWork(std::uint64_t seed, int rounds)
{
    std::uint64_t x = seed | 1U;
    for (int i = 0; i < rounds; ++i) {
        x ^= x << 13U;
        x ^= x >> 7U;
        x ^= x << 17U;
    }
    return x;
}

void runTask(int i, int rounds)
{
    g_sink.fetch_add(rounds > 0 ? cpuWork(static_cast<std::uint64_t>(i), rounds) : 1U, std::memory_order_relaxed);
}

// The same tasks run directly on this thread; tasks per second.
double direct(int tasks, int rounds)
{
    return median([&] {
        const auto start = Clock::now();
        for (int i = 0; i < tasks; ++i) {
            runTask(i, rounds);
        }
        return tasks / secondsSince(start);
    });
}

// One producer submits `tasks` tasks and waits for all; tasks per second.
double throughput(std::size_t workers, std::size_t capacity, int tasks, int rounds)
{
    return median([&] {
        ThreadPool pool(workers, capacity);
        std::vector<std::future<void>> futures;
        futures.reserve(static_cast<std::size_t>(tasks));
        const auto start = Clock::now();
        for (int i = 0; i < tasks; ++i) {
            futures.push_back(pool.submit(runTask, i, rounds));
        }
        for (auto& f : futures) {
            f.get();
        }
        return tasks / secondsSince(start);
    });
}

void row(const std::string& name, double value, const char* unit)
{
    std::cout << "| " << std::left << std::setw(56) << name << " | " << std::right << std::setw(12) << std::fixed
              << std::setprecision(value < 100 ? 2 : 0) << value << " | " << unit << " |\n";
}

} // namespace

int main()
{
    std::cout << "ThreadPool benchmark: median of " << kRuns
              << " runs, hardware threads: " << std::thread::hardware_concurrency() << "\n\n"
              << "| Measurement | Value | Unit |\n|---|---:|---|\n";

    row("direct call, empty task (no pool)", direct(kEmptyTasks, 0), "tasks/s");
    row("direct call, small CPU task (no pool)", direct(kSmallTasks, kSmallRounds), "tasks/s");
    row("direct call, large CPU task (no pool)", direct(kLargeTasks, kLargeRounds), "tasks/s");

    // Time spent inside submit() per task; the queue never fills, so the
    // producer never blocks.
    row("submit() call, empty task", median([] {
            ThreadPool pool(1, kEmptyTasks);
            std::vector<std::future<void>> futures;
            futures.reserve(kEmptyTasks);
            const auto start = Clock::now();
            for (int i = 0; i < kEmptyTasks; ++i) {
                futures.push_back(pool.submit(runTask, i, 0));
            }
            const double perTaskNs = secondsSince(start) * 1e9 / kEmptyTasks;
            for (auto& f : futures) {
                f.get();
            }
            return perTaskNs;
        }),
        "ns per submit");

    const std::size_t workerCounts[] = {1, 2, 4, 8, 16};
    for (const std::size_t workers : workerCounts) {
        row(std::to_string(workers) + " worker(s), empty tasks", throughput(workers, 1024, kEmptyTasks, 0), "tasks/s");
    }
    for (const std::size_t workers : workerCounts) {
        row(std::to_string(workers) + " worker(s), small CPU tasks",
            throughput(workers, 1024, kSmallTasks, kSmallRounds), "tasks/s");
    }
    for (const std::size_t workers : workerCounts) {
        row(std::to_string(workers) + " worker(s), large CPU tasks",
            throughput(workers, 1024, kLargeTasks, kLargeRounds), "tasks/s");
    }

    // Queue pressure: a small queue makes the producer block (backpressure).
    const std::size_t capacities[] = {1, 16, 1024};
    for (const std::size_t capacity : capacities) {
        row("4 workers, queue " + std::to_string(capacity) + ", small CPU tasks",
            throughput(4, capacity, kSmallTasks, kSmallRounds), "tasks/s");
    }
    // trySubmit against a small queue: how often the queue is full.
    {
        ThreadPool pool(2, 16);
        int accepted = 0;
        int refused = 0;
        std::vector<std::future<void>> futures;
        const auto start = Clock::now();
        while (accepted < kSmallTasks) {
            if (auto f = pool.trySubmit(runTask, accepted, kSmallRounds)) {
                futures.push_back(std::move(*f));
                ++accepted;
            } else {
                ++refused;
            }
        }
        for (auto& f : futures) {
            f.get();
        }
        row("2 workers, queue 16: trySubmit refusals per accepted task", static_cast<double>(refused) / accepted,
            "ratio");
        row("2 workers, queue 16: trySubmit-and-retry throughput", accepted / secondsSince(start), "tasks/s");
    }
    std::cout << "\n(sink " << g_sink.load() % 10 << ")\n";
    return 0;
}
