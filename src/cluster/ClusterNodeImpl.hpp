#pragma once

// Internals of ClusterNode, shared by ClusterNode.cpp (identity, bus,
// membership, administration), Replication.cpp and Sharding.cpp.
//
// Locking (always in this order, never the other way round):
//
//   writeBarrier_  shared by every write admitted on a sharded node, for as
//                  long as it executes; exclusive while a migration marks
//                  slots as migrating (so it waits for admitted writes)
//   persistMutex_  one write of node.state at a time, so an older state
//                  never overwrites a newer one
//   mutex_         node metadata: role, epoch, fencing, shard map,
//                  migration marks, replica-link status. Held briefly;
//                  never during network I/O or engine calls.
//   acksMutex_     the primary's view of its replicas (acknowledged offsets)
//   syncMutex_     full-synchronisation sessions (primary)
//   linksMutex_, poolMutex_  peer threads and pooled bus connections
//   votesMutex_    this node's promises as a voter (held while votes.state
//                  is written, so a promise is on disk before it is sent)
//   leaseMutex_    this primary's write lease (which voters confirmed it)
//   promoteMutex_  one CLUSTER PROMOTE at a time on this node; taken
//                  first, before any of the above
//
// The engine's own lock is taken by engine calls and, inside it, the
// replication log's lock (the engine's observer appends to the log).
// Nothing here calls the engine while holding mutex_.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

#include "client/Client.hpp"
#include "cluster/ClusterNode.hpp"
#include "cluster/Coordination.hpp"
#include "cluster/Membership.hpp"
#include "cluster/NodeStore.hpp"
#include "cluster/ReplicationLog.hpp"
#include "net/TcpServer.hpp"
#include "net/WireProtocol.hpp"
#include "parser/Parser.hpp"
#include "persistence/Format.hpp"

namespace miniredis::cluster {

using Clock = std::chrono::steady_clock;
using miniredis::processor::Reply;
using miniredis::processor::ReplyResult;

// A bus call failed. `sent` says whether the request may have reached the
// other node (then its outcome is unknown and it must not be retried).
class BusError : public std::runtime_error {
public:
    BusError(const std::string& message, bool sent) : std::runtime_error(message), sent_(sent) {}
    [[nodiscard]] bool sent() const noexcept { return sent_; }

private:
    bool sent_;
};

struct BusCredentials {
    NodeId self;
    std::string clusterName;
    std::string secret;
    std::chrono::milliseconds connectTimeout{2000};
    std::chrono::milliseconds requestTimeout{5000};
};

// One authenticated connection to another node's cluster bus. Not
// thread-safe: one user at a time (pooled, or owned by one thread).
class BusClient {
public:
    BusClient(Endpoint endpoint, BusCredentials credentials);

    // Connects and authenticates if not connected. Throws BusError (sent =
    // false) on failure, and if the other node is not `expected` (when set).
    void connect(const NodeId& expected = {});
    // Sends one message and returns the reply (error replies included).
    // Connects first if needed. Throws BusError; the connection is then
    // closed.
    Reply call(MessageType type, std::vector<std::string> fields);
    void close() noexcept;

