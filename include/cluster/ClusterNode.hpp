#pragma once

// One MiniRedis server's membership in a cluster (docs/cluster.md,
// docs/replication.md, docs/sharding.md).
//
// A ClusterNode is created by the server programs when cluster.enabled is
// on, next to the MiniRedisService it serves, and plugs into it twice:
//
//   - as its CommandRouter: CLUSTER subcommands are answered here; with a
//     shard map, key commands for slots another node owns are forwarded to
//     that node over the cluster bus (the client sees the owner's reply);
//     multi-key commands across owners are refused (CROSSSLOT); replicas
//     apply their read policy;
//   - as a WriteGate: a replica refuses client writes (READONLY), a fenced
//     primary refuses them (CLUSTERDOWN), and with min_replicas a write
//     waits for that many replica acknowledgements or reports that it
//     could not get them (NOREPLICAS) - never a false success.
//
// It owns the cluster bus (a TcpServer speaking the internal protocol of
// ClusterTypes.hpp on its own port), one heartbeat thread per peer, the
// replication log (a primary) or the replication link (a replica), and the
// slot migration thread. Everything it keeps on disk is in its NodeStore.
//
// Thread safety: every public method may be called from any thread.

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "cluster/ClusterTypes.hpp"
#include "cluster/ShardMap.hpp"
#include "metrics/Metrics.hpp"
#include "processor/CommandProcessor.hpp"
#include "server/Health.hpp"
#include "server/MiniRedisService.hpp"

namespace miniredis::cluster {

// Aborting: the migration failed before the ownership changed; the source
// keeps the data and retries telling the target to discard its copy.
enum class MigrationPhase { Preparing, Copying, Verifying, Committing, Cleaning, Aborting, Done, Failed };
[[nodiscard]] std::string_view migrationPhaseName(MigrationPhase phase) noexcept;

struct MigrationStatus {
    std::string id;
    std::string ranges;
    NodeId source;
    NodeId target;
    MigrationPhase phase = MigrationPhase::Preparing;
    std::uint64_t keysTotal = 0;
    std::uint64_t keysCopied = 0;
    std::uint64_t bytesCopied = 0;
    std::string error;
    std::int64_t startedUnixMs = 0;
    std::int64_t finishedUnixMs = 0;
};

// A replica as its primary sees it.
struct ReplicaLink {
    NodeId id;
    std::string address;
    std::uint64_t ackedOffset = 0;
    std::uint64_t lagRecords = 0;
    std::int64_t lastSeenMsAgo = 0;
    bool online = false; // fetched recently and not in a full sync
    bool fullSync = false;
};

struct ReplicationStatus {
    Role role = Role::Primary;
    std::uint64_t epoch = 0;
    bool fenced = false;
    std::string fenceReason;
    std::string replId;
    std::uint64_t offset = 0;
    std::uint64_t backlogFirstOffset = 0;
    std::size_t backlogBytes = 0;
    unsigned minReplicas = 0;
    std::vector<ReplicaLink> replicas; // a primary's replicas
    // A replica's link to its primary.
    std::string primaryAddress;
    NodeId primaryId;
    std::string linkState; // connecting, full-sync, loading, streaming, error, stopped
    bool synced = false;
    std::uint64_t primaryOffset = 0;
    std::uint64_t lagRecords = 0;
    std::int64_t lagMs = 0; // since the replica last had everything
    std::uint64_t syncBytesDone = 0;
    std::uint64_t syncBytesTotal = 0;
    std::uint64_t fullSyncs = 0;
    std::uint64_t partialSyncs = 0;
    std::string lastError;
    // Promotion coordination (docs/replication.md, coordinated promotion).
    bool coordinated = false; // voters are configured
    std::size_t voters = 0;
    std::size_t quorum = 0;
    bool voter = false; // this node is one of them
    std::int64_t leaseMs = 0;
    std::string writeLease;        // a primary's: valid, none or superseded ("" otherwise)
    std::int64_t leaseMsLeft = 0;  // until the lease ends unless renewed
    std::size_t leaseConfirmedBy = 0; // voters whose confirmation still runs
};

struct MemberStatus {
    NodeInfo info;
    NodeState state = NodeState::Starting;
    bool self = false;
    std::int64_t lastHeardMsAgo = -1;
    std::uint64_t failures = 0;
    std::string lastError;
};

struct ClusterCounters {
    std::uint64_t forwarded = 0;
    std::uint64_t forwardFailures = 0;
    std::uint64_t routingErrors = 0;
    std::uint64_t crossSlot = 0;
    std::uint64_t staleRoutes = 0;
    std::uint64_t heartbeatsSent = 0;
    std::uint64_t heartbeatFailures = 0;
    std::uint64_t busAuthFailures = 0;
    std::uint64_t busProtocolErrors = 0;
    std::uint64_t fullSyncs = 0;
    std::uint64_t partialSyncs = 0;
    std::uint64_t promotions = 0;
    std::uint64_t demotions = 0;
    std::uint64_t ackTimeouts = 0;
    std::uint64_t migrationsDone = 0;
    std::uint64_t migrationsFailed = 0;
    std::uint64_t keysMigrated = 0;
    std::uint64_t votesGranted = 0; // promotion votes this node (a voter) granted
    std::uint64_t votesRefused = 0;
    std::uint64_t leaseLosses = 0; // times a voter told this primary a newer epoch was promised
};

struct ClusterStatus {
    std::string name;
    NodeId self;
    NodeState state = NodeState::Starting;
    std::string health = "ok"; // ok, degraded, fail
    std::vector<std::string> problems;
    std::vector<MemberStatus> members; // this node first, then by id
    ReplicationStatus replication;
    std::uint64_t mapVersion = 0;
    std::string mapHash;
    std::vector<std::pair<SlotRange, NodeId>> ranges;
    std::size_t slotsAssigned = 0;
    bool mapConflict = false;
    std::string mapConflictDetail;
    std::vector<MigrationStatus> migrations;
    ClusterCounters counters;
};

class ClusterNode final : public miniredis::server::CommandRouter, public miniredis::processor::WriteGate {
public:
    // Opens the cluster directory (identity, state, shard map) and checks it
    // against the configuration. Throws ClusterError (another cluster's
    // directory, a node id that differs from the stored one, a damaged
    // file) or IoError. `persistence` says whether the service keeps its
    // data on disk; replication positions are only remembered across
    // restarts if it does.
    ClusterNode(ClusterConfig config, miniredis::server::MiniRedisService& service, bool persistence);
    ~ClusterNode() override;

