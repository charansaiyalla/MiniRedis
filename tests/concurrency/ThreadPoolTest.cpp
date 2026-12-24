// Tests for miniredis::concurrency::ThreadPool.
//
// Concurrency is proven with synchronisation, not with sleeps: a task that
// waits on a std::latch can only finish if the other tasks counting down that
// latch run at the same time. Blocking points are bounded by a generous
// deadline (waitUntil), so a broken pool fails a check instead of hanging;
// the CTest timeout is the last resort.

#include "concurrency/ThreadPool.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <exception>
#include <functional>
#include <future>
#include <iostream>
#include <latch>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using miniredis::concurrency::ThreadPool;
using miniredis::concurrency::ThreadPoolStopped;
using namespace std::chrono_literals;

namespace {

int g_failedChecks = 0;
std::mutex g_reportMutex;

void reportFailure(const char* expr, const char* file, int line)
{
    const std::lock_guard lock(g_reportMutex);
    ++g_failedChecks;
    std::cerr << "    CHECK failed: " << expr << " (" << file << ':' << line << ")\n";
}

#define CHECK(expr)                                        \
    do {                                                   \
        if (!(expr)) {                                     \
            reportFailure(#expr, __FILE__, __LINE__);      \
        }                                                  \
    } while (false)

#define CHECK_THROWS_AS(expr, exception)                   \
    do {                                                   \
        bool macroCaught = false;                          \
        try {                                              \
            [&] { return expr; }();                        \
        } catch (const exception&) {                       \
            macroCaught = true;                            \
        } catch (...) {                                    \
        }                                                  \
        if (!macroCaught) {                                \
            reportFailure(#expr " throws " #exception, __FILE__, __LINE__); \
        }                                                  \
    } while (false)

// Polls pred until it holds or 10 seconds pass; true if it held. Used only
// as a safety net around waits that a correct pool satisfies immediately.
bool waitUntil(const std::function<bool()>& pred)
{
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!pred()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::yield();
    }
    return true;
}

// A latch-like wait with a deadline: arrive, then wait for everyone.
bool arriveAndWait(std::latch& latch)
{
    latch.count_down();
    return waitUntil([&latch] { return latch.try_wait(); });
}

// A gate that tasks can block on until the test opens it.
class Gate {
public:
    void open()
    {
        {
            const std::lock_guard lock(mutex_);
            open_ = true;
        }
        cv_.notify_all();
    }
    void wait()
    {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [this] { return open_; });
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool open_ = false;
};

// --- Tests ----------------------------------------------------------------------

void construction()
{
    ThreadPool pool(2, 8);
    CHECK(pool.workerCount() == 2);
    CHECK(pool.queueCapacity() == 8);
    CHECK(!pool.isShutDown());
    CHECK(pool.queuedTasks() == 0);
    CHECK_THROWS_AS(ThreadPool(0), std::invalid_argument);
    CHECK_THROWS_AS(ThreadPool(1, 0), std::invalid_argument);
}

// Exactly N distinct threads execute tasks: N tasks that all wait for each
// other can only finish if N workers run them at once, and an extra task
// never adds a new thread.
void explicitWorkerCount()
{
    constexpr std::size_t kWorkers = 3;
    ThreadPool pool(kWorkers);
    std::latch together(kWorkers);
    std::mutex idsMutex;
    std::set<std::thread::id> ids;
    std::vector<std::future<bool>> futures;
    for (std::size_t i = 0; i < kWorkers; ++i) {
        futures.push_back(pool.submit([&] {
            {
                const std::lock_guard lock(idsMutex);
                ids.insert(std::this_thread::get_id());
            }
            return arriveAndWait(together);
        }));
    }
    for (auto& f : futures) {
        CHECK(f.get());
    }
    for (int i = 0; i < 50; ++i) {
        pool.submit([&] {
            const std::lock_guard lock(idsMutex);
            ids.insert(std::this_thread::get_id());
        }).get();
    }
    CHECK(ids.size() == kWorkers);
    CHECK(ids.count(std::this_thread::get_id()) == 0);
}

void defaultWorkerCount()
{
    const std::size_t expected = ThreadPool::defaultWorkerCount();
    CHECK(expected >= 1 && expected <= ThreadPool::kMaxDefaultWorkers);
    if (std::thread::hardware_concurrency() == 0) {
        CHECK(expected == ThreadPool::kFallbackWorkers);
    } else {
        CHECK(expected == std::min<std::size_t>(std::thread::hardware_concurrency(), ThreadPool::kMaxDefaultWorkers));
    }
    ThreadPool pool;
    CHECK(pool.workerCount() == expected);
    CHECK(pool.queueCapacity() == ThreadPool::kDefaultQueueCapacity);
    CHECK(pool.submit([] { return 1; }).get() == 1);
}

void multipleTasks()
{
    ThreadPool pool(4);
    std::atomic<int> count{0};
    std::vector<std::future<void>> futures;
    for (int i = 0; i < 1000; ++i) {
        futures.push_back(pool.submit([&count] { count.fetch_add(1); }));
    }
    for (auto& f : futures) {
        f.get();
    }
    CHECK(count.load() == 1000);
}

void tasksReturningValues()
{
    ThreadPool pool(2);
    auto answer = pool.submit([] { return 42; });
    auto text = pool.submit([] { return std::string("mini") + "redis"; });
    std::vector<std::future<int>> squares;
    for (int i = 0; i < 100; ++i) {
        squares.push_back(pool.submit([i] { return i * i; }));
    }
    CHECK(answer.get() == 42);
    CHECK(text.get() == "miniredis");
    for (int i = 0; i < 100; ++i) {
        CHECK(squares[static_cast<std::size_t>(i)].get() == i * i);
    }
}

void voidTasks()
{
    ThreadPool pool(2);
    bool ran = false;
    std::future<void> done = pool.submit([&ran] { ran = true; });
    done.get(); // get() synchronises with the task's completion
    CHECK(ran);
}

void tasksWithArguments()
{
    ThreadPool pool(2);
    CHECK(pool.submit([](int a, const std::string& b) { return b + std::to_string(a); }, 7, std::string("n")).get() ==
          "n7");
    // Move-only argument.
    auto owned = std::make_unique<int>(5);
    CHECK(pool.submit([](std::unique_ptr<int> p) { return *p * 2; }, std::move(owned)).get() == 10);
    // A reference, explicitly.
    int target = 0;
    pool.submit([](int& t, int v) { t = v; }, std::ref(target), 9).get();
    CHECK(target == 9);
    // A plain function pointer.
    CHECK(pool.submit(static_cast<int (*)(int)>([](int x) { return x + 1; }), 1).get() == 2);
}

void taskExceptionPropagation()
{
    ThreadPool pool(1); // one worker: it must survive the exception
    auto failing = pool.submit([]() -> int { throw std::runtime_error("boom"); });
    bool caught = false;
    try {
        (void)failing.get();
    } catch (const std::runtime_error& e) {
        caught = std::string(e.what()) == "boom";
    }
    CHECK(caught);
    auto failingVoid = pool.submit([] { throw std::logic_error("void boom"); });
    CHECK_THROWS_AS(failingVoid.get(), std::logic_error);
    // The same worker keeps processing.
    CHECK(pool.submit([] { return 3; }).get() == 3);
}

// Many producers at once; every task runs exactly once.
void concurrentSubmission()
{
    constexpr int kProducers = 8;
    constexpr int kPerProducer = 500;
    ThreadPool pool(4, 64); // small queue: producers also block on backpressure
    std::vector<std::atomic<int>> runs(kProducers * kPerProducer);
    std::latch start(kProducers);
    std::vector<std::thread> producers;
    for (int p = 0; p < kProducers; ++p) {
        producers.emplace_back([&, p] {
            start.arrive_and_wait();
            std::vector<std::future<void>> futures;
            for (int i = 0; i < kPerProducer; ++i) {
                const auto id = static_cast<std::size_t>(p * kPerProducer + i);
                futures.push_back(pool.submit([&runs, id] { runs[id].fetch_add(1); }));
            }
            for (auto& f : futures) {
                f.get();
            }
        });
    }
    for (auto& t : producers) {
        t.join();
    }
    CHECK(std::all_of(runs.begin(), runs.end(), [](const std::atomic<int>& r) { return r.load() == 1; }));
}

// Four tasks waiting for each other finish only if four workers run them at
// the same time; the observed peak concurrency is exactly four.
void workersRunConcurrently()
{
    constexpr std::size_t kWorkers = 4;
    ThreadPool pool(kWorkers);
    std::latch together(kWorkers);
    std::atomic<int> active{0};
    std::atomic<int> peak{0};
    std::vector<std::future<bool>> futures;
    for (std::size_t i = 0; i < kWorkers; ++i) {
        futures.push_back(pool.submit([&] {
            const int now = active.fetch_add(1) + 1;
            int seen = peak.load();
            while (now > seen && !peak.compare_exchange_weak(seen, now)) {
            }
            const bool met = arriveAndWait(together);
            active.fetch_sub(1);
            return met;
        }));
    }
    for (auto& f : futures) {
        CHECK(f.get());
    }
    CHECK(peak.load() == static_cast<int>(kWorkers));
}

void shutdownWithEmptyQueue()
{
    ThreadPool pool(3);
    pool.shutdown();
    CHECK(pool.isShutDown());
    CHECK(pool.queuedTasks() == 0);
}

// Accepted tasks are drained: shutdown() waits for queued tasks to run.
void shutdownWithQueuedTasks()
{
    ThreadPool pool(1, 32);
    Gate gate;
    std::atomic<int> ran{0};
    auto first = pool.submit([&] {
        gate.wait();
        ran.fetch_add(1);
    });
    std::vector<std::future<void>> queued;
    for (int i = 0; i < 10; ++i) {
        queued.push_back(pool.submit([&ran] { ran.fetch_add(1); }));
    }
    std::thread stopper([&pool] { pool.shutdown(); });
    CHECK(waitUntil([&pool] { return pool.isShutDown(); }));
    CHECK_THROWS_AS(pool.submit([] {}), ThreadPoolStopped); // no longer accepting
    gate.open();
    stopper.join(); // returns only after every queued task ran
    CHECK(ran.load() == 11);
    first.get();
    for (auto& f : queued) {
        f.get(); // all fulfilled, none broken
    }
}

void submissionAfterShutdown()
{
    ThreadPool pool(2);
    pool.shutdown();
    CHECK_THROWS_AS(pool.submit([] { return 1; }), ThreadPoolStopped);
    CHECK_THROWS_AS(pool.trySubmit([] { return 1; }), ThreadPoolStopped);
}

void repeatedShutdown()
{
    ThreadPool pool(2);
    pool.shutdown();
    pool.shutdown();
    pool.shutdown();
    CHECK(pool.isShutDown());

    // From several threads at once: all return, none throws.
    ThreadPool shared(3);
    std::vector<std::thread> stoppers;
    std::atomic<int> returned{0};
    for (int i = 0; i < 4; ++i) {
        stoppers.emplace_back([&] {
            shared.shutdown();
            returned.fetch_add(1);
        });
    }
    for (auto& t : stoppers) {
        t.join();
    }
    CHECK(returned.load() == 4);
}

// Producers keep submitting while the pool shuts down: every accepted task
// runs exactly once, every rejected one throws ThreadPoolStopped.
void shutdownDuringSubmission()
{
    for (int round = 0; round < 5; ++round) {
        ThreadPool pool(3, 16);
        std::atomic<int> accepted{0};
        std::atomic<int> rejected{0};
        std::atomic<int> executed{0};
        std::atomic<bool> stop{false};
        std::vector<std::thread> producers;
        for (int p = 0; p < 4; ++p) {
            producers.emplace_back([&] {
                while (!stop.load()) {
                    try {
                        pool.submit([&executed] { executed.fetch_add(1); });
                        accepted.fetch_add(1);
                    } catch (const ThreadPoolStopped&) {
                        rejected.fetch_add(1);
                        return;
                    }
                }
            });
        }
        CHECK(waitUntil([&accepted] { return accepted.load() >= 200; }));
        pool.shutdown();
        stop.store(true);
        for (auto& t : producers) {
            t.join();
        }
        CHECK(executed.load() == accepted.load());
        CHECK(rejected.load() >= 1);
    }
}

// The bounded queue: trySubmit reports "full" instead of queuing, and a
// blocking submit waits until a worker frees a slot.
void boundedQueueBackpressure()
{
    ThreadPool pool(1, 2);
    Gate gate;
    std::latch started(1);
    auto busy = pool.submit([&] {
        started.count_down();
        gate.wait();
    });
    started.wait(); // the worker holds the gated task; the queue is empty
    auto a = pool.trySubmit([] { return 1; });
    auto b = pool.trySubmit([] { return 2; });
    CHECK(a.has_value() && b.has_value());
    CHECK(pool.queuedTasks() == 2);
    CHECK(!pool.trySubmit([] { return 3; }).has_value()); // full: rejected, not dropped later

    std::atomic<bool> submitted{false};
    std::thread blocking([&] {
        pool.submit([] {}).get();
        submitted.store(true);
    });
    // While the gate is closed the queue stays full, so the blocking submit
    // cannot have returned (no timing assumption is involved).
    CHECK(!submitted.load());
    gate.open();
    blocking.join();
    CHECK(submitted.load());
    busy.get();
    CHECK(a->get() == 1);
    CHECK(b->get() == 2);
}

// The destructor drains accepted tasks and joins every worker: each worker
// thread's thread_local object is destroyed (the thread has ended) by the
// time the pool is gone.
std::atomic<int> g_exitedWorkers{0};
struct ThreadExitProbe {
    bool armed = false;
    ~ThreadExitProbe()
    {
        if (armed) {
            g_exitedWorkers.fetch_add(1);
        }
    }
};
thread_local ThreadExitProbe t_probe;

void workerCleanupAndJoining()
{
    g_exitedWorkers.store(0);
    constexpr std::size_t kWorkers = 3;
    std::atomic<int> completed{0};
    {
        ThreadPool pool(kWorkers);
        std::latch together(kWorkers);
        for (std::size_t i = 0; i < kWorkers; ++i) {
            pool.submit([&] {
                t_probe.armed = true;
                (void)arriveAndWait(together); // makes every worker take one
                completed.fetch_add(1);
            });
        }
        for (int i = 0; i < 100; ++i) {
            pool.submit([&completed] { completed.fetch_add(1); });
        }
    } // ~ThreadPool: drain, then join
    CHECK(completed.load() == static_cast<int>(kWorkers) + 100);
    CHECK(g_exitedWorkers.load() == static_cast<int>(kWorkers));
}

// Threads started after the workers have finished may get a finished
// worker's thread id (Linux reuses them at once). They are not the pool's
// workers, so their shutdown() is not refused (it found a real bug: the
// check once compared stored worker ids, and a reused id made a later
// shutdown() throw in a plain thread, which ended the process).
void shutdownFromThreadsThatReuseWorkerIds()
{
    for (int round = 0; round < 20; ++round) {
        ThreadPool pool(4);
        pool.shutdown();
        std::atomic<int> refused{0};
        for (int i = 0; i < 20; ++i) {
            std::thread caller([&pool, &refused] {
                try {
                    pool.shutdown();
                } catch (const std::logic_error&) {
                    refused.fetch_add(1);
                }
            });
            caller.join();
        }
        CHECK(refused.load() == 0);
    }
}

void shutdownFromOwnTaskIsRefused()
{
    ThreadPool pool(1);
    auto attempt = pool.submit([&pool] { pool.shutdown(); });
    CHECK_THROWS_AS(attempt.get(), std::logic_error);
    // The refused call changed nothing: the pool still accepts and runs tasks.
    CHECK(!pool.isShutDown());
    CHECK(pool.submit([] { return 7; }).get() == 7);
    pool.shutdown(); // from outside it works
    CHECK(pool.isShutDown());
}

} // namespace

int main()
{
    const std::vector<std::pair<const char*, std::function<void()>>> tests = {
        {"construction and validation", construction},
        {"explicit worker count", explicitWorkerCount},
        {"default worker count", defaultWorkerCount},
        {"multiple tasks", multipleTasks},
        {"tasks returning values", tasksReturningValues},
        {"void tasks", voidTasks},
        {"tasks with arguments", tasksWithArguments},
        {"task exceptions reach the caller", taskExceptionPropagation},
        {"concurrent submission", concurrentSubmission},
        {"workers run tasks concurrently", workersRunConcurrently},
        {"shutdown with an empty queue", shutdownWithEmptyQueue},
        {"shutdown drains queued tasks", shutdownWithQueuedTasks},
        {"submission after shutdown is rejected", submissionAfterShutdown},
        {"repeated and concurrent shutdown", repeatedShutdown},
        {"shutdown while submissions are occurring", shutdownDuringSubmission},
        {"bounded queue and backpressure", boundedQueueBackpressure},
        {"workers are joined on destruction", workerCleanupAndJoining},
        {"shutdown from a task is refused", shutdownFromOwnTaskIsRefused},
        {"shutdown from threads that reuse worker ids", shutdownFromThreadsThatReuseWorkerIds},
    };

    std::size_t failedTests = 0;
    for (const auto& [name, test] : tests) {
        const int failuresBefore = g_failedChecks;
        try {
            test();
        } catch (const std::exception& e) {
            reportFailure(e.what(), "unexpected exception", 0);
        } catch (...) {
            reportFailure("unknown exception", "unexpected exception", 0);
        }
        const bool passed = g_failedChecks == failuresBefore;
        if (!passed) {
            ++failedTests;
        }
        std::cout << (passed ? "[PASS] " : "[FAIL] ") << name << '\n';
    }

    std::cout << '\n' << (tests.size() - failedTests) << '/' << tests.size() << " tests passed\n";
    return failedTests == 0 ? 0 : 1;
}