    [[nodiscard]] const Endpoint& endpoint() const noexcept { return endpoint_; }
    [[nodiscard]] const NodeId& peerId() const noexcept { return peerId_; }
    [[nodiscard]] bool connected() const noexcept { return authenticated_ && client_.isConnected(); }

private:
    Endpoint endpoint_;
    BusCredentials credentials_;
    miniredis::client::Client client_;
    NodeId peerId_;
    bool authenticated_ = false;
};

// The bus server's view of one incoming connection.
struct BusSession {
    bool authenticated = false;
    NodeId peer;
    NodeId pendingPeer;
    std::string clientNonce;
    std::string serverNonce;
    bool close = false; // end the connection after this reply
};

// Heartbeats to one peer address, on its own thread.
struct PeerLink {
    Endpoint endpoint; // guarded by linksMutex_ (a member may move)
    NodeId id;         // learned at the handshake (guarded by linksMutex_)
    bool seed = false;
    std::atomic<bool> retired{false}; // a duplicate, this node itself, or forgotten
    std::thread thread;
};

// Text of an error reply without the generic "ERR " code (a forwarded
// reply is relayed as if it were local).
[[nodiscard]] std::string errorText(const Reply& reply);
[[nodiscard]] ReplyResult replyResult(Reply reply);
// A replication or migration record as engine mutations (absolute expiry
// times become the time left at `nowMs`).
[[nodiscard]] std::vector<miniredis::storage::Mutation> toMutations(const miniredis::persistence::AofRecord& record,
                                                                    std::int64_t nowMs);
// A Reply::Error, logged at debug level by the caller if wanted.
[[nodiscard]] inline Reply errorReply(std::string message)
{
    return Reply::error(std::move(message));
}

class ClusterNode::Impl {
public:
    Impl(ClusterNode& owner, ClusterConfig config, miniredis::server::MiniRedisService& service, bool persistence);
    ~Impl();

    // --- ClusterNode.cpp: lifecycle, identity, bus, membership, admin ---
    void start();
    void stop();
    void markCleanShutdown();
    [[nodiscard]] ClusterStatus status() const;
    [[nodiscard]] NodeInfo selfInfo() const;
    [[nodiscard]] BusCredentials credentials() const;
    void persistState(bool clean) const;
    Reply clusterCommand(const std::vector<std::string>& arguments);
    [[nodiscard]] std::string healthText(std::vector<std::string>* problems, bool* degraded, bool* failed) const;

    miniredis::net::EncodedReply handleBus(miniredis::net::Request& request);
    Reply dispatch(BusSession& session, Message& message);
    Reply onHello(BusSession& session, const Message& message);
    Reply onAuth(BusSession& session, const Message& message);
    Reply onHeartbeat(const BusSession& session, const Message& message);
    Reply heartbeatReply() const;

    void ensureLink(const Endpoint& endpoint, bool seed, const NodeId& id = {});
    [[nodiscard]] bool banned(const NodeId& id);
    void announceLeave();
    void peerLoop(PeerLink& link);
    void heartbeat(BusClient& client, PeerLink& link);
    // A heartbeat exchange with `info` succeeded: membership, discovery,
    // shard map and supersession checks.
    void learned(const NodeInfo& info, const std::vector<std::pair<NodeId, Endpoint>>& others);
    void monitorLoop();
    void evaluateFence();
    void reviewMapConflict();
    void wakeAll();
    bool sleepFor(std::chrono::milliseconds duration); // false when stopping

    std::unique_ptr<BusClient> acquire(const Endpoint& endpoint);
    void release(std::unique_ptr<BusClient> client);
    void dropPooled(const Endpoint& endpoint); // closes idle connections to it
    [[nodiscard]] std::optional<Endpoint> endpointOf(const NodeId& id) const;

    // --- Replication.cpp ---
    void startReplication();
    void stopReplication();
    void onEngineGroup(const std::vector<miniredis::storage::Mutation>& group);
    Reply onFetch(const Message& message);
    Reply onSyncStart(const Message& message);
    Reply onSyncRead(const Message& message);
    Reply onSyncDone(const Message& message);
    void replicaLoop();
    void fullSync(BusClient& client);
    void stream(BusClient& client);
    void cleanupSyncs(bool all);
    std::optional<std::string> gateBeforeWrite();
    std::optional<std::string> gateAfterWrite();
    // Waits up to replica_ack_timeout until min_replicas streaming replicas
    // acknowledged `offset`; returns how many did.
    unsigned awaitReplicaAcks(std::uint64_t offset);
    // (Re)starts the replica thread unless the node is stopping; stops and
    // joins it. Safe from several threads.
    void startReplicaThread();
    void stopReplicaThread();
    // The version of this node's shard map, after fetching a newer one if a
    // member reports it; throws if it is still behind (or in conflict): a
    // map change must be built on the newest map, not on a stale copy.
    std::uint64_t newestMapBase();
    Reply promote(bool force, bool acceptDataLoss, bool uncoordinated);
    void stepDown(const NodeInfo& successor);
    void followPrimary(const Endpoint& primary, const NodeId& primaryId, std::uint64_t epoch);
    void setLink(std::string state, std::string error = {});
    [[nodiscard]] unsigned goodReplicas() const;
    [[nodiscard]] ReplicationStatus replicationStatus() const;
    [[nodiscard]] std::optional<std::string> replicaReadRefusal() const;
    Reply replicationText() const;

