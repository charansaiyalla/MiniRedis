#pragma once

// Durable storage for one StorageEngine: an append-only file (AOF) of every
// write, periodic snapshots that compact it, and recovery at start-up.
// docs/persistence.md describes the design, guarantees and file formats.
//
// Life cycle (one engine, one data directory):
//
//   PersistenceManager manager(config);    // locks the directory
//   auto report = manager.recover(engine, maxMemory); // snapshot + AOF replay
//   processor.setWriteGate(&manager);
//   manager.start(engine);                 // journal every write from now on
//   ...                                    // serve
//   manager.stop();                        // final snapshot, flush, close
//
// How a write becomes durable:
//   1. The engine applies it and, still under its lock, hands the group of
//      mutations to append(), which encodes one AOF record into a buffer.
//      Holding the engine lock makes the AOF order the order of effect.
//   2. A writer thread writes the buffer to the current segment file and
//      syncs it according to the policy:
//        always    sync after every batch; a write command's reply waits for
//                  that sync (group commit: one fsync covers every write
//                  that arrived meanwhile);
//        everysec  sync once per second; a crash of the machine may lose up
//                  to about one second of acknowledged writes, a crash of
//                  the process loses nothing that was written;
//        no        never sync explicitly; the operating system decides.
//   3. If writing or syncing fails (disk full, I/O error), persistence is
//      marked failed: later write commands are refused (beforeWrite) and a
//      write that was applied but not persisted is reported as an error
//      (afterWrite). Reads keep working.
//
// Snapshots: the engine is copied under its lock, and at the same instant
// the AOF switches to a new segment, so the snapshot contains exactly the
// segments before it. The copy is written to dump.mrdb.tmp, synced, and
// atomically renamed to dump.mrdb; then the covered segments are deleted.
// That is the AOF rewrite (compaction). Triggered by time, by AOF size and
// at shutdown.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "persistence/FileIo.hpp"
#include "processor/CommandProcessor.hpp"
#include "storage/StorageEngine.hpp"

namespace miniredis::persistence {

enum class FsyncPolicy { Always, EverySecond, No };

[[nodiscard]] std::string_view fsyncPolicyName(FsyncPolicy policy) noexcept; // "always", "everysec", "no"

struct PersistenceConfig {
    bool enabled = false;
    std::filesystem::path dataDirectory = "data";
    FsyncPolicy fsync = FsyncPolicy::EverySecond;
    std::chrono::seconds snapshotInterval{300}; // 0: no periodic snapshot
    std::uint64_t rewriteBytes = 64ULL * 1024 * 1024; // AOF size that triggers a snapshot; 0: never
    bool truncateCorrupt = false; // recover past a corrupt record by discarding it and what follows
    std::size_t maxBufferBytes = 64 * 1024 * 1024; // unwritten AOF data before writes wait
    bool snapshotOnShutdown = true;
};

struct PersistenceConfigResult {
    std::optional<PersistenceConfig> config;
    std::string error;
};

// MINIREDIS_PERSISTENCE (off), MINIREDIS_DATA_DIR (./data),
// MINIREDIS_AOF_FSYNC (everysec), MINIREDIS_SNAPSHOT_INTERVAL (300 s),
// MINIREDIS_AOF_REWRITE_SIZE (64mb), MINIREDIS_AOF_TRUNCATE_CORRUPT (no).
[[nodiscard]] PersistenceConfigResult persistenceConfigFromEnvironment(
    const std::function<std::optional<std::string>(const std::string&)>& lookup);

// One line for start-up output, e.g. "Persistence: on (data directory
// data, fsync everysec)" or "Persistence: off (data is lost when the
// server stops)".
[[nodiscard]] std::string describePersistence(const PersistenceConfig& config);

// Recovery refused to start: the message says what is wrong and what to do.
class RecoveryError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct RecoveryReport {
    bool snapshotLoaded = false;
    std::size_t snapshotEntries = 0;
    std::size_t segmentsRead = 0;
    std::size_t recordsReplayed = 0;
    std::size_t duplicatesSkipped = 0;
    std::size_t expiredDropped = 0;     // keys whose time ran out while the server was down
    std::uint64_t tailBytesDiscarded = 0;    // incomplete last record (crash during a write)
    std::uint64_t corruptBytesDiscarded = 0; // only with truncateCorrupt
    std::size_t temporaryFilesRemoved = 0;   // from an interrupted snapshot
    std::size_t keys = 0;
    std::chrono::milliseconds duration{0};
    std::vector<std::string> warnings;
};

struct PersistenceStatus {
    bool enabled = false;
    bool healthy = true;
    std::string failure;
    FsyncPolicy fsync = FsyncPolicy::EverySecond;
    std::uint64_t segment = 0;              // current AOF segment
    std::uint64_t aofBytes = 0;             // AOF bytes since the last snapshot
    std::uint64_t lastSequence = 0;         // last record appended
    std::uint64_t writtenSequence = 0;      // handed to the operating system
    std::uint64_t syncedSequence = 0;       // forced to disk (0 with policy "no")
    std::optional<std::int64_t> lastSyncUnixMs;
    std::optional<std::int64_t> lastSnapshotUnixMs;
    std::uint64_t lastSnapshotBytes = 0;
    std::chrono::milliseconds lastSnapshotDuration{0};
    std::uint64_t snapshots = 0;
    std::uint64_t snapshotFailures = 0;
    std::string lastSnapshotError;
    RecoveryReport recovery;
};

class PersistenceManager final : public miniredis::processor::WriteGate {
public:
    // Creates the data directory if needed, checks that it is writable and
    // locks it. Throws IoError with the reason.
    explicit PersistenceManager(PersistenceConfig config);
    ~PersistenceManager() override;

