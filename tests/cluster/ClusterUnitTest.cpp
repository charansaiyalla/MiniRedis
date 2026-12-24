// Unit tests of the cluster building blocks: identities, node states,
// configuration, the bus message format and handshake, hash slots and the
// shard map, membership and failure detection, the replication log and the
// node store. The multi-process behaviour (real nodes talking to each
// other) is tested by ClusterProcessTest.cpp.

#include <atomic>
#include <chrono>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "cluster/ClusterTypes.hpp"
#include "cluster/Coordination.hpp"
#include "cluster/Membership.hpp"
#include "cluster/NodeStore.hpp"
#include "cluster/ReplicationLog.hpp"
#include "cluster/ShardMap.hpp"
#include "persistence/Format.hpp"
#include "support/TestHarness.hpp"

namespace {

using namespace miniredis::cluster;
using namespace std::chrono_literals;
using miniredis::storage::Mutation;

// --- Identity and states ---------------------------------------------------------

void nodeIdsAreRandomHexAndValidated()
{
    std::set<NodeId> ids;
    for (int i = 0; i < 100; ++i) {
        const NodeId id = generateNodeId();
        CHECK(id.size() == 40);
        CHECK(isValidNodeId(id));
        ids.insert(id);
    }
    CHECK(ids.size() == 100);
    CHECK(!isValidNodeId(""));
    CHECK(!isValidNodeId(std::string(39, 'a')));
    CHECK(!isValidNodeId(std::string(41, 'a')));
    CHECK(!isValidNodeId(std::string(39, 'a') + "g"));
    CHECK(!isValidNodeId(std::string(40, 'A'))); // lower case only
    CHECK(shortId(std::string(40, 'b')) == "bbbbbbbb");
}

void stateTransitionsFollowTheTable()
{
    CHECK(canTransition(NodeState::Starting, NodeState::Joining));
    CHECK(canTransition(NodeState::Joining, NodeState::Healthy));
    CHECK(canTransition(NodeState::Healthy, NodeState::Unhealthy));
    CHECK(canTransition(NodeState::Unhealthy, NodeState::Unreachable));
    CHECK(canTransition(NodeState::Unreachable, NodeState::Healthy));
    CHECK(canTransition(NodeState::Healthy, NodeState::Leaving));
    CHECK(canTransition(NodeState::Leaving, NodeState::Stopped));
    CHECK(canTransition(NodeState::Stopped, NodeState::Joining));
    // Never straight back from the dead, never out of order.
    CHECK(!canTransition(NodeState::Stopped, NodeState::Healthy));
    CHECK(!canTransition(NodeState::Starting, NodeState::Healthy));
    CHECK(!canTransition(NodeState::Leaving, NodeState::Healthy));
    for (const auto state : {NodeState::Starting, NodeState::Joining, NodeState::Healthy, NodeState::Unhealthy,
                             NodeState::Unreachable, NodeState::Leaving, NodeState::Stopped}) {
        CHECK(parseNodeState(nodeStateName(state)) == state);
    }
    CHECK(!parseNodeState("bogus"));
    CHECK(parseRole("master") == Role::Primary);
    CHECK(parseRole("replica") == Role::Replica);
    CHECK(!parseRole("leader"));
}

void endpointsParse()
{
    auto endpoint = parseEndpoint("10.0.0.5:7000");
    CHECK(endpoint && endpoint->host == "10.0.0.5" && endpoint->port == 7000);
    endpoint = parseEndpoint("node-2.cluster.local:16381");
    CHECK(endpoint && endpoint->host == "node-2.cluster.local");
    endpoint = parseEndpoint("[::1]:16381");
    CHECK(endpoint && endpoint->host == "::1" && endpoint->port == 16381);
    CHECK(endpoint && endpoint->text() == "[::1]:16381");
    CHECK(!parseEndpoint("no-port"));
    CHECK(!parseEndpoint("host:0"));
    CHECK(!parseEndpoint("host:65536"));
    CHECK(!parseEndpoint(":7000"));
    CHECK(!parseEndpoint("a b:7000"));
}

// --- Configuration ---------------------------------------------------------------------

ClusterConfigResult configure(const std::map<std::string, std::string>& values)
{
    return clusterConfigFromLookup(
        [&](const std::string& name) -> std::optional<std::string> {
            const auto it = values.find(name);
            return it == values.end() ? std::nullopt : std::optional<std::string>(it->second);
        },
        "data");
}

void configurationIsValidated()
{
    auto result = configure({});
    CHECK(result.errors.empty());
    CHECK(!result.config.enabled);
    CHECK(result.config.port == 16381);
    CHECK(result.config.dataDirectory == std::filesystem::path("data") / "cluster");

    result = configure({{"MINIREDIS_CLUSTER", "on"}});
    CHECK(!result.errors.empty()); // the secret is required

    const std::string secret = "a-long-enough-secret";
    result = configure({{"MINIREDIS_CLUSTER", "on"},
                        {"MINIREDIS_CLUSTER_SECRET", secret},
                        {"MINIREDIS_CLUSTER_PEERS", "10.0.0.2:16381, 10.0.0.3:16381"},
                        {"MINIREDIS_CLUSTER_ROLE", "replica"},
                        {"MINIREDIS_REPLICA_OF", "10.0.0.2:16381"},
                        {"MINIREDIS_REPLICA_READS", "any"},
                        {"MINIREDIS_MIN_REPLICAS", "1"}});
    CHECK(result.errors.empty());
    CHECK(result.config.peers.size() == 2);
    CHECK(result.config.role == Role::Replica);
    CHECK(result.config.replicaReads == ReplicaReads::Any);
    CHECK(result.config.minReplicas == 1);

    // Each problem is reported.
    CHECK(!configure({{"MINIREDIS_CLUSTER", "on"}, {"MINIREDIS_CLUSTER_SECRET", "short"}}).errors.empty());
    CHECK(!configure({{"MINIREDIS_CLUSTER", "on"},
                      {"MINIREDIS_CLUSTER_SECRET", secret},
                      {"MINIREDIS_CLUSTER_ROLE", "replica"}})
               .errors.empty()); // no replica_of
    CHECK(!configure({{"MINIREDIS_CLUSTER", "on"},
                      {"MINIREDIS_CLUSTER_SECRET", secret},
                      {"MINIREDIS_REPLICA_OF", "10.0.0.2:16381"}})
               .errors.empty()); // a primary with replica_of
    CHECK(!configure({{"MINIREDIS_CLUSTER", "on"},
                      {"MINIREDIS_CLUSTER_SECRET", secret},
                      {"MINIREDIS_CLUSTER_HEARTBEAT", "1000"},
                      {"MINIREDIS_CLUSTER_FAILURE_TIMEOUT", "1500"}})
               .errors.empty()); // failure timeout under two heartbeats
    CHECK(!configure({{"MINIREDIS_CLUSTER", "on"},
                      {"MINIREDIS_CLUSTER_SECRET", secret},
                      {"MINIREDIS_CLUSTER_PEERS", "127.0.0.1:16381"}})
               .errors.empty()); // its own address
    CHECK(!configure({{"MINIREDIS_NODE_ID", "xyz"}}).errors.empty());
    CHECK(!configure({{"MINIREDIS_CLUSTER_NAME", "bad name"}}).errors.empty());
    CHECK(!configure({{"MINIREDIS_REPLICA_READS", "sometimes"}}).errors.empty());
    CHECK(configure({{"MINIREDIS_CLUSTER_PORT", "0"}}).errors.empty()); // any free port
    // Voters: node ids (case does not matter), each once; the lease in range.
    const std::string v1(40, 'a');
    const std::string v2(40, 'b');
    result = configure({{"MINIREDIS_CLUSTER_VOTERS", v1 + ", " + std::string(40, 'B')},
                        {"MINIREDIS_CLUSTER_LEASE", "1500"}});
    CHECK(result.errors.empty());
    CHECK(result.config.voters == (std::vector<NodeId>{v1, v2}));
    CHECK(result.config.lease == 1500ms);
    CHECK(configure({}).config.voters.empty());
    CHECK(!configure({{"MINIREDIS_CLUSTER_VOTERS", v1 + "," + v1}}).errors.empty());
    CHECK(!configure({{"MINIREDIS_CLUSTER_VOTERS", v1 + ",not-an-id"}}).errors.empty());
    CHECK(!configure({{"MINIREDIS_CLUSTER_LEASE", "50"}}).errors.empty());
    // The secret never appears in a message.
    for (const auto& error : configure({{"MINIREDIS_CLUSTER", "on"}, {"MINIREDIS_CLUSTER_SECRET", "has space in it!"}})
                                 .errors) {
        CHECK(error.find("has space") == std::string::npos);
    }
}

// --- Bus messages and the handshake -------------------------------------------------------

void messagesAreVersionedAndValidated()
{
    auto request = makeMessage(MessageType::Leave, {std::string(40, 'a')});
    CHECK(request.size() == 4);
    CHECK(request[0] == "MRCLUSTER" && request[1] == "1" && request[2] == "LEAVE");
    auto parsed = parseMessage(std::move(request));
    CHECK(std::holds_alternative<Message>(parsed));
    CHECK(std::get<Message>(parsed).type == MessageType::Leave);

    const auto error = [](std::vector<std::string> fields) {
        auto result = parseMessage(std::move(fields));
        return std::holds_alternative<std::string>(result) ? std::get<std::string>(result) : std::string();
    };
    CHECK(error({"GET", "k"}).rfind("PROTOCOL", 0) == 0);
    CHECK(error({"MRCLUSTER", "2", "LEAVE", "x"}).rfind("VERSION", 0) == 0);
    CHECK(error({"MRCLUSTER", "1", "NOSUCH"}).rfind("PROTOCOL", 0) == 0);
    CHECK(error({"MRCLUSTER", "1", "LEAVE"}).rfind("PROTOCOL", 0) == 0);           // too few fields
    CHECK(error({"MRCLUSTER", "1", "LEAVE", "a", "b"}).rfind("PROTOCOL", 0) == 0); // too many
    CHECK(error({"MRCLUSTER", "1", "GETMAP"}).empty());
}

void nodeInfoRoundTrips()
{
    NodeInfo info;
    info.id = generateNodeId();
    info.clusterName = "prod";
    info.bus = Endpoint{"10.1.2.3", 16381};
    info.state = NodeState::Healthy;
    info.role = Role::Replica;
    info.primaryId = generateNodeId();
    info.epoch = 7;
    info.replId = generateNodeId();
    info.replOffset = 12345;
    info.fenced = false;
    info.synced = true;
    info.clientHost = "10.1.2.3";
    info.respPort = 6381;
    info.tcpPort = 6380;
    info.mapVersion = 4;
    info.mapHash = "deadbeef";
    info.startedUnixMs = 1700000000000;
    info.group = generateNodeId();
    std::vector<std::string> fields;
    appendNodeInfo(fields, info);
    CHECK(fields.size() == kNodeInfoFields);
    std::string error;
    const auto decoded = decodeNodeInfo(fields, error);
    CHECK(decoded.has_value());
    if (decoded) {
        CHECK(decoded->id == info.id && decoded->bus == info.bus && decoded->state == info.state);
        CHECK(decoded->role == Role::Replica && decoded->primaryId == info.primaryId && decoded->epoch == 7);
        CHECK(decoded->replOffset == 12345 && decoded->synced && !decoded->fenced);
        CHECK(decoded->mapVersion == 4 && decoded->mapHash == "deadbeef" && decoded->group == info.group);
    }
    fields[0] = "not-an-id";
    CHECK(!decodeNodeInfo(fields, error));
    fields.pop_back();
    CHECK(!decodeNodeInfo(fields, error));
}

void handshakeProofsBindEveryInput()
{
    const auto proof = [](std::string secret, std::string side, std::string nonce, std::string from) {
        return handshakeProof(secret, side, "c", nonce, "server-nonce", from, "to");
    };
    const std::string base = proof("secret-secret-123", "client", "n1", "from");
    CHECK(base.size() == 64); // hex HMAC-SHA-256
    CHECK(base == proof("secret-secret-123", "client", "n1", "from"));
    CHECK(base != proof("secret-secret-124", "client", "n1", "from"));
    CHECK(base != proof("secret-secret-123", "server", "n1", "from"));
    CHECK(base != proof("secret-secret-123", "client", "n2", "from"));
    CHECK(base != proof("secret-secret-123", "client", "n1", "frm"));
}

// --- Hash slots and the shard map ---------------------------------------------------------

void slotsMatchTheReferenceHash()
{
    CHECK(crc16("123456789") == 0x31C3); // CRC-16/XMODEM check value
    // Values Redis Cluster documents for the same function.
    CHECK(keySlot("somekey") == 11058);
    CHECK(keySlot("foo{hash_tag}") == 2515);
    // Hash tags: the first {...} with content decides.
    CHECK(keySlot("{user1000}.following") == keySlot("{user1000}.followers"));
    CHECK(keySlot("{user1000}.following") == keySlot("user1000"));
    CHECK(hashTag("foo{}{bar}") == "foo{}{bar}"); // empty first tag: the whole key
    CHECK(hashTag("foo{{bar}}") == "{bar");
    CHECK(hashTag("foo{bar}{zap}") == "bar");
    CHECK(hashTag("no-tag") == "no-tag");
    for (const std::string key : {"", "a", "\x00\xff", "long-key-long-key-long-key"}) {
        CHECK(keySlot(key) < kSlotCount);
    }
}

void slotRangesParse()
{
    const auto ranges = parseSlotRanges("0-99,200,16383");
    CHECK(ranges && ranges->size() == 3);
    if (ranges) {
        CHECK((*ranges)[0].size() == 100 && (*ranges)[1].first == 200 && (*ranges)[2].last == 16383);
        CHECK(slotRangesText(*ranges) == "0-99,200,16383");
    }
    CHECK(!parseSlotRanges(""));
    CHECK(!parseSlotRanges("5-1"));
    CHECK(!parseSlotRanges("16384"));
    CHECK(!parseSlotRanges("1,,2"));
    CHECK(!parseSlotRanges("a-b"));
}

void shardMapAssignsEncodesAndDetectsChanges()
{
    const NodeId a = generateNodeId();
    const NodeId b = generateNodeId();
    ShardMap map;
    CHECK(map.empty());
    map.assign({0, 8191}, a);
    map.assign({8192, 16383}, b);
    map.setVersion(3);
    CHECK(map.owner(0) == a && map.owner(8191) == a && map.owner(8192) == b);
    CHECK(map.slotsOwnedBy(a) == 8192 && map.assignedSlots() == kSlotCount);
    CHECK(map.ranges().size() == 2);
    const std::string hash = map.hash();
    std::string error;
    const auto decoded = ShardMap::decode(map.encode(), error);
    CHECK(decoded && decoded->version() == 3 && decoded->hash() == hash);
    // Moving one slot changes the content hash; the version is separate.
    ShardMap moved = map;
    moved.assign({100, 100}, b);
    CHECK(moved.hash() != hash);
    CHECK(moved.ranges().size() == 4);
    moved.unassign({0, 99});
    CHECK(!moved.owner(50) && moved.assignedSlots() == kSlotCount - 100);
    // Invalid documents are refused.
    CHECK(!ShardMap::decode("garbage", error));
    CHECK(!ShardMap::decode("MRSHARDS 1\nversion 1\n0-10 " + a + "\n5-20 " + b + "\n", error)); // overlap
    CHECK(!ShardMap::decode("MRSHARDS 1\nversion 1\n0-10 not-an-id\n", error));
    CHECK(!ShardMap::decode("MRSHARDS 2\nversion 1\n", error));
}

// --- Membership -------------------------------------------------------------------------------

NodeInfo member(const NodeId& id, NodeState state = NodeState::Healthy)
{
    NodeInfo info;
    info.id = id;
    info.clusterName = "c";
    info.bus = Endpoint{"127.0.0.1", 7000};
    info.state = state;
    return info;
}

void membershipDetectsFailuresBySuspicion()
{
    const NodeId self = generateNodeId();
    const NodeId peer = generateNodeId();
    Membership membership(self, "c", 1000ms);
    const auto t0 = Membership::Clock::now();
    std::vector<Membership::Transition> transitions;
    CHECK(membership.heard(member(peer), t0, &transitions));
    CHECK(transitions.size() == 2); // starting -> joining -> healthy
    CHECK(membership.find(peer)->state == NodeState::Healthy);
    CHECK(membership.tick(t0 + 400ms).empty());
    auto changes = membership.tick(t0 + 600ms); // over half the timeout
    CHECK(changes.size() == 1 && changes[0].to == NodeState::Unhealthy);
    changes = membership.tick(t0 + 1100ms);
    CHECK(changes.size() == 1 && changes[0].to == NodeState::Unreachable);
    CHECK(membership.tick(t0 + 5000ms).empty()); // stays; never removed
    CHECK(membership.size() == 1);
    // Heard again: healthy, no restart needed.
    CHECK(membership.heard(member(peer), t0 + 5100ms));
    CHECK(membership.find(peer)->state == NodeState::Healthy);
    // A clean departure, then a restart.
    membership.left(peer);
    CHECK(membership.find(peer)->state == NodeState::Stopped);
    CHECK(membership.tick(t0 + 60s).empty()); // silence expected
    CHECK(membership.heard(member(peer), t0 + 61s));
    CHECK(membership.find(peer)->state == NodeState::Healthy);
    CHECK(membership.refusedTransitions() == 0);
    membership.failed(peer, "timed out");
    CHECK(membership.find(peer)->failures == 1 && membership.find(peer)->lastError == "timed out");
    CHECK(membership.forget(peer));
    CHECK(!membership.find(peer));
}

void membershipRefusesStrangers()
{
    const NodeId self = generateNodeId();
    Membership membership(self, "c", 1000ms);
    const auto now = Membership::Clock::now();
    CHECK(!membership.heard(member(self), now)); // itself
    NodeInfo other = member(generateNodeId());
    other.clusterName = "another";
    CHECK(!membership.heard(other, now));
    for (std::size_t i = 0; i + 1 < kMaxMembers; ++i) {
        CHECK(membership.heard(member(generateNodeId()), now));
    }
    CHECK(!membership.heard(member(generateNodeId()), now)); // full
    CHECK(membership.size() == kMaxMembers - 1);
}

// --- Replication log ------------------------------------------------------------------------------

std::vector<Mutation> setGroup(const std::string& key, const std::string& value)
{
    Mutation mutation;
    mutation.kind = Mutation::Kind::Set;
    mutation.key = key;
    mutation.value = value;
    mutation.version = 1;
    return {mutation};
}

void replicationLogOrdersAndBoundsRecords()
{
    ReplicationLog log(1024);
    CHECK(log.append(setGroup("k", "v")) == 0); // inactive (a replica)
    log.activate("history-a", 0);
    for (std::uint64_t i = 1; i <= 5; ++i) {
        CHECK(log.append(setGroup("k" + std::to_string(i), std::string("v\0\r\n", 4))) == i);
        CHECK(ReplicationLog::lastOffsetOnThisThread() == i);
    }
    auto result = log.read("history-a", 0, 1 << 20, 0ms);
    CHECK(!result.fullSyncNeeded && result.records.size() == 5 && result.lastOffset == 5);
    for (std::size_t i = 0; i < result.records.size(); ++i) {
        const auto record = miniredis::persistence::decodeAofRecord(result.records[i]);
        CHECK(record && record->sequence == i + 1);
        CHECK(record && record->mutations.size() == 1 && record->mutations[0].value == std::string("v\0\r\n", 4));
    }
    result = log.read("history-a", 3, 1 << 20, 0ms);
    CHECK(result.records.size() == 2);
    result = log.read("history-a", 5, 1 << 20, 0ms);
    CHECK(!result.fullSyncNeeded && result.records.empty());
    // A size limit still returns at least one record.
    result = log.read("history-a", 0, 1, 0ms);
    CHECK(result.records.size() == 1);
    // Another history, or a position the log never reached: full sync.
    CHECK(log.read("history-b", 2, 1 << 20, 0ms).fullSyncNeeded);
    CHECK(log.read("history-a", 9, 1 << 20, 0ms).fullSyncNeeded);
    // Past the backlog limit the oldest records go; a replica that needs
    // them gets a full synchronisation, never a gap.
    for (int i = 0; i < 100; ++i) {
        (void)log.append(setGroup("key-" + std::to_string(i), std::string(40, 'x')));
    }
    const auto position = log.position();
    CHECK(position.offset == 105);
    CHECK(position.backlogBytes <= 1024 && position.firstOffset > 1);
    result = log.read("history-a", 3, 1 << 20, 0ms);
    CHECK(result.fullSyncNeeded);
    CHECK(!log.read("history-a", position.firstOffset - 1, 1 << 20, 0ms).fullSyncNeeded);
    // A new history drops the backlog.
    log.activate("history-c", 50);
    CHECK(log.position().offset == 50 && log.position().backlogRecords == 0);
    CHECK(log.append(setGroup("k", "v")) == 51);
}

void replicationLogLongPollWakesOnAppend()
{
    ReplicationLog log(1 << 20);
    log.activate("h", 0);
    std::atomic<bool> appended{false};
    std::thread writer([&] {
        std::this_thread::sleep_for(50ms);
        appended = true;
        (void)log.append(setGroup("k", "v"));
    });
    const auto start = std::chrono::steady_clock::now();
    const auto result = log.read("h", 0, 1 << 20, 5000ms);
    const auto waited = std::chrono::steady_clock::now() - start;
    writer.join();
    CHECK(appended.load());
    CHECK(result.records.size() == 1);
    CHECK(waited < 2000ms);
    // close() ends a wait at once.
    std::thread closer([&] {
        std::this_thread::sleep_for(50ms);
        log.close();
    });
    const auto before = std::chrono::steady_clock::now();
    (void)log.read("h", 1, 1 << 20, 5000ms);
    CHECK(std::chrono::steady_clock::now() - before < 2000ms);
    closer.join();
}

// --- Node store --------------------------------------------------------------------------------------

std::filesystem::path freshDirectory(const std::string& name)
{
    const auto path = std::filesystem::temp_directory_path() / ("miniredis_cluster_unit_" + name);
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
    return path;
}

void nodeStoreKeepsStateAtomically()
{
    const auto directory = freshDirectory("store");
    PersistedNodeState state;
    state.id = generateNodeId();
    state.clusterName = "c";
    state.epoch = 3;
    state.role = Role::Replica;
    state.replicaOf = Endpoint{"10.0.0.1", 16381};
    state.primaryId = generateNodeId();
    state.replId = generateNodeId();
    state.replOffset = 99;
    state.cleanShutdown = true;
    state.group = generateNodeId();
    state.knownPeers = {KnownPeer{generateNodeId(), Endpoint{"10.0.0.1", 16381}},
                        KnownPeer{generateNodeId(), Endpoint{"10.0.0.2", 16381}}};
    {
        NodeStore store(directory);
        CHECK(!store.loadState());
        CHECK(!store.loadMap());
        store.saveState(state);
        ShardMap map;
        map.assign({0, 16383}, state.id);
        map.setVersion(2);
        store.saveMap(map);
        store.saveMigration(MigrationRecord{"m1", "0-10", state.primaryId, "copying", 0});
        // A second process may not use the same directory.
        bool refused = false;
        try {
            NodeStore second(directory);
        } catch (const std::exception&) {
            refused = true;
        }
        CHECK(refused);
    }
    {
        NodeStore store(directory);
        const auto loaded = store.loadState();
        CHECK(loaded.has_value());
        if (loaded) {
            CHECK(loaded->id == state.id && loaded->epoch == 3 && loaded->role == Role::Replica);
            CHECK(loaded->replicaOf == state.replicaOf && loaded->primaryId == state.primaryId);
            CHECK(loaded->replId == state.replId && loaded->replOffset == 99 && loaded->cleanShutdown);
            CHECK(loaded->group == state.group && loaded->knownPeers.size() == 2);
            CHECK(loaded->knownPeers.size() == 2 && loaded->knownPeers[1].id == state.knownPeers[1].id &&
                  loaded->knownPeers[1].bus == state.knownPeers[1].bus);
        }
        const auto map = store.loadMap();
        CHECK(map && map->version() == 2 && map->owner(5) == state.id);
        const auto migration = store.loadMigration();
        CHECK(migration && migration->id == "m1" && migration->ranges == "0-10");
        store.removeMigration();
        CHECK(!store.loadMigration());
        // A damaged file is reported, not guessed at.
        store.writeFile("node.state", "MRNODE 1\nid nonsense\n");
        bool damaged = false;
        try {
            (void)store.loadState();
        } catch (const ClusterError&) {
            damaged = true;
        }
        CHECK(damaged);
    }
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
}

// --- Promotion coordination ---------------------------------------------------------------------

const NodeId kGroup(40, '1');
const NodeId kA(40, 'a'); // candidates and primaries
const NodeId kB(40, 'b');
const NodeId kC(40, 'c');

void votersDecideOneOwnerPerEpoch()
{
    CHECK(quorumOf(1) == 1 && quorumOf(2) == 2 && quorumOf(3) == 2 && quorumOf(4) == 3 && quorumOf(5) == 3);
    CHECK(voterSetHash({kA, kB, kC}) == voterSetHash({kC, kA, kB}));
    CHECK(voterSetHash({kA, kB}) != voterSetHash({kA, kB, kC}));
    CHECK(leaseHold(1000ms) == 1500ms);

    const auto now = LeaseClock::now();
    // Two promotions from the same view, at every order of arrival at three
    // voters, for the same epoch and for different ones: never two winners.
    for (const bool sameEpoch : {true, false}) {
        for (int order = 0; order < 8; ++order) {
            std::vector<VoterState> voters(3, VoterState(1000ms, now));
            int votesA = 0;
            int votesB = 0;
            for (int v = 0; v < 3; ++v) {
                const bool aFirst = (order >> v & 1) != 0;
                for (int turn = 0; turn < 2; ++turn) {
                    const bool isA = aFirst == (turn == 0);
                    const std::uint64_t epoch = isA || sameEpoch ? 1 : 2;
                    const auto decision = voters[static_cast<std::size_t>(v)].decideVote(kGroup, epoch, isA ? kA : kB,
                                                                                         0, false, now);
                    if (decision.granted) {
                        voters[static_cast<std::size_t>(v)].recordPromise(kGroup, decision.promise);
                        (isA ? votesA : votesB) += 1;
                    } else {
                        CHECK(decision.refusal.rfind("PROMISED ", 0) == 0);
                    }
                }
            }
            CHECK(votesA + votesB == 3);  // each voter promised exactly one
            CHECK((votesA >= 2) != (votesB >= 2)); // exactly one majority
        }
    }

    VoterState voter(1000ms, now);
    // The group's first primary (epoch 0) is recorded by its first lease.
    auto lease = voter.decideLease(kGroup, 0, kA);
    CHECK(lease.granted && lease.record);
    voter.recordPromise(kGroup, lease.promise);
    voter.recordLease(kGroup, kA, 0, now);
    CHECK(!voter.decideLease(kGroup, 0, kA).record); // renewals change nothing on disk
    // While A's lease runs, B is refused - unless FORCE, which waits for it.
    auto vote = voter.decideVote(kGroup, 1, kB, 0, false, now + 100ms);
    CHECK(!vote.granted && vote.refusal.rfind("LEASED 1400 " + kA, 0) == 0);
    vote = voter.decideVote(kGroup, 1, kB, 0, true, now + 100ms);
    CHECK(vote.granted && vote.wait == 1400ms && vote.record);
    voter.recordPromise(kGroup, vote.promise);
    // From now on A's lease is not renewed here, and C (who saw epoch 0
    // last) cannot overtake B's promotion; B's retry of the same epoch can.
    lease = voter.decideLease(kGroup, 0, kA);
    CHECK(!lease.granted && lease.refusal.rfind("SUPERSEDED 1 " + kB, 0) == 0);
    vote = voter.decideVote(kGroup, 2, kC, 0, true, now + 2s);
    CHECK(!vote.granted && vote.refusal.rfind("PROMISED 1 " + kB, 0) == 0);
    vote = voter.decideVote(kGroup, 1, kB, 0, false, now + 2s);
    CHECK(vote.granted && !vote.record && vote.wait == 0ms);
    // B takes over at epoch 1; a node that knows about epoch 1 may later
    // replace B, once B's lease has run out.
    lease = voter.decideLease(kGroup, 1, kB);
    CHECK(lease.granted && !lease.record);
    voter.recordLease(kGroup, kB, 1, now + 2s);
    CHECK(!voter.decideVote(kGroup, 2, kC, 1, false, now + 3s).granted);
    vote = voter.decideVote(kGroup, 2, kC, 1, false, now + 3600ms);
    CHECK(vote.granted && vote.wait == 0ms);
    // The loser of a race refuses the winner's lease at that epoch - unless
    // the loser is this voter's own node, which then knows it lost.
    VoterState loser(1000ms, now);
    loser.recordPromise(kGroup, Promise{5, kC});
    CHECK(!loser.decideLease(kGroup, 5, kB).granted);
    CHECK(!loser.decideLease(kGroup, 5, kB, kA).granted);       // promised to another node, not to itself
    CHECK(!loser.decideLease(kGroup, 5, kB, kC, true).granted); // kC holds epoch 5 itself
    lease = loser.decideLease(kGroup, 5, kB, kC, false);
    CHECK(lease.granted && lease.record && lease.promise == (Promise{5, kB}));
    // Another group is independent.
    CHECK(voter.decideVote(NodeId(40, '2'), 1, kC, 0, false, now + 2s).granted);
    // Malformed: an epoch not above its basis.
    CHECK(voter.decideVote(kGroup, 1, kC, 1, false, now + 4s).refusal.rfind("PROTOCOL", 0) == 0);

    // A voter that restarted waits before it votes again.
    VoterState restarted(1000ms, now + 1500ms);
    vote = restarted.decideVote(kGroup, 1, kA, 0, false, now);
    CHECK(!vote.granted && vote.refusal.rfind("RESTARTED 1500 ", 0) == 0);
    CHECK(restarted.decideVote(kGroup, 1, kA, 0, false, now + 1500ms).granted);

    // Promises survive in votes.state; damage is detected.
    VoterState stored(1000ms, now);
    std::string error;
    CHECK(stored.load(voter.encodeWith(kGroup, Promise{7, kC}), error));
    CHECK(stored.promise(kGroup) == std::optional<Promise>(Promise{7, kC}));
    CHECK(!stored.decideLease(kGroup, 6, kB).granted);
    CHECK(!stored.load("MRVOTES 1\n" + kGroup + " x " + kA + "\n", error) && !error.empty());
    CHECK(!stored.load("something else\n", error));
    CHECK(stored.promise(kGroup) == std::optional<Promise>(Promise{7, kC})); // unchanged by a failed load
}

void leaseNeedsAQuorumOfRecentConfirmations()
{
    const auto t0 = LeaseClock::now();
    LeaseTracker tracker(3, 1000ms);
    tracker.reset(4);
    CHECK(!tracker.validUntil());
    tracker.confirmed(0, 4, t0);
    CHECK(!tracker.validUntil()); // 1 of 3
    tracker.confirmed(2, 4, t0 + 300ms);
    CHECK(tracker.validUntil() == std::optional(t0 + 1000ms)); // the older of the two
    tracker.confirmed(1, 4, t0 + 500ms);
    CHECK(tracker.validUntil() == std::optional(t0 + 1300ms));
    CHECK(tracker.confirmedAt(t0 + 1200ms) == 2);
    tracker.confirmed(1, 3, t0 + 900ms); // another epoch: ignored
    CHECK(tracker.validUntil() == std::optional(t0 + 1300ms));
    tracker.revoked(1);
    tracker.revoked(2);
    CHECK(!tracker.validUntil());
    tracker.confirmed(0, 4, t0 + 600ms);
    tracker.reset(5);
    CHECK(!tracker.validUntil() && tracker.epoch() == 5);
    LeaseTracker single(1, 1000ms);
    single.reset(0);
    single.confirmed(0, 0, t0);
    CHECK(single.validUntil() == std::optional(t0 + 1000ms));
}

// A confirmation that arrives late (a slow network, a stalled voter) counts
// from when it was REQUESTED, never from when it arrived: the voter may have
// confirmed it at any moment in between, so the primary must assume the
// earliest. A reply that arrives after its lease would have ended adds
// nothing.
void delayedLeaseRepliesCountFromTheirRequest()
{
    const auto t0 = LeaseClock::now();
    LeaseTracker tracker(3, 1000ms);
    tracker.reset(7);
    // Two replies to requests sent at t0, arriving 900 ms later: valid until
    // t0 + 1000 ms, not t0 + 1900 ms.
    tracker.confirmed(0, 7, t0);
    tracker.confirmed(1, 7, t0);
    CHECK(tracker.validUntil() == std::optional(t0 + 1000ms));
    CHECK(tracker.confirmedAt(t0 + 999ms) == 2);
    CHECK(tracker.confirmedAt(t0 + 1000ms) == 0);
    // A late reply to an old request does not replace a newer confirmation.
    tracker.confirmed(1, 7, t0 + 500ms);
    tracker.confirmed(1, 7, t0 + 100ms); // the older request's reply, delivered last
    CHECK(tracker.validUntil() == std::optional(t0 + 1000ms)); // still limited by voter 0
    tracker.confirmed(0, 7, t0 + 400ms);
    CHECK(tracker.validUntil() == std::optional(t0 + 1400ms));

    // The voter holds every lease it confirms 1.5 times as long as the
    // primary counts on it, from when the request ARRIVED there, so even a
    // request delayed on its way in cannot let a promotion overtake the
    // primary's own view.
    CHECK(leaseHold(1000ms) == 1500ms);
}

} // namespace

