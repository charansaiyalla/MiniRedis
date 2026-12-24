// ClusterNode replication: the primary's log, FETCH and full
// synchronisation, the replica's link, the write gate (READONLY, fencing,
// min_replicas), and manual promotion. See docs/replication.md.

#include <algorithm>
#include <fstream>
#include <sstream>

#include "ClusterNodeImpl.hpp"
#include "log/Logger.hpp"
#include "persistence/FileIo.hpp"
#include "persistence/Format.hpp"
#include "security/Security.hpp"

namespace miniredis::cluster {

namespace {

constexpr std::string_view kLog = "replication";
constexpr std::size_t kFetchBytes = 4 * 1024 * 1024;

constexpr std::size_t kSyncChunk = 4 * 1024 * 1024;
constexpr std::size_t kMaxSyncSessions = 4;
constexpr auto kSyncIdle = std::chrono::seconds(60);

using miniredis::persistence::kNoExpiry;
using miniredis::storage::Mutation;

std::int64_t msSince(Clock::time_point then, Clock::time_point now)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(now - then).count();
}

} // namespace

// Converts a decoded record to engine mutations. Expiry times are absolute
// (Unix ms) on the wire; the engine takes the time left.
std::vector<Mutation> toMutations(const miniredis::persistence::AofRecord& record, std::int64_t nowMs)
{
    std::vector<Mutation> group;
    group.reserve(record.mutations.size());
    for (const auto& stored : record.mutations) {
        Mutation mutation;
        mutation.kind = stored.kind;
        mutation.key = stored.key;
        mutation.value = stored.value;
        mutation.version = stored.version;
        if (stored.expiresAt != kNoExpiry) {
            mutation.ttl = std::chrono::milliseconds(stored.expiresAt - nowMs);
        }
        group.push_back(std::move(mutation));
    }
    return group;
}

// --- Start and stop ------------------------------------------------------------

void ClusterNode::Impl::startReplication()
{
    service_.storage().setObserver([this](std::vector<Mutation>& group) { onEngineGroup(group); });
    bool replica = false;
    {
        const std::lock_guard lock(mutex_);
        if (role_ == Role::Primary) {
            if (startedFromCleanState_) {
                log_.activate(recoveredReplId_, recoveredOffset_);
                miniredis::log::info(kLog, "Continuing replication history " + recoveredReplId_ + " at offset " +
                                               std::to_string(recoveredOffset_) + " (clean restart)");
            } else {
                const std::string replId = miniredis::security::randomToken(20);
                log_.activate(replId, 0);
                miniredis::log::info(kLog, "New replication history " + replId);
            }
        } else {
            replica = true;
            if (startedFromCleanState_) {
                linkReplId_ = recoveredReplId_;
                linkOffset_ = recoveredOffset_;
            }
        }
    }
    if (replica) {
        startReplicaThread();
    }
}

void ClusterNode::Impl::stopReplication()
{
    stopReplicaThread();
}

void ClusterNode::Impl::stopReplicaThread()
{
    replicaStop_ = true;
    const std::lock_guard lock(replicaThreadMutex_);
    if (replica_.joinable()) {
        replica_.join();
    }
}

void ClusterNode::Impl::startReplicaThread()
{
    const std::lock_guard lock(replicaThreadMutex_);
    if (stopping_.load()) {
        return; // stop() joins whatever runs; nothing new may start
    }
    if (replica_.joinable()) {
        replicaStop_ = true; // restart: the old loop ends first
        replica_.join();
    }
    replicaStop_ = false;
    replica_ = std::thread([this] { replicaLoop(); });
}

void ClusterNode::Impl::onEngineGroup(const std::vector<Mutation>& group)
{
    // Called under the engine's lock: only the log's own lock is taken.
    (void)log_.append(group);
}

// --- Primary: serving replicas -------------------------------------------------------

Reply ClusterNode::Impl::onFetch(const Message& message)
{
    const std::string& replId = message.fields[0];
    const auto offset = parseUnsigned(message.fields[1]);
    const auto maxBytes = parseUnsigned(message.fields[2]);
    const auto waitMs = parseUnsigned(message.fields[3]);
    const NodeId& replica = message.fields[4];
    if (!offset || !maxBytes || !waitMs || !isValidNodeId(replica)) {
        return errorReply("PROTOCOL malformed FETCH");
    }
    {
        const std::lock_guard lock(mutex_);
        if (role_ != Role::Primary) {
            return errorReply("NOTPRIMARY this node is a replica" +
                              (replicaOf_ ? " of " + replicaOf_->text() : std::string()));
        }
    }
    const auto position = log_.position();
    {
        const std::lock_guard lock(acksMutex_);
        ReplicaState& state = replicas_[replica];
        if (const auto member = membership_->find(replica)) {
            state.address = member->info.bus;
        }
        state.lastSeen = Clock::now();
        state.streaming = replId == position.replId;
        state.fullSync = false;
        if (state.streaming) {
            state.acked = *offset;
        }
    }
    acksChanged_.notify_all();
    const auto wait = std::min(std::chrono::milliseconds(*waitMs), config_.requestTimeout / 2);
    // Answered as soon as a record exists. Holding the reply back to batch
    // single writes was measured and rejected: on Windows the short timeout
    // is rounded up to the timer tick, and every append during it still
    // wakes this thread (docs/benchmark_results/cluster.md).
    auto result = log_.read(replId, *offset, std::clamp<std::size_t>(*maxBytes, 1024, kFetchBytes), wait);
    if (result.fullSyncNeeded) {
        return Reply::array({Reply::bulk("FULLRESYNC"), Reply::bulk(result.reason)});
    }
    std::vector<Reply> items;
    items.reserve(result.records.size() + 2);
    items.push_back(Reply::bulk("RECORDS"));
    items.push_back(Reply::number(static_cast<std::int64_t>(result.lastOffset)));
    for (auto& record : result.records) {
        items.push_back(Reply::bulk(std::move(record)));
    }
    return Reply::array(std::move(items));
}