    PersistenceManager(const PersistenceManager&) = delete;
    PersistenceManager& operator=(const PersistenceManager&) = delete;

    // Loads the snapshot and replays the AOF into `engine`, which must be
    // empty. The memory limit is applied afterwards: if the recovered data
    // does not fit, RecoveryError (nothing is evicted silently). Throws
    // RecoveryError for an invalid snapshot, an incompatible format, or a
    // corrupt record not at the end of the log (unless truncateCorrupt).
    RecoveryReport recover(miniredis::storage::StorageEngine& engine, std::optional<std::size_t> maxMemory);

    // Starts journaling `engine` into a new segment. Call once, after
    // recover(). The engine must outlive stop().
    void start(miniredis::storage::StorageEngine& engine);

    // Takes a snapshot and deletes the AOF segments it covers. Throws
    // IoError if the snapshot could not be written (the AOF is kept).
    void snapshotNow();

    // Makes every write journaled so far durable now, whatever the fsync
    // policy: waits until the writer thread has written and synced it.
    // Returns nullopt once it is, or the reason it cannot be (persistence
    // failed or is closing). A shard migration's target calls it before it
    // confirms the copy, so the source never deletes keys the target holds
    // only in memory.
    [[nodiscard]] std::optional<std::string> syncAll();

    // Final snapshot (if configured and healthy), flush, sync, close; stops
    // journaling. Idempotent; the destructor calls it.
    void stop();

    [[nodiscard]] PersistenceStatus status() const;
    [[nodiscard]] const PersistenceConfig& config() const noexcept { return config_; }

    // WriteGate.
    [[nodiscard]] std::optional<std::string> beforeWrite() override;
    [[nodiscard]] std::optional<std::string> afterWrite() override;

private:
    struct Chunk {
        std::uint64_t segment = 0;
        std::string bytes;
        std::uint64_t lastSequence = 0;
    };

    void append(std::vector<miniredis::storage::Mutation>& group);
    void writerLoop();
    void maintenanceLoop();
    void fail(const std::string& message);
    void openSegment(std::uint64_t segment);
    [[nodiscard]] std::filesystem::path segmentPath(std::uint64_t segment) const;
    void removeSegmentsUpTo(std::uint64_t segment);

    PersistenceConfig config_;
    std::unique_ptr<DirectoryLock> lock_;
    miniredis::storage::StorageEngine* engine_ = nullptr;

    // Guards everything below up to the threads.
    mutable std::mutex mutex_;
    std::condition_variable writerWake_;   // data to write, or stop
    std::condition_variable progress_;     // written/synced/drained/failed changed
    std::deque<Chunk> chunks_;
    std::size_t bufferedBytes_ = 0;
    std::uint64_t currentSegment_ = 0;     // segment new records go to
    std::uint64_t nextSegment_ = 1;
    std::uint64_t nextSequence_ = 1;
    std::uint64_t writtenSequence_ = 0;
    std::uint64_t syncedSequence_ = 0;
    std::uint64_t writerSegment_ = 0;      // segment the writer has open
    std::uint64_t aofBytesSinceSnapshot_ = 0;
    std::uint64_t changesSinceSnapshot_ = 0;
    std::optional<std::int64_t> lastSyncUnixMs_;
    bool failed_ = false;
    std::string failure_;
    bool forceSync_ = false; // syncAll() asks the writer for a sync now
    bool stopping_ = false;
    bool started_ = false;
    bool stopped_ = false;

    // Snapshot bookkeeping (guarded by mutex_ as well).
    std::optional<std::int64_t> lastSnapshotUnixMs_;
    std::uint64_t lastSnapshotBytes_ = 0;
    std::chrono::milliseconds lastSnapshotDuration_{0};
    std::uint64_t snapshots_ = 0;
    std::uint64_t snapshotFailures_ = 0;
    std::string lastSnapshotError_;
    RecoveryReport recovery_;

    std::mutex snapshotMutex_; // one snapshot at a time
    std::condition_variable maintenanceWake_;
    File segmentFile_; // used by the writer thread only
    std::thread writer_;
    std::thread maintenance_;
};

} // namespace miniredis::persistence