int main()
{
    return miniredis::testing::runTests({
        {"node ids are random hex and validated", nodeIdsAreRandomHexAndValidated},
        {"state transitions follow the table", stateTransitionsFollowTheTable},
        {"endpoints parse", endpointsParse},
        {"configuration is validated", configurationIsValidated},
        {"bus messages are versioned and validated", messagesAreVersionedAndValidated},
        {"node info round-trips", nodeInfoRoundTrips},
        {"handshake proofs bind every input", handshakeProofsBindEveryInput},
        {"hash slots match the reference hash", slotsMatchTheReferenceHash},
        {"slot ranges parse", slotRangesParse},
        {"shard map assigns, encodes and detects changes", shardMapAssignsEncodesAndDetectsChanges},
        {"membership detects failures by suspicion", membershipDetectsFailuresBySuspicion},
        {"membership refuses strangers", membershipRefusesStrangers},
        {"replication log orders and bounds records", replicationLogOrdersAndBoundsRecords},
        {"replication log long-poll wakes on append", replicationLogLongPollWakesOnAppend},
        {"node store keeps state atomically", nodeStoreKeepsStateAtomically},
        {"voters decide one owner per epoch", votersDecideOneOwnerPerEpoch},
        {"a lease needs a quorum of recent confirmations", leaseNeedsAQuorumOfRecentConfirmations},
        {"delayed lease replies count from their request", delayedLeaseRepliesCountFromTheirRequest},
    });
}
