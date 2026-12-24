#include "persistence/PersistenceManager.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <system_error>
#include <utility>

#include "log/Logger.hpp"
#include "persistence/Format.hpp"

namespace miniredis::persistence {

namespace {

using miniredis::storage::Mutation;
namespace fs = std::filesystem;

constexpr const char* kComponent = "persistence";
constexpr const char* kSnapshotName = "dump.mrdb";
constexpr const char* kSnapshotTemp = "dump.mrdb.tmp";

// The sequence number of the last record the calling thread appended (for
// afterWrite); reset by beforeWrite.
thread_local std::uint64_t t_lastSequence = 0;
// Set by the journal installed at stop(): the write was not persisted.
constexpr std::uint64_t kNotPersisted = ~std::uint64_t{0};

std::int64_t wallNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string lower(std::string text)
{
    for (char& c : text) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return text;
}

std::optional<bool> parseFlag(const std::string& text)
{
    const std::string value = lower(text);
    if (value == "1" || value == "true" || value == "on" || value == "yes") {
        return true;
    }
    if (value == "0" || value == "false" || value == "off" || value == "no") {
        return false;
    }
    return std::nullopt;
}

std::optional<std::uint64_t> parseNumber(std::string_view text)
{
    std::uint64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc() || end != text.data() + text.size() || text.empty()) {
        return std::nullopt;
    }
    return value;
}

// "64mb", "512kb", "1gb", "1048576" (bytes).
std::optional<std::uint64_t> parseSize(const std::string& text)
{
    std::string value = lower(text);
    std::uint64_t multiplier = 1;
    const auto strip = [&](std::string_view suffix, std::uint64_t factor) {
        if (value.size() > suffix.size() && value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0) {
            value.resize(value.size() - suffix.size());
            multiplier = factor;
            return true;
        }
        return false;
    };
    (void)(strip("gb", 1ULL << 30) || strip("mb", 1ULL << 20) || strip("kb", 1ULL << 10) || strip("b", 1));
    const auto number = parseNumber(value);
    if (!number || *number > (1ULL << 50) / multiplier) {
        return std::nullopt;
    }
    return *number * multiplier;
}

// appendonly.<n>.aof -> n
std::optional<std::uint64_t> segmentNumber(const std::string& name)
{
    constexpr std::string_view prefix = "appendonly.";
    constexpr std::string_view suffix = ".aof";
    if (name.size() <= prefix.size() + suffix.size() || name.compare(0, prefix.size(), prefix) != 0 ||
        name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) {
        return std::nullopt;
    }
    return parseNumber(std::string_view(name).substr(prefix.size(), name.size() - prefix.size() - suffix.size()));
}

std::optional<std::chrono::milliseconds> remaining(std::int64_t expiresAt, std::int64_t wallNow)
{
    if (expiresAt == kNoExpiry) {
        return std::nullopt;
    }
    return std::chrono::milliseconds(expiresAt - wallNow);
}

} // namespace

std::string_view fsyncPolicyName(FsyncPolicy policy) noexcept
{
    switch (policy) {
    case FsyncPolicy::Always: return "always";
    case FsyncPolicy::EverySecond: return "everysec";
    case FsyncPolicy::No: return "no";
    }
    return "everysec";
}

std::string describePersistence(const PersistenceConfig& config)
{
    if (!config.enabled) {
        return "Persistence: off (data is kept in memory only and lost when the server stops; "
               "MINIREDIS_PERSISTENCE=on keeps it)";
    }
    return "Persistence: on (data directory " + config.dataDirectory.string() + ", fsync " +
           std::string(fsyncPolicyName(config.fsync)) + ")";
}

