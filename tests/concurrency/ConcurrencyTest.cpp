// Multithreaded tests for StorageEngine and ExpiryWorker (Step 5).
//
// Each test starts its threads together (a std::latch), lets them hammer one
// shared engine, joins them and then checks results that hold for EVERY
// interleaving: exact totals, values that can only come from whole writes,
// and verifyIntegrity(), which recounts the engine's internal bookkeeping
// from scratch. Nothing relies on a particular schedule, and nothing sleeps
// to "let the other thread run". Each scenario also runs several rounds, so
// one run of the program exercises many schedules.
//
// Passing these tests shows the guarantees hold in the schedules that
// happened; it cannot prove the absence of data races. A race detector
// (ThreadSanitizer) is the tool for that; see docs/testing.md for where it
// is and is not available.

#include "storage/ExpiryWorker.hpp"
#include "storage/StorageEngine.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <iostream>
#include <latch>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

using miniredis::storage::ExpiryWorker;
using miniredis::storage::IncrementResult;
using miniredis::storage::StorageEngine;
using miniredis::storage::TtlStatus;
using std::chrono::seconds;

namespace {

int g_failedChecks = 0;
std::mutex g_reportMutex;

void reportFailure(const char* expr, const char* file, int line)
{
    const std::lock_guard lock(g_reportMutex);
    ++g_failedChecks;
    std::cerr << "    CHECK failed: " << expr << " (" << file << ':' << line << ")\n";
}

// Usable from any thread.
#define CHECK(expr)                                        \
    do {                                                   \
        if (!(expr)) {                                     \
            reportFailure(#expr, __FILE__, __LINE__);      \
        }                                                  \
    } while (false)

constexpr int kRounds = 5;

// Runs body(threadIndex) on `threads` threads that start together, and
// returns once all have finished. An exception in a thread is reported as a
// failed check instead of terminating the program.
void runThreads(int threads, const std::function<void(int)>& body)
{
    std::latch start(threads);
    std::vector<std::thread> pool;
    pool.reserve(static_cast<std::size_t>(threads));
    for (int t = 0; t < threads; ++t) {
        pool.emplace_back([&start, &body, t] {
            start.arrive_and_wait();
            try {
                body(t);
            } catch (const std::exception& e) {
                reportFailure(e.what(), "exception in a test thread", 0);
            } catch (...) {
                reportFailure("unknown exception", "exception in a test thread", 0);
            }
        });
    }
    for (std::thread& thread : pool) {
        thread.join();
    }
}

// A clock that tests move forward by hand and that any thread may read.
class SharedClock {
public:
    StorageEngine::TimePoint now() const
    {
        return StorageEngine::TimePoint{StorageEngine::Clock::duration{ticks_.load()}};
    }
    void advance(StorageEngine::Clock::duration by) { ticks_.fetch_add(by.count()); }
    StorageEngine::TimeSource source()
    {
        return [this] { return now(); };
    }

private:
    std::atomic<StorageEngine::Clock::rep> ticks_{0};
};

std::int64_t valueOf(const IncrementResult& result)
{
    const auto* value = std::get_if<std::int64_t>(&result);
    return value != nullptr ? *value : -1;
}

// --- 1. Different keys --------------------------------------------------------

void setDifferentKeys()
{
    constexpr int kThreads = 8;
    constexpr int kKeys = 5'000;
    for (int round = 0; round < kRounds; ++round) {
        StorageEngine store;
        runThreads(kThreads, [&store](int t) {
            for (int i = 0; i < kKeys; ++i) {
                store.set("t" + std::to_string(t) + ":" + std::to_string(i), std::to_string(i));
            }
        });
        CHECK(store.size() == std::size_t{kThreads} * kKeys);
        bool allCorrect = true;
        for (int t = 0; t < kThreads; ++t) {
            for (int i = 0; i < kKeys; i += 97) {
                allCorrect = allCorrect && store.get("t" + std::to_string(t) + ":" + std::to_string(i)) ==
                                               std::to_string(i);
            }
        }
        CHECK(allCorrect);
        // Every write took exactly one version.
        CHECK(store.verifyIntegrity());
        store.set("probe", "x");
        CHECK(store.version("probe") == std::uint64_t{kThreads} * kKeys + 1);
    }
}

// --- 2. Same key --------------------------------------------------------------

void updateSameKey()
{
    constexpr int kThreads = 8;
    constexpr int kWrites = 5'000;
    for (int round = 0; round < kRounds; ++round) {
        StorageEngine store;
        runThreads(kThreads, [&store](int t) {
            for (int i = 0; i < kWrites; ++i) {
                store.set("shared", "t" + std::to_string(t) + "-" + std::to_string(i));
            }
        });
        // The final value is some thread's last write, never a mix.
        const auto value = store.get("shared");
        bool isALastWrite = false;
        for (int t = 0; t < kThreads; ++t) {
            isALastWrite = isALastWrite || value == "t" + std::to_string(t) + "-" + std::to_string(kWrites - 1);
        }
        CHECK(isALastWrite);
        CHECK(store.version("shared") == std::uint64_t{kThreads} * kWrites);
        CHECK(store.size() == 1);
        CHECK(store.verifyIntegrity());
    }
}

// --- 3. INCR on one key -------------------------------------------------------

void incrementSameKey()
{
    // The requirement's example: 100 threads x 1,000 increments.
    constexpr int kThreads = 100;
    constexpr int kIncrements = 1'000;
    for (int round = 0; round < kRounds; ++round) {
        StorageEngine store;
        std::vector<std::vector<std::int64_t>> seen(kThreads);
        runThreads(kThreads, [&store, &seen](int t) {
            auto& mine = seen[static_cast<std::size_t>(t)];
            mine.reserve(kIncrements);
            for (int i = 0; i < kIncrements; ++i) {
                mine.push_back(valueOf(store.incrementBy("counter", 1)));
            }
        });
        CHECK(store.get("counter") == std::to_string(kThreads * kIncrements));
        // No lost update: the returned values are exactly 1..100000, each
        // once, so every increment saw the result of the one before it.
        std::vector<std::int64_t> all;
        all.reserve(std::size_t{kThreads} * kIncrements);
        for (const auto& mine : seen) {
            all.insert(all.end(), mine.begin(), mine.end());
            CHECK(std::is_sorted(mine.begin(), mine.end())); // each thread saw a rising counter
        }
        std::sort(all.begin(), all.end());
        bool exact = all.size() == std::size_t{kThreads} * kIncrements;
        for (std::size_t i = 0; exact && i < all.size(); ++i) {
            exact = all[i] == static_cast<std::int64_t>(i) + 1;
        }
        CHECK(exact);
        CHECK(store.version("counter") == std::uint64_t{kThreads} * kIncrements);
    }
}

// --- 4. INCR and DECR ---------------------------------------------------------

void incrementAndDecrement()
{
    constexpr int kThreads = 16;
    constexpr int kOps = 10'000;
    for (int round = 0; round < kRounds; ++round) {
        StorageEngine store;
        store.set("balance", "1000");
        runThreads(kThreads, [&store](int t) {
            const std::int64_t delta = t % 2 == 0 ? 1 : -1;
            for (int i = 0; i < kOps; ++i) {
                (void)store.incrementBy("balance", delta);
            }
        });
        CHECK(store.get("balance") == "1000"); // as many +1 as -1
        CHECK(store.version("balance") == std::uint64_t{kThreads} * kOps + 1);
    }
}

// --- 5. GET and SET -----------------------------------------------------------

void getAndSet()
{
    // Writers store long values made of one repeated letter; readers must
    // only ever see a whole value, never a torn mix of two.
    const std::string valueA(4'096, 'A');
    const std::string valueB(4'096, 'B');
    for (int round = 0; round < kRounds; ++round) {
        StorageEngine store;
        store.set("doc", valueA);
        std::atomic<int> reads{0};
        runThreads(8, [&](int t) {
            for (int i = 0; i < 2'000; ++i) {
                if (t < 4) {
                    store.set("doc", (i + t) % 2 == 0 ? valueA : valueB);
                } else {
                    const auto value = store.get("doc");
                    CHECK(value == valueA || value == valueB);
                    reads.fetch_add(1);
                }
            }
        });
        CHECK(reads.load() == 4 * 2'000);
        CHECK(store.verifyIntegrity());
        CHECK(store.memoryEstimate().dataBytes == 3 + 4'096);
    }
}

// --- 6. DELETE and EXISTS -----------------------------------------------------

void deleteAndExists()
{
    constexpr int kThreads = 9;
    constexpr int kOps = 5'000;
    for (int round = 0; round < kRounds; ++round) {
        StorageEngine store;
        std::atomic<int> creates{0};
        std::atomic<int> removes{0};
        runThreads(kThreads, [&](int t) {
            for (int i = 0; i < kOps; ++i) {
                const std::string key = "k" + std::to_string(i % 10);
                if (t % 3 == 0) {
                    // incrementBy reports the new value, so a result of 1
                    // means this call created the key: an exact count.
                    if (valueOf(store.incrementBy(key, 1)) == 1) {
                        creates.fetch_add(1);
                    }
                } else if (t % 3 == 1) {
                    if (store.remove(key)) {
                        removes.fetch_add(1);
                    }
                } else {
                    // Separate calls, so other threads may act between
                    // them; each one alone sees a whole value.
                    (void)store.exists(key);
                    const auto value = store.get(key);
                    CHECK(!value || std::stoll(*value) >= 1);
                }
            }
        });
        // Every successful remove deleted a key that a create made, and
        // whatever is left was created and not yet removed.
        CHECK(removes.load() <= creates.load());
        CHECK(static_cast<int>(store.size()) == creates.load() - removes.load());
        CHECK(store.verifyIntegrity());
    }
}

// --- 7. MSET and MGET ---------------------------------------------------------

void msetAndGetMany()
{
    // Writers store batches {a:i, b:i, c:i}; readers must never see values
    // from two different batches in one getMany or one entries() snapshot.
    for (int round = 0; round < kRounds; ++round) {
        StorageEngine store;
        store.setMany({{"a", "0"}, {"b", "0"}, {"c", "0"}});
        runThreads(8, [&store](int t) {
            for (int i = 1; i <= 2'000; ++i) {
                if (t < 4) {
                    const std::string v = std::to_string(t) + ":" + std::to_string(i);
                    store.setMany({{"a", v}, {"b", v}, {"c", v}});
                } else if (t < 6) {
                    const auto values = store.getMany({"a", "b", "c"});
                    CHECK(values.size() == 3 && values[0] && values[0] == values[1] && values[1] == values[2]);
                } else {
                    const auto snapshot = store.entries();
                    CHECK(snapshot.size() == 3);
                    bool same = true;
                    for (const auto& pair : snapshot) {
                        same = same && pair.second == snapshot.front().second;
                    }
                    CHECK(same);
                }
            }
        });
        CHECK(store.verifyIntegrity());
    }
}

// --- 8. EXPIRE and GET --------------------------------------------------------

void expireAndGet()
{
    for (int round = 0; round < kRounds; ++round) {
        SharedClock clock;
        StorageEngine store(clock.source());
        constexpr int kKeys = 500;
        for (int i = 0; i < kKeys; ++i) {
            store.set("k" + std::to_string(i), "v");
        }
        std::atomic<bool> done{false};
        runThreads(6, [&](int t) {
            if (t == 0) {
                // Moves time forward while the others work.
                for (int i = 0; i < 200; ++i) {
                    clock.advance(std::chrono::milliseconds{50});
                    std::this_thread::yield();
                }
                done.store(true);
            } else if (t < 3) {
                for (int i = 0; !done.load(); i = (i + 1) % kKeys) {
                    (void)store.expire("k" + std::to_string(i), seconds{1});
                }
            } else {
                for (int i = 0; !done.load(); i = (i + 7) % kKeys) {
                    const auto value = store.get("k" + std::to_string(i));
                    CHECK(!value || *value == "v");
                }
            }
        });
        // Once every deadline has passed, nothing is visible any more.
        clock.advance(seconds{2});
        CHECK(store.size() == store.stats().keys);
        std::size_t live = 0;
        for (int i = 0; i < kKeys; ++i) {
            live += store.exists("k" + std::to_string(i)) ? 1U : 0U;
        }
        // Keys that never got an expiry are still there; the rest are gone.
        CHECK(live == store.size());
        CHECK(store.stats().expiringKeys == 0);
        CHECK(store.stats().expiredKeys + live == std::uint64_t{kKeys});
        CHECK(store.verifyIntegrity());
    }
}

// --- 9. PERSIST and TTL -------------------------------------------------------

void persistAndTtl()
{
    for (int round = 0; round < kRounds; ++round) {
        SharedClock clock; // never advanced: nothing can expire
        StorageEngine store(clock.source());
        store.set("k", "v");
        std::atomic<int> persisted{0};
        runThreads(6, [&](int t) {
            for (int i = 0; i < 5'000; ++i) {
                if (t < 2) {
                    CHECK(store.expire("k", seconds{100}));
                } else if (t < 4) {
                    if (store.persist("k")) {
                        persisted.fetch_add(1);
                    }
                } else {
                    const auto info = store.ttl("k");
                    // Always one of two whole states, never missing.
                    CHECK(info.status == TtlStatus::NoExpiry ||
                          (info.status == TtlStatus::Expiring && info.remaining == seconds{100}));
                }
            }
        });
        CHECK(persisted.load() <= 2 * 5'000); // each persist undid one expire
        CHECK(store.get("k") == "v");
        CHECK(store.version("k") == std::uint64_t{1}); // metadata only
        CHECK(store.verifyIntegrity());
    }
}

// --- 10. Expiry cleanup alongside normal operations ---------------------------

void cleanupAlongsideOperations()
{
    for (int round = 0; round < kRounds; ++round) {
        SharedClock clock;
        StorageEngine store(clock.source());
        constexpr int kWriters = 4;
        constexpr int kKeysPerWriter = 2'000;
        {
            ExpiryWorker worker(store, {std::chrono::milliseconds{1}, 50, 4});
            runThreads(kWriters + 3, [&](int t) {
                if (t < kWriters) {
                    // Every key is unique, so each one expires exactly once.
                    for (int i = 0; i < kKeysPerWriter; ++i) {
                        store.set("w" + std::to_string(t) + ":" + std::to_string(i), "v", seconds{1});
                        store.set("permanent" + std::to_string(t) + ":" + std::to_string(i % 10), "p");
                    }
                } else if (t == kWriters) {
                    for (int i = 0; i < 300; ++i) {
                        clock.advance(std::chrono::milliseconds{10});
                        std::this_thread::yield();
                    }
                } else if (t == kWriters + 1) {
                    for (int i = 0; i < 300; ++i) {
                        (void)store.removeExpired(20);
                    }
                } else {
                    for (int i = 0; i < 2'000; ++i) {
                        (void)store.stats();
                        (void)store.get("w0:" + std::to_string(i));
                    }
                }
            });
            clock.advance(seconds{10}); // every expiring key is now due
        } // the worker is stopped and joined here
        while (store.removeExpired(1'000) > 0) {
        }
        const auto stats = store.stats();
        CHECK(stats.keys == std::size_t{kWriters} * 10); // only the permanent keys
        CHECK(stats.expiredKeys == std::uint64_t{kWriters} * kKeysPerWriter);
        CHECK(stats.expiringKeys == 0);
        CHECK(store.verifyIntegrity());
    }
}

void workerRemovesExpiredKeysInTheBackground()
{
    SharedClock clock;
    StorageEngine store(clock.source());
    for (int i = 0; i < 1'000; ++i) {
        store.set("k" + std::to_string(i), "v", seconds{1});
    }
    store.set("permanent", "v");
    ExpiryWorker worker(store, {std::chrono::milliseconds{5}, 100, 3});
    clock.advance(seconds{1});
    // No reads or writes from here on: only the worker can remove the keys.
    // Wait for it, up to a generous deadline (it needs a few ticks).
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (store.stats().expiredKeys < 1'000 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    CHECK(store.stats().expiredKeys == 1'000);
    CHECK(store.memoryEstimate().dataBytes == 9 + 1);
    worker.stop();
    worker.stop(); // idempotent
    CHECK(store.verifyIntegrity());
}

void workerOptionsAreValidated()
{
    StorageEngine store;
    bool threw = false;
    try {
        ExpiryWorker worker(store, {std::chrono::milliseconds{0}, 10, 1});
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);
    threw = false;
    try {
        ExpiryWorker worker(store, {std::chrono::milliseconds{10}, 0, 1});
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);
    // Default options; construction and destruction alone must not hang.
    { ExpiryWorker worker(store); }
}

// --- 11. LRU access and eviction ----------------------------------------------

void lruAccessAndEviction()
{
    for (int round = 0; round < kRounds; ++round) {
        StorageEngine store;
        constexpr int kThreads = 8;
        constexpr int kKeysPerThread = 2'000;
        store.setMaxMemory(std::size_t{64} * 1024);
        runThreads(kThreads, [&store](int t) {
            for (int i = 0; i < kKeysPerThread; ++i) {
                store.set("t" + std::to_string(t) + ":" + std::to_string(i), "value");
                (void)store.get("t" + std::to_string((t + 1) % kThreads) + ":" + std::to_string(i / 2));
                (void)store.getMany({"t0:0", "t1:1"});
            }
        });
        const auto stats = store.stats();
        // Every key was written once and never deleted: each one is either
        // still there or was evicted, exactly once.
        CHECK(stats.keys + stats.evictedKeys == std::uint64_t{kThreads} * kKeysPerThread);
        CHECK(stats.evictedKeys > 0);
        CHECK(store.memoryUsage() <= *store.maxMemory());
        CHECK(store.verifyIntegrity());
    }
}

// --- 12. FLUSHDB and ordinary operations --------------------------------------

void clearAlongsideOperations()
{
    for (int round = 0; round < kRounds; ++round) {
        StorageEngine store;
        runThreads(6, [&store](int t) {
            for (int i = 0; i < 3'000; ++i) {
                if (t == 0) {
                    if (i % 100 == 0) {
                        store.clear();
                    }
                } else if (t < 4) {
                    store.setMany({{"a" + std::to_string(t), "1"}, {"b" + std::to_string(t), "1"}});
                    (void)store.incrementBy("n", 1);
                } else {
                    // A snapshot never shows half of a batch: clear() and
                    // setMany() are each atomic.
                    const auto snapshot = store.entries();
                    for (int w = 1; w < 4; ++w) {
                        const auto has = [&snapshot](const std::string& key) {
                            return std::any_of(snapshot.begin(), snapshot.end(),
                                               [&key](const auto& pair) { return pair.first == key; });
                        };
                        CHECK(has("a" + std::to_string(w)) == has("b" + std::to_string(w)));
                    }
                }
            }
        });
        CHECK(store.verifyIntegrity());
        store.clear();
        CHECK(store.size() == 0);
        CHECK(store.memoryEstimate().dataBytes == 0);
    }
}

// --- 13. Memory-limit changes and writes --------------------------------------

void limitChangesAlongsideWrites()
{
    for (int round = 0; round < kRounds; ++round) {
        StorageEngine store;
        runThreads(6, [&store](int t) {
            for (int i = 0; i < 3'000; ++i) {
                if (t == 0) {
                    switch (i % 3) {
                    case 0: store.setMaxMemory(std::size_t{256} * 1024); break;
                    case 1: store.setMaxMemory(std::size_t{1024} * 1024); break;
                    default: store.setMaxMemory(std::nullopt); break;
                    }
                } else {
                    store.set("t" + std::to_string(t) + ":" + std::to_string(i), "value");
                    (void)store.memoryUsage();
                }
            }
        });
        store.setMaxMemory(std::size_t{256} * 1024);
        CHECK(store.memoryUsage() <= std::size_t{256} * 1024);
        const auto stats = store.stats();
        CHECK(stats.keys + stats.evictedKeys == std::uint64_t{5} * 3'000);
        CHECK(store.verifyIntegrity());
    }
}

// --- Copies of an engine in use -----------------------------------------------

void copyWhileWriting()
{
    StorageEngine store;
    runThreads(4, [&store](int t) {
        for (int i = 0; i < 2'000; ++i) {
            if (t == 0) {
                if (i % 50 == 0) {
                    const StorageEngine copy = store; // a consistent snapshot
                    CHECK(copy.verifyIntegrity());
                }
            } else {
                store.set("t" + std::to_string(t) + ":" + std::to_string(i), "v", seconds{100});
            }
        }
    });
    CHECK(store.size() == 3 * 2'000);
    CHECK(store.verifyIntegrity());
}

} // namespace

int main()
{
    const std::vector<std::pair<const char*, std::function<void()>>> tests = {
        {"threads setting different keys", setDifferentKeys},
        {"threads updating the same key", updateSameKey},
        {"100 threads x 1000 INCR on one key", incrementSameKey},
        {"concurrent INCR and DECR", incrementAndDecrement},
        {"concurrent GET and SET", getAndSet},
        {"concurrent DELETE and EXISTS", deleteAndExists},
        {"concurrent MSET and MGET", msetAndGetMany},
        {"concurrent EXPIRE and GET", expireAndGet},
        {"concurrent PERSIST and TTL", persistAndTtl},
        {"expiry cleanup alongside operations", cleanupAlongsideOperations},
        {"worker removes expired keys in the background", workerRemovesExpiredKeysInTheBackground},
        {"worker options are validated", workerOptionsAreValidated},
        {"concurrent LRU access and eviction", lruAccessAndEviction},
        {"concurrent FLUSHDB and operations", clearAlongsideOperations},
        {"memory-limit changes alongside writes", limitChangesAlongsideWrites},
        {"copying an engine in use", copyWhileWriting},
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

    std::cout << '\n'
              << (tests.size() - failedTests) << '/' << tests.size() << " tests passed\n";
    return failedTests == 0 ? 0 : 1;
}
