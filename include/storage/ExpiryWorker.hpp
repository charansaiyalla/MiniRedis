#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <stop_token>
#include <thread>

#include "storage/StorageEngine.hpp"

namespace miniredis::storage {

// Background active expiry: a thread that periodically removes keys whose
// time is up from one StorageEngine, so their memory is freed even if
// nobody touches them again and no other writes happen.
//
// Every tick it calls StorageEngine::removeExpired(batchSize) up to
// maxBatchesPerTick times, stopping early once a batch comes back smaller
// than batchSize (nothing more is expired). The engine's own lock is taken
// once per batch and released in between, so other threads' operations
// interleave with a long cleanup instead of waiting for all of it. Between
// ticks the thread sleeps on a condition variable: no busy waiting.
//
// RAII: the thread starts in the constructor and is stopped and joined in
// the destructor (or by stop()). The engine must outlive the worker; declare
// the worker after the engine so it is destroyed first.
class ExpiryWorker {
public:
    struct Options {
        std::chrono::milliseconds interval{100};
        std::size_t batchSize = 200;
        std::size_t maxBatchesPerTick = 10;
    };

    explicit ExpiryWorker(StorageEngine& storage);
    // Throws std::invalid_argument if interval is not positive or batchSize
    // or maxBatchesPerTick is zero.
    ExpiryWorker(StorageEngine& storage, Options options);

    ExpiryWorker(const ExpiryWorker&) = delete;
    ExpiryWorker& operator=(const ExpiryWorker&) = delete;

    ~ExpiryWorker();

    // Stops the thread and waits for it. Safe to call more than once.
    void stop();

private:
    void run(const std::stop_token& stopToken);

    StorageEngine& storage_;
    Options options_;
    std::mutex mutex_;                   // for waiting on wake_ only
    std::condition_variable_any wake_;
    std::jthread thread_;                // last: starts after everything above
};

} // namespace miniredis::storage