PersistenceConfigResult persistenceConfigFromEnvironment(
    const std::function<std::optional<std::string>(const std::string&)>& lookup)
{
    PersistenceConfig config;
    const auto invalid = [](const std::string& message) { return PersistenceConfigResult{std::nullopt, message}; };
    if (const auto value = lookup("MINIREDIS_PERSISTENCE")) {
        const auto flag = parseFlag(*value);
        if (!flag) {
            return invalid("MINIREDIS_PERSISTENCE must be on or off, got '" + *value + "'");
        }
        config.enabled = *flag;
    }
    if (const auto value = lookup("MINIREDIS_DATA_DIR")) {
        if (value->empty()) {
            return invalid("MINIREDIS_DATA_DIR must not be empty");
        }
        config.dataDirectory = *value;
    }
    if (const auto value = lookup("MINIREDIS_AOF_FSYNC")) {
        const std::string policy = lower(*value);
        if (policy == "always") {
            config.fsync = FsyncPolicy::Always;
        } else if (policy == "everysec") {
            config.fsync = FsyncPolicy::EverySecond;
        } else if (policy == "no") {
            config.fsync = FsyncPolicy::No;
        } else {
            return invalid("MINIREDIS_AOF_FSYNC must be always, everysec or no, got '" + *value + "'");
        }
    }
    if (const auto value = lookup("MINIREDIS_SNAPSHOT_INTERVAL")) {
        const auto seconds = parseNumber(*value);
        if (!seconds || *seconds > 7 * 24 * 3600) {
            return invalid("MINIREDIS_SNAPSHOT_INTERVAL must be seconds between 0 and 604800, got '" + *value + "'");
        }
        config.snapshotInterval = std::chrono::seconds(*seconds);
    }
    if (const auto value = lookup("MINIREDIS_AOF_REWRITE_SIZE")) {
        const auto bytes = parseSize(*value);
        if (!bytes || (*bytes != 0 && *bytes < 1024)) {
            return invalid("MINIREDIS_AOF_REWRITE_SIZE must be 0 (off) or a size of at least 1kb, got '" + *value +
                           "'");
        }
        config.rewriteBytes = *bytes;
    }
    if (const auto value = lookup("MINIREDIS_AOF_TRUNCATE_CORRUPT")) {
        const auto flag = parseFlag(*value);
        if (!flag) {
            return invalid("MINIREDIS_AOF_TRUNCATE_CORRUPT must be yes or no, got '" + *value + "'");
        }
        config.truncateCorrupt = *flag;
    }
    return {config, ""};
}

PersistenceManager::PersistenceManager(PersistenceConfig config) : config_(std::move(config))
{
    std::error_code error;
    fs::create_directories(config_.dataDirectory, error);
    if (error) {
        throw IoError("cannot create data directory " + config_.dataDirectory.string() + ": " + error.message());
    }
    if (!fs::is_directory(config_.dataDirectory)) {
        throw IoError("data directory " + config_.dataDirectory.string() + " is not a directory");
    }
    lock_ = std::make_unique<DirectoryLock>(config_.dataDirectory);
    // Fail now, not at the first write, if the directory is not writable.
    const fs::path probe = config_.dataDirectory / "write-test.tmp";
    {
        File file(probe, File::Mode::Truncate);
        file.write("ok");
        file.sync();
    }
    fs::remove(probe, error);
}

PersistenceManager::~PersistenceManager()
{
    try {
        stop();
    } catch (...) {
        // stop() logs its own failures.
    }
}

fs::path PersistenceManager::segmentPath(std::uint64_t segment) const
{
    return config_.dataDirectory / ("appendonly." + std::to_string(segment) + ".aof");
}