    // --- Promotion.cpp: coordination (include/cluster/Coordination.hpp) ---
    struct VoterAnswer {
        bool answered = false; // false: unreachable, or no reply
        Reply reply;
        std::string problem;    // why there is no reply
        SteadyTime at{}; // when the reply arrived (LeaseClock)
    };
    struct Election {
        bool won = false;
        std::size_t granted = 0;
        std::chrono::milliseconds wait{0}; // the longest wait a voter asked for
        SteadyTime notBefore{};         // when every lease the voters waited for has ended
        std::string report;                // per voter, for the administrator
    };
    // Bus credentials for voter calls: a voter that does not answer within
    // half a lease is of no use to a lease, and must not hold up an election.
    [[nodiscard]] BusCredentials voterCredentials() const;
    void loadVotes();
    [[nodiscard]] bool isVoter(const NodeId& id) const;
    // A voter's answers, for requests from the bus and from this node itself.
    Reply voteRequest(const NodeId& group, std::uint64_t epoch, const NodeId& candidate, std::uint64_t basedOn,
                      bool force, const std::string& votersHash);
    Reply leaseRequest(const NodeId& group, std::uint64_t epoch, const NodeId& holder, const std::string& votersHash);
    Reply onVote(const BusSession& session, const Message& message);
    Reply onLease(const BusSession& session, const Message& message);
    // Sends one request to every voter at once (this node answers its own).
    std::vector<VoterAnswer> askVoters(MessageType type, const std::vector<std::string>& fields);
    [[nodiscard]] std::optional<Endpoint> voterEndpoint(const NodeId& id) const;
    Election elect(const NodeId& group, std::uint64_t epoch, std::uint64_t basedOn, bool force);
    // One lease round for `epoch` before taking over; true with a majority,
    // and then `confirmations` holds who confirmed (voter index, sent at).
    bool confirmLease(const NodeId& group, std::uint64_t epoch,
                      std::vector<std::pair<std::size_t, SteadyTime>>& confirmations, std::string& report);
    void startLease(std::uint64_t epoch,
                    const std::vector<std::pair<std::size_t, SteadyTime>>& confirmations = {});
    void noteLease(std::size_t voter, std::uint64_t epoch, SteadyTime sentAt, const Reply& reply);
    void updateLeaseLocked(); // with leaseMutex_ held
    void leaseWorker(std::size_t voter);
    [[nodiscard]] bool leaseValid() const;
    // Without voters always true; with voters, whether this node's write
    // lease is valid. Lock-free, so it may be called with mutex_ held.
    [[nodiscard]] bool ownsWrites() const { return !coordinated_ || leaseValid(); }
    [[nodiscard]] std::string leaseRefusal() const; // why a primary may not write now
    // CLUSTER PROMOTE on a primary that lost its write lease.
    Reply reclaim(bool force);
    // The epoch a promotion asks for and the one it is based on.
    [[nodiscard]] std::pair<std::uint64_t, std::uint64_t> nextEpoch(const NodeId& group);
    void coordinationStatus(ReplicationStatus& status) const;

