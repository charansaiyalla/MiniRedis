#include "storage/ExpiryWorker.hpp"

#include <stdexcept>

namespace miniredis::storage {

ExpiryWorker::ExpiryWorker(StorageEngine& storage) : ExpiryWorker(storage, Options{}) {}

ExpiryWorker::ExpiryWorker(StorageEngine& storage, Options options) : storage_(storage), options_(options)
{
    if (options_.interval <= std::chrono::milliseconds::zero() || options_.batchSize == 0 ||
        options_.maxBatchesPerTick == 0) {
        throw std::invalid_argument("ExpiryWorker: interval, batchSize and maxBatchesPerTick must be positive");
    }
    // Started last, once every member it uses is initialised.
    thread_ = std::jthread([this](const std::stop_token& stopToken) { run(stopToken); });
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
        for (std::size_t batch = 0; batch < options_.maxBatchesPerTick; ++batch) {
            if (storage_.removeExpired(options_.batchSize) < options_.batchSize) {
                break;
            }
        }
    }
}

} // namespace miniredis::storage