RecoveryReport PersistenceManager::recover(miniredis::storage::StorageEngine& engine,
                                           std::optional<std::size_t> maxMemory)
{
    const auto started = std::chrono::steady_clock::now();
    RecoveryReport report;
    engine.setMaxMemory(std::nullopt); // the limit is checked once everything is loaded
    const fs::path& directory = config_.dataDirectory;

    std::vector<std::uint64_t> segments;
    for (const auto& item : fs::directory_iterator(directory)) {
        const std::string name = item.path().filename().string();
        if (name == kSnapshotTemp) {
            // An interrupted snapshot: dump.mrdb (if any) is still the old,
            // complete one, and the AOF still holds everything after it.
            std::error_code error;
            fs::remove(item.path(), error);
            ++report.temporaryFilesRemoved;
            report.warnings.push_back("removed " + name + " left by an interrupted snapshot");
        } else if (const auto number = segmentNumber(name)) {
            segments.push_back(*number);
        }
    }
    std::sort(segments.begin(), segments.end());

    const std::int64_t wallNow = wallNowMs();
    std::uint64_t covered = 0;
    std::uint64_t lastSequence = 0;
    const auto apply = [&](Mutation mutation) {
        const bool expired = mutation.ttl && *mutation.ttl <= std::chrono::milliseconds::zero() &&
                             (mutation.kind == Mutation::Kind::Set || mutation.kind == Mutation::Kind::Expire);
        (void)engine.applyMutation(mutation);
        if (expired) {
            ++report.expiredDropped;
        }
    };

    const fs::path snapshotPath = directory / kSnapshotName;
    if (fs::exists(snapshotPath)) {
        std::string content;
        {
            File file(snapshotPath, File::Mode::Read);
            content = file.readAll();
        }
        LoadedSnapshot snapshot;
        try {
            snapshot = decodeSnapshot(content);
        } catch (const FormatError& error) {
            throw RecoveryError("cannot load the snapshot " + snapshotPath.string() + ": " + error.what() +
                                ". The server does not start with possibly missing data; restore the file from "
                                "a backup, or move it away to start without it (data it held is then lost).");
        }
        content.clear();
        content.shrink_to_fit();
        for (auto& entry : snapshot.entries) {
            if (entry.expiresAt != kNoExpiry && entry.expiresAt <= wallNow) {
                ++report.expiredDropped;
                continue;
            }
            apply({Mutation::Kind::Set, std::move(entry.key), std::move(entry.value), entry.version,
                   remaining(entry.expiresAt, wallNow)});
        }
        engine.restoreLastVersion(snapshot.lastVersion);
        covered = snapshot.coversSegment;
        lastSequence = snapshot.lastSequence;
        report.snapshotLoaded = true;
        report.snapshotEntries = snapshot.entries.size();
    }

    std::vector<std::uint64_t> pending;
    for (const std::uint64_t segment : segments) {
        if (segment <= covered) {
            // Already in the snapshot: the previous run stopped before it
            // could delete this segment. Replaying it again is not needed.
            std::error_code error;
            fs::remove(segmentPath(segment), error);
            report.warnings.push_back("removed appendonly." + std::to_string(segment) +
                                      ".aof, already contained in the snapshot");
        } else {
            pending.push_back(segment);
        }
    }

    for (std::size_t i = 0; i < pending.size(); ++i) {
        const std::uint64_t segment = pending[i];
        const bool last = i + 1 == pending.size();
        const fs::path path = segmentPath(segment);
        const std::string name = path.filename().string();
        File file(path, File::Mode::Append);
        const std::string content = file.readAll();
        AofScan scan = scanAof(content, last);
        if (!content.empty() && scan.end == AofScan::End::Clean && scan.segment != segment) {
            scan.end = AofScan::End::Corrupt;
            scan.problem = "header names segment " + std::to_string(scan.segment);
            scan.validBytes = 0;
            scan.records.clear();
        }
        if (scan.end == AofScan::End::Incompatible) {
            throw RecoveryError("append-only file " + name + " has an incompatible " + scan.problem +
                                "; it was written by another version of MiniRedis.");
        }
        for (AofRecord& record : scan.records) {
            if (record.sequence <= lastSequence) {
                ++report.duplicatesSkipped;
                continue;
            }
            for (StoredMutation& stored : record.mutations) {
                apply({stored.kind, std::move(stored.key), std::move(stored.value), stored.version,
                       remaining(stored.expiresAt, wallNow)});
            }
            lastSequence = record.sequence;
            ++report.recordsReplayed;
        }
        ++report.segmentsRead;
        if (scan.end == AofScan::End::TruncatedTail) {
            const std::uint64_t discarded = content.size() - scan.validBytes;
            file.truncate(scan.validBytes);
            file.sync();
            report.tailBytesDiscarded += discarded;
            report.warnings.push_back(name + ": discarded an incomplete last record (" + std::to_string(discarded) +
                                      " bytes, " + scan.problem + "), as left by a crash during a write");
        } else if (scan.end == AofScan::End::Corrupt) {
            std::uint64_t after = content.size() - scan.validBytes;
            for (std::size_t j = i + 1; j < pending.size(); ++j) {
                std::error_code error;
                after += fs::file_size(segmentPath(pending[j]), error);
            }
            if (!config_.truncateCorrupt) {
                throw RecoveryError("append-only file " + name + " is corrupt (" + scan.problem + "). " +
                                    std::to_string(after) +
                                    " bytes of changes follow the damage. Restore the data directory from a "
                                    "backup, or start once with MINIREDIS_AOF_TRUNCATE_CORRUPT=yes to discard the "
                                    "damaged record and everything after it.");
            }
            file.truncate(scan.validBytes);
            file.sync();
            for (std::size_t j = i + 1; j < pending.size(); ++j) {
                const fs::path later = segmentPath(pending[j]);
                std::error_code error;
                fs::rename(later, fs::path(later.string() + ".discarded"), error);
            }
            report.corruptBytesDiscarded = after;
            report.warnings.push_back(name + " is corrupt (" + scan.problem + "); discarded " +
                                      std::to_string(after) +
                                      " bytes from there on (MINIREDIS_AOF_TRUNCATE_CORRUPT); later segments were "
                                      "renamed to *.discarded");
            break;
        }
    }

    // Replay ran without the limit, so the bucket array may have grown past
    // what the live engine had: size it to the keys before comparing.
    engine.shrinkIndex();
    if (maxMemory && engine.memoryUsage() > *maxMemory) {
        throw RecoveryError("the recovered data needs an estimated " + std::to_string(engine.memoryUsage()) +
                            " bytes, more than MINIREDIS_MAX_MEMORY (" + std::to_string(*maxMemory) +
                            " bytes). Raise the limit; nothing is evicted silently at start-up.");
    }
    engine.setMaxMemory(maxMemory);

    {
        const std::lock_guard lock(mutex_);
        const std::uint64_t highest = segments.empty() ? 0 : segments.back();
        nextSegment_ = std::max(covered, highest) + 1;
        nextSequence_ = lastSequence + 1;
    }
    report.keys = engine.size();
    report.duration =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
    for (const std::string& warning : report.warnings) {
        log::warning(kComponent, warning);
    }
    log::info(kComponent, "Recovered " + std::to_string(report.keys) + " keys in " +
                              std::to_string(report.duration.count()) + " ms (snapshot: " +
                              (report.snapshotLoaded ? std::to_string(report.snapshotEntries) + " entries" : "none") +
                              "; " + std::to_string(report.recordsReplayed) + " AOF records from " +
                              std::to_string(report.segmentsRead) + " segments; " +
                              std::to_string(report.expiredDropped) + " expired while down)");
    {
        const std::lock_guard lock(mutex_);
        recovery_ = report;
    }
    return report;
}

