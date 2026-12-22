#include "storage/ExpiryWorker.hpp"

#include "log/Logger.hpp"

#include <exception>
#include <stdexcept>
#include <string>

namespace miniredis::storage {

ExpiryWorker::ExpiryWorker(StorageEngine& storage) : ExpiryWorker(storage, Options{}) {}

ExpiryWorker::ExpiryWorker(StorageEngine& storage, Options options)
    : storage_(storage), options_(options),
      lastSweepTicks_(std::chrono::steady_clock::now().time_since_epoch().count())
{
    if (options_.interval <= std::chrono::milliseconds::zero() || options_.batchSize == 0 ||
        options_.maxBatchesPerTick == 0) {
        throw std::invalid_argument("ExpiryWorker: interval, batchSize and maxBatchesPerTick must be positive");
    }
    // Started last, once every member it uses is initialised.
    running_ = true;
    thread_ = std::jthread([this](const std::stop_token& stopToken) {
        run(stopToken);
        running_ = false;
    });
}

ExpiryWorker::~ExpiryWorker()
{
    stop();
}

void ExpiryWorker::stop()
{
    if (thread_.joinable()) {
        thread_.request_stop(); // also wakes the wait in run()
        thread_.join();
    }
}

void ExpiryWorker::run(const std::stop_token& stopToken)
{
    while (!stopToken.stop_requested()) {
        {
            std::unique_lock lock(mutex_);
            // Returns at the end of the interval, or at once when a stop is
            // requested (the stop token wakes the condition variable).
            wake_.wait_for(lock, stopToken, options_.interval, [] { return false; });
        }
        if (stopToken.stop_requested()) {
            break;
        }
        sweep();
    }
}

void ExpiryWorker::sweep()
{
    try {
        for (std::size_t batch = 0; batch < options_.maxBatchesPerTick; ++batch) {
            if (storage_.removeExpired(options_.batchSize) < options_.batchSize) {
                break;
            }
        }
        sweeps_.fetch_add(1, std::memory_order_relaxed);
        lastSweepTicks_.store(std::chrono::steady_clock::now().time_since_epoch().count(),
                              std::memory_order_relaxed);
    } catch (const std::exception& error) {
        // Error isolation: a failed sweep (e.g. out of memory) must not end
        // the thread; lazy expiry still hides expired keys meanwhile.
        failures_.fetch_add(1, std::memory_order_relaxed);
        log::error("expiry", std::string("Expiry sweep failed: ") + error.what());
    } catch (...) {
        failures_.fetch_add(1, std::memory_order_relaxed);
        log::error("expiry", "Expiry sweep failed: unknown exception");
    }
}

ExpiryWorker::Status ExpiryWorker::status() const
{
    Status result;
    result.running = running_.load();
    result.lastSweep = std::chrono::steady_clock::time_point(
        std::chrono::steady_clock::duration(lastSweepTicks_.load(std::memory_order_relaxed)));
    result.interval = options_.interval;
    result.sweeps = sweeps_.load(std::memory_order_relaxed);
    result.failures = failures_.load(std::memory_order_relaxed);
    return result;
}

} // namespace miniredis::storage
