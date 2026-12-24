#pragma once

// The primary's replication log (docs/replication.md).
//
// Every group of mutations the engine journals (one write command, one
// eviction, ...) becomes one record with the next offset of the current
// replication history. A history is identified by a random id (replId);
// offsets are unique and strictly increasing within it, starting at 1, so
// (replId, offset) names one exact point of the data's evolution. A new
// history starts when a node becomes primary (first start, promotion, or a
// restart that cannot prove its data matches the old history).
//
// Records use the append-only file's record encoding (persistence/Format):
// length-prefixed, binary-safe keys and values, absolute expiry times, a
// CRC-32. The log keeps the most recent records in memory, up to a byte
// limit (the backlog); a replica that falls further behind than the backlog
// reaches gets a full synchronisation instead - it never skips records.
//
// append() is called by the engine's observer while the engine lock is
// held, so record order is exactly the order writes took effect.

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include "storage/StorageEngine.hpp"

namespace miniredis::cluster {

class ReplicationLog {
public:
    explicit ReplicationLog(std::size_t limitBytes);

    // Starts a history: `offset` is the position the current data already
    // corresponds to (0 for a new history). Drops the backlog. While a log
    // is inactive (a replica), append() records nothing.
    void activate(std::string replId, std::uint64_t offset);
    void deactivate();
    [[nodiscard]] bool active() const;

    // Appends one record; returns its offset (0 when inactive). Also
    // remembered per thread (lastOffsetOnThisThread), so the write gate can
    // wait for the record of the command the thread just ran.
    std::uint64_t append(const std::vector<miniredis::storage::Mutation>& group);
    [[nodiscard]] static std::uint64_t lastOffsetOnThisThread() noexcept;
    static void resetOffsetOnThisThread() noexcept;

    struct Position {
        std::string replId;
        std::uint64_t offset = 0;      // last record
        std::uint64_t firstOffset = 0; // oldest record still in the backlog (0: none)
        std::size_t backlogBytes = 0;
        std::size_t backlogRecords = 0;
    };
    [[nodiscard]] Position position() const;

    struct ReadResult {
        bool fullSyncNeeded = false;   // history differs, or `after` is not in the backlog
        std::string reason;            // when fullSyncNeeded
        std::vector<std::string> records; // encoded, offsets after+1, after+2, ...
        std::uint64_t lastOffset = 0;  // the log's last offset when read
    };
    // Records after offset `after` of history `replId`, at most maxBytes
    // (at least one record if any). With none available, waits up to
    // `wait` for one to arrive (or for close()).
    [[nodiscard]] ReadResult read(const std::string& replId, std::uint64_t after, std::size_t maxBytes,
                                  std::chrono::milliseconds wait);

    // Wakes every waiting reader (shutdown).
    void close();

private:
    struct Record {
        std::uint64_t offset;
        std::string bytes;
    };
    void trimLocked();

    const std::size_t limitBytes_;
    mutable std::mutex mutex_;
    std::condition_variable appended_;
    int waiters_ = 0; // readers blocked in read(); append() wakes only when one is
    bool active_ = false;
    bool closed_ = false;
    std::string replId_;
    std::uint64_t offset_ = 0;
    std::deque<Record> backlog_;
    std::size_t bytes_ = 0;
};

} // namespace miniredis::cluster