Reply ClusterNode::Impl::onSyncStart(const Message& message)
{
    const NodeId& replica = message.fields[0];
    if (!isValidNodeId(replica)) {
        return errorReply("PROTOCOL malformed SYNCSTART");
    }
    {
        const std::lock_guard lock(mutex_);
        if (role_ != Role::Primary) {
            return errorReply("NOTPRIMARY this node is a replica");
        }
    }
    {
        const std::lock_guard lock(syncMutex_);
        if (syncs_.size() >= kMaxSyncSessions) {
            return errorReply("BUSY too many synchronisations in progress; retry later");
        }
    }
    const std::string syncId = miniredis::security::randomToken(8);
    const auto path = store_->directory() / ("sync-" + syncId + ".tmp");
    // One consistent copy and the log position it corresponds to, both
    // taken under the engine's lock.
    ReplicationLog::Position position;
    auto snapshot = service_.storage().snapshot([&] { position = log_.position(); });
    {
        miniredis::persistence::File file(path, miniredis::persistence::File::Mode::Truncate);
        const std::int64_t now = wallNowMs();
        miniredis::persistence::SnapshotWriter writer(file, 0, position.offset, snapshot.lastVersion, now,
                                                      snapshot.entries.size());
        for (const auto& entry : snapshot.entries) {
            writer.add(entry, now);
        }
        writer.finish();
        file.close();
    }
    snapshot = {};
    std::uint64_t size = 0;
    {
        std::error_code error;
        size = std::filesystem::file_size(path, error);
        if (error) {
            return errorReply("cannot size the synchronisation file: " + error.message());
        }
    }
    {
        const std::lock_guard lock(syncMutex_);
        syncs_[syncId] = SyncSession{replica, path, size, Clock::now()};
    }
    {
        const std::lock_guard lock(acksMutex_);
        ReplicaState& state = replicas_[replica];
        state.fullSync = true;
        state.streaming = false;
        state.lastSeen = Clock::now();
    }
    ++counters_.fullSyncs;
    miniredis::log::info(kLog, "Full synchronisation for replica " + shortId(replica) + ": " +
                                   std::to_string(size) + " bytes at offset " + std::to_string(position.offset));
    return Reply::array({Reply::bulk(syncId), Reply::number(static_cast<std::int64_t>(size)),
                         Reply::bulk(position.replId), Reply::number(static_cast<std::int64_t>(position.offset))});
}

Reply ClusterNode::Impl::onSyncRead(const Message& message)
{
    const auto position = parseUnsigned(message.fields[1]);
    const auto length = parseUnsigned(message.fields[2]);
    if (!position || !length || *length == 0 || *length > kSyncChunk) {
        return errorReply("PROTOCOL malformed SYNCREAD");
    }
    std::filesystem::path path;
    std::uint64_t size = 0;
    {
        const std::lock_guard lock(syncMutex_);
        const auto it = syncs_.find(message.fields[0]);
        if (it == syncs_.end()) {
            return errorReply("NOSYNC unknown or expired synchronisation");
        }
        it->second.lastUse = Clock::now();
        path = it->second.file;
        size = it->second.size;
    }
    if (*position > size) {
        return errorReply("PROTOCOL SYNCREAD past the end");
    }
    const std::uint64_t count = std::min<std::uint64_t>(*length, size - *position);
    std::ifstream in(path, std::ios::binary);
    std::string chunk(static_cast<std::size_t>(count), '\0');
    in.seekg(static_cast<std::streamoff>(*position));
    in.read(chunk.data(), static_cast<std::streamsize>(count));
    if (!in) {
        return errorReply("cannot read the synchronisation file");
    }
    return Reply::bulk(std::move(chunk));
}

Reply ClusterNode::Impl::onSyncDone(const Message& message)
{
    std::filesystem::path path;
    NodeId replica;
    {
        const std::lock_guard lock(syncMutex_);
        const auto it = syncs_.find(message.fields[0]);
        if (it == syncs_.end()) {
            return Reply::simple("OK");
        }
        path = it->second.file;
        replica = it->second.replica;
        syncs_.erase(it);
    }
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    {
        const std::lock_guard lock(acksMutex_);
        replicas_[replica].fullSync = false;
    }
    return Reply::simple("OK");
}

