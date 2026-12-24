#include "cluster/ReplicationLog.hpp"

#include <utility>

#include "cluster/ClusterTypes.hpp"
#include "persistence/Format.hpp"

namespace miniredis::cluster {

namespace {
thread_local std::uint64_t t_lastOffset = 0;
}

ReplicationLog::ReplicationLog(std::size_t limitBytes) : limitBytes_(limitBytes) {}

void ReplicationLog::activate(std::string replId, std::uint64_t offset)
{
    const std::lock_guard lock(mutex_);
    active_ = true;
    replId_ = std::move(replId);
    offset_ = offset;
    backlog_.clear();
    bytes_ = 0;
    appended_.notify_all();
}

void ReplicationLog::deactivate()
{
    const std::lock_guard lock(mutex_);
    active_ = false;
    backlog_.clear();
    bytes_ = 0;
    appended_.notify_all();
}

bool ReplicationLog::active() const
{
    const std::lock_guard lock(mutex_);
    return active_;
}

std::uint64_t ReplicationLog::append(const std::vector<miniredis::storage::Mutation>& group)
{
    std::uint64_t offset = 0;
    bool wake = false;
    {
        const std::lock_guard lock(mutex_);
        if (!active_) {
            return 0;
        }
        wake = waiters_ > 0;
        offset = ++offset_;
        std::string bytes;
        miniredis::persistence::appendAofRecord(bytes, offset, group, wallNowMs());
        bytes_ += bytes.size();
        backlog_.push_back({offset, std::move(bytes)});
        trimLocked();
    }
    t_lastOffset = offset;
    // This runs inside the engine's lock (the engine's observer), so every
    // microsecond here delays other commands. Only a reader that is waiting
    // needs a wake-up (one that is busy sends this record with its next
    // reply), and it is woken after unlocking, so it does not block on the
    // lock straight away. No wake-up is lost: a reader registers in
    // waiters_ under the lock before it waits, and append() reads waiters_
    // under the same lock after adding the record.
    if (wake) {
        appended_.notify_all();
    }
    return offset;
}

std::uint64_t ReplicationLog::lastOffsetOnThisThread() noexcept
{
    return t_lastOffset;
}

void ReplicationLog::resetOffsetOnThisThread() noexcept
{
    t_lastOffset = 0;
}

void ReplicationLog::trimLocked()
{
    // Keep at least the newest record, however large.
    while (bytes_ > limitBytes_ && backlog_.size() > 1) {
        bytes_ -= backlog_.front().bytes.size();
        backlog_.pop_front();
    }
}

ReplicationLog::Position ReplicationLog::position() const
{
    const std::lock_guard lock(mutex_);
    Position position;
    position.replId = replId_;
    position.offset = offset_;
    position.firstOffset = backlog_.empty() ? 0 : backlog_.front().offset;
    position.backlogBytes = bytes_;
    position.backlogRecords = backlog_.size();
    return position;
}

ReplicationLog::ReadResult ReplicationLog::read(const std::string& replId, std::uint64_t after, std::size_t maxBytes,
                                                std::chrono::milliseconds wait)
{
    std::unique_lock lock(mutex_);
    ReadResult result;
    const auto check = [&]() -> bool {
        if (!active_) {
            result.fullSyncNeeded = true;
            result.reason = "this node is not a primary";
            return false;
        }
        if (replId != replId_) {
            result.fullSyncNeeded = true;
            result.reason = "replication history changed";
            return false;
        }
        if (after > offset_) {
            result.fullSyncNeeded = true;
            result.reason = "replica is ahead of the primary (offset " + std::to_string(after) + " > " +
                            std::to_string(offset_) + ")";
            return false;
        }
        if (after < offset_ && (backlog_.empty() || backlog_.front().offset > after + 1)) {
            result.fullSyncNeeded = true;
            result.reason = "offset " + std::to_string(after + 1) + " is no longer in the backlog";
            return false;
        }
        return true;
    };
    if (!check()) {
        return result;
    }
    if (after == offset_ && wait.count() > 0 && !closed_) {
        const std::string history = replId_;
        ++waiters_;
        appended_.wait_for(lock, wait, [&] { return closed_ || offset_ > after || !active_ || replId_ != history; });
        --waiters_;
        if (!check()) {
            return result;
        }

    }
    result.lastOffset = offset_;
    if (after < offset_) {
        std::uint64_t index = after + 1 - backlog_.front().offset; // within the backlog: checked above
        std::size_t total = 0;
        while (index < backlog_.size()) {
            const std::string& bytes = backlog_[index].bytes;
            if (!result.records.empty() && total + bytes.size() > maxBytes) {
                break;
            }
            total += bytes.size();
            result.records.push_back(bytes);
            ++index;
        }
    }
    return result;
}

void ReplicationLog::close()
{
    const std::lock_guard lock(mutex_);
    closed_ = true;
    appended_.notify_all();
}

} // namespace miniredis::cluster
