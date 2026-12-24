#include "cluster/ClusterTypes.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <limits>
#include <utility>

#include "security/Security.hpp"

namespace miniredis::cluster {

namespace {

std::string lower(std::string_view text)
{
    std::string result(text);
    for (char& c : result) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return result;
}

std::string trim(std::string_view text)
{
    const std::size_t start = text.find_first_not_of(" \t");
    if (start == std::string_view::npos) {
        return {};
    }
    const std::size_t end = text.find_last_not_of(" \t");
    return std::string(text.substr(start, end - start + 1));
}

std::optional<bool> parseFlag(std::string_view text)
{
    const std::string value = lower(trim(text));
    if (value == "on" || value == "yes" || value == "true" || value == "1") {
        return true;
    }
    if (value == "off" || value == "no" || value == "false" || value == "0") {
        return false;
    }
    return std::nullopt;
}

std::optional<std::uint64_t> parseSize(std::string_view text)
{
    std::string value = lower(trim(text));
    std::uint64_t multiplier = 1;
    const auto suffix = [&](std::string_view unit, std::uint64_t factor) {
        if (value.size() > unit.size() && value.compare(value.size() - unit.size(), unit.size(), unit) == 0) {
            value.resize(value.size() - unit.size());
            multiplier = factor;
            return true;
        }
        return false;
    };
    (void)(suffix("gb", 1ULL << 30) || suffix("mb", 1ULL << 20) || suffix("kb", 1ULL << 10) || suffix("b", 1));
    const auto number = parseUnsigned(value);
    if (!number || *number > std::numeric_limits<std::uint64_t>::max() / multiplier) {
        return std::nullopt;
    }
    return *number * multiplier;
}

struct TypeInfo {
    MessageType type;
    std::string_view name;
    std::size_t minFields;
    std::size_t maxFields;
};

constexpr std::size_t kMaxForwardArguments = 1 + 2 * 100000; // a big MSET

constexpr std::array kTypes{
    TypeInfo{MessageType::Hello, "HELLO", 3, 3},
    TypeInfo{MessageType::Auth, "AUTH", 1, 1},
    TypeInfo{MessageType::Heartbeat, "HEARTBEAT", kNodeInfoFields, kNodeInfoFields},
    TypeInfo{MessageType::Leave, "LEAVE", 1, 1},
    TypeInfo{MessageType::Fetch, "FETCH", 5, 5},
    TypeInfo{MessageType::SyncStart, "SYNCSTART", 1, 1},
    TypeInfo{MessageType::SyncRead, "SYNCREAD", 3, 3},
    TypeInfo{MessageType::SyncDone, "SYNCDONE", 1, 1},
    TypeInfo{MessageType::GetMap, "GETMAP", 0, 0},
    TypeInfo{MessageType::Forward, "FORWARD", 2, kMaxForwardArguments},
    TypeInfo{MessageType::MigratePrepare, "MIGRATEPREPARE", 3, 3},
    TypeInfo{MessageType::MigrateData, "MIGRATEDATA", 1, 1 + 100000},
    TypeInfo{MessageType::MigrateCheck, "MIGRATECHECK", 3, 3},
    TypeInfo{MessageType::MigrateAbort, "MIGRATEABORT", 2, 2},
    TypeInfo{MessageType::PushMap, "PUSHMAP", 1, 1},
    TypeInfo{MessageType::Vote, "VOTE", 5, 5},
    TypeInfo{MessageType::Lease, "LEASE", 3, 3},
};

std::optional<std::uint16_t> parsePort(std::string_view text)
{
    const auto value = parseUnsigned(text);
    if (!value || *value == 0 || *value > 65535) {
        return std::nullopt;
    }
    return static_cast<std::uint16_t>(*value);
}

} // namespace

// --- Identity -----------------------------------------------------------------------------

bool isValidNodeId(std::string_view id) noexcept
{
    return id.size() == 40 &&
           std::all_of(id.begin(), id.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

NodeId generateNodeId()
{
    return miniredis::security::randomToken(20);
}

std::string shortId(std::string_view id)
{
    return std::string(id.substr(0, 8));
}

// --- States -------------------------------------------------------------------------------

std::string_view nodeStateName(NodeState state) noexcept
{
    switch (state) {
    case NodeState::Starting: return "starting";
    case NodeState::Joining: return "joining";
    case NodeState::Healthy: return "healthy";
    case NodeState::Unhealthy: return "unhealthy";
    case NodeState::Unreachable: return "unreachable";
    case NodeState::Leaving: return "leaving";
    case NodeState::Stopped: return "stopped";
    }
    return "unknown";
}

std::optional<NodeState> parseNodeState(std::string_view text) noexcept
{
    for (const NodeState state : {NodeState::Starting, NodeState::Joining, NodeState::Healthy, NodeState::Unhealthy,
                                  NodeState::Unreachable, NodeState::Leaving, NodeState::Stopped}) {
        if (nodeStateName(state) == text) {
            return state;
        }
    }
    return std::nullopt;
}

bool canTransition(NodeState from, NodeState to) noexcept
{
    using S = NodeState;
    if (from == to) {
        return false; // not a transition
    }
    switch (from) {
    case S::Starting: return to == S::Joining || to == S::Leaving || to == S::Stopped;
    case S::Joining: return to != S::Starting;
    case S::Healthy:
    case S::Unhealthy: return to != S::Starting && to != S::Joining;
    case S::Unreachable: return to != S::Starting && to != S::Unhealthy;
    case S::Leaving: return to == S::Stopped;
    case S::Stopped: return to == S::Joining;
    }
    return false;
}

std::string_view roleName(Role role) noexcept
{
    return role == Role::Primary ? "primary" : "replica";
}

std::optional<Role> parseRole(std::string_view text) noexcept
{
    if (text == "primary" || text == "master") {
        return Role::Primary;
    }
    if (text == "replica" || text == "slave") {
        return Role::Replica;
    }
    return std::nullopt;
}

std::string_view replicaReadsName(ReplicaReads policy) noexcept
{
    switch (policy) {
    case ReplicaReads::Deny: return "deny";
    case ReplicaReads::Synced: return "synced";
    case ReplicaReads::Any: return "any";
    }
    return "synced";
}

// --- Addresses -------------------------------------------------------------------------------

std::string Endpoint::text() const
{
    if (host.find(':') != std::string::npos) {
        return '[' + host + "]:" + std::to_string(port);
    }
    return host + ':' + std::to_string(port);
}

std::optional<Endpoint> parseEndpoint(std::string_view text)
{
    const std::string value = trim(text);
    std::string host;
    std::string_view portText;
    if (!value.empty() && value.front() == '[') {
        const std::size_t close = value.find(']');
        if (close == std::string::npos || close + 1 >= value.size() || value[close + 1] != ':') {
            return std::nullopt;
        }
        host = value.substr(1, close - 1);
        portText = std::string_view(value).substr(close + 2);
    } else {
        const std::size_t colon = value.rfind(':');
        if (colon == std::string::npos || value.find(':') != colon) {
            return std::nullopt;
        }
        host = value.substr(0, colon);
        portText = std::string_view(value).substr(colon + 1);
    }
    const auto port = parsePort(portText);
    if (host.empty() || !port || host.find_first_of(" \t,") != std::string::npos) {
        return std::nullopt;
    }
    return Endpoint{std::move(host), *port};
}

Endpoint ClusterConfig::advertised() const
{
    if (advertise) {
        return *advertise;
    }
    const bool wildcard = bindHost == "0.0.0.0" || bindHost == "::" || bindHost.empty();
    return Endpoint{wildcard ? std::string("127.0.0.1") : bindHost, port};
}

ClusterConfigResult clusterConfigFromLookup(const std::function<std::optional<std::string>(const std::string&)>& lookup,
                                            const std::filesystem::path& dataDirectory)
{
    ClusterConfigResult result;
    ClusterConfig& config = result.config;
    config.dataDirectory = dataDirectory / "cluster";
    const auto fail = [&](std::string message) { result.errors.push_back(std::move(message)); };
    const auto shown = [](const std::string& value) {
        std::string text = value.substr(0, 64);
        for (char& c : text) {
            if (static_cast<unsigned char>(c) < 0x20) {
                c = '?';
            }
        }
        return text;
    };

    if (const auto value = lookup("MINIREDIS_CLUSTER")) {
        if (const auto flag = parseFlag(*value)) {
            config.enabled = *flag;
        } else {
            fail("MINIREDIS_CLUSTER must be on or off, got '" + shown(*value) + "'");
        }
    }
    if (const auto value = lookup("MINIREDIS_CLUSTER_NAME")) {
        const std::string name = trim(*value);
        if (name.empty() || name.size() > 64 ||
            !std::all_of(name.begin(), name.end(), [](char c) {
                return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.';
            })) {
            fail("MINIREDIS_CLUSTER_NAME must be 1 to 64 letters, digits, '.', '-' or '_', got '" + shown(*value) + "'");
        } else {
            config.name = name;
        }
    }
    if (const auto value = lookup("MINIREDIS_NODE_ID"); value && !trim(*value).empty()) {
        const std::string id = lower(trim(*value));
        if (!isValidNodeId(id)) {
            fail("MINIREDIS_NODE_ID must be 40 hexadecimal characters, got '" + shown(*value) + "'");
        } else {
            config.nodeId = id;
        }
    }
    if (const auto value = lookup("MINIREDIS_CLUSTER_HOST")) {
        const std::string host = trim(*value);
        if (host.empty() || host.find_first_of(" \t,") != std::string::npos) {
            fail("MINIREDIS_CLUSTER_HOST must be a host name or address, got '" + shown(*value) + "'");
        } else {
            config.bindHost = host;
        }
    }
    if (const auto value = lookup("MINIREDIS_CLUSTER_PORT")) {
        // 0: any free port (tests); peers then need its actual address.
        if (const auto port = parseUnsigned(trim(*value)); port && *port <= 65535) {
            config.port = static_cast<std::uint16_t>(*port);
        } else {
            fail("MINIREDIS_CLUSTER_PORT must be a port between 0 and 65535, got '" + shown(*value) + "'");
        }
    }
    if (const auto value = lookup("MINIREDIS_CLUSTER_ADVERTISE"); value && !trim(*value).empty()) {
        if (auto endpoint = parseEndpoint(*value)) {
            config.advertise = std::move(*endpoint);
        } else {
            fail("MINIREDIS_CLUSTER_ADVERTISE must be host:port, got '" + shown(*value) + "'");
        }
    }
    if (const auto value = lookup("MINIREDIS_CLUSTER_PEERS"); value && !trim(*value).empty()) {
        std::string_view rest = *value;
        while (!rest.empty()) {
            const std::size_t comma = rest.find(',');
            const std::string item = trim(rest.substr(0, comma));
            rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
            if (item.empty()) {
                continue;
            }
            if (auto endpoint = parseEndpoint(item)) {
                if (std::find(config.peers.begin(), config.peers.end(), *endpoint) == config.peers.end()) {
                    config.peers.push_back(std::move(*endpoint));
                }
            } else {
                fail("MINIREDIS_CLUSTER_PEERS: '" + shown(item) + "' is not host:port");
            }
        }
        if (config.peers.size() >= kMaxMembers) {
            fail("MINIREDIS_CLUSTER_PEERS lists more than " + std::to_string(kMaxMembers - 1) + " peers");
        }
    }
    if (const auto value = lookup("MINIREDIS_CLUSTER_SECRET"); value && !value->empty()) {
        if (value->size() < 16 || value->size() > 1024 || value->find_first_of(" \t\r\n") != std::string::npos) {
            fail("MINIREDIS_CLUSTER_SECRET must have 16 to 1024 characters and no spaces"); // never the value
        } else {
            config.secret = *value;
        }
    }
    if (const auto value = lookup("MINIREDIS_CLUSTER_DIR"); value && !trim(*value).empty()) {
        config.dataDirectory = std::filesystem::path(trim(*value));
    }
    const auto millis = [&](const char* variable, std::uint64_t low, std::uint64_t high,
                            std::chrono::milliseconds& target) {
        if (const auto value = lookup(variable)) {
            const auto number = parseUnsigned(trim(*value));
            if (!number || *number < low || *number > high) {
                fail(std::string(variable) + " must be a number of milliseconds between " + std::to_string(low) +
                     " and " + std::to_string(high) + ", got '" + shown(*value) + "'");
            } else {
                target = std::chrono::milliseconds(*number);
            }
        }
    };
    millis("MINIREDIS_CLUSTER_CONNECT_TIMEOUT", 50, 60000, config.connectTimeout);
    millis("MINIREDIS_CLUSTER_REQUEST_TIMEOUT", 100, 300000, config.requestTimeout);
    millis("MINIREDIS_CLUSTER_HEARTBEAT", 50, 60000, config.heartbeatInterval);
    millis("MINIREDIS_CLUSTER_FAILURE_TIMEOUT", 200, 600000, config.failureTimeout);
    millis("MINIREDIS_REPLICA_ACK_TIMEOUT", 10, 60000, config.replicaAckTimeout);
    millis("MINIREDIS_REPLICA_MAX_LAG", 100, 3600000, config.replicaMaxLag);
    millis("MINIREDIS_CLUSTER_LEASE", 100, 600000, config.lease);
    if (const auto value = lookup("MINIREDIS_CLUSTER_VOTERS"); value && !trim(*value).empty()) {
        std::string_view rest = *value;
        while (!rest.empty()) {
            const std::size_t comma = rest.find(',');
            const std::string item = lower(trim(rest.substr(0, comma)));
            rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
            if (item.empty()) {
                continue;
            }
            if (!isValidNodeId(item)) {
                fail("MINIREDIS_CLUSTER_VOTERS: '" + shown(item) + "' is not a node id (40 hexadecimal characters)");
            } else if (std::find(config.voters.begin(), config.voters.end(), item) != config.voters.end()) {
                fail("MINIREDIS_CLUSTER_VOTERS lists node " + item + " twice");
            } else {
                config.voters.push_back(item);
            }
        }
        if (config.voters.size() > kMaxMembers) {
            fail("MINIREDIS_CLUSTER_VOTERS lists more than " + std::to_string(kMaxMembers) + " nodes");
        }
    }

    if (const auto value = lookup("MINIREDIS_CLUSTER_ROLE")) {
        if (const auto role = parseRole(lower(trim(*value)))) {
            config.role = *role;
        } else {
            fail("MINIREDIS_CLUSTER_ROLE must be primary or replica, got '" + shown(*value) + "'");
        }
    }
    if (const auto value = lookup("MINIREDIS_REPLICA_OF"); value && !trim(*value).empty()) {
        if (auto endpoint = parseEndpoint(*value)) {
            config.replicaOf = std::move(*endpoint);
        } else {
            fail("MINIREDIS_REPLICA_OF must be the primary's cluster address host:port, got '" + shown(*value) + "'");
        }
    }
    if (const auto value = lookup("MINIREDIS_REPL_BACKLOG")) {
        const auto bytes = parseSize(*value);
        if (!bytes || *bytes < 64 * 1024 || *bytes > (4ULL << 30)) {
            fail("MINIREDIS_REPL_BACKLOG must be a size between 64kb and 4gb, got '" + shown(*value) + "'");
        } else {
            config.backlogBytes = static_cast<std::size_t>(*bytes);
        }
    }
    if (const auto value = lookup("MINIREDIS_MIN_REPLICAS")) {
        const auto number = parseUnsigned(trim(*value));
        if (!number || *number > kMaxMembers) {
            fail("MINIREDIS_MIN_REPLICAS must be a number between 0 and " + std::to_string(kMaxMembers) + ", got '" +
                 shown(*value) + "'");
        } else {
            config.minReplicas = static_cast<unsigned>(*number);
        }
    }
    if (const auto value = lookup("MINIREDIS_REPLICA_READS")) {
        const std::string policy = lower(trim(*value));
        if (policy == "deny") {
            config.replicaReads = ReplicaReads::Deny;
        } else if (policy == "synced") {
            config.replicaReads = ReplicaReads::Synced;
        } else if (policy == "any") {
            config.replicaReads = ReplicaReads::Any;
        } else {
            fail("MINIREDIS_REPLICA_READS must be deny, synced or any, got '" + shown(*value) + "'");
        }
    }

    // Combinations, only when clustering is on.
    if (config.enabled) {
        if (config.secret.empty()) {
            fail("MINIREDIS_CLUSTER_SECRET is required when MINIREDIS_CLUSTER is on: every node must prove it "
                 "belongs to the cluster");
        }
        if (config.role == Role::Replica && !config.replicaOf) {
            fail("MINIREDIS_CLUSTER_ROLE is replica but MINIREDIS_REPLICA_OF (the primary's cluster address) is "
                 "not set");
        }
        if (config.role == Role::Primary && config.replicaOf) {
            fail("MINIREDIS_REPLICA_OF is set but MINIREDIS_CLUSTER_ROLE is primary");
        }
        if (config.failureTimeout < 2 * config.heartbeatInterval) {
            fail("MINIREDIS_CLUSTER_FAILURE_TIMEOUT must be at least twice MINIREDIS_CLUSTER_HEARTBEAT, so one late "
                 "heartbeat does not mark a node unreachable");
        }
        const Endpoint self = config.advertised();
        for (const Endpoint& peer : config.peers) {
            if (peer == self) {
                fail("MINIREDIS_CLUSTER_PEERS lists this node's own address " + peer.text());
            }
        }
    }
    return result;
}

// --- NodeInfo ----------------------------------------------------------------------------------

void appendNodeInfo(std::vector<std::string>& out, const NodeInfo& info)
{
    out.push_back(info.id);
    out.push_back(info.clusterName);
    out.push_back(info.bus.host);
    out.push_back(std::to_string(info.bus.port));
    out.emplace_back(nodeStateName(info.state));
    out.emplace_back(roleName(info.role));
    out.push_back(info.primaryId.empty() ? "-" : info.primaryId);
    out.push_back(std::to_string(info.epoch));
    out.push_back(info.replId.empty() ? "-" : info.replId);
    out.push_back(std::to_string(info.replOffset));
    out.push_back(std::string(info.fenced ? "1" : "0") + (info.synced ? "1" : "0"));
    out.push_back(info.clientHost);
    out.push_back(std::to_string(info.respPort));
    out.push_back(std::to_string(info.tcpPort));
    out.push_back(std::to_string(info.httpPort));
    out.push_back(std::to_string(info.mapVersion));
    out.push_back(info.mapHash.empty() ? "-" : info.mapHash);
    out.push_back(std::to_string(info.startedUnixMs));
    out.push_back(info.group.empty() ? "-" : info.group);
}

std::optional<NodeInfo> decodeNodeInfo(std::span<const std::string> fields, std::string& error)
{
    if (fields.size() != kNodeInfoFields) {
        error = "node info needs " + std::to_string(kNodeInfoFields) + " fields";
        return std::nullopt;
    }
    NodeInfo info;
    const auto bad = [&](const char* what) {
        error = std::string("invalid node info: ") + what;
        return std::nullopt;
    };
    info.id = fields[0];
    if (!isValidNodeId(info.id)) {
        return bad("node id");
    }
    info.clusterName = fields[1];
    if (info.clusterName.empty() || info.clusterName.size() > 64) {
        return bad("cluster name");
    }
    info.bus.host = fields[2];
    const auto busPort = parsePort(fields[3]);
    if (info.bus.host.empty() || info.bus.host.size() > 255 || !busPort) {
        return bad("bus address");
    }
    info.bus.port = *busPort;
    const auto state = parseNodeState(fields[4]);
    const auto role = parseRole(fields[5]);
    if (!state || !role) {
        return bad("state or role");
    }
    info.state = *state;
    info.role = *role;
    if (fields[6] != "-") {
        if (!isValidNodeId(fields[6])) {
            return bad("primary id");
        }
        info.primaryId = fields[6];
    }
    const auto epoch = parseUnsigned(fields[7]);
    const auto offset = parseUnsigned(fields[9]);
    if (!epoch || !offset) {
        return bad("epoch or offset");
    }
    info.epoch = *epoch;
    info.replOffset = *offset;
    if (fields[8] != "-") {
        if (!isValidNodeId(fields[8])) {
            return bad("replication id");
        }
        info.replId = fields[8];
    }
    if (fields[10].size() != 2 || (fields[10][0] != '0' && fields[10][0] != '1') ||
        (fields[10][1] != '0' && fields[10][1] != '1')) {
        return bad("flags");
    }
    info.fenced = fields[10][0] == '1';
    info.synced = fields[10][1] == '1';
    info.clientHost = fields[11];
    if (info.clientHost.size() > 255) {
        return bad("client host");
    }
    const auto port = [&](const std::string& text, std::uint16_t& target) {
        const auto value = parseUnsigned(text);
        if (!value || *value > 65535) {
            return false;
        }
        target = static_cast<std::uint16_t>(*value);
        return true;
    };
    if (!port(fields[12], info.respPort) || !port(fields[13], info.tcpPort) || !port(fields[14], info.httpPort)) {
        return bad("client ports");
    }
    const auto mapVersion = parseUnsigned(fields[15]);
    if (!mapVersion) {
        return bad("map version");
    }
    info.mapVersion = *mapVersion;
    if (fields[16] != "-") {
        if (fields[16].size() != 8) {
            return bad("map hash");
        }
        info.mapHash = fields[16];
    }
    const auto started = parseUnsigned(fields[17]);
    if (!started || *started > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return bad("start time");
    }
    info.startedUnixMs = static_cast<std::int64_t>(*started);
    if (fields[18] != "-") {
        if (!isValidNodeId(fields[18])) {
            return bad("group id");
        }
        info.group = fields[18];
    }
    return info;
}

// --- Messages ------------------------------------------------------------------------------------

std::string_view messageTypeName(MessageType type) noexcept
{
    for (const TypeInfo& info : kTypes) {
        if (info.type == type) {
            return info.name;
        }
    }
    return "UNKNOWN";
}

std::vector<std::string> makeMessage(MessageType type, std::vector<std::string> fields)
{
    std::vector<std::string> message;
    message.reserve(fields.size() + 3);
    message.emplace_back(kMessageMarker);
    message.push_back(std::to_string(kProtocolVersion));
    message.emplace_back(messageTypeName(type));
    for (std::string& field : fields) {
        message.push_back(std::move(field));
    }
    return message;
}

std::variant<Message, std::string> parseMessage(std::vector<std::string>&& request)
{
    if (request.size() < 3 || request[0] != kMessageMarker) {
        return std::string("PROTOCOL not a cluster message");
    }
    if (request[1] != std::to_string(kProtocolVersion)) {
        return "VERSION unsupported cluster protocol version '" + request[1].substr(0, 16) + "' (this node speaks " +
               std::to_string(kProtocolVersion) + ")";
    }
    const TypeInfo* found = nullptr;
    for (const TypeInfo& info : kTypes) {
        if (info.name == request[2]) {
            found = &info;
            break;
        }
    }
    if (found == nullptr) {
        std::string name = request[2].substr(0, 32);
        for (char& c : name) {
            if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) {
                c = '?';
            }
        }
        return "PROTOCOL unknown message type '" + name + "'";
    }
    const std::size_t count = request.size() - 3;
    if (count < found->minFields || count > found->maxFields) {
        return "PROTOCOL " + std::string(found->name) + " takes " + std::to_string(found->minFields) +
               (found->maxFields == found->minFields ? "" : " or more") + " fields, got " + std::to_string(count);
    }
    Message message;
    message.type = found->type;
    message.fields.assign(std::make_move_iterator(request.begin() + 3), std::make_move_iterator(request.end()));
    return message;
}

std::string handshakeProof(std::string_view secret, std::string_view side, std::string_view clusterName,
                           std::string_view clientNonce, std::string_view serverNonce, std::string_view fromId,
                           std::string_view toId)
{
    std::string material = "miniredis-cluster-v1";
    for (const std::string_view part : {side, clusterName, clientNonce, serverNonce, fromId, toId}) {
        material += '\n';
        material += part;
    }
    return miniredis::security::hmacSha256Hex(secret, material);
}

std::optional<std::uint64_t> parseUnsigned(std::string_view text) noexcept
{
    if (text.empty() || text.size() > 20) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size()) {
        return std::nullopt;
    }
    return value;
}

std::int64_t wallNowMs() noexcept
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

} // namespace miniredis::cluster