void ClusterNode::Impl::cleanupSyncs(bool all)
{
    std::vector<std::filesystem::path> stale;
    {
        const std::lock_guard lock(syncMutex_);
        const auto now = Clock::now();
        for (auto it = syncs_.begin(); it != syncs_.end();) {
            if (all || now - it->second.lastUse > kSyncIdle) {
                stale.push_back(it->second.file);
                it = syncs_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (const auto& path : stale) {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
    }
}

// --- Replica: the link to the primary ------------------------------------------------

void ClusterNode::Impl::setLink(std::string state, std::string error)
{
    const std::lock_guard lock(mutex_);
    if (state != "streaming") {
        linkSynced_ = false;
    }
    linkState_ = std::move(state);
    linkError_ = std::move(error);
}

void ClusterNode::Impl::replicaLoop()
{
    auto backoff = std::chrono::milliseconds(100);
    std::string lastError;
    while (!replicaStop_.load() && !stopping_.load()) {
        std::optional<Endpoint> primary;
        {
            // followPrimary changes replicaOf_ under this lock before it
            // raises relink_, so a change is never missed.
            const std::lock_guard lock(mutex_);
            primary = replicaOf_;
            relink_ = false;
        }
        if (!primary) {
            setLink("error", "no primary configured");
            (void)sleepFor(std::chrono::seconds(1));
            continue;
        }
        BusClient client(*primary, credentials());
        try {
            setLink("connecting");
            client.connect();
            // A different node at the primary's address may be a new primary
            // of this group (a replacement), but never one of another group:
            // following it would replace this replica's data with another
            // shard's.
            const auto answering = membership_->find(client.peerId());
            {
                const std::lock_guard lock(mutex_);
                if (primaryId_ != client.peerId() && answering && !group_.empty() && !answering->info.group.empty() &&
                    answering->info.group != group_) {
                    throw ClusterError("the node at " + primary->text() + " is now " + shortId(client.peerId()) +
                                       ", a member of another replication group; not following it");
                }
                if (primaryId_ != client.peerId()) {
                    if (!primaryId_.empty()) {
                        miniredis::log::warning(kLog, "The node at " + primary->text() + " is now " +
                                                          shortId(client.peerId()) + " (was " +
                                                          shortId(primaryId_) + ")");
                    }
                    primaryId_ = client.peerId();
                }
            }
            stream(client);
            backoff = std::chrono::milliseconds(100);
            lastError.clear();
        } catch (const std::exception& error) {
            client.close();
            const std::string text = error.what();
            setLink("error", text);
            if (text != lastError) {
                miniredis::log::warning(kLog, "Link to primary " + primary->text() + ": " + text);
                lastError = text;
            }
            // Retry later, or at once if the primary changed meanwhile.
            {
                std::unique_lock lock(wakeMutex_);
                wake_.wait_for(lock, backoff, [this] { return stopping_.load() || relink_.load(); });
            }
            backoff = std::min(backoff * 2, std::chrono::milliseconds(2000));
        }
    }
    setLink("stopped");
}

void ClusterNode::Impl::stream(BusClient& client)
{
    bool partialCounted = false;
    const auto wait = std::clamp(config_.replicaMaxLag / 2, std::chrono::milliseconds(50),
                                 std::chrono::milliseconds(1000));
    while (!replicaStop_.load() && !stopping_.load() && !relink_.load()) {
        std::string replId;
        std::uint64_t offset = 0;
        {
            const std::lock_guard lock(mutex_);
            replId = linkReplId_;
            offset = linkOffset_;
        }
        const Reply reply = client.call(MessageType::Fetch, {replId.empty() ? "-" : replId, std::to_string(offset),
                                                             std::to_string(kFetchBytes),
                                                             std::to_string(wait.count()), id_});
        if (reply.type == Reply::Type::Error) {
            throw BusError("primary refused FETCH: " + errorText(reply), true);
        }
        if (reply.type != Reply::Type::Array || reply.elements.size() < 2) {
            throw BusError("malformed FETCH reply", true);
        }
        if (reply.elements[0].text == "FULLRESYNC") {
            miniredis::log::info(kLog, "Full synchronisation needed: " + reply.elements[1].text);
            fullSync(client);
            partialCounted = true;
            continue;
        }
        if (reply.elements[0].text != "RECORDS" || reply.elements[1].type != Reply::Type::Integer) {
            throw BusError("malformed FETCH reply", true);
        }
        if (!partialCounted) {
            partialCounted = true;
            ++counters_.partialSyncs;
            miniredis::log::info(kLog, "Streaming from offset " + std::to_string(offset) + " of " + replId +
                                           " (partial resynchronisation)");
        }
        const auto primaryOffset = static_cast<std::uint64_t>(reply.elements[1].integer);
        std::uint64_t applied = offset;
        for (std::size_t i = 2; i < reply.elements.size(); ++i) {
            const auto record = miniredis::persistence::decodeAofRecord(reply.elements[i].text);
            if (!record) {
                throw BusError("a replication record failed its checksum", true);
            }
            if (record->sequence != applied + 1) {
                // Never skip or repeat a record: start over from a full copy.
                {
                    const std::lock_guard lock(mutex_);
                    linkReplId_.clear();
                }
                throw BusError("replication records out of order (expected " + std::to_string(applied + 1) +
                                   ", got " + std::to_string(record->sequence) + ")",
                               true);
            }
            (void)service_.storage().applyGroup(toMutations(*record, wallNowMs()));
            applied = record->sequence;
            const std::lock_guard lock(mutex_);
            linkOffset_ = applied;
        }
        const std::lock_guard lock(mutex_);
        linkPrimaryOffset_ = primaryOffset;
        linkState_ = "streaming";
        linkError_.clear();
        if (applied >= primaryOffset) {
            linkCaughtUp_ = Clock::now();
        }
        linkSynced_ = Clock::now() - linkCaughtUp_ <= config_.replicaMaxLag;
    }
}

void ClusterNode::Impl::fullSync(BusClient& client)
{
    setLink("full-sync");
    const Reply start = client.call(MessageType::SyncStart, {id_});
    if (start.type == Reply::Type::Error) {
        throw BusError("primary refused SYNCSTART: " + errorText(start), true);
    }
    if (start.type != Reply::Type::Array || start.elements.size() != 4 ||
        start.elements[1].type != Reply::Type::Integer || start.elements[3].type != Reply::Type::Integer ||
        start.elements[1].integer < 0) {
        throw BusError("malformed SYNCSTART reply", true);
    }
    const std::string syncId = start.elements[0].text;
    const auto size = static_cast<std::uint64_t>(start.elements[1].integer);
    const std::string replId = start.elements[2].text;
    const auto offset = static_cast<std::uint64_t>(start.elements[3].integer);
    {
        const std::lock_guard lock(mutex_);
        syncBytesDone_ = 0;
        syncBytesTotal_ = size;
    }
    // Download into a temporary file, verify it completely, and only then
    // replace the data: a failed or corrupt transfer changes nothing.
    const auto path = store_->directory() / "replica-sync.tmp";
    {
        miniredis::persistence::File file(path, miniredis::persistence::File::Mode::Truncate);
        std::uint64_t position = 0;
        while (position < size) {
            if (replicaStop_.load() || stopping_.load()) {
                throw BusError("stopped during a full synchronisation", false);
            }
            const std::uint64_t length = std::min<std::uint64_t>(kSyncChunk, size - position);
            const Reply chunk = client.call(MessageType::SyncRead,
                                            {syncId, std::to_string(position), std::to_string(length)});
            if (chunk.type != Reply::Type::BulkString || chunk.text.size() != length) {
                throw BusError("synchronisation transfer failed: " +
                                   (chunk.type == Reply::Type::Error ? errorText(chunk) : std::string("bad chunk")),
                               true);
            }
            file.write(chunk.text);
            position += length;
            const std::lock_guard lock(mutex_);
            syncBytesDone_ = position;
        }
        file.sync();
        file.close();
    }
    setLink("loading");
    miniredis::persistence::LoadedSnapshot loaded;
    {
        miniredis::persistence::File file(path, miniredis::persistence::File::Mode::Read);
        const std::string content = file.readAll();
        file.close();
        try {
            loaded = miniredis::persistence::decodeSnapshot(content);
        } catch (const std::exception& error) {
            throw BusError(std::string("the synchronisation file is invalid: ") + error.what(), true);
        }
    }
    if (loaded.lastSequence != offset) {
        throw BusError("the synchronisation file does not match its announced offset", true);
    }
    std::vector<miniredis::storage::SnapshotEntry> entries;
    entries.reserve(loaded.entries.size());
    const std::int64_t now = wallNowMs();
    for (auto& entry : loaded.entries) {
        miniredis::storage::SnapshotEntry converted;
        if (entry.expiresAt != kNoExpiry) {
            if (entry.expiresAt <= now) {
                continue;
            }
            converted.ttl = std::chrono::milliseconds(entry.expiresAt - now);
        }
        converted.key = std::move(entry.key);
        converted.value = std::move(entry.value);
        converted.version = entry.version;
        entries.push_back(std::move(converted));
    }
    loaded.entries.clear();
    service_.storage().replaceAll(entries, loaded.lastVersion);
    {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
    }
    try {
        (void)client.call(MessageType::SyncDone, {syncId});
    } catch (const BusError&) {
        // The primary removes it when it expires.
    }
    {
        const std::lock_guard lock(mutex_);
        linkReplId_ = replId;
        linkOffset_ = offset;
        linkPrimaryOffset_ = offset;
        linkCaughtUp_ = Clock::now();
    }
    ++counters_.fullSyncs;
    miniredis::log::info(kLog, "Loaded " + std::to_string(entries.size()) + " keys from the primary (" +
                                   std::to_string(size) + " bytes, history " + replId + " offset " +
                                   std::to_string(offset) + ")");
}

// --- Write gate ---------------------------------------------------------------------------

unsigned ClusterNode::Impl::goodReplicas() const
{
    const auto now = Clock::now();
    const std::lock_guard lock(acksMutex_);
    unsigned count = 0;
    for (const auto& [id, state] : replicas_) {
        if (state.streaming && !state.fullSync && now - state.lastSeen <= config_.replicaMaxLag) {
            ++count;
        }
    }
    return count;
}

std::optional<std::string> ClusterNode::Impl::gateBeforeWrite()
{
    ReplicationLog::resetOffsetOnThisThread();
    {
        const std::lock_guard lock(mutex_);
        if (role_ == Role::Replica) {
            return "READONLY You can't write against a replica; its primary is " +
                   (replicaOf_ ? replicaOf_->text() + " (cluster bus)" : std::string("unknown")) + ".";
        }
        if (fenced_) {
            return "CLUSTERDOWN Writes are fenced on this primary: " + fenceReason_ + ".";
        }
        if (selfState_ == NodeState::Leaving || selfState_ == NodeState::Stopped) {
            return std::string("CLUSTERDOWN This node is leaving the cluster.");
        }
    }
    if (coordinated_ && !leaseValid()) {
        return "CLUSTERDOWN Writes are refused on this primary: " + leaseRefusal() + ".";
    }
    if (config_.minReplicas > 0) {
        const unsigned good = goodReplicas();
        if (good < config_.minReplicas) {
            return "NOREPLICAS Not enough good replicas to write: " + std::to_string(good) + " in sync, " +
                   std::to_string(config_.minReplicas) + " required (min_replicas).";
        }
    }
    return std::nullopt;
}

std::optional<std::string> ClusterNode::Impl::gateAfterWrite()
{
    // The write lease is not checked here: the engine checked it at the
    // write's commit point (StorageEngine::setWriteGuard), so a write that
    // got this far committed while this node owned its group, and is
    // acknowledged like any other (with min_replicas 0 it may still be lost
    // in a failover, as every asynchronously replicated write may).
    if (config_.minReplicas == 0) {
        return std::nullopt;
    }
    const std::uint64_t offset = ReplicationLog::lastOffsetOnThisThread();
    if (offset == 0) {
        return std::nullopt; // the command changed nothing
    }
    const unsigned got = awaitReplicaAcks(offset);
    if (got >= config_.minReplicas) {
        return std::nullopt;
    }
    ++counters_.ackTimeouts;
    return "NOREPLICAS The write was applied on the primary, but only " + std::to_string(got) + " of the " +
           std::to_string(config_.minReplicas) + " required replicas acknowledged it within " +
           std::to_string(config_.replicaAckTimeout.count()) +
           " ms; it is not guaranteed to survive a failover.";
}

unsigned ClusterNode::Impl::awaitReplicaAcks(std::uint64_t offset)
{
    const auto acknowledged = [&] {
        unsigned count = 0;
        for (const auto& [id, state] : replicas_) {
            count += state.streaming && state.acked >= offset ? 1 : 0;
        }
        return count;
    };
    std::unique_lock lock(acksMutex_);
    (void)acksChanged_.wait_for(lock, config_.replicaAckTimeout, [&] {
        return acknowledged() >= config_.minReplicas || stopping_.load();
    });
    return stopping_.load() ? std::min(acknowledged(), config_.minReplicas - 1) : acknowledged();
}

// --- Failover --------------------------------------------------------------------------------

Reply ClusterNode::Impl::promote(bool force, bool acceptDataLoss, bool uncoordinated)
{
    // One promotion at a time on this node; a second request (a retry sent
    // while the first still runs) is refused rather than run twice.
    std::unique_lock busy(promoteMutex_, std::try_to_lock);
    if (!busy.owns_lock()) {
        return errorReply("A promotion is already running on this node; wait for its reply.");
    }
    if (coordinated_ && uncoordinated) {
        return errorReply("UNCOORDINATED is for clusters without voters; this cluster's " +
                          std::to_string(config_.voters.size()) +
                          " voters (MINIREDIS_CLUSTER_VOTERS) decide every promotion.");
    }
    if (!coordinated_ && !uncoordinated) {
        return errorReply("This cluster has no voters (MINIREDIS_CLUSTER_VOTERS), so nothing would stop two "
                          "replicas from being promoted at the same time, or a replaced primary from accepting "
                          "writes. Configure voters (docs/replication.md, coordinated promotion), or - only after "
                          "making sure the old primary is stopped and no other promotion of this group is running - "
                          "use CLUSTER PROMOTE UNCOORDINATED.");
    }
    NodeId oldPrimary;
    NodeId group;
    std::string history;
    std::uint64_t applied = 0;
    std::uint64_t primaryOffset = 0;
    bool everSynced = false;
    bool primary = false;
    {
        const std::lock_guard lock(mutex_);
        primary = role_ == Role::Primary;
        oldPrimary = primaryId_;
        group = group_;
        history = linkReplId_;
        applied = linkOffset_;
        primaryOffset = linkPrimaryOffset_;
        everSynced = !linkReplId_.empty();
    }
    if (primary) {
        if (!coordinated_ || leaseValid()) {
            return errorReply("This node is already a primary.");
        }
        return reclaim(force); // a primary that lost its write lease
    }
    // Another node of this group already took over: follow it instead.
    for (const auto& member : membership_->members()) {
        const bool reachable = member.state == NodeState::Healthy || member.state == NodeState::Unhealthy;
        if (reachable && member.info.role == Role::Primary && !group.empty() && member.info.group == group &&
            member.info.id != oldPrimary) {
            return errorReply("Node " + shortId(member.info.id) + " (" + member.info.bus.text() +
                              ") is already the primary of this group at epoch " +
                              std::to_string(member.info.epoch) +
                              "; promotion refused to avoid two primaries. This replica follows it.");
        }
    }
    // The most complete copy this replica knows of, in its own history: the
    // old primary's last report (its FETCH replies and heartbeats) and the
    // other replicas' heartbeats. Writes nobody reported cannot be known.
    std::uint64_t best = 0;
    std::uint64_t missing = 0;
    // Measures what a promotion would lose; refuses (returns the error)
    // without ACCEPT-DATA-LOSS. Run here, and again once this replica has
    // stopped applying the old primary's stream, right before it takes
    // over (the old primary may have written more while the voters were
    // asked and its lease ran out).
    const auto lossCheck = [&]() -> std::optional<Reply> {
        best = primaryOffset;
        std::string bestSource = "the primary's last report";
        NodeId bestReplica;
        for (const auto& member : membership_->members()) {
            if (history.empty() || member.info.replId != history || member.info.replOffset <= best) {
                continue;
            }
            const bool sameGroup = member.info.id == oldPrimary || (!group.empty() && member.info.group == group);
            if (!sameGroup) {
                continue;
            }
            best = member.info.replOffset;
            if (member.info.id == oldPrimary) {
                bestSource = "the primary's last heartbeat";
                bestReplica.clear();
            } else {
                bestSource = "replica " + shortId(member.info.id) + " (" + member.info.bus.text() + ")";
                bestReplica = member.info.id;
            }
        }
        missing = best > applied ? best - applied : 0;
        if (missing == 0 || acceptDataLoss) {
            return std::nullopt;
        }
        std::string advice = bestReplica.empty()
                                 ? std::string()
                                 : " Promote " + shortId(bestReplica) + " instead: it has offset " +
                                       std::to_string(best) + ".";
        return errorReply("This replica is behind: it applied offset " + std::to_string(applied) + " of history " +
                          history + ", but " + bestSource + " is at offset " + std::to_string(best) +
                          ". Promoting it would lose at least " + std::to_string(missing) +
                          " acknowledged writes." + advice +
                          " To promote it anyway, run CLUSTER PROMOTE ACCEPT-DATA-LOSS (add FORCE if needed).");
    };
    // The position this replica reached, once its replica thread stopped.
    const auto finalPosition = [&] {
        const std::lock_guard lock(mutex_);
        if (linkReplId_ == history) {
            applied = linkOffset_;
            primaryOffset = std::max(primaryOffset, linkPrimaryOffset_);
        }
    };
    if (auto refused = lossCheck()) {
        return *refused;
    }
    if (!oldPrimary.empty()) {
        if (const auto member = membership_->find(oldPrimary)) {
            const bool reachable = member->state == NodeState::Healthy || member->state == NodeState::Unhealthy;
            if (reachable && !force) {
                return errorReply("The primary " + shortId(oldPrimary) + " (" + member->info.bus.text() +
                                  ") is still reachable; promotion refused to avoid two primaries. Stop it first, "
                                  "or use CLUSTER PROMOTE FORCE if you are certain clients cannot reach it.");
            }
        }
    }
    if (!everSynced && !(force && acceptDataLoss)) {
        // Without a synchronised position nothing says how much is missing:
        // possibly everything. That is a loss, and needs both confirmations.
        return errorReply("This replica has no synchronised position (it never completed a synchronisation, or "
                          "lost its position in a crash) and may hold no data, so the writes a promotion would "
                          "lose cannot be counted; promotion refused (CLUSTER PROMOTE FORCE ACCEPT-DATA-LOSS "
                          "overrides).");
    }
    std::uint64_t epoch = 0;
    Election election;
    if (coordinated_) {
        // The voters decide: a majority must promise this replica a new
        // epoch of the group, and then confirm its first write lease.
        if (group.empty()) {
            return errorReply("This replica does not know its replication group yet (it has not heard from its "
                              "primary), so the voters cannot tell which primary it would replace; promotion "
                              "refused.");
        }
        std::uint64_t basedOn = 0;
        std::tie(epoch, basedOn) = nextEpoch(group);
        election = elect(group, epoch, basedOn, force);
        if (!election.won) {
            return errorReply(
                "Promotion refused by the voters: " + std::to_string(election.granted) + " of " +
                std::to_string(config_.voters.size()) + " promised epoch " + std::to_string(epoch) +
                " of this group, " + std::to_string(quorumOf(config_.voters.size())) + " needed. " +
                election.report +
                ". This node stays a replica. Voters keep the promises they gave; if one names a promotion that "
                "never finished, running CLUSTER PROMOTE again supersedes it.");
        }
        if (const auto now = LeaseClock::now(); now < election.notBefore) {
            const auto wait = std::chrono::duration_cast<std::chrono::milliseconds>(election.notBefore - now);
            miniredis::log::info(kLog, "Elected at epoch " + std::to_string(epoch) + "; waiting " +
                                           std::to_string(wait.count()) +
                                           " ms for the old primary's write lease to run out");
            // Meanwhile this replica keeps applying what the old primary
            // still sends.
            if (!sleepFor(wait + std::chrono::milliseconds(10))) {
                return errorReply("The node is stopping.");
            }
        }
        // Stop following the old primary, then confirm the first lease right
        // before taking over (so it is fresh when writes start).
        stopReplicaThread();
        finalPosition();
        if (auto refused = lossCheck()) {
            if (!stopping_.load()) {
                startReplicaThread();
            }
            return errorReply(refused->text + " (This replica won epoch " + std::to_string(epoch) +
                              " meanwhile, so the old primary's write lease is no longer renewed; promote the most "
                              "complete replica, or this one with ACCEPT-DATA-LOSS.)");
        }
        std::vector<std::pair<std::size_t, SteadyTime>> confirmations;
        std::string report;
        if (!confirmLease(group, epoch, confirmations, report)) {
            if (!stopping_.load()) {
                startReplicaThread();
            }
            return errorReply("This replica won epoch " + std::to_string(epoch) +
                              ", but a newer promotion overtook it before it took over (" + report +
                              "). It stays a replica.");
        }
        startLease(epoch, confirmations);
    } else {
        {
            const std::lock_guard lock(mutex_);
            epoch = epoch_;
        }
        for (const auto& member : membership_->members()) {
            epoch = std::max(epoch, member.info.epoch);
        }
        ++epoch;
    }
    // Stop following the old primary before taking over.
    stopReplicaThread();
    if (!coordinated_) {
        finalPosition();
        if (auto refused = lossCheck()) {
            if (!stopping_.load()) {
                startReplicaThread();
            }
            return *refused;
        }
    }
    // Build the slot takeover below on the newest shard map in the cluster.
    try {
        (void)newestMapBase();
    } catch (const std::exception& error) {
        miniredis::log::warning(kLog, std::string("Taking over the old primary's slots from a shard map that may "
                                                  "be out of date: ") + error.what());
    }
    const std::string replId = miniredis::security::randomToken(20);
    bool mapChanged = false;
    {
        const std::lock_guard lock(mutex_);
        role_ = Role::Primary;
        replicaOf_.reset();
        primaryId_.clear();
        epoch_ = epoch;
        fenced_ = false;
        fenceReason_.clear();
        if (group_.empty()) {
            group_ = oldPrimary.empty() ? id_ : oldPrimary;
        }
        linkSynced_ = false;
        linkState_ = "stopped";
        log_.activate(replId, 0);
        // Take over the old primary's slots.
        if (!map_.empty() && !oldPrimary.empty() && map_.slotsOwnedBy(oldPrimary) > 0) {
            ShardMap updated = map_;
            for (const auto& [range, owner] : map_.ranges()) {
                if (owner == oldPrimary) {
                    updated.assign(range, id_);
                }
            }
            std::uint64_t version = map_.version();
            for (const auto& member : membership_->members()) {
                version = std::max(version, member.info.mapVersion);
            }
            updated.setVersion(version + 1);
            map_ = std::move(updated);
            store_->saveMap(map_);
            mapChanged = true;
        }
    }
    {
        const std::lock_guard lock(acksMutex_);
        replicas_.clear();
    }
    persistState(false);
    wakeAll(); // the lease workers renew at once
    if (mapChanged) {
        pushMapToMembers();
    }
    ++counters_.promotions;
    const std::string text =
        "Promoted to primary at epoch " + std::to_string(epoch) + " (new replication history " + replId + "). " +
        (coordinated_ ? "Elected by " + std::to_string(election.granted) + " of " +
                            std::to_string(config_.voters.size()) + " voters; write lease held. "
                      : std::string("Uncoordinated (no voters). ")) +
        (everSynced ? "Applied offset " + std::to_string(applied) + "; highest offset known in the old history " +
                          std::to_string(best) + "; records lost: " + std::to_string(missing) +
                          (missing > 0 ? " (accepted by an administrator)" : "") +
                          ". Writes the old primary accepted but never reported are lost as well."
                    : std::string("This replica had no synchronised position: records lost unknown, possibly all "
                                  "(accepted by an administrator)."));
    miniredis::log::warning(kLog, text + (force ? " Forced by an administrator." : ""));
    return Reply::bulk(text);
}

void ClusterNode::Impl::stepDown(const NodeInfo& successor)
{
    {
        const std::lock_guard lock(mutex_);
        if (role_ != Role::Primary || successor.epoch <= epoch_) {
            return;
        }
        role_ = Role::Replica;
        replicaOf_ = successor.bus;
        primaryId_ = successor.id;
        epoch_ = successor.epoch;
        fenced_ = false;
        fenceReason_.clear();
        // Writes this node accepted after the promotion are not in the
        // successor's history: start over from a full copy.
        linkReplId_.clear();
        linkOffset_ = 0;
        linkSynced_ = false;
        log_.deactivate();
    }
    if (coordinated_) {
        startLease(successor.epoch); // no lease: replicas do not write
    }
    {
        const std::lock_guard lock(acksMutex_);
        replicas_.clear();
    }
    acksChanged_.notify_all();
    ++counters_.demotions;
    miniredis::log::warning(kLog, "Primary " + shortId(successor.id) + " (" + successor.bus.text() +
                                      ") replaced this node at epoch " + std::to_string(successor.epoch) +
                                      "; stepping down to replica and resynchronising from it");
    persistState(false);
    if (!stopping_.load()) {
        startReplicaThread();
    }
}

void ClusterNode::Impl::followPrimary(const Endpoint& primary, const NodeId& primaryId, std::uint64_t epoch)
{
    {
        const std::lock_guard lock(mutex_);
        if (role_ != Role::Replica || primaryId == primaryId_ || epoch <= epoch_) {
            return;
        }
        replicaOf_ = primary;
        primaryId_ = primaryId;
        epoch_ = epoch;
        linkSynced_ = false;
    }
    relink_ = true;
    wakeAll();
    miniredis::log::info(kLog, "Following the new primary " + shortId(primaryId) + " (" + primary.text() +
                                   ") at epoch " + std::to_string(epoch));
    persistState(false);
}

// --- Status --------------------------------------------------------------------------------------

std::optional<std::string> ClusterNode::Impl::replicaReadRefusal() const
{
    const std::lock_guard lock(mutex_);
    if (role_ != Role::Replica) {
        return std::nullopt;
    }
    switch (config_.replicaReads) {
    case ReplicaReads::Any:
        return std::nullopt;
    case ReplicaReads::Deny:
        return "READONLY This replica does not serve reads (replica_reads=deny); read from its primary " +
               (replicaOf_ ? replicaOf_->text() : std::string("(unknown)")) + ".";
    case ReplicaReads::Synced:
        if (!linkSynced_ || Clock::now() - linkCaughtUp_ > config_.replicaMaxLag) {
            return "REPLICALAG This replica is not in sync with its primary (" + linkState_ +
                   "); reads are refused while it may be more than " +
                   std::to_string(config_.replicaMaxLag.count()) + " ms behind.";
        }
        return std::nullopt;
    }
    return std::nullopt;
}

ReplicationStatus ClusterNode::Impl::replicationStatus() const
{
    ReplicationStatus status;
    const auto now = Clock::now();
    {
        const std::lock_guard lock(mutex_);
        status.role = role_;
        status.epoch = epoch_;
        status.fenced = fenced_;
        status.fenceReason = fenceReason_;
        status.minReplicas = config_.minReplicas;
        if (role_ == Role::Replica) {
            status.primaryAddress = replicaOf_ ? replicaOf_->text() : std::string();
            status.primaryId = primaryId_;
            status.linkState = linkState_;
            status.lastError = linkError_;
            status.replId = linkReplId_;
            status.offset = linkOffset_;
            status.primaryOffset = linkPrimaryOffset_;
            status.lagRecords = linkPrimaryOffset_ > linkOffset_ ? linkPrimaryOffset_ - linkOffset_ : 0;
            status.synced = linkSynced_ && now - linkCaughtUp_ <= config_.replicaMaxLag;
            status.lagMs = linkCaughtUp_ == Clock::time_point{} ? -1 : msSince(linkCaughtUp_, now);
            status.syncBytesDone = syncBytesDone_;
            status.syncBytesTotal = syncBytesTotal_;
        }
    }
    status.fullSyncs = counters_.fullSyncs.load();
    status.partialSyncs = counters_.partialSyncs.load();
    coordinationStatus(status);
    if (status.role == Role::Primary) {
        const auto position = log_.position();
        status.replId = position.replId;
        status.offset = position.offset;
        status.backlogFirstOffset = position.firstOffset;
        status.backlogBytes = position.backlogBytes;
        const std::lock_guard lock(acksMutex_);
        for (const auto& [id, state] : replicas_) {
            ReplicaLink link;
            link.id = id;
            link.address = state.address.text();
            link.ackedOffset = state.acked;
            link.lagRecords = state.streaming && position.offset > state.acked ? position.offset - state.acked : 0;
            link.lastSeenMsAgo = msSince(state.lastSeen, now);
            link.fullSync = state.fullSync;
            link.online = state.streaming && !state.fullSync && now - state.lastSeen <= config_.replicaMaxLag;
            status.replicas.push_back(std::move(link));
        }
    }
    return status;
}

Reply ClusterNode::Impl::replicationText() const
{
    const ReplicationStatus s = replicationStatus();
    std::ostringstream out;
    out << "role:" << roleName(s.role) << "\n"
        << "epoch:" << s.epoch << "\n"
        << "repl_id:" << (s.replId.empty() ? "-" : s.replId) << "\n"
        << "repl_offset:" << s.offset << "\n";
    if (s.role == Role::Primary) {
        out << "fenced:" << (s.fenced ? 1 : 0) << "\n";
        if (s.fenced) {
            out << "fence_reason:" << s.fenceReason << "\n";
        }
        out << "backlog_first_offset:" << s.backlogFirstOffset << "\n"
            << "backlog_bytes:" << s.backlogBytes << "\n"
            << "min_replicas:" << s.minReplicas << "\n"
            << "connected_replicas:"
            << std::count_if(s.replicas.begin(), s.replicas.end(), [](const ReplicaLink& r) { return r.online; })
            << "\n"
            << "known_replicas:" << s.replicas.size() << "\n";
        std::size_t index = 0;
        for (const auto& replica : s.replicas) {
            out << "replica" << index++ << ":id=" << replica.id << ",address=" << replica.address
                << ",acked=" << replica.ackedOffset << ",lag=" << replica.lagRecords
                << ",last_seen_ms=" << replica.lastSeenMsAgo
                << ",state=" << (replica.fullSync ? "full-sync" : replica.online ? "online" : "offline") << "\n";
        }
    } else {
        out << "primary:" << (s.primaryAddress.empty() ? "-" : s.primaryAddress) << "\n"
            << "primary_id:" << (s.primaryId.empty() ? "-" : s.primaryId) << "\n"
            << "link:" << s.linkState << "\n"
            << "synced:" << (s.synced ? 1 : 0) << "\n"
            << "primary_offset:" << s.primaryOffset << "\n"
            << "lag_records:" << s.lagRecords << "\n"
            << "lag_ms:" << s.lagMs << "\n";
        if (s.linkState == "full-sync") {
            out << "sync_progress:" << s.syncBytesDone << "/" << s.syncBytesTotal << "\n";
        }
        if (!s.lastError.empty()) {
            out << "last_error:" << s.lastError << "\n";
        }
    }
    if (!s.coordinated) {
        out << "coordination:none\n";
    } else {
        out << "coordination:voters\n"
            << "voters:" << s.voters << "\n"
            << "quorum:" << s.quorum << "\n"
            << "voter:" << (s.voter ? "yes" : "no") << "\n"
            << "lease_ms:" << s.leaseMs << "\n";
        if (s.role == Role::Primary) {
            out << "write_lease:" << s.writeLease << "\n"
                << "lease_ms_left:" << s.leaseMsLeft << "\n"
                << "lease_confirmed_by:" << s.leaseConfirmedBy << "\n";
        }
    }
    out << "full_syncs:" << s.fullSyncs << "\n"
        << "partial_syncs:" << s.partialSyncs;
    return Reply::bulk(out.str());
}

} // namespace miniredis::cluster
