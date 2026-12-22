#pragma once

#include <condition_variable>
#include <cstddef>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace miniredis::concurrency {

// Thrown by submit/trySubmit once shutdown() has begun: the task was not
// accepted and will never run.
class ThreadPoolStopped : public std::runtime_error {
public:
    ThreadPoolStopped() : std::runtime_error("ThreadPool: shut down; no new tasks are accepted") {}
};

// A fixed set of worker threads executing submitted tasks from one bounded
// FIFO queue.
//
// - Workers sleep on a condition variable while the queue is empty (no busy
//   waiting) and take one task at a time, so every accepted task runs exactly
//   once, on one worker.
// - The queue is bounded, so a burst of submissions cannot grow memory
//   without limit. When it is full, submit() blocks until a worker frees a
//   slot (backpressure) and trySubmit() returns std::nullopt at once; no task
//   is ever dropped silently.
// - Results and exceptions reach the caller through std::future: a task that
//   throws does not affect its worker, which goes on with the next task.
// - shutdown() stops accepting tasks, lets the workers finish every task
//   already accepted (queued ones included), and joins them. It is safe to
//   call more than once and from several threads, and the destructor calls
//   it, so no joinable thread is ever left behind. A submission racing with
//   shutdown is either accepted (and then runs) or rejected with
//   ThreadPoolStopped, never lost.
//
// All public member functions are thread-safe. shutdown() (and therefore the
// destructor) must not be called from one of the pool's own tasks: a worker
// cannot join itself, so that throws std::logic_error and leaves the pool
// unchanged.
class ThreadPool {
public:
    static constexpr std::size_t kDefaultQueueCapacity = 1024;
    static constexpr std::size_t kMaxDefaultWorkers = 64;
    static constexpr std::size_t kFallbackWorkers = 4;

    // std::thread::hardware_concurrency(), clamped to 1..kMaxDefaultWorkers;
    // kFallbackWorkers if the platform reports 0 (unknown).
    [[nodiscard]] static std::size_t defaultWorkerCount() noexcept;

    // defaultWorkerCount() workers, kDefaultQueueCapacity queued tasks.
    ThreadPool();
    // Throws std::invalid_argument if workers or queueCapacity is 0.
    explicit ThreadPool(std::size_t workers, std::size_t queueCapacity = kDefaultQueueCapacity);

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;
    ThreadPool(ThreadPool&&) = delete;
    ThreadPool& operator=(ThreadPool&&) = delete;

    ~ThreadPool();

    // Queues f(args...) and returns a future for its result (or exception).
    // Arguments are copied or moved into the task. Blocks while the queue is
    // full. Throws ThreadPoolStopped if the pool is (or, while waiting,
    // becomes) shut down.
    template <typename F, typename... Args>
    auto submit(F&& f, Args&&... args) -> std::future<std::invoke_result_t<std::decay_t<F>, std::decay_t<Args>...>>
    {
        auto [task, future] = makeTask(std::forward<F>(f), std::forward<Args>(args)...);
        enqueue(std::move(task), true);
        return std::move(future);
    }

    // As submit(), but never blocks: returns std::nullopt if the queue is
    // full (the task is not queued). Throws ThreadPoolStopped after shutdown.
    template <typename F, typename... Args>
    auto trySubmit(F&& f, Args&&... args)
        -> std::optional<std::future<std::invoke_result_t<std::decay_t<F>, std::decay_t<Args>...>>>
    {
        auto [task, future] = makeTask(std::forward<F>(f), std::forward<Args>(args)...);
        if (!enqueue(std::move(task), false)) {
            return std::nullopt;
        }
        return std::move(future);
    }

    // Stops accepting tasks, runs every task already accepted, joins all
    // workers. Returns once they are joined. Idempotent.
    void shutdown();

    [[nodiscard]] std::size_t workerCount() const noexcept { return workerCount_; }
    [[nodiscard]] std::size_t queueCapacity() const noexcept { return queueCapacity_; }
    // Tasks accepted but not yet started (a snapshot).
    [[nodiscard]] std::size_t queuedTasks() const;
    [[nodiscard]] bool isShutDown() const;

private:
    using Task = std::function<void()>;

    template <typename F, typename... Args> static auto makeTask(F&& f, Args&&... args)
    {
        using Result = std::invoke_result_t<std::decay_t<F>, std::decay_t<Args>...>;
        // std::function needs a copyable target; packaged_task is move-only,
        // so it is shared. Exactly one worker ever invokes it.
        auto packaged = std::make_shared<std::packaged_task<Result()>>(
            [fn = std::forward<F>(f), ... bound = std::forward<Args>(args)]() mutable -> Result {
                return std::invoke(std::move(fn), std::move(bound)...);
            });
        std::future<Result> future = packaged->get_future();
        Task task = [packaged] { (*packaged)(); };
        return std::pair<Task, std::future<Result>>(std::move(task), std::move(future));
    }

    // Returns false only when wait is false and the queue is full.
    bool enqueue(Task task, bool wait);
    void workerLoop();

    const std::size_t workerCount_;
    const std::size_t queueCapacity_;

    mutable std::mutex mutex_;
    std::condition_variable taskAvailable_; // workers wait here
    std::condition_variable spaceAvailable_; // blocked submitters wait here
    std::queue<Task> tasks_;
    bool stopping_ = false;

    std::mutex joinMutex_; // serialises joining between concurrent shutdowns
    std::vector<std::thread> workers_;
};

} // namespace miniredis::concurrency