void PersistenceManager::openSegment(std::uint64_t segment)
{
    segmentFile_ = File(segmentPath(segment), File::Mode::Truncate);
    segmentFile_.write(encodeAofHeader(segment));
    segmentFile_.sync();
    syncDirectory(config_.dataDirectory);
}

void PersistenceManager::start(miniredis::storage::StorageEngine& engine)
{
    {
        const std::lock_guard lock(mutex_);
        if (started_) {
            throw std::logic_error("PersistenceManager::start called twice");
        }
        started_ = true;
        currentSegment_ = nextSegment_++;
        writerSegment_ = currentSegment_;
    }
    try {
        openSegment(currentSegment_); // before the threads: errors surface here
    } catch (...) {
        // Not started after all: stop() (and the destructor) then have
        // nothing to undo, and the caller reports the error.
        const std::lock_guard lock(mutex_);
        started_ = false;
        throw;
    }
    engine_ = &engine;
    engine.setJournal([this](std::vector<Mutation>& group) { append(group); });
    writer_ = std::thread([this] { writerLoop(); });
    maintenance_ = std::thread([this] { maintenanceLoop(); });
    log::info(kComponent, "Append-only file " + segmentPath(currentSegment_).filename().string() + " (fsync " +
                              std::string(fsyncPolicyName(config_.fsync)) + ")");
}

void PersistenceManager::append(std::vector<Mutation>& group)
{
    std::unique_lock lock(mutex_);
    // Backpressure: if the disk cannot keep up, writers wait here (holding
    // the engine lock, so every write waits) until the buffer drains.
    progress_.wait(lock, [this] { return bufferedBytes_ < config_.maxBufferBytes || failed_ || stopping_; });
    if (failed_ || stopping_) {
        t_lastSequence = nextSequence_; // never synced: afterWrite reports it
        return;
    }
    const std::uint64_t sequence = nextSequence_++;
    if (chunks_.empty() || chunks_.back().segment != currentSegment_) {
        chunks_.push_back({currentSegment_, {}, 0});
    }
    Chunk& chunk = chunks_.back();
    const std::size_t before = chunk.bytes.size();
    try {
        appendAofRecord(chunk.bytes, sequence, group, wallNowMs());
    } catch (const std::exception& error) {
        chunk.bytes.resize(before);
        fail(std::string("cannot record a write: ") + error.what());
        t_lastSequence = sequence; // never synced: afterWrite reports it
        return;
    }
    chunk.lastSequence = sequence;
    const std::size_t added = chunk.bytes.size() - before;
    bufferedBytes_ += added;
    aofBytesSinceSnapshot_ += added;
    ++changesSinceSnapshot_;
    t_lastSequence = sequence;
    writerWake_.notify_one();
}

