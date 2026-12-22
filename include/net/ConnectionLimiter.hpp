#pragma once

#include <atomic>
#include <cstddef>
#include <optional>

namespace miniredis::net {

// Counts open connections against a fixed maximum. A connection holds a Slot
// for its whole life; destroying (or moving out of) the Slot frees it, so a
// connection can never be counted twice or forgotten, whichever way it ends.
// The limiter must outlive every Slot it hands out. Thread-safe.
class ConnectionLimiter {
public:
    class Slot {
    public:
        Slot(Slot&& other) noexcept : owner_(other.owner_) { other.owner_ = nullptr; }
        Slot& operator=(Slot&& other) noexcept;
        Slot(const Slot&) = delete;
        Slot& operator=(const Slot&) = delete;
        ~Slot() { release(); }

    private:
        friend class ConnectionLimiter;
        explicit Slot(ConnectionLimiter* owner) noexcept : owner_(owner) {}
        void release() noexcept;

        ConnectionLimiter* owner_;
    };

    // maxConnections must be at least 1 (std::invalid_argument otherwise).
    explicit ConnectionLimiter(std::size_t maxConnections);
    ConnectionLimiter(const ConnectionLimiter&) = delete;
    ConnectionLimiter& operator=(const ConnectionLimiter&) = delete;

    // A slot, or std::nullopt if maxConnections slots are already taken.
    [[nodiscard]] std::optional<Slot> tryAcquire() noexcept;

    [[nodiscard]] std::size_t active() const noexcept { return active_.load(); }
    [[nodiscard]] std::size_t maxConnections() const noexcept { return max_; }

private:
    const std::size_t max_;
    std::atomic<std::size_t> active_{0};
};

} // namespace miniredis::net