    ClusterNode(const ClusterNode&) = delete;
    ClusterNode& operator=(const ClusterNode&) = delete;

    // Binds the cluster bus and starts the heartbeat, replication and
    // monitoring threads; installs itself as the service's router and
    // write gate. Throws NetworkError if the bus port cannot be bound.
    void start();
    // Tells the peers this node is leaving, stops every thread and closes
    // the bus. Idempotent. Call after the client servers have stopped.
    void stop();
    // Records a clean shutdown and the replication position; call after the
    // service has written its final persistence snapshot.
    void markCleanShutdown();

    // Where clients reach this node (shown to other nodes and in the GUI);
    // call once the client servers know their ports (0 = not served).
    void setClientAddress(std::string host, std::uint16_t respPort, std::uint16_t tcpPort, std::uint16_t httpPort);

    [[nodiscard]] const NodeId& id() const noexcept;
    [[nodiscard]] std::uint16_t busPort() const;
    [[nodiscard]] ClusterStatus status() const;

    // The CLUSTER command (arguments after the name). The service calls it
    // through route(); exposed for tests.
    [[nodiscard]] miniredis::processor::Reply clusterCommand(const std::vector<std::string>& arguments);

    // Health probe (component "cluster"): Down when stopped, Degraded when
    // members are unreachable, the node is fenced, a replica is not in
    // sync, or the shard map is in conflict.
    [[nodiscard]] miniredis::server::HealthMonitor::Probe healthProbe();
    // Series labelled with fixed values only (no node ids or keys).
    [[nodiscard]] std::vector<miniredis::metrics::Registration> registerMetrics(
        miniredis::metrics::MetricsRegistry& registry);

    // CommandRouter.
    [[nodiscard]] std::optional<miniredis::processor::ReplyResult> route(const miniredis::parser::Command& command,
                                                                       std::shared_ptr<void>& hold) override;
    // WriteGate.
    [[nodiscard]] std::optional<std::string> beforeWrite() override;
    [[nodiscard]] std::optional<std::string> afterWrite() override;

    class Impl;

private:
    std::unique_ptr<Impl> impl_;
};

} // namespace miniredis::cluster