void PersistenceManager::fail(const std::string& message)
{
    // Called with mutex_ held.
    if (!failed_) {
        failed_ = true;
        failure_ = message;
        log::error(kComponent, "Persistence failed: " + message + ". Write commands are refused from now on.");
    }
    chunks_.clear();
    bufferedBytes_ = 0;
    progress_.notify_all();
}

void PersistenceManager::writerLoop()
{
    using Clock = std::chrono::steady_clock;
    std::unique_lock lock(mutex_);
    Clock::time_point lastSync = Clock::now();
    std::uint64_t fileSize = segmentFile_.isOpen() ? segmentFile_.size() : 0;
    std::uint64_t openSegmentNumber = writerSegment_;
    for (;;) {
        if (chunks_.empty() && !stopping_) {
            if (config_.fsync == FsyncPolicy::EverySecond && writtenSequence_ > syncedSequence_) {
                writerWake_.wait_until(lock, lastSync + std::chrono::seconds(1));
            } else {
                writerWake_.wait(lock, [this] { return !chunks_.empty() || stopping_ || forceSync_; });
            }
        }
        std::deque<Chunk> work;
        work.swap(chunks_);
        std::size_t workBytes = 0;
        for (const Chunk& chunk : work) {
            workBytes += chunk.bytes.size();
        }
        const bool finishing = stopping_ && work.empty();
        const bool unsynced = writtenSequence_ > syncedSequence_;
        const bool forced = std::exchange(forceSync_, false);
        const bool failedAlready = failed_;
        lock.unlock();

        std::uint64_t written = 0;
        bool synced = false;
        std::string error;
        if (!failedAlready) {
            try {
                bool wrote = false;
                for (const Chunk& chunk : work) {
                    if (chunk.segment != openSegmentNumber) {
                        segmentFile_.sync();
                        segmentFile_.close();
                        openSegment(chunk.segment);
                        openSegmentNumber = chunk.segment;
                        fileSize = segmentFile_.size();
                    }
                    if (!chunk.bytes.empty()) {
                        try {
                            segmentFile_.write(chunk.bytes);
                        } catch (...) {
                            // Cut a partial write back to whole records.
                            try {
                                segmentFile_.truncate(fileSize);
                            } catch (...) {
                            }
                            throw;
                        }
                        fileSize += chunk.bytes.size();
                        wrote = true;
                    }
                    written = std::max(written, chunk.lastSequence);
                }
                const bool syncDue =
                    finishing || (forced && (wrote || unsynced)) || (config_.fsync == FsyncPolicy::Always && wrote) ||
                    (config_.fsync == FsyncPolicy::EverySecond && (wrote || unsynced) &&
                     Clock::now() - lastSync >= std::chrono::seconds(1));
                if (syncDue && segmentFile_.isOpen()) {
                    segmentFile_.sync();
                    synced = true;
                    lastSync = Clock::now();
                }
            } catch (const std::exception& e) {
                error = e.what();
            }
        }

        lock.lock();
        bufferedBytes_ -= std::min(bufferedBytes_, workBytes);
        if (!error.empty()) {
            fail(error);
        } else if (!failedAlready) {
            writtenSequence_ = std::max(writtenSequence_, written);
            writerSegment_ = openSegmentNumber;
            if (synced) {
                syncedSequence_ = writtenSequence_;
                lastSyncUnixMs_ = wallNowMs();
            }
        }
        progress_.notify_all();
        if (finishing) {
            break;
        }
    }
    lock.unlock();
    segmentFile_.close();
}

