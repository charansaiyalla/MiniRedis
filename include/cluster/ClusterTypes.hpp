#pragma once

// The vocabulary of a MiniRedis cluster (docs/cluster.md): node identities,
// node states and their allowed transitions, roles, addresses, the cluster
// configuration, and the versioned internal message format nodes use to
// talk to each other.
//
// Internal messages travel over a separate TCP port (the cluster bus) as
// RESP arrays of bulk strings:
//
//     MRCLUSTER <protocol version> <TYPE> <field> ...
//
// RESP gives binary-safe framing and length limits for free (the existing
// codec and TcpServer are reused); this layer checks the marker, the
// version, the type and each type's number of fields. Client ports never
// accept these messages (MRCLUSTER is not a command there), and the bus
// accepts nothing else. Every bus connection must authenticate first, with
// a challenge-response over a shared secret (see handshakeProof).

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace miniredis::cluster {

inline constexpr std::uint32_t kProtocolVersion = 1;
inline constexpr std::string_view kMessageMarker = "MRCLUSTER";
// Upper bound on cluster members, so a misbehaving peer cannot make a node
// keep unbounded state.
inline constexpr std::size_t kMaxMembers = 64;

// --- Node identity --------------------------------------------------------------

// 40 lowercase hexadecimal characters (160 random bits), generated once and
// kept in the node's cluster directory, so a node keeps its identity across
// restarts and address changes.
using NodeId = std::string;
[[nodiscard]] bool isValidNodeId(std::string_view id) noexcept;
[[nodiscard]] NodeId generateNodeId();
// The first 8 characters, for logs.
[[nodiscard]] std::string shortId(std::string_view id);

// --- Node states ------------------------------------------------------------------
//
//   Starting     the process is opening its data; not serving the cluster yet
//   Joining      contacting peers / handshake in progress
//   Healthy      heartbeats arrive in time
//   Unhealthy    heartbeats are late (suspected; no action is taken)
//   Unreachable  no heartbeat within the failure timeout (still a member)
//   Leaving      shutting down gracefully, announced to the peers
//   Stopped      left the cluster (or this node's own final state)
//
// Allowed transitions (anything else is refused and logged):
//   Starting    -> Joining, Leaving, Stopped (every node joins before it is healthy)
//   Joining     -> Healthy, Unhealthy, Unreachable, Leaving, Stopped
//   Healthy     -> Unhealthy, Unreachable, Leaving, Stopped
//   Unhealthy   -> Healthy, Unreachable, Leaving, Stopped
//   Unreachable -> Joining, Healthy, Leaving, Stopped
//   Leaving     -> Stopped
//   Stopped     -> Joining (a node that left comes back)
enum class NodeState { Starting, Joining, Healthy, Unhealthy, Unreachable, Leaving, Stopped };

[[nodiscard]] std::string_view nodeStateName(NodeState state) noexcept; // "healthy", ...
[[nodiscard]] std::optional<NodeState> parseNodeState(std::string_view text) noexcept;
[[nodiscard]] bool canTransition(NodeState from, NodeState to) noexcept;

// --- Roles -------------------------------------------------------------------------

enum class Role { Primary, Replica };
[[nodiscard]] std::string_view roleName(Role role) noexcept; // "primary", "replica"
[[nodiscard]] std::optional<Role> parseRole(std::string_view text) noexcept;

// When a replica answers reads from clients.
enum class ReplicaReads {
    Deny,   // never: clients must read from the primary
    Synced, // only while streaming and at most replicaMaxLag behind (default)
    Any,    // always, possibly stale or empty (before the first sync)
};
[[nodiscard]] std::string_view replicaReadsName(ReplicaReads policy) noexcept;

// --- Addresses ---------------------------------------------------------------------

struct Endpoint {
    std::string host;
    std::uint16_t port = 0;

    [[nodiscard]] std::string text() const; // host:port, [v6]:port
    bool operator==(const Endpoint&) const = default;
};
// "host:port" or "[ipv6]:port"; port 1-65535.
[[nodiscard]] std::optional<Endpoint> parseEndpoint(std::string_view text);

// --- Configuration -------------------------------------------------------------------

struct ClusterConfig {
    bool enabled = false;
    std::string name = "miniredis";
    std::optional<NodeId> nodeId; // fixed identity; otherwise generated once and kept
    std::string bindHost = "127.0.0.1";
    std::uint16_t port = 16381; // the cluster bus
    std::optional<Endpoint> advertise; // what peers dial; default bindHost:port
    std::vector<Endpoint> peers;       // seed nodes to contact
    std::string secret;                // shared by every node; at least 16 characters
    std::filesystem::path dataDirectory = "data/cluster";
    std::chrono::milliseconds connectTimeout{2000};
    std::chrono::milliseconds requestTimeout{5000};
    std::chrono::milliseconds heartbeatInterval{1000};
    std::chrono::milliseconds failureTimeout{5000};

    // Replication.
    Role role = Role::Primary;
    std::optional<Endpoint> replicaOf; // the primary's cluster bus address (role replica)
    std::size_t backlogBytes = 16 * 1024 * 1024;
    unsigned minReplicas = 0; // replica acknowledgements a write waits for
    std::chrono::milliseconds replicaAckTimeout{1000};
    ReplicaReads replicaReads = ReplicaReads::Synced;
    std::chrono::milliseconds replicaMaxLag{5000};

    // Promotion coordination (include/cluster/Coordination.hpp): the node
    // ids whose majority decides who is a group's primary, the same on
    // every node. Empty: no coordination (CLUSTER PROMOTE UNCOORDINATED).
    std::vector<NodeId> voters;
    std::chrono::milliseconds lease{3000}; // a primary's write lease

    // Where clients reach this node (for MOVED errors, CLUSTER NODES and the
    // GUI). Filled in by the server programs from their listener settings.
    std::string clientHost = "127.0.0.1";
    std::uint16_t respPort = 0;
    std::uint16_t tcpPort = 0;
    std::uint16_t httpPort = 0;

    [[nodiscard]] Endpoint advertised() const;
};

struct ClusterConfigResult {
    ClusterConfig config;
    std::vector<std::string> errors; // one message per bad setting
};

// Reads the MINIREDIS_CLUSTER_* settings (docs/configuration.md) through
// `lookup`. `dataDirectory` is persistence.data_dir, the default parent of
// the cluster directory.
[[nodiscard]] ClusterConfigResult clusterConfigFromLookup(
    const std::function<std::optional<std::string>(const std::string&)>& lookup,
    const std::filesystem::path& dataDirectory);

// --- What a node says about itself -----------------------------------------------------

struct NodeInfo {
    NodeId id;
    std::string clusterName;
    Endpoint bus;
    NodeState state = NodeState::Starting;
    Role role = Role::Primary;
    NodeId primaryId;            // a replica's primary ("" if unknown)
    std::uint64_t epoch = 0;     // configuration epoch; raised by every promotion
    std::string replId;          // replication history id ("" before one exists)
    std::uint64_t replOffset = 0;
    bool fenced = false;         // a primary that may not accept writes yet
    bool synced = false;         // a replica streaming from its primary
    std::string clientHost;
    std::uint16_t respPort = 0;
    std::uint16_t tcpPort = 0;
    std::uint16_t httpPort = 0;
    std::uint64_t mapVersion = 0; // shard map version (0: no map)
    std::string mapHash;          // shard map content hash ("" with no map)
    std::int64_t startedUnixMs = 0;
    // The replication group: the id of the group's first primary, kept by a
    // promoted replica. A primary that sees another primary of its own group
    // at a higher epoch has been replaced, and steps down.
    NodeId group;
};

inline constexpr std::size_t kNodeInfoFields = 19;
void appendNodeInfo(std::vector<std::string>& out, const NodeInfo& info);
// Decodes kNodeInfoFields fields; nullopt with `error` set if any is invalid.
[[nodiscard]] std::optional<NodeInfo> decodeNodeInfo(std::span<const std::string> fields, std::string& error);

// --- Messages ------------------------------------------------------------------------------

enum class MessageType {
    Hello,          // node id, cluster name, client nonce          -> challenge
    Auth,           // proof                                        -> OK
    Heartbeat,      // NodeInfo                                     -> NodeInfo + members
    Leave,          // node id                                      -> OK
    Fetch,          // repl id, offset, max bytes, wait ms, replica  -> records | FULLRESYNC
    SyncStart,      // replica id                                   -> sync id, size, repl id, offset
    SyncRead,       // sync id, position, length                    -> bytes
    SyncDone,       // sync id                                      -> OK
    GetMap,         //                                              -> shard map
    Forward,        // map version, command arguments...           -> reply
    MigratePrepare, // migration id, slot ranges, source id         -> OK
    MigrateData,    // migration id, records...                    -> OK
    MigrateCheck,   // migration id, slot ranges, expiry cutoff     -> count, checksum
    MigrateAbort,   // migration id, slot ranges                    -> OK
    PushMap,        // encoded shard map                            -> OK (adopted if newer)
    Vote,           // group, epoch, based-on epoch, force, voters  -> GRANTED <wait ms> | refusal
    Lease,          // group, epoch, voters                         -> OK | SUPERSEDED ...
};
[[nodiscard]] std::string_view messageTypeName(MessageType type) noexcept;

struct Message {
    MessageType type = MessageType::Hello;
    std::vector<std::string> fields; // after the type
};

// MRCLUSTER <version> <TYPE> fields...
[[nodiscard]] std::vector<std::string> makeMessage(MessageType type, std::vector<std::string> fields = {});
// Checks the marker, version, type and field count. On failure, the
// error text to send back (and log).
[[nodiscard]] std::variant<Message, std::string> parseMessage(std::vector<std::string>&& request);

// The handshake's proof that a side knows the cluster secret: HMAC-SHA-256
// over every value both sides agreed on, so a proof is bound to one
// connection's nonces and both node ids and cannot be replayed elsewhere.
// `side` is "client" or "server".
[[nodiscard]] std::string handshakeProof(std::string_view secret, std::string_view side, std::string_view clusterName,
                                         std::string_view clientNonce, std::string_view serverNonce,
                                         std::string_view fromId, std::string_view toId);

// Unsigned decimal with no sign, spaces or overflow.
[[nodiscard]] std::optional<std::uint64_t> parseUnsigned(std::string_view text) noexcept;

// Milliseconds since the Unix epoch (wall clock), as stored in snapshots.
[[nodiscard]] std::int64_t wallNowMs() noexcept;

} // namespace miniredis::cluster
