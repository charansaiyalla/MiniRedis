#include "net/ConnectionLimiter.hpp"

#include <stdexcept>
#include <utility>

namespace miniredis::net {

ConnectionLimiter::Slot& ConnectionLimiter::Slot::operator=(Slot&& other) noexcept
{
    if (this != &other) {
        release();
        owner_ = std::exchange(other.owner_, nullptr);
    }
    return *this;
}

void ConnectionLimiter::Slot::release() noexcept
{
    if (owner_ != nullptr) {
        owner_->active_.fetch_sub(1);
        owner_ = nullptr;
    }
}

ConnectionLimiter::ConnectionLimiter(std::size_t maxConnections) : max_(maxConnections)
{
    if (maxConnections == 0) {
        throw std::invalid_argument("the connection limit must be at least 1");
    }
}

std::optional<ConnectionLimiter::Slot> ConnectionLimiter::tryAcquire() noexcept
{
    std::size_t current = active_.load();
    do {
        if (current >= max_) {
            return std::nullopt;
        }
    } while (!active_.compare_exchange_weak(current, current + 1));
    return Slot(this);
}

} // namespace miniredis::net