void PersistenceManager::maintenanceLoop()
{
    using Clock = std::chrono::steady_clock;
    Clock::time_point lastSnapshot = Clock::now();
    Clock::time_point nextAttempt = Clock::now();
    std::unique_lock lock(mutex_);
    while (!stopping_) {
        maintenanceWake_.wait_for(lock, std::chrono::seconds(1), [this] { return stopping_; });
        if (stopping_) {
            break;
        }
        const auto now = Clock::now();
        const bool byTime = config_.snapshotInterval.count() > 0 && changesSinceSnapshot_ > 0 &&
                            now - lastSnapshot >= config_.snapshotInterval;
        const bool bySize = config_.rewriteBytes > 0 && aofBytesSinceSnapshot_ >= config_.rewriteBytes;
        if (!(byTime || bySize) || failed_ || now < nextAttempt) {
            continue;
        }
        lock.unlock();
        try {
            snapshotNow();
            lastSnapshot = Clock::now();
        } catch (const std::exception& error) {
            log::error(kComponent, std::string("Snapshot failed (retrying in 60 s): ") + error.what());
            nextAttempt = Clock::now() + std::chrono::seconds(60);
        }
        lock.lock();
    }
}

void PersistenceManager::snapshotNow()
{
    const std::lock_guard snapshotLock(snapshotMutex_);
    if (engine_ == nullptr) {
        throw IoError("persistence is not started");
    }
    const auto started = std::chrono::steady_clock::now();
    std::uint64_t covered = 0;
    std::uint64_t sequence = 0;
    // Copy the data and switch to a new AOF segment at the same instant
    // (under the engine's lock): the snapshot holds exactly the segments
    // before the switch.
    miniredis::storage::StorageEngine::Snapshot copy = engine_->snapshot([&] {
        const std::lock_guard lock(mutex_);
        covered = currentSegment_;
        sequence = nextSequence_ - 1;
        currentSegment_ = nextSegment_++;
        chunks_.push_back({currentSegment_, {}, sequence}); // tells the writer to switch files
        aofBytesSinceSnapshot_ = 0;
        changesSinceSnapshot_ = 0;
        writerWake_.notify_one();
    });

    const fs::path temp = config_.dataDirectory / kSnapshotTemp;
    const fs::path target = config_.dataDirectory / kSnapshotName;
    std::uint64_t bytes = 0;
    try {
        File file(temp, File::Mode::Truncate);
        const std::int64_t wallNow = wallNowMs();
        SnapshotWriter writer(file, covered, sequence, copy.lastVersion, wallNow, copy.entries.size());
        for (const auto& entry : copy.entries) {
            writer.add(entry, wallNow);
        }
        writer.finish();
        file.sync();
        bytes = file.size();
        file.close();
        replaceFile(temp, target);
        syncDirectory(config_.dataDirectory);
    } catch (const std::exception& error) {
        std::error_code ignored;
        fs::remove(temp, ignored);
        const std::lock_guard lock(mutex_);
        ++snapshotFailures_;
        lastSnapshotError_ = error.what();
        throw;
    }
    const std::size_t entries = copy.entries.size();
    copy.entries.clear();
    copy.entries.shrink_to_fit();

    {
        // The covered segments can go once the writer has moved past them.
        std::unique_lock lock(mutex_);
        progress_.wait(lock, [&] { return writerSegment_ > covered || failed_ || stopping_; });
        if (failed_ || writerSegment_ <= covered) {
            return;
        }
    }
    removeSegmentsUpTo(covered);
    const auto duration =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
    {
        const std::lock_guard lock(mutex_);
        ++snapshots_;
        lastSnapshotUnixMs_ = wallNowMs();
        lastSnapshotBytes_ = bytes;
        lastSnapshotDuration_ = duration;
        lastSnapshotError_.clear();
    }
    log::info(kComponent, "Snapshot of " + std::to_string(entries) + " keys (" + std::to_string(bytes) +
                              " bytes) in " + std::to_string(duration.count()) + " ms; AOF compacted");
}

void PersistenceManager::removeSegmentsUpTo(std::uint64_t segment)
{
    std::error_code error;
    for (const auto& item : fs::directory_iterator(config_.dataDirectory, error)) {
        const auto number = segmentNumber(item.path().filename().string());
        if (number && *number <= segment) {
            std::error_code removeError;
            fs::remove(item.path(), removeError);
            if (removeError) {
                // Harmless: recovery skips segments the snapshot covers.
                log::warning(kComponent, "Could not delete " + item.path().filename().string() + ": " +
                                             removeError.message());
            }
        }
    }
}