    // --- Sharding.cpp ---
    std::optional<ReplyResult> route(const miniredis::parser::Command& command, std::shared_ptr<void>& hold);
    std::optional<ReplyResult> routeKeys(const miniredis::parser::Command& command, std::shared_ptr<void>& hold,
                                         bool retried);
    // For FORWARD: nullopt to execute here, else the refusal.
    std::optional<Reply> admitForwarded(const miniredis::parser::Command& command, std::uint64_t requesterVersion,
                                        std::shared_ptr<void>& hold);
    ReplyResult forward(const NodeId& owner, const miniredis::parser::Command& command, bool retried,
                        std::shared_ptr<void>& hold);
    Reply onForward(Message& message);
    Reply onGetMap() const;
    Reply onPushMap(const Message& message);
    bool adoptMap(const ShardMap& map, const std::string& from);
    bool pullMap(const Endpoint& endpoint);
    void pushMapToMembers();
    [[nodiscard]] std::uint64_t nextMapVersion() const;
    Reply setupSlots();
    Reply startMigration(const std::vector<SlotRange>& ranges, const NodeId& target);
    bool runMigration(MigrationStatus status, std::vector<SlotRange> ranges);
    void finishMigration(MigrationStatus status, bool ok);
    // Tells the target to discard its copy of an uncommitted migration,
    // retrying until it answers. False when the node stops first (the
    // record stays, and the next start retries) or the target was forgotten.
    bool deliverAbort(MigrationStatus& status);
    void deleteSlots(const std::vector<SlotRange>& ranges);
    [[nodiscard]] std::pair<std::uint64_t, std::uint64_t> slotChecksum(const std::vector<SlotRange>& ranges,
                                                                      std::int64_t cutoffMs) const;
    void resumeMigration();
    Reply onMigratePrepare(const Message& message);
    Reply onMigrateData(const Message& message);
    Reply onMigrateCheck(const Message& message);
    Reply onMigrateAbort(const Message& message);
    Reply rebalance();
    Reply shardsText() const;
    Reply routingText(const std::string& key) const;
    Reply migrationsText() const;

    // --- State -------------------------------------------------------------
    ClusterNode& owner_;
    ClusterConfig config_;
    miniredis::server::MiniRedisService& service_;
    const bool persistence_;
    std::unique_ptr<NodeStore> store_;
    NodeId id_;
    const std::int64_t startedUnixMs_;
    std::unique_ptr<Membership> membership_;
    miniredis::parser::Parser parser_;

    mutable std::mutex mutex_;
    NodeState selfState_ = NodeState::Starting;
    Role role_ = Role::Primary;
    std::optional<Endpoint> replicaOf_;
    NodeId primaryId_;
    std::uint64_t epoch_ = 0;
    NodeId group_;
    bool fenced_ = false;
    std::string fenceReason_;
    std::map<NodeId, Endpoint> knownPeers_; // guarded by mutex_; see PersistedNodeState
    mutable std::mutex persistMutex_;       // one node.state write at a time, in order; before mutex_
    ShardMap map_;
    bool mapConflict_ = false;
    std::string mapConflictDetail_;
    std::vector<bool> migrating_; // by slot
    std::optional<MigrationStatus> migration_;
    std::vector<MigrationStatus> pastMigrations_; // newest last, at most 20
    std::vector<Endpoint> pendingMapPulls_;
    std::map<NodeId, Clock::time_point> banned_; // forgotten members, ignored until then
    std::uint64_t mapConflicts_ = 0;
    // A replica's link to its primary.
    std::string linkState_ = "stopped";
    std::string linkError_;
    std::string linkReplId_;
    std::uint64_t linkOffset_ = 0;
    std::uint64_t linkPrimaryOffset_ = 0;
    Clock::time_point linkCaughtUp_{};
    bool linkSynced_ = false;
    std::uint64_t syncBytesDone_ = 0;
    std::uint64_t syncBytesTotal_ = 0;
    bool startedFromCleanState_ = false;
    std::string recoveredReplId_;
    std::uint64_t recoveredOffset_ = 0;

