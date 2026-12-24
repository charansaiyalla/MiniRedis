#include "concurrency/ThreadPool.hpp"

#include <algorithm>

namespace miniredis::concurrency {

namespace {

// The pool whose worker loop the calling thread runs, if any. Set by the
// worker itself, so it is exact: thread ids are not compared (a finished
// worker's id may be reused by an unrelated thread, as on Linux), and no
// std::thread object is read while another shutdown() may be joining it.
thread_local const ThreadPool* t_workerOf = nullptr;

} // namespace

std::size_t ThreadPool::defaultWorkerCount() noexcept
{
    const std::size_t hint = std::thread::hardware_concurrency();
    if (hint == 0) {
        return kFallbackWorkers;
    }
    return std::clamp<std::size_t>(hint, 1, kMaxDefaultWorkers);
}

ThreadPool::ThreadPool() : ThreadPool(defaultWorkerCount(), kDefaultQueueCapacity) {}

ThreadPool::ThreadPool(std::size_t workers, std::size_t queueCapacity)
    : workerCount_(workers), queueCapacity_(queueCapacity)
{
    if (workers == 0) {
        throw std::invalid_argument("ThreadPool: worker count must be at least 1");
    }
    if (queueCapacity == 0) {
        throw std::invalid_argument("ThreadPool: queue capacity must be at least 1");
    }
    workers_.reserve(workers);
    try {
        for (std::size_t i = 0; i < workers; ++i) {
            workers_.emplace_back([this] { workerLoop(); });
        }
    } catch (...) {
        // Could not start every thread: stop and join the ones that started,
        // so no joinable thread is left behind.
        shutdown();
        throw;
    }
}

ThreadPool::~ThreadPool()
{
    shutdown();
}

bool ThreadPool::enqueue(Task task, bool wait)
{
    {
        std::unique_lock lock(mutex_);
        if (wait) {
            spaceAvailable_.wait(lock, [this] { return stopping_ || tasks_.size() < queueCapacity_; });
        }
        if (stopping_) {
            throw ThreadPoolStopped();
        }
        if (tasks_.size() >= queueCapacity_) {
            return false;
        }
        tasks_.push(std::move(task));
    }
    taskAvailable_.notify_one();
    return true;
}

void ThreadPool::workerLoop()
{
    t_workerOf = this;
    for (;;) {
        Task task;
        {
            std::unique_lock lock(mutex_);
            taskAvailable_.wait(lock, [this] { return stopping_ || !tasks_.empty(); });
            if (tasks_.empty()) {
                return; // stopping and drained
            }
            task = std::move(tasks_.front());
            tasks_.pop();
        }
        spaceAvailable_.notify_one();
        // A packaged_task stores its callable's exception in the future, so
        // this does not throw for a failing task. The catch only guards the
        // worker against anything unexpected.
        try {
            task();
        } catch (...) {
        }
    }
}

void ThreadPool::shutdown()
{
    // Checked first, so a refused call changes nothing: the pool keeps
    // accepting and running tasks. (The std::thread objects are read only
    // under joinMutex_, since another shutdown() may be joining them.)
    if (t_workerOf == this) {
        throw std::logic_error("ThreadPool: shutdown() called from one of its own tasks");
    }
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    taskAvailable_.notify_all();
    spaceAvailable_.notify_all();

    const std::lock_guard joinLock(joinMutex_);
    for (auto& worker : workers_) {
        if (worker.joinable()) {
            worker.join();
        }
    }
}

std::size_t ThreadPool::queuedTasks() const
{
    const std::lock_guard lock(mutex_);
    return tasks_.size();
}

bool ThreadPool::isShutDown() const
{
    const std::lock_guard lock(mutex_);
    return stopping_;
}

} // namespace miniredis::concurrency