void PersistenceManager::stop()
{
    {
        const std::lock_guard lock(mutex_);
        if (!started_ || stopped_) {
            stopped_ = true;
            return;
        }
    }
    bool healthy = false;
    {
        const std::lock_guard lock(mutex_);
        healthy = !failed_;
    }
    if (config_.snapshotOnShutdown && healthy) {
        try {
            snapshotNow();
        } catch (const std::exception& error) {
            log::error(kComponent, std::string("Final snapshot failed (the AOF is kept): ") + error.what());
        }
    }
    // No more appends (waits for any write in progress). A write that still
    // reaches the engine is marked, so afterWrite reports it as not persisted
    // instead of acknowledging it.
    if (engine_ != nullptr) {
        engine_->setJournal([](std::vector<Mutation>&) { t_lastSequence = kNotPersisted; });
    }
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
        writerWake_.notify_all();
        maintenanceWake_.notify_all();
        progress_.notify_all();
    }
    if (writer_.joinable()) {
        writer_.join();
    }
    if (maintenance_.joinable()) {
        maintenance_.join();
    }
    {
        const std::lock_guard lock(mutex_);
        stopped_ = true;
    }
    log::info(kComponent, "Closed");
}

PersistenceStatus PersistenceManager::status() const
{
    const std::lock_guard lock(mutex_);
    PersistenceStatus status;
    status.enabled = true;
    status.healthy = !failed_;
    status.failure = failure_;
    status.fsync = config_.fsync;
    status.segment = currentSegment_;
    status.aofBytes = aofBytesSinceSnapshot_;
    status.lastSequence = nextSequence_ - 1;
    status.writtenSequence = writtenSequence_;
    status.syncedSequence = syncedSequence_;
    status.lastSyncUnixMs = lastSyncUnixMs_;
    status.lastSnapshotUnixMs = lastSnapshotUnixMs_;
    status.lastSnapshotBytes = lastSnapshotBytes_;
    status.lastSnapshotDuration = lastSnapshotDuration_;
    status.snapshots = snapshots_;
    status.snapshotFailures = snapshotFailures_;
    status.lastSnapshotError = lastSnapshotError_;
    status.recovery = recovery_;
    return status;
}

std::optional<std::string> PersistenceManager::syncAll()
{
    std::unique_lock lock(mutex_);
    const auto problem = [this]() -> std::optional<std::string> {
        if (failed_) {
            return "persistence failure (" + failure_ + ")";
        }
        if (stopping_ || stopped_ || !started_) {
            return std::string("persistence is closed");
        }
        return std::nullopt;
    };
    if (auto refused = problem()) {
        return refused;
    }
    const std::uint64_t target = nextSequence_ - 1;
    if (syncedSequence_ >= target) {
        return std::nullopt;
    }
    forceSync_ = true;
    writerWake_.notify_all();
    progress_.wait(lock, [&] { return syncedSequence_ >= target || failed_ || stopping_ || stopped_; });
    if (syncedSequence_ >= target) {
        return std::nullopt;
    }
    return problem().value_or("persistence is closed");
}

std::optional<std::string> PersistenceManager::beforeWrite()
{
    t_lastSequence = 0;
    const std::lock_guard lock(mutex_);
    if (failed_) {
        return "Persistence failure (" + failure_ +
               "); write commands are refused until the problem is fixed and the server restarted.";
    }
    if (stopping_ || stopped_) {
        return std::string("Persistence is closed (server shutting down); write commands are refused.");
    }
    return std::nullopt;
}

std::optional<std::string> PersistenceManager::afterWrite()
{
    const std::uint64_t sequence = t_lastSequence;
    if (sequence == 0) {
        return std::nullopt; // the command changed nothing
    }
    if (sequence == kNotPersisted) {
        return std::string("The change was applied in memory but not persisted (server shutting down).");
    }
    std::unique_lock lock(mutex_);
    if (config_.fsync == FsyncPolicy::Always) {
        progress_.wait(lock, [&] { return syncedSequence_ >= sequence || failed_ || stopped_; });
    }
    if ((failed_ || stopping_) && syncedSequence_ < sequence && writtenSequence_ < sequence) {
        return "The change was applied in memory but could not be persisted (" +
               (failed_ ? failure_ : std::string("server shutting down")) + ").";
    }
    return std::nullopt;
}

} // namespace miniredis::persistence