    ReplicationLog log_;
    std::shared_mutex writeBarrier_;

    // Promotion coordination.
    const bool coordinated_;         // voters are configured
    const std::string votersHash_;
    std::mutex promoteMutex_;
    mutable std::mutex votesMutex_;
    VoterState voter_;               // guarded by votesMutex_
    mutable std::mutex leaseMutex_;
    LeaseTracker lease_;             // guarded by leaseMutex_
    std::optional<Promise> superseded_; // guarded by leaseMutex_: a voter promised a newer epoch
    std::atomic<std::int64_t> leaseUntil_{0}; // steady-clock ticks; 0: no lease
    std::map<NodeId, std::uint64_t> seenPromises_; // guarded by mutex_: newest epoch voters reported, by group
    std::vector<std::thread> leaseWorkers_;

    struct ReplicaState {
        Endpoint address;
        std::uint64_t acked = 0;
        Clock::time_point lastSeen{};
        bool fullSync = false;
        bool streaming = false;
    };
    mutable std::mutex acksMutex_;
    std::condition_variable acksChanged_;
    std::map<NodeId, ReplicaState> replicas_;

    struct SyncSession {
        NodeId replica;
        std::filesystem::path file;
        std::uint64_t size = 0;
        Clock::time_point lastUse{};
    };
    std::mutex syncMutex_;
    std::map<std::string, SyncSession> syncs_;

    struct Counters {
        std::atomic<std::uint64_t> forwarded{0};
        std::atomic<std::uint64_t> forwardFailures{0};
        std::atomic<std::uint64_t> routingErrors{0};
        std::atomic<std::uint64_t> crossSlot{0};
        std::atomic<std::uint64_t> staleRoutes{0};
        std::atomic<std::uint64_t> heartbeatsSent{0};
        std::atomic<std::uint64_t> heartbeatFailures{0};
        std::atomic<std::uint64_t> busAuthFailures{0};
        std::atomic<std::uint64_t> busProtocolErrors{0};
        std::atomic<std::uint64_t> fullSyncs{0};
        std::atomic<std::uint64_t> partialSyncs{0};
        std::atomic<std::uint64_t> promotions{0};
        std::atomic<std::uint64_t> votesGranted{0};
        std::atomic<std::uint64_t> votesRefused{0};
        std::atomic<std::uint64_t> leaseLosses{0};
        std::atomic<std::uint64_t> demotions{0};
        std::atomic<std::uint64_t> ackTimeouts{0};
        std::atomic<std::uint64_t> migrationsDone{0};
        std::atomic<std::uint64_t> migrationsFailed{0};
        std::atomic<std::uint64_t> keysMigrated{0};
    };
    mutable Counters counters_;

    std::unique_ptr<miniredis::net::TcpServer> bus_;
    std::mutex linksMutex_;
    std::map<std::string, std::unique_ptr<PeerLink>> links_; // by endpoint text
    std::mutex poolMutex_;
    std::map<std::string, std::vector<std::unique_ptr<BusClient>>> pool_;
    std::thread monitor_;
    std::thread replica_; // only through startReplicaThread / stopReplicaThread
    std::mutex replicaThreadMutex_; // guards replica_: promote, stepDown and stop all replace or join it
    std::thread migrationThread_;
    std::atomic<bool> started_{false};
    std::atomic<bool> stopping_{false};
    std::atomic<bool> replicaStop_{false};
    std::atomic<bool> relink_{false}; // the replica's primary changed: reconnect
    // Slots being received from another node (the target of a migration).
    std::optional<std::pair<std::string, std::vector<SlotRange>>> incoming_; // guarded by mutex_
    NodeId incomingSource_;                                                  // guarded by mutex_
    std::mutex wakeMutex_;
    std::condition_variable wake_;
};

} // namespace miniredis::cluster
