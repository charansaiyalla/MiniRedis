// Multi-process cluster tests: real MiniRedisTcpServer nodes, started as
// child processes on free ports, talking over the cluster bus. Every check
// reads actual values back from the nodes; nothing is simulated.
//
//   membership       three nodes find each other through one seed, a node
//                    with the wrong secret is refused, a killed node is
//                    detected, and it rejoins with the same identity
//   replication      a primary and two replicas: binary-safe values, deletes
//                    and expiry replicated, READONLY on replicas, crash and
//                    clean restarts, manual promotion with the old primary
//                    stepping down when it comes back
//   ack policy       min_replicas refuses writes without replicas and
//                    reports (never hides) a missing acknowledgement
//   sharding         three primaries: slots assigned, keys routed through
//                    any node, CROSSSLOT, hash tags, a slot migration that
//                    keeps every value, a failed owner reported honestly,
//                    and a restarted owner serving its keys again
//   migration faults the target, then the source, is killed in the middle of
//                    copying: no key is lost or duplicated, the target's
//                    partial copy is discarded once it is reachable, and a
//                    later migration of the same slots succeeds
//   bus and map      malformed and unauthenticated cluster bus messages are
//   faults           refused without harm; two nodes with different shard
//                    maps of the same version refuse to route (CLUSTERDOWN)
//                    until the wrong map is removed

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "client/Client.hpp"
#include "cluster/ClusterNodeImpl.hpp" // BusClient: speaks to a node as another member would
#include "support/Process.hpp"
#include "support/TestHarness.hpp"

namespace {

using namespace std::chrono_literals;
using miniredis::client::Client;
using miniredis::client::Reply;
using miniredis::testing::ChildProcess;
namespace fs = std::filesystem;

const std::string kSecret = "cluster-test-secret-0123";

// All files of one run, kept apart from any other run of these tests (two
// runs at once used to share directories and refuse each other's nodes).
fs::path scratchRoot()
{
    static const fs::path root = fs::temp_directory_path() / ("miniredis_cluster_" +
                                                              std::to_string(miniredis::testing::currentProcessId()));
    return root;
}

fs::path scratch(const std::string& name)
{
    return scratchRoot() / name;
}

struct Node {
    Node(std::string nodeName, fs::path directory) : name(std::move(nodeName)), data(std::move(directory)) {}

    std::string name;
    fs::path data;
    std::unique_ptr<ChildProcess> process;
    std::uint16_t resp = 0;
    std::uint16_t bus = 0;
    std::string id;
    int runs = 0;

    [[nodiscard]] std::string busAddress() const { return "127.0.0.1:" + std::to_string(bus); }
};

// Starts (or restarts, keeping its data) a node. `bus` 0 picks a free port.
bool start(Node& node, ChildProcess::Environment extra, std::uint16_t bus = 0, bool expectRefusal = false)
{
    if (node.runs == 0) {
        std::error_code ignored;
        fs::remove_all(node.data, ignored);
        fs::create_directories(node.data);
    }
    const std::string log = (node.data.parent_path() / (node.name + "-" + std::to_string(++node.runs) + ".log")).string();
    ChildProcess::Environment environment{
        {"MINIREDIS_CLUSTER", "on"},
        {"MINIREDIS_CLUSTER_SECRET", kSecret},
        {"MINIREDIS_CLUSTER_PORT", std::to_string(bus)},
        {"MINIREDIS_RESP_PORT", "0"},
        {"MINIREDIS_TCP_PORT", "0"},
        {"MINIREDIS_PERSISTENCE", "on"},
        {"MINIREDIS_AOF_FSYNC", "always"},
        {"MINIREDIS_DATA_DIR", node.data.string()},
        {"MINIREDIS_CLUSTER_HEARTBEAT", "100"},
        {"MINIREDIS_CLUSTER_FAILURE_TIMEOUT", "800"},
        {"MINIREDIS_CLUSTER_CONNECT_TIMEOUT", "500"},
        {"MINIREDIS_CLUSTER_REQUEST_TIMEOUT", "3000"},
        {"MINIREDIS_REPLICA_MAX_LAG", "2000"},
    };
    for (auto& entry : extra) {
        auto same = std::find_if(environment.begin(), environment.end(),
                                 [&](const auto& existing) { return existing.first == entry.first; });
        if (same != environment.end()) {
            same->second = std::move(entry.second);
        } else {
            environment.push_back(std::move(entry));
        }
    }
    node.process = std::make_unique<ChildProcess>(MINIREDIS_TCP_SERVER_EXE, std::vector<std::string>{}, environment, log);
    // Until it is ready, or has exited (a refused start), or 15 s passed.
    std::string started;
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    while (started.empty() && std::chrono::steady_clock::now() < deadline) {
        const bool exited = !node.process->running();
        started = miniredis::testing::waitForOutput(log, "Press Ctrl+C to stop.", 0ms);
        if (exited && started.empty()) {
            break;
        }
        if (started.empty()) {
            std::this_thread::sleep_for(20ms);
        }
    }
    if (started.empty()) {
        if (!expectRefusal) {
            std::cerr << "    node " << node.name << " did not start:\n" << miniredis::testing::readFile(log) << '\n';
        }
        return false;
    }
    node.resp = static_cast<std::uint16_t>(miniredis::testing::portAfter(started, "RESP on "));
    node.bus = static_cast<std::uint16_t>(miniredis::testing::portAfter(started, ", bus "));
    const std::size_t at = started.find("': node ");
    node.id = at == std::string::npos ? std::string() : started.substr(at + 8, 40);
    if (node.resp == 0 || node.bus == 0 || node.id.size() != 40) {
        std::cerr << "    node " << node.name << ": start-up output not understood:\n" << started << '\n';
        return false;
    }
    return true;
}

std::map<std::uint16_t, std::unique_ptr<Client>>& connections(); // kept connections, see run()

void kill(Node& node)
{
    connections().erase(node.resp);
    if (node.process) {
        node.process->kill();
        (void)node.process->wait(10s);
        node.process.reset();
    }
}

// Graceful stop (Ctrl+Break); false where the signal cannot be delivered.
bool stopCleanly(Node& node)
{
    connections().erase(node.resp);
    if (!node.process || !node.process->interrupt()) {
        return false;
    }
    const bool ok = node.process->wait(15s) == std::optional<int>(0);
    node.process.reset();
    return ok;
}

// One kept connection per node: opening one per command (thousands per
// test) exhausts the ephemeral ports on Windows through TIME_WAIT.
std::map<std::uint16_t, std::unique_ptr<Client>>& connections()
{
    static std::map<std::uint16_t, std::unique_ptr<Client>> cache;
    return cache;
}

Reply run(const Node& node, const std::vector<std::string>& command)
{
    for (int attempt = 0;; ++attempt) {
        auto& client = connections()[node.resp];
        const bool kept = client != nullptr;
        try {
            if (!client) {
                client = std::make_unique<Client>("127.0.0.1", node.resp);
            }
            return client->execute(command);
        } catch (const std::exception& error) {
            client.reset();
            // A kept connection may belong to a node that was stopped
            // since: one new connection decides.
            if (!kept || attempt > 0) {
                return Reply::error(std::string("CLIENT ") + error.what());
            }
        }
    }
}

std::string text(const Node& node, const std::vector<std::string>& command)
{
    return run(node, command).text;
}

bool waitUntil(const std::function<bool()>& condition, std::chrono::milliseconds timeout = 15s)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (condition()) {
            return true;
        }
        std::this_thread::sleep_for(50ms);
    }
    return condition();
}

bool contains(const std::string& haystack, const std::string& needle)
{
    return haystack.find(needle) != std::string::npos;
}

std::string binaryValue(int i)
{
    std::string value = "v" + std::to_string(i);
    value += std::string("\0\r\n\xff", 4);
    value += std::string(static_cast<std::size_t>(i % 50), 'x');
    return value;
}

std::int64_t number(const Node& node, const std::vector<std::string>& command)
{
    const Reply reply = run(node, command);
    return reply.type == Reply::Type::Integer ? reply.integer : -1;
}

// --- Membership --------------------------------------------------------------------------

void membershipAuthenticationAndFailureDetection()
{
    Node a{"m-a", scratch("m/a")};
    Node b{"m-b", scratch("m/b")};
    Node c{"m-c", scratch("m/c")};
    CHECK(start(a, {}));
    CHECK(start(b, {{"MINIREDIS_CLUSTER_PEERS", a.busAddress()}}));
    CHECK(start(c, {{"MINIREDIS_CLUSTER_PEERS", a.busAddress()}}));
    // B and C know only A, and discover each other through it.
    for (const Node* node : {&a, &b, &c}) {
        CHECK(waitUntil([&] {
            const std::string info = text(*node, {"CLUSTER", "INFO"});
            return contains(info, "cluster_known_nodes:3") && contains(info, "cluster_healthy_nodes:3");
        }));
    }
    CHECK(contains(text(b, {"CLUSTER", "NODES"}), c.id));

    // A node with another secret never gets in.
    Node intruder{"m-x", scratch("m/x")};
    // Replaces the common secret.
    CHECK(start(intruder, {{"MINIREDIS_CLUSTER_PEERS", a.busAddress()},
                           {"MINIREDIS_CLUSTER_SECRET", "a-completely-different-secret"}}));
    std::this_thread::sleep_for(1500ms);
    CHECK(!contains(text(a, {"CLUSTER", "NODES"}), intruder.id));
    CHECK(contains(text(intruder, {"CLUSTER", "INFO"}), "cluster_known_nodes:1"));
    kill(intruder);

    // A killed node is suspected, then unreachable; it is not removed.
    kill(c);
    CHECK(waitUntil([&] { return contains(text(a, {"CLUSTER", "INFO"}), "cluster_unreachable_nodes:1"); }, 10s));
    CHECK(contains(text(a, {"CLUSTER", "HEALTH"}), "unreachable"));
    // It comes back (another port) with the identity it keeps on disk.
    const std::string oldId = c.id;
    CHECK(start(c, {{"MINIREDIS_CLUSTER_PEERS", a.busAddress()}}));
    CHECK(c.id == oldId);
    CHECK(waitUntil([&] {
        const std::string nodes = text(a, {"CLUSTER", "NODES"});
        return contains(nodes, oldId + " " + c.busAddress()) && contains(text(a, {"CLUSTER", "INFO"}),
                                                                         "cluster_unreachable_nodes:0");
    }));
    // A clean departure is announced (where the signal can be delivered).
    if (stopCleanly(b)) {
        CHECK(waitUntil([&] {
            const std::string nodes = text(a, {"CLUSTER", "NODES"});
            return contains(nodes, b.id) && contains(nodes.substr(nodes.find(b.id)), "stopped");
        }));
    }
    kill(a);
    kill(b);
    kill(c);
}

// --- Replication and failover ------------------------------------------------------------------

std::string replication(const Node& node)
{
    return text(node, {"CLUSTER", "REPLICATION"});
}

std::string field(const std::string& info, const std::string& name)
{
    const std::size_t at = info.find(name + ":");
    if (at == std::string::npos) {
        return "";
    }
    const std::size_t end = info.find('\n', at);
    return info.substr(at + name.size() + 1, end == std::string::npos ? std::string::npos : end - at - name.size() - 1);
}

bool caughtUp(const Node& replica, const Node& primary)
{
    const std::string mine = replication(replica);
    return field(mine, "synced") == "1" && field(mine, "link") == "streaming" &&
           field(mine, "repl_offset") == field(replication(primary), "repl_offset");
}

void replicationFailoverAndRestarts()
{
    Node p{"r-p", scratch("r/p")};
    Node r1{"r-1", scratch("r/1")};
    Node r2{"r-2", scratch("r/2")};
    CHECK(start(p, {}));
    // Data written before the replicas exist arrives by full synchronisation.
    for (int i = 0; i < 100; ++i) {
        CHECK(run(p, {"SET", "early" + std::to_string(i), binaryValue(i)}).text == "OK");
    }
    const ChildProcess::Environment replica{{"MINIREDIS_CLUSTER_ROLE", "replica"},
                                            {"MINIREDIS_REPLICA_OF", p.busAddress()},
                                            {"MINIREDIS_CLUSTER_PEERS", p.busAddress()}};
    CHECK(start(r1, replica));
    CHECK(start(r2, replica));
    // Then incremental changes: sets, overwrites, deletes, expiry, counters.
    for (int i = 0; i < 200; ++i) {
        CHECK(run(p, {"SET", "key" + std::to_string(i), binaryValue(i)}).text == "OK");
    }
    for (int i = 0; i < 20; ++i) {
        CHECK(number(p, {"DELETE", "key" + std::to_string(i)}) == 1);
    }
    CHECK(run(p, {"SET", "temp", "t", "EX", "1000"}).text == "OK");
    CHECK(number(p, {"EXPIRE", "key50", "500"}) == 1);
    for (int i = 0; i < 7; ++i) {
        (void)run(p, {"INCR", "counter"});
    }
    for (const Node* r : {&r1, &r2}) {
        CHECK(waitUntil([&] { return caughtUp(*r, p); }));
        bool allEqual = true;
        for (int i = 0; i < 100; ++i) {
            allEqual = allEqual && text(*r, {"GET", "early" + std::to_string(i)}) == binaryValue(i);
        }
        for (int i = 20; i < 200; ++i) {
            allEqual = allEqual && text(*r, {"GET", "key" + std::to_string(i)}) == binaryValue(i);
        }
        CHECK(allEqual);
        CHECK(run(*r, {"GET", "key5"}).type == Reply::Type::Null);
        CHECK(text(*r, {"GET", "counter"}) == "7");
        const auto ttl = number(*r, {"TTL", "key50"});
        CHECK(ttl > 400 && ttl <= 500);
        CHECK(number(*r, {"DBSIZE"}) == number(p, {"DBSIZE"}));
        // Clients cannot write to a replica.
        CHECK(contains(text(*r, {"SET", "x", "1"}), "READONLY"));
    }
    CHECK(contains(replication(p), "connected_replicas:2"));

    // A clean restart resumes from its position (partial resynchronisation).
    if (stopCleanly(r2)) {
        CHECK(run(p, {"SET", "while-r2-stopped", "1"}).text == "OK");
        CHECK(start(r2, replica));
        CHECK(waitUntil([&] { return caughtUp(r2, p); }));
        CHECK(text(r2, {"GET", "while-r2-stopped"}) == "1");
        CHECK(contains(miniredis::testing::readFile(
                           (r2.data.parent_path() / (r2.name + "-" + std::to_string(r2.runs) + ".log")).string()),
                       "partial resynchronisation"));
    } else {
        std::cout << "    note: Ctrl+Break could not be delivered; clean replica restart not tested here\n";
    }
    // A crash loses the position: the replica synchronises from scratch.
    kill(r2);
    CHECK(run(p, {"SET", "while-r2-down", "yes"}).text == "OK");
    CHECK(start(r2, replica));
    CHECK(waitUntil([&] { return caughtUp(r2, p); }));
    CHECK(text(r2, {"GET", "while-r2-down"}) == "yes");
    CHECK(text(r2, {"GET", "key199"}) == binaryValue(199));

    // Without voters, a promotion is not coordinated: it needs an explicit
    // UNCOORDINATED, and is still refused while the primary is reachable.
    CHECK(contains(text(r1, {"CLUSTER", "PROMOTE"}), "has no voters"));
    CHECK(contains(text(r1, {"CLUSTER", "PROMOTE", "UNCOORDINATED"}), "still reachable"));
    // The primary fails; an administrator promotes r1.
    CHECK(run(p, {"SET", "last-before-failure", "1"}).text == "OK");
    CHECK(waitUntil([&] { return caughtUp(r1, p) && caughtUp(r2, p); }));
    const std::uint16_t oldBus = p.bus;
    kill(p);
    CHECK(waitUntil([&] { return contains(text(r1, {"CLUSTER", "NODES"}), "unreachable"); }, 10s));
    const Reply promoted = run(r1, {"CLUSTER", "PROMOTE", "UNCOORDINATED"});
    CHECK(promoted.type == Reply::Type::BulkString && contains(promoted.text, "Promoted to primary at epoch 1"));
    CHECK(contains(promoted.text, "Uncoordinated (no voters)"));
    CHECK(contains(replication(r1), "role:primary"));
    CHECK(run(r1, {"SET", "after-failover", "new"}).text == "OK");
    // The other replica follows the new primary of its group.
    CHECK(waitUntil([&] {
        const std::string info = replication(r2);
        return field(info, "primary_id") == r1.id && caughtUp(r2, r1);
    }));
    CHECK(text(r2, {"GET", "after-failover"}) == "new");
    CHECK(text(r2, {"GET", "last-before-failure"}) == "1");

    // The old primary comes back on its old address: it learns it was
    // replaced, refuses writes, and resynchronises from the new primary.
    CHECK(start(p, {{"MINIREDIS_CLUSTER_PEERS", r1.busAddress()}}, oldBus));
    const bool steppedDown = waitUntil([&] { return contains(replication(p), "role:replica") && caughtUp(p, r1); });
    if (!steppedDown) {
        std::cerr << "    old primary:\n" << replication(p) << "\n" << text(p, {"CLUSTER", "NODES"})
                  << "\n    new primary:\n" << replication(r1) << "\n" << text(r1, {"CLUSTER", "NODES"})
                  << "\n    old primary's log:\n"
                  << miniredis::testing::readFile(
                         (p.data.parent_path() / (p.name + "-" + std::to_string(p.runs) + ".log")).string())
                  << '\n';
    }
    CHECK(steppedDown);
    CHECK(text(p, {"GET", "after-failover"}) == "new");
    CHECK(contains(text(p, {"SET", "stale-write", "x"}), "READONLY"));
    CHECK(run(r1, {"GET", "stale-write"}).type == Reply::Type::Null);
    kill(r2);
    kill(r1);
    kill(p);
}

// The line of CLUSTER NODES on `observer` that describes node `id`.
std::string nodeLine(const Node& observer, const std::string& id)
{
    const std::string all = text(observer, {"CLUSTER", "NODES"});
    const std::size_t at = all.find(id + " ");
    return at == std::string::npos ? std::string() : all.substr(at, all.find('\n', at) - at);
}

// --- Coordinated promotion (voters and write leases) ----------------------------------------

// A fixed node id, so the list of voters can be written before nodes start.
std::string fixedId(char digit)
{
    return std::string(40, digit);
}

// Settings of a node of a coordinated cluster.
ChildProcess::Environment voting(const std::string& id, const std::string& voters, const std::string& lease = "1000")
{
    return {{"MINIREDIS_NODE_ID", id}, {"MINIREDIS_CLUSTER_VOTERS", voters}, {"MINIREDIS_CLUSTER_LEASE", lease}};
}

ChildProcess::Environment with(ChildProcess::Environment base, const ChildProcess::Environment& more)
{
    base.insert(base.end(), more.begin(), more.end());
    return base;
}

ChildProcess::Environment replicaOf(const Node& primary)
{
    return {{"MINIREDIS_CLUSTER_ROLE", "replica"},
            {"MINIREDIS_REPLICA_OF", primary.busAddress()},
            {"MINIREDIS_CLUSTER_PEERS", primary.busAddress()}};
}

std::string logOf(const Node& node)
{
    return miniredis::testing::readFile(
        (node.data.parent_path() / (node.name + "-" + std::to_string(node.runs) + ".log")).string());
}

// CLUSTER PROMOTE, asked again while the voters only say "not yet": a voter
// that restarted moments ago, or the lease of a primary that just died, which
// a voter keeps for 1.5 leases. Any other answer is returned.
Reply promoteWhenVotersAllow(const Node& node, const std::vector<std::string>& options = {})
{
    std::vector<std::string> command{"CLUSTER", "PROMOTE"};
    command.insert(command.end(), options.begin(), options.end());
    Reply reply;
    (void)waitUntil([&] {
        reply = run(node, command);
        return !(reply.type == Reply::Type::Error &&
                 (contains(reply.text, "votes again in") || contains(reply.text, "holds a write lease")));
    });
    return reply;
}

// A connection of its own, for a thread (the kept connections are not
// shared between threads).
Reply runAlone(std::uint16_t port, const std::vector<std::string>& command)
{
    try {
        Client client("127.0.0.1", port);
        return client.execute(command);
    } catch (const std::exception& error) {
        return Reply::error(std::string("CLIENT ") + error.what());
    }
}

// Two replicas are promoted at the same moment, again and again (with FORCE,
// while the primary is alive): every time at most one wins, and at no
// moment do two nodes hold a write lease.
void concurrentPromotionsElectAtMostOnePrimary()
{
    const std::string voters = fixedId('1') + "," + fixedId('2') + "," + fixedId('3');
    Node p{"c-p", scratch("c/p")};
    Node r1{"c-1", scratch("c/1")};
    Node r2{"c-2", scratch("c/2")};
    CHECK(start(p, voting(fixedId('1'), voters)));
    CHECK(start(r1, with(voting(fixedId('2'), voters), replicaOf(p))));
    CHECK(start(r2, with(voting(fixedId('3'), voters), replicaOf(p))));
    // The primary writes once a majority of voters confirmed its lease.
    CHECK(waitUntil([&] { return run(p, {"SET", "before", "1"}).text == "OK"; }));
    CHECK(contains(replication(p), "write_lease:valid"));
    std::this_thread::sleep_for(1600ms); // the replicas' voters were just started
    std::vector<Node*> nodes{&p, &r1, &r2};
    Node* primary = &p;
    constexpr int kRounds = 6;
    int decided = 0;
    for (int round = 1; round <= kRounds; ++round) {
        std::vector<Node*> candidates;
        for (Node* node : nodes) {
            if (node != primary) {
                candidates.push_back(node);
            }
        }
        CHECK(waitUntil([&] { return caughtUp(*candidates[0], *primary) && caughtUp(*candidates[1], *primary); }));
        std::atomic<bool> go{false};
        std::atomic<bool> done{false};
        std::atomic<int> samples{0};
        std::atomic<int> overlaps{0};
        Reply replies[2];
        std::vector<std::thread> racers;
        for (std::size_t i = 0; i < 2; ++i) {
            racers.emplace_back([&, i] {
                std::unique_ptr<Client> client;
                try {
                    client = std::make_unique<Client>("127.0.0.1", candidates[i]->resp);
                } catch (const std::exception& error) {
                    replies[i] = Reply::error(std::string("CLIENT ") + error.what());
                    return;
                }
                while (!go.load()) {
                    std::this_thread::yield();
                }
                try {
                    replies[i] = client->execute({"CLUSTER", "PROMOTE", "FORCE"});
                } catch (const std::exception& error) {
                    replies[i] = Reply::error(std::string("CLIENT ") + error.what());
                }
            });
        }
        // Meanwhile: how many nodes believe they may write, sampled often.
        std::thread sampler([&] {
            std::vector<std::unique_ptr<Client>> clients(nodes.size());
            while (!done.load()) {
                int valid = 0;
                for (std::size_t j = 0; j < nodes.size(); ++j) {
                    try {
                        if (!clients[j]) {
                            clients[j] = std::make_unique<Client>("127.0.0.1", nodes[j]->resp);
                        }
                        valid += contains(clients[j]->execute({"CLUSTER", "REPLICATION"}).text, "write_lease:valid")
                                     ? 1
                                     : 0;
                    } catch (const std::exception&) {
                        clients[j].reset();
                    }
                }
                ++samples;
                if (valid > 1) {
                    ++overlaps;
                }
                std::this_thread::sleep_for(5ms);
            }
        });
        go = true;
        for (auto& racer : racers) {
            racer.join();
        }
        std::this_thread::sleep_for(500ms);
        done = true;
        sampler.join();
        CHECK(samples.load() > 10);
        CHECK(overlaps.load() == 0);
        int winners = 0;
        Node* winner = nullptr;
        for (std::size_t i = 0; i < 2; ++i) {
            if (replies[i].type == Reply::Type::BulkString && contains(replies[i].text, "Promoted to primary")) {
                ++winners;
                winner = candidates[i];
            } else {
                CHECK(replies[i].type == Reply::Type::Error);
            }
        }
        CHECK(winners <= 1); // the safety property
        if (winners != 1) {
            std::cerr << "    round " << round << ": " << winners << " winners\n      " << candidates[0]->name
                      << ": " << replies[0].text << "\n      " << candidates[1]->name << ": " << replies[1].text
                      << '\n';
            continue;
        }
        ++decided;
        // The old primary and the loser follow the winner; only it writes.
        const bool settled = waitUntil([&] {
            for (const Node* node : nodes) {
                if (node != winner && !(contains(replication(*node), "role:replica") &&
                                        field(replication(*node), "primary_id") == winner->id &&
                                        caughtUp(*node, *winner))) {
                    return false;
                }
            }
            return true;
        });
        CHECK(settled);
        CHECK(run(*winner, {"SET", "round" + std::to_string(round), "x"}).text == "OK");
        CHECK(contains(text(*primary, {"SET", "stale" + std::to_string(round), "x"}), "READONLY"));
        primary = winner;
    }
    CHECK(decided == kRounds); // each race had a winner (liveness, not safety)
    for (const Node* node : nodes) {
        CHECK(waitUntil([&] { return node == primary || caughtUp(*node, *primary); }));
        for (int round = 1; round <= kRounds; ++round) {
            const std::string key = std::to_string(round);
            CHECK(round > decided || text(*node, {"GET", "round" + key}) == "x");
            CHECK(run(*node, {"GET", "stale" + key}).type == Reply::Type::Null);
        }
        CHECK(text(*node, {"GET", "before"}) == "1");
    }
    kill(r2);
    kill(r1);
    kill(p);
}

// A primary that freezes (a stalled VM) is replaced while frozen. When it
// wakes up, its lease has run out: the write it was sent meanwhile and the
// next one are refused, never acknowledged, and it steps down.
void stalePrimaryStopsWritingAndStepsDown()
{
    const std::string voters = fixedId('4') + "," + fixedId('5') + "," + fixedId('6');
    Node p{"s-p", scratch("s/p")};
    Node r1{"s-1", scratch("s/1")};
    Node r2{"s-2", scratch("s/2")};
    CHECK(start(p, voting(fixedId('4'), voters)));
    CHECK(start(r1, with(voting(fixedId('5'), voters), replicaOf(p))));
    CHECK(start(r2, with(voting(fixedId('6'), voters), replicaOf(p))));
    CHECK(waitUntil([&] { return run(p, {"SET", "key0", "v"}).text == "OK"; }));
    for (int i = 1; i < 50; ++i) {
        CHECK(run(p, {"SET", "key" + std::to_string(i), "v"}).text == "OK");
    }
    CHECK(waitUntil([&] { return caughtUp(r1, p) && caughtUp(r2, p); }));
    std::this_thread::sleep_for(1600ms); // the replicas' voters were just started
    // Without FORCE nothing happens while the primary is alive.
    const std::string refused = text(r1, {"CLUSTER", "PROMOTE"});
    CHECK(contains(refused, "still reachable"));
    CHECK(contains(replication(p), "write_lease:valid"));

    if (!p.process->suspend()) {
        std::cout << "    note: the process could not be suspended; stale primary not tested here\n";
        kill(r2);
        kill(r1);
        kill(p);
        return;
    }
    // A client writes to the frozen primary: the request waits in its socket.
    Reply inflight;
    std::thread writer([&] { inflight = runAlone(p.resp, {"SET", "inflight", "x"}); });
    // FORCE: the voters still see the primary's lease and make the promotion
    // wait until it has run out.
    const auto before = std::chrono::steady_clock::now();
    const Reply promoted = run(r1, {"CLUSTER", "PROMOTE", "FORCE"});
    const auto waited = std::chrono::steady_clock::now() - before;
    CHECK(promoted.type == Reply::Type::BulkString && contains(promoted.text, "Promoted to primary at epoch 1"));
    CHECK(contains(promoted.text, "Elected by 2 of 3 voters"));
    CHECK(waited >= 200ms); // it waited for the frozen primary's lease
    CHECK(contains(logOf(r1), "for the old primary's write lease to run out"));
    CHECK(run(r1, {"SET", "after", "new"}).text == "OK");

    CHECK(p.process->resume());
    writer.join();
    CHECK(inflight.type == Reply::Type::Error && contains(inflight.text, "CLUSTERDOWN"));
    const Reply stale = run(p, {"SET", "stale", "x"});
    CHECK(stale.type == Reply::Type::Error);
    CHECK(contains(stale.text, "CLUSTERDOWN") || contains(stale.text, "READONLY"));
    const bool steppedDown = waitUntil([&] { return contains(replication(p), "role:replica") && caughtUp(p, r1); });
    if (!steppedDown) {
        std::cerr << "    old primary:\n" << replication(p) << "\n    its log:\n" << logOf(p) << '\n';
    }
    CHECK(steppedDown);
    CHECK(waitUntil([&] { return field(replication(r2), "primary_id") == r1.id && caughtUp(r2, r1); }));
    for (const Node* node : {&p, &r1, &r2}) {
        CHECK(text(*node, {"GET", "after"}) == "new");
        CHECK(text(*node, {"GET", "key49"}) == "v");
        CHECK(run(*node, {"GET", "inflight"}).type == Reply::Type::Null);
        CHECK(run(*node, {"GET", "stale"}).type == Reply::Type::Null);
    }
    kill(r2);
    kill(r1);
    kill(p);
}

// The primary's write lease against a minority partition, a voter restart,
// and a voter whose votes.state was lost or damaged.
void votersPartitionsRestartsAndLostState()
{
    const std::string voters = fixedId('7') + "," + fixedId('8') + "," + fixedId('9');
    Node p{"v-p", scratch("v/p")};
    Node r1{"v-1", scratch("v/1")};
    Node r2{"v-2", scratch("v/2")};
    CHECK(start(p, voting(fixedId('7'), voters)));
    CHECK(start(r1, with(voting(fixedId('8'), voters), replicaOf(p))));
    CHECK(start(r2, with(voting(fixedId('9'), voters), replicaOf(p))));
    CHECK(waitUntil([&] { return run(p, {"SET", "before", "v"}).text == "OK"; }));
    CHECK(waitUntil([&] { return field(replication(p), "lease_confirmed_by") == "3"; }));

    // 1. Minority partition: both other voters stop answering (suspended).
    // The primary keeps only its own confirmation: its lease runs out within
    // one lease period and every write is refused; nothing is acknowledged.
    if (r1.process->suspend() && r2.process->suspend()) {
        CHECK(waitUntil([&] { return field(replication(p), "write_lease") != "valid"; }, 5s));
        int acknowledged = 0;
        for (int i = 0; i < 20; ++i) {
            const Reply reply = run(p, {"SET", "partitioned" + std::to_string(i), "x"});
            acknowledged += reply.type == Reply::Type::Error ? 0 : 1;
            CHECK(reply.type == Reply::Type::Error && contains(reply.text, "CLUSTERDOWN"));
        }
        CHECK(acknowledged == 0);
        CHECK(run(p, {"GET", "before"}).text == "v"); // reads go on (they are not leased)
        // The partition heals: the voters confirm the same epoch again.
        CHECK(r1.process->resume() && r2.process->resume());
        CHECK(waitUntil([&] { return run(p, {"SET", "healed", "v"}).text == "OK"; }, 10s));
        CHECK(contains(replication(p), "role:primary"));
        for (int i = 0; i < 20; ++i) {
            CHECK(run(p, {"GET", "partitioned" + std::to_string(i)}).type == Reply::Type::Null);
        }
    } else {
        std::cout << "    note: the processes could not be suspended; minority partition not tested here\n";
        (void)r1.process->resume();
    }

    // 2. A voter restarts: the primary keeps its lease with the other two
    // (a majority) throughout, and the restarted voter confirms it again.
    kill(r2);
    CHECK(run(p, {"SET", "during-restart", "v"}).text == "OK");
    CHECK(start(r2, with(voting(fixedId('9'), voters), replicaOf(p))));
    CHECK(waitUntil([&] { return field(replication(p), "lease_confirmed_by") == "3"; }, 10s));
    CHECK(run(p, {"SET", "after-restart", "v"}).text == "OK");

    // 3. The voter's votes.state disappears (a lost file, a directory
    // restored without it): it refuses to start rather than forget promises.
    const fs::path votes = r2.data / "cluster" / "votes.state";
    if (!stopCleanly(r2)) {
        kill(r2);
    }
    const std::string saved = miniredis::testing::readFile(votes.string());
    CHECK(saved.rfind("MRVOTES 1", 0) == 0);
    fs::remove(votes);
    CHECK(!start(r2, with(voting(fixedId('9'), voters), replicaOf(p)), 0, true));
    CHECK(contains(logOf(r2), "votes.state is missing"));
    kill(r2);
    // 4. A damaged votes.state is refused as well.
    {
        std::ofstream damaged(votes, std::ios::binary);
        damaged << "garbage\n";
    }
    CHECK(!start(r2, with(voting(fixedId('9'), voters), replicaOf(p)), 0, true));
    CHECK(contains(logOf(r2), "votes.state does not start with MRVOTES 1"));
    kill(r2);
    // The primary still writes with two of three voters meanwhile.
    CHECK(run(p, {"SET", "voter-down", "v"}).text == "OK");
    // 5. Restored from the backup, the voter starts and votes again.
    {
        std::ofstream restored(votes, std::ios::binary);
        restored << saved;
    }
    CHECK(start(r2, with(voting(fixedId('9'), voters), replicaOf(p))));
    CHECK(waitUntil([&] { return field(replication(p), "lease_confirmed_by") == "3"; }, 10s));
    CHECK(waitUntil([&] { return caughtUp(r2, p); }));
    CHECK(text(r2, {"GET", "voter-down"}) == "v");
    kill(r2);
    kill(r1);
    kill(p);
}

// The candidate crashes after the voters elected it and before it took over.
// The old primary loses its lease (the voters promised the new epoch), so no
// node accepts writes; CLUSTER PROMOTE on the old primary reclaims the lease,
// and the crashed node comes back as a replica.
// One authenticated cluster bus message from a made-up member (the test knows
// the secret): its reply text, or the transport error.
std::string busAs(const Node& node, miniredis::cluster::MessageType type, std::vector<std::string> fields)
{
    namespace mc = miniredis::cluster;
    try {
        mc::BusClient client(mc::Endpoint{"127.0.0.1", node.bus}, mc::BusCredentials{fixedId('e'), "miniredis", kSecret});
        return client.call(type, std::move(fields)).text;
    } catch (const std::exception& error) {
        return std::string("bus error: ") + error.what();
    }
}

void interruptedPromotionIsRecovered()
{
    const std::string voters = fixedId('7') + "," + fixedId('8') + "," + fixedId('9');
    const std::string lease = "2000"; // FORCE then waits long enough to crash the candidate
    Node p{"i-p", scratch("i/p")};
    Node r1{"i-1", scratch("i/1")};
    Node r2{"i-2", scratch("i/2")};
    CHECK(start(p, voting(fixedId('7'), voters, lease)));
    CHECK(start(r1, with(voting(fixedId('8'), voters, lease), replicaOf(p))));
    CHECK(start(r2, with(voting(fixedId('9'), voters, lease), replicaOf(p))));
    CHECK(waitUntil([&] { return run(p, {"SET", "key0", "v"}).text == "OK"; }));
    for (int i = 1; i < 30; ++i) {
        CHECK(run(p, {"SET", "key" + std::to_string(i), "v"}).text == "OK");
    }
    CHECK(waitUntil([&] { return caughtUp(r1, p) && caughtUp(r2, p); }));
    std::this_thread::sleep_for(3100ms); // the replicas' voters were just started

    Reply attempt;
    std::thread promoter([&] { attempt = runAlone(r1.resp, {"CLUSTER", "PROMOTE", "FORCE"}); });
    const bool elected = waitUntil([&] { return contains(logOf(r1), "Elected at epoch 1"); }, 10s);
    CHECK(elected);
    kill(r1); // elected, waiting for the old lease to end: never took over
    promoter.join();
    CHECK(!contains(attempt.text, "Promoted"));

    // The voters promised epoch 1 to r1: nobody may write now.
    CHECK(waitUntil([&] { return contains(replication(p), "write_lease:superseded"); }, 10s));
    CHECK(contains(replication(p), "role:primary"));
    CHECK(contains(text(p, {"SET", "during", "x"}), "CLUSTERDOWN"));
    CHECK(contains(text(r2, {"SET", "during", "x"}), "READONLY"));
    // Nor may it change slot ownership or take in migrated keys: those are
    // writes too.
    CHECK(contains(text(p, {"CLUSTER", "SETUP"}), "holds its write lease"));
    CHECK(contains(busAs(p, miniredis::cluster::MessageType::MigratePrepare, {"m-stale", "0-9", fixedId('e')}),
                   "holds its write lease"));
    // The first attempt names the unfinished promotion; asked again, the
    // old primary supersedes it and keeps its data and replicas.
    const std::string first = text(p, {"CLUSTER", "PROMOTE"});
    CHECK(contains(first, "promised to node " + r1.id.substr(0, 8)));
    const Reply reclaimed = run(p, {"CLUSTER", "PROMOTE"});
    CHECK(contains(reclaimed.text, "Reclaimed the write lease at epoch 2"));
    CHECK(run(p, {"SET", "after", "y"}).text == "OK");
    CHECK(text(p, {"GET", "key29"}) == "v");
    CHECK(run(p, {"GET", "during"}).type == Reply::Type::Null);
    // The crashed candidate restarts as what it still is: a replica of p.
    CHECK(start(r1, with(voting(fixedId('8'), voters, lease), replicaOf(p))));
    CHECK(waitUntil([&] { return caughtUp(r1, p) && caughtUp(r2, p); }));
    CHECK(contains(replication(r1), "role:replica"));
    CHECK(text(r1, {"GET", "after"}) == "y");
    CHECK(text(r2, {"GET", "after"}) == "y");
    kill(r2);
    kill(r1);
    kill(p);
}

// A primary that was replaced while it was down comes back believing it is
// still the primary, at its old epoch. Two deterministic cases:
//
// 1. The lease alone. Its successor is frozen meanwhile, and the third voter
//    is a primary of ANOTHER group, which knows nothing of this group's
//    epochs: the old primary reaches a majority of nodes, its restart fence
//    lifts, and only the write lease stands between it and stale writes. It
//    must not acknowledge a single one (the voters promised a newer epoch,
//    so it never gathers a quorum of lease confirmations), and it steps down
//    once its successor is back.
// 2. The fence. A replica that already follows the successor is reachable:
//    it reports this group at a newer epoch, so the restart fence stays
//    even though a majority of nodes is reachable.
void restartedOldPrimaryNeverWrites()
{
    const std::string voters = fixedId('4') + "," + fixedId('5') + "," + fixedId('6');
    Node p{"o-p", scratch("o/p")};
    Node r1{"o-1", scratch("o/1")};
    Node v{"o-v", scratch("o/v")};
    Node r2{"o-2", scratch("o/2")};
    CHECK(start(p, voting(fixedId('4'), voters)));
    CHECK(start(r1, with(voting(fixedId('5'), voters), replicaOf(p))));
    CHECK(start(v, with(voting(fixedId('6'), voters), {{"MINIREDIS_CLUSTER_PEERS", p.busAddress()}})));
    CHECK(waitUntil([&] { return run(p, {"SET", "before", "1"}).text == "OK"; }));
    CHECK(waitUntil([&] { return caughtUp(r1, p); }));
    CHECK(waitUntil([&] { return contains(text(p, {"CLUSTER", "INFO"}), "cluster_healthy_nodes:3"); }));
    const std::uint16_t oldBus = p.bus;
    kill(p);
    const Reply promoted = promoteWhenVotersAllow(r1, {"FORCE"});
    CHECK(contains(promoted.text, "Promoted to primary at epoch 1"));
    CHECK(waitUntil([&] { return run(r1, {"SET", "after", "2"}).text == "OK"; }));

    if (!r1.process->suspend()) {
        std::cout << "    note: the process could not be suspended; restarted old primary not tested here\n";
        kill(v);
        kill(r1);
        return;
    }
    // Writes sent to a restarted old primary; every refusal is counted by
    // its first words, and none may be acknowledged.
    int attempts = 0;
    int acknowledged = 0;
    std::map<std::string, int> refusals;
    std::string lastRefusal;
    const auto attempt = [&](Node& node) {
        ++attempts;
        const Reply reply = run(node, {"SET", "stale" + std::to_string(attempts), "x"});
        if (reply.text == "OK") {
            ++acknowledged;
        } else {
            ++refusals[reply.text.substr(0, reply.text.find(':'))];
            lastRefusal = reply.text;
        }
    };
    const auto report = [&](const char* label) {
        std::cout << "    note (" << label << "): " << attempts << " writes sent so far, " << acknowledged
                  << " acknowledged; refusals:";
        for (const auto& [reason, count] : refusals) {
            std::cout << "\n      " << count << " x " << reason.substr(0, 110);
        }
        std::cout << "\n";
    };

    // 1. The old primary restarts on its old address with its data and
    // epoch 0, and is asked to write for 4 s (well past the restart fence)
    // while its successor is frozen, then until it has stepped down.
    CHECK(start(p, voting(fixedId('4'), voters), oldBus));
    const auto frozenUntil = std::chrono::steady_clock::now() + 4s;
    while (std::chrono::steady_clock::now() < frozenUntil) {
        attempt(p);
        std::this_thread::sleep_for(50ms);
    }
    CHECK(contains(replication(p), "role:primary")); // it did not hear of its successor
    CHECK(contains(replication(p), "fenced:0"));     // and its restart fence was lifted
    CHECK(r1.process->resume());
    CHECK(waitUntil(
        [&] {
            attempt(p);
            return contains(replication(p), "role:replica");
        },
        20s));
    CHECK(acknowledged == 0);
    CHECK(refusals.count("CLUSTERDOWN Writes are refused on this primary") != 0); // the lease refused them
    report("lease");
    CHECK(waitUntil([&] { return caughtUp(p, r1); }));

    // 2. A replica of the group joins and follows r1; then r1 is killed, p
    // is promoted (epoch 2) and the replica follows p. With p frozen, r1
    // restarts as the primary of epoch 1. It reaches 3 of 4 nodes, but the
    // replica reports epoch 2: the fence must stay.
    CHECK(start(r2, with(voting(fixedId('7'), voters), replicaOf(r1))));
    CHECK(waitUntil([&] { return caughtUp(r2, r1); }));
    CHECK(waitUntil([&] { return contains(text(r1, {"CLUSTER", "INFO"}), "cluster_healthy_nodes:4"); }));
    const std::uint16_t r1Bus = r1.bus;
    kill(r1);
    const Reply second = promoteWhenVotersAllow(p, {"FORCE"});
    CHECK(contains(second.text, "Promoted to primary at epoch 2"));
    CHECK(waitUntil([&] { return field(replication(r2), "primary_id") == p.id && caughtUp(r2, p); }, 20s));
    CHECK(run(p, {"SET", "third", "3"}).text == "OK");
    CHECK(waitUntil([&] { return caughtUp(r2, p); }));
    if (!p.process->suspend()) {
        std::cout << "    note: the process could not be suspended; fence case not tested here\n";
    } else {
        const int before = attempts;
        refusals.clear();
        CHECK(start(r1, voting(fixedId('5'), voters), r1Bus));
        CHECK(waitUntil([&] { return contains(text(r1, {"CLUSTER", "INFO"}), "cluster_healthy_nodes:3"); }));
        const auto until = std::chrono::steady_clock::now() + 3s;
        while (std::chrono::steady_clock::now() < until) {
            attempt(r1);
            std::this_thread::sleep_for(50ms);
        }
        const std::string state = replication(r1);
        CHECK(contains(state, "role:primary") && contains(state, "fenced:1"));
        CHECK(contains(lastRefusal, "reports this group at a newer epoch"));
        CHECK(acknowledged == 0);
        CHECK(refusals.size() == 1 && refusals.count("CLUSTERDOWN Writes are fenced on this primary") == 1);
        CHECK(attempts > before);
        report("fence");
        CHECK(p.process->resume());
        CHECK(waitUntil([&] { return contains(replication(r1), "role:replica") && caughtUp(r1, p); }, 20s));
        CHECK(waitUntil([&] { return caughtUp(r2, p); }, 20s)); // its link was idle while p was frozen
    }
    for (const Node* node : {&p, &r1, &r2}) {
        if (text(*node, {"GET", "before"}) != "1") {
            std::cerr << "    " << node->name << " answers GET before: " << text(*node, {"GET", "before"}) << "\n"
                      << replication(*node) << "\n";
        }
        CHECK(text(*node, {"GET", "before"}) == "1");
        CHECK(text(*node, {"GET", "after"}) == "2");
        CHECK(text(*node, {"GET", "third"}) == "3");
    }
    for (int i = 1; i <= attempts; ++i) {
        const std::string key = "stale" + std::to_string(i);
        for (const Node* node : {&p, &r1, &r2}) {
            CHECK(run(*node, {"GET", key}).type == Reply::Type::Null);
        }
    }
    kill(r2);
    kill(v);
    kill(r1);
    kill(p);
}

// A replica that missed acknowledged writes is never promoted silently: it
// reports its offset and the loss, the more complete replica is promoted
// instead, and a lossy promotion needs ACCEPT-DATA-LOSS.
void promotionRefusesALaggingReplica()
{
    Node p{"l-p", scratch("l/p")};
    Node r1{"l-1", scratch("l/1")};
    Node r2{"l-2", scratch("l/2")};
    // Coordinated: the three nodes are the voters.
    const std::string voters = fixedId('a') + "," + fixedId('b') + "," + fixedId('c');
    CHECK(start(p, voting(fixedId('a'), voters)));
    const ChildProcess::Environment replica1 = with(voting(fixedId('b'), voters), replicaOf(p));
    const ChildProcess::Environment replica2 = with(voting(fixedId('c'), voters), replicaOf(p));
    CHECK(start(r1, replica1));
    CHECK(start(r2, replica2));
    CHECK(waitUntil([&] { return run(p, {"SET", "base0", "b"}).text == "OK"; }));
    for (int i = 0; i < 50; ++i) {
        CHECK(run(p, {"SET", "base" + std::to_string(i), "b"}).text == "OK");
    }
    CHECK(waitUntil([&] { return caughtUp(r1, p) && caughtUp(r2, p); }));
    // r1 stops cleanly (keeping its position); 30 more writes reach r2 only.
    if (!stopCleanly(r1)) {
        std::cout << "    note: Ctrl+Break could not be delivered; lagging promotion not tested here\n";
        kill(r2);
        kill(p);
        return;
    }
    for (int i = 0; i < 30; ++i) {
        CHECK(run(p, {"SET", "lag" + std::to_string(i), "v" + std::to_string(i)}).text == "OK");
    }
    CHECK(waitUntil([&] { return caughtUp(r2, p); }));
    const std::string r2Offset = field(replication(r2), "repl_offset");
    const std::uint16_t oldBus = p.bus;
    kill(p);
    CHECK(start(r1, replica1));
    // Wait until r1 has heard r2's position and no longer hears the primary.
    CHECK(waitUntil([&] {
        const std::string line = nodeLine(r1, r2.id);
        return contains(line, " healthy ") && contains(line, "offset=" + r2Offset + " ") &&
               !contains(nodeLine(r1, p.id), " healthy ") && !contains(nodeLine(r1, p.id), " unhealthy ");
    }));
    const Reply refused = run(r1, {"CLUSTER", "PROMOTE"});
    CHECK(refused.type == Reply::Type::Error);
    CHECK(contains(refused.text, "This replica is behind"));
    CHECK(contains(refused.text, "is at offset " + r2Offset));
    CHECK(contains(refused.text, "would lose at least 30 acknowledged writes"));
    CHECK(contains(refused.text, "Promote " + r2.id.substr(0, 8) + " instead"));
    CHECK(contains(refused.text, "ACCEPT-DATA-LOSS"));
    CHECK(contains(replication(r1), "role:replica"));
    // The complete replica is promoted without loss; r1 follows it.
    CHECK(waitUntil([&] { return !contains(nodeLine(r2, p.id), "healthy "); }, 10s));
    const Reply promoted = promoteWhenVotersAllow(r2);
    CHECK(contains(promoted.text, "Promoted to primary at epoch 1"));
    CHECK(contains(promoted.text, "records lost: 0."));
    CHECK(contains(promoted.text, "Elected by 2 of 3 voters"));
    CHECK(waitUntil([&] { return field(replication(r1), "primary_id") == r2.id && caughtUp(r1, r2); }));
    CHECK(text(r1, {"GET", "lag29"}) == "v29");
    CHECK(text(r1, {"GET", "base0"}) == "b");

    // Now a loss that is accepted explicitly. The old primary comes back as a
    // replica of r2 and catches up; r1 stops; 20 writes reach r2 and p only.
    CHECK(start(p, with(voting(fixedId('a'), voters), {{"MINIREDIS_CLUSTER_PEERS", r2.busAddress()}}), oldBus));
    const bool steppedDown = waitUntil([&] { return contains(replication(p), "role:replica") && caughtUp(p, r2); });
    if (!steppedDown) {
        std::cerr << "    old primary:\n" << replication(p) << "\n" << text(p, {"CLUSTER", "NODES"})
                  << "\n    new primary:\n" << replication(r2) << "\n" << text(r2, {"CLUSTER", "NODES"})
                  << "\n    old primary's log:\n"
                  << miniredis::testing::readFile(
                         (p.data.parent_path() / (p.name + "-" + std::to_string(p.runs) + ".log")).string())
                  << "\n    new primary's log:\n"
                  << miniredis::testing::readFile(
                         (r2.data.parent_path() / (r2.name + "-" + std::to_string(r2.runs) + ".log")).string())
                  << '\n';
    }
    CHECK(steppedDown);
    CHECK(stopCleanly(r1));
    for (int i = 0; i < 20; ++i) {
        CHECK(run(r2, {"SET", "late" + std::to_string(i), "x"}).text == "OK");
    }
    CHECK(waitUntil([&] { return caughtUp(p, r2); }));
    const std::string pOffset = field(replication(p), "repl_offset");
    kill(r2);
    CHECK(start(r1, with(voting(fixedId('b'), voters), {{"MINIREDIS_CLUSTER_ROLE", "replica"},
                                                        {"MINIREDIS_REPLICA_OF", r2.busAddress()},
                                                        {"MINIREDIS_CLUSTER_PEERS", p.busAddress()}})));
    CHECK(waitUntil([&] {
        const std::string line = nodeLine(r1, p.id);
        return contains(line, " healthy ") && contains(line, "offset=" + pOffset + " ") &&
               !contains(nodeLine(r1, r2.id), "healthy ");
    }));
    const Reply refusedAgain = run(r1, {"CLUSTER", "PROMOTE"});
    CHECK(contains(refusedAgain.text, "would lose at least 20 acknowledged writes"));
    CHECK(contains(replication(r1), "role:replica"));
    const Reply lossy = promoteWhenVotersAllow(r1, {"ACCEPT-DATA-LOSS"});
    CHECK(contains(lossy.text, "Promoted to primary at epoch 2"));
    CHECK(contains(lossy.text, "records lost: 20 (accepted by an administrator)"));
    // The loss is real and the same everywhere: p follows the new primary
    // and drops the writes r1 never had.
    CHECK(run(r1, {"GET", "late0"}).type == Reply::Type::Null);
    CHECK(run(r1, {"SET", "after-lossy", "1"}).text == "OK");
    CHECK(waitUntil([&] { return field(replication(p), "primary_id") == r1.id && caughtUp(p, r1); }));
    CHECK(run(p, {"GET", "late0"}).type == Reply::Type::Null);
    CHECK(text(p, {"GET", "after-lossy"}) == "1");
    CHECK(text(p, {"GET", "lag29"}) == "v29");

    // A replica with no synchronised position (its primary is gone before
    // it ever synchronised): the loss cannot be counted, so FORCE alone is
    // not enough.
    Node r3{"l-3", scratch("l/3")};
    // r3 is a member but not a voter.
    CHECK(start(r3, {{"MINIREDIS_CLUSTER_VOTERS", voters},
                     {"MINIREDIS_CLUSTER_ROLE", "replica"},
                     {"MINIREDIS_REPLICA_OF", r2.busAddress()},
                     {"MINIREDIS_CLUSTER_PEERS", p.busAddress()}}));
    CHECK(contains(text(r3, {"CLUSTER", "PROMOTE"}), "no synchronised position"));
    const std::string forcedOnly = text(r3, {"CLUSTER", "PROMOTE", "FORCE"});
    CHECK(contains(forcedOnly, "no synchronised position") && contains(forcedOnly, "FORCE ACCEPT-DATA-LOSS"));
    CHECK(contains(text(r3, {"CLUSTER", "PROMOTE", "ACCEPT-DATA-LOSS", "FORCE", "FORCE"}), "Usage: CLUSTER PROMOTE"));
    CHECK(contains(replication(r3), "role:replica"));
    kill(r3);
    kill(r1);
    kill(p);
}

void minReplicasAcknowledgementPolicy()
{
    Node p{"a-p", scratch("a/p")};
    Node r{"a-r", scratch("a/r")};
    CHECK(start(p, {{"MINIREDIS_MIN_REPLICAS", "1"}, {"MINIREDIS_REPLICA_ACK_TIMEOUT", "300"}}));
    // No replica: refused before anything changes.
    CHECK(contains(text(p, {"SET", "k", "v"}), "NOREPLICAS Not enough good replicas"));
    CHECK(run(p, {"GET", "k"}).type == Reply::Type::Null);
    CHECK(start(r, {{"MINIREDIS_CLUSTER_ROLE", "replica"},
                    {"MINIREDIS_REPLICA_OF", p.busAddress()},
                    {"MINIREDIS_CLUSTER_PEERS", p.busAddress()}}));
    CHECK(waitUntil([&] { return run(p, {"SET", "k", "v"}).text == "OK"; }));
    std::string lastRead;
    const bool replicated = waitUntil([&] {
        lastRead = text(r, {"GET", "k"});
        return lastRead == "v";
    });
    if (!replicated) {
        std::cerr << "    replica GET k answered: " << lastRead << "\n    replica status:\n"
                  << text(r, {"CLUSTER", "REPLICATION"}) << "\n    primary status:\n"
                  << text(p, {"CLUSTER", "REPLICATION"}) << "\n";
    }
    CHECK(replicated);
    // The replica dies: the next write is applied but reported as not
    // acknowledged - never as a plain success.
    kill(r);
    const Reply reply = run(p, {"SET", "k2", "v2"});
    CHECK(reply.type == Reply::Type::Error);
    CHECK(contains(reply.text, "NOREPLICAS"));
    if (contains(reply.text, "was applied")) {
        CHECK(text(p, {"GET", "k2"}) == "v2");
    }
    // Once the replica is no longer counted, writes are refused up front.
    CHECK(waitUntil([&] { return contains(text(p, {"SET", "k3", "v3"}), "Not enough good replicas"); }, 10s));
    kill(p);
}

// --- Sharding ---------------------------------------------------------------------------------------

std::string ownerRange(const std::string& shards, const std::string& id)
{
    std::size_t at = 0;
    while ((at = shards.find('\n', at)) != std::string::npos) {
        ++at;
        const std::size_t end = shards.find('\n', at);
        const std::string line = shards.substr(at, end == std::string::npos ? std::string::npos : end - at);
        if (contains(line, " " + id + " ")) {
            return line.substr(0, line.find(' '));
        }
    }
    return "";
}

void shardingRoutingAndMigration()
{
    std::vector<Node> nodes;
    nodes.emplace_back("s-a", scratch("s/a"));
    nodes.emplace_back("s-b", scratch("s/b"));
    nodes.emplace_back("s-c", scratch("s/c"));
    CHECK(start(nodes[0], {}));
    CHECK(start(nodes[1], {{"MINIREDIS_CLUSTER_PEERS", nodes[0].busAddress()}}));
    CHECK(start(nodes[2], {{"MINIREDIS_CLUSTER_PEERS", nodes[0].busAddress()}}));
    for (const Node& node : nodes) {
        CHECK(waitUntil([&] { return contains(text(node, {"CLUSTER", "INFO"}), "cluster_healthy_nodes:3"); }));
    }
    Node& a = nodes[0];
    Node& b = nodes[1];
    Node& c = nodes[2];
    CHECK(contains(text(a, {"CLUSTER", "SETUP"}), "16384 slots assigned to 3 primaries"));
    for (const Node& node : nodes) {
        CHECK(waitUntil([&] { return contains(text(node, {"CLUSTER", "INFO"}), "cluster_shard_map_version:1"); }));
    }
    // Keys written through any node, read back through another.
    constexpr int kKeys = 300;
    for (int i = 0; i < kKeys; ++i) {
        CHECK(run(nodes[static_cast<std::size_t>(i % 3)], {"SET", "user:" + std::to_string(i), binaryValue(i)}).text ==
              "OK");
    }
    bool allRead = true;
    for (int i = 0; i < kKeys; ++i) {
        allRead = allRead &&
                  text(nodes[static_cast<std::size_t>((i + 1) % 3)], {"GET", "user:" + std::to_string(i)}) == binaryValue(i);
    }
    CHECK(allRead);
    std::int64_t total = 0;
    for (const Node& node : nodes) {
        const auto size = number(node, {"DBSIZE"}); // keyless: this node only
        CHECK(size > 0);
        total += size;
    }
    CHECK(total == kKeys);
    // The other key commands are routed the same way.
    CHECK(number(b, {"INCR", "visits"}) == 1);
    CHECK(number(c, {"INCR", "visits"}) == 2);
    CHECK(number(a, {"DECR", "visits"}) == 1);
    CHECK(number(c, {"EXPIRE", "visits", "100"}) == 1);
    const auto ttl = number(a, {"TTL", "visits"});
    CHECK(ttl > 0 && ttl <= 100);
    CHECK(number(b, {"PERSIST", "visits"}) == 1);
    CHECK(number(a, {"EXISTS", "visits"}) == 1);
    // Multi-key commands: one owner or CROSSSLOT; hash tags keep keys together.
    CHECK(contains(text(a, {"MGET", "user:1", "user:2", "user:3"}), "CROSSSLOT"));
    CHECK(run(b, {"MSET", "{cart:9}:a", "1", "{cart:9}:b", "2"}).text == "OK");
    const Reply both = run(c, {"MGET", "{cart:9}:a", "{cart:9}:b"});
    CHECK(both.type == Reply::Type::Array && both.elements.size() == 2 && both.elements[0].text == "1" &&
          both.elements[1].text == "2");
    CHECK(number(a, {"CLUSTER", "KEYSLOT", "{cart:9}:a"}) == number(a, {"CLUSTER", "KEYSLOT", "cart:9"}));

    // Migrate the first 1000 of A's slots to B; every value survives.
    const std::string range = ownerRange(text(a, {"CLUSTER", "SHARDS"}), a.id);
    CHECK(!range.empty());
    const int first = std::stoi(range.substr(0, range.find('-')));
    const std::string moved = std::to_string(first) + "-" + std::to_string(first + 999);
    CHECK(contains(text(a, {"CLUSTER", "MIGRATE", moved, b.id}), "started"));
    CHECK(waitUntil([&] { return contains(text(a, {"CLUSTER", "MIGRATIONS"}), "phase=done"); }));
    for (const Node& node : nodes) {
        CHECK(waitUntil([&] { return contains(text(node, {"CLUSTER", "INFO"}), "cluster_shard_map_version:2"); }));
    }
    allRead = true;
    for (int i = 0; i < kKeys; ++i) {
        for (const Node& node : nodes) {
            allRead = allRead && text(node, {"GET", "user:" + std::to_string(i)}) == binaryValue(i);
        }
    }
    CHECK(allRead);
    total = 0;
    for (const Node& node : nodes) {
        total += number(node, {"DBSIZE"});
    }
    CHECK(total == kKeys + 3); // + visits and the two cart keys
    // A key in the moved range is now executed on B.
    std::string movedKey;
    for (int i = 0; i < 100000 && movedKey.empty(); ++i) {
        const std::string key = "probe" + std::to_string(i);
        const auto slot = number(a, {"CLUSTER", "KEYSLOT", key});
        if (slot >= first && slot <= first + 999) {
            movedKey = key;
        }
    }
    CHECK(contains(text(a, {"CLUSTER", "ROUTING", movedKey}), b.id));
    CHECK(run(a, {"SET", movedKey, "on-b"}).text == "OK");
    CHECK(text(b, {"GET", movedKey}) == "on-b");

    // An owner fails: its keys are unavailable, honestly; others still work.
    std::string onC;
    std::string notOnC;
    for (int i = 0; i < kKeys && (onC.empty() || notOnC.empty()); ++i) {
        const std::string key = "user:" + std::to_string(i);
        (contains(text(a, {"CLUSTER", "ROUTING", key}), c.id) ? onC : notOnC) = key;
    }
    const std::uint16_t cBus = c.bus;
    kill(c);
    // A's pool still holds idle connections to the dead process (from the
    // reads above); nothing is forwarded until A sees C unreachable.
    CHECK(waitUntil([&] { return contains(nodeLine(a, c.id), " unreachable "); }, 10s));
    CHECK(contains(text(a, {"GET", onC}), "CLUSTERDOWN"));
    CHECK(waitUntil([&] { return text(a, {"CLUSTER", "HEALTH"}).rfind("fail", 0) == 0; }, 10s));
    CHECK(!contains(text(b, {"GET", notOnC}), "CLUSTERDOWN"));
    // It restarts with its data and its map, on the same bus address (as a
    // real node would), and serves its keys again.
    CHECK(start(c, {{"MINIREDIS_CLUSTER_PEERS", a.busAddress()}}, cBus));
    const std::string cInfo = text(c, {"CLUSTER", "INFO"});
    if (!contains(cInfo, "cluster_shard_map_version:2")) {
        std::cerr << "    restarted owner's CLUSTER INFO:\n" << cInfo << "\n    its log:\n"
                  << miniredis::testing::readFile(
                         (c.data.parent_path() / (c.name + "-" + std::to_string(c.runs) + ".log")).string())
                  << "\n    its previous log:\n"
                  << miniredis::testing::readFile(
                         (c.data.parent_path() / (c.name + "-" + std::to_string(c.runs - 1) + ".log")).string())
                  << '\n';
    }
    CHECK(contains(cInfo, "cluster_shard_map_version:2"));
    CHECK(waitUntil([&] { return contains(nodeLine(a, c.id), " healthy "); }));
    // The first forwarded command after the restart must not use a stale
    // pooled connection (which would answer "may or may not have been
    // executed").
    const std::string firstRead = text(a, {"GET", onC});
    if (firstRead != binaryValue(std::stoi(onC.substr(5)))) {
        std::cerr << "    first forwarded GET after the restart answered: " << firstRead << "\n";
    }
    CHECK(firstRead == binaryValue(std::stoi(onC.substr(5))));
    for (Node& node : nodes) {
        kill(node);
    }
}

// --- Faults --------------------------------------------------------------------------------------

constexpr int kTags = 200;
constexpr int kPerTag = 100;

std::string bigKey(int i)
{
    return "{t" + std::to_string(i / kPerTag) + "}:" + std::to_string(i % kPerTag);
}

std::string bigValue(int i)
{
    std::string value = std::to_string(i) + ":";
    value += std::string(4096 - value.size(), static_cast<char>('a' + i % 26));
    return value;
}

// Every 7th value, read through `node` (routed to the owner).
bool sampleIntact(const Node& node)
{
    for (int i = 0; i < kTags * kPerTag; i += 7) {
        const std::string got = text(node, {"GET", bigKey(i)});
        if (got != bigValue(i)) {
            std::cerr << "    " << bigKey(i) << " differs through " << node.name << ": got \"" << got.substr(0, 160)
                      << "\"\n";
            return false;
        }
    }
    return true;
}

// Waits until the migration is copying (some keys sent, not all), so a
// kill lands in the middle of it. False if it ended first.
bool waitUntilCopying(const Node& source)
{
    const auto deadline = std::chrono::steady_clock::now() + 20s;
    while (std::chrono::steady_clock::now() < deadline) {
        const std::string migrations = text(source, {"CLUSTER", "MIGRATIONS"});
        const std::size_t at = migrations.rfind("phase=copying keys=");
        if (at != std::string::npos && migrations.compare(at + 19, 2, "0/") != 0) {
            return true;
        }
        if (contains(migrations, "phase=done")) {
            std::cerr << "    the migration finished before it could be interrupted\n";
            return false;
        }
        std::this_thread::sleep_for(2ms);
    }
    return false;
}

void migrationFaults()
{
    std::vector<Node> nodes;
    nodes.emplace_back("m-a", scratch("m/a"));
    nodes.emplace_back("m-b", scratch("m/b"));
    Node& a = nodes[0];
    Node& b = nodes[1];
    const ChildProcess::Environment fast{{"MINIREDIS_AOF_FSYNC", "no"}};
    CHECK(start(a, fast));
    ChildProcess::Environment joinA = fast;
    joinA.emplace_back("MINIREDIS_CLUSTER_PEERS", a.busAddress());
    CHECK(start(b, joinA));
    CHECK(waitUntil([&] { return contains(text(a, {"CLUSTER", "INFO"}), "cluster_healthy_nodes:2"); }));
    CHECK(contains(text(a, {"CLUSTER", "SETUP"}), "16384 slots assigned to 2 primaries"));
    CHECK(waitUntil([&] { return contains(text(b, {"CLUSTER", "INFO"}), "cluster_shard_map_version:1"); }));

    // 20000 values of 4 KiB, 100 per hash tag, written through A.
    for (int tag = 0; tag < kTags; ++tag) {
        std::vector<std::string> mset{"MSET"};
        for (int j = 0; j < kPerTag; ++j) {
            mset.push_back(bigKey(tag * kPerTag + j));
            mset.push_back(bigValue(tag * kPerTag + j));
        }
        CHECK(run(a, mset).text == "OK");
    }
    const auto total = [&] { return number(a, {"DBSIZE"}) + number(b, {"DBSIZE"}); };
    CHECK(total() == kTags * kPerTag);
    const std::int64_t onA = number(a, {"DBSIZE"});
    const std::string range = ownerRange(text(a, {"CLUSTER", "SHARDS"}), a.id);
    CHECK(!range.empty() && onA > 1000);

    // 1. The target dies while receiving. The source keeps the slots and
    // the data, keeps serving writes to them, and retries the abort.
    CHECK(contains(text(a, {"CLUSTER", "MIGRATE", range, b.id}), "started"));
    CHECK(waitUntilCopying(a));
    kill(b);
    CHECK(waitUntil([&] { return contains(text(a, {"CLUSTER", "MIGRATIONS"}), "phase=aborting"); }));
    CHECK(contains(text(a, {"CLUSTER", "MIGRATE", range, b.id}), "still running"));
    std::string keyOnA;
    for (int i = 0; i < kTags * kPerTag && keyOnA.empty(); i += kPerTag) {
        if (contains(text(a, {"CLUSTER", "ROUTING", bigKey(i)}), a.id)) {
            keyOnA = bigKey(i);
        }
    }
    CHECK(run(a, {"SET", keyOnA + "-new", "written while aborting"}).text == "OK");
    CHECK(run(a, {"DELETE", keyOnA + "-new"}).type != Reply::Type::Error);
    // The target comes back with its partial copy; the abort reaches it and
    // the copy is discarded.
    CHECK(start(b, joinA));
    CHECK(waitUntil([&] { return contains(text(a, {"CLUSTER", "MIGRATIONS"}), "phase=failed"); }, 30s));
    CHECK(waitUntil([&] { return total() == kTags * kPerTag; }));
    CHECK(number(a, {"DBSIZE"}) == onA);
    CHECK(contains(text(b, {"CLUSTER", "INFO"}), "cluster_shard_map_version:1"));
    CHECK(sampleIntact(b));

    // 2. The source dies while sending. After its restart it finds the
    // unfinished record, aborts, and the target discards its copy.
    CHECK(contains(text(a, {"CLUSTER", "MIGRATE", range, b.id}), "started"));
    CHECK(waitUntilCopying(a));
    kill(a);
    ChildProcess::Environment joinB = fast;
    joinB.emplace_back("MINIREDIS_CLUSTER_PEERS", b.busAddress());
    CHECK(start(a, joinB));
    CHECK(waitUntil([&] { return contains(text(a, {"CLUSTER", "MIGRATIONS"}), "phase=failed"); }, 30s));
    CHECK(contains(text(a, {"CLUSTER", "MIGRATIONS"}), "interrupted by a restart"));
    CHECK(waitUntil([&] { return total() == kTags * kPerTag; }));
    CHECK(number(a, {"DBSIZE"}) == onA);
    CHECK(contains(text(a, {"CLUSTER", "INFO"}), "cluster_shard_map_version:1"));
    CHECK(sampleIntact(a));
    CHECK(sampleIntact(b));

    // 3. Undisturbed, the same migration completes and keeps every value.
    CHECK(waitUntil([&] { return contains(text(a, {"CLUSTER", "HEALTH"}), "ok"); }));
    CHECK(contains(text(a, {"CLUSTER", "MIGRATE", range, b.id}), "started"));
    CHECK(waitUntil([&] { return contains(text(a, {"CLUSTER", "MIGRATIONS"}), "phase=done"); }, 60s));
    CHECK(waitUntil([&] { return contains(text(b, {"CLUSTER", "INFO"}), "cluster_shard_map_version:2"); }));
    CHECK(number(a, {"DBSIZE"}) == 0);
    CHECK(number(b, {"DBSIZE"}) == kTags * kPerTag);
    CHECK(sampleIntact(a));
    for (Node& node : nodes) {
        kill(node);
    }
}

// The source crashes at each point of the commit (MINIREDIS_TEST_MIGRATION_
// HALT, a test-only fault hook), and is restarted:
//   verified    the target accepted and confirmed its copy, nothing is
//               committed: the source keeps the slots and every key, and the
//               target discards its copy;
//   committing  the commit is recorded but the new map is not installed:
//               the same (the commit point was not reached);
//   committed   the new map is installed on the source: the target owns the
//               slots, the new map reaches every node, and the source
//               deletes its copy only now.
// In no case is a key lost or served from two owners.
void migrationInterruptedAtTheCommit()
{
    constexpr int kSmallTags = 20; // 2000 values of 4 KiB
    std::vector<Node> nodes;
    nodes.emplace_back("h-a", scratch("h/a"));
    nodes.emplace_back("h-b", scratch("h/b"));
    Node& a = nodes[0];
    Node& b = nodes[1];
    const ChildProcess::Environment fast{{"MINIREDIS_AOF_FSYNC", "no"}};
    const auto halting = [&](const std::string& point) {
        ChildProcess::Environment environment = fast;
        environment.emplace_back("MINIREDIS_TEST_MIGRATION_HALT", point);
        if (b.bus != 0) {
            environment.emplace_back("MINIREDIS_CLUSTER_PEERS", b.busAddress());
        }
        return environment;
    };
    CHECK(start(a, halting("verified")));
    ChildProcess::Environment joinA = fast;
    joinA.emplace_back("MINIREDIS_CLUSTER_PEERS", a.busAddress());
    CHECK(start(b, joinA));
    CHECK(waitUntil([&] { return contains(text(a, {"CLUSTER", "INFO"}), "cluster_healthy_nodes:2"); }));
    CHECK(contains(text(a, {"CLUSTER", "SETUP"}), "16384 slots assigned to 2 primaries"));
    CHECK(waitUntil([&] { return contains(text(b, {"CLUSTER", "INFO"}), "cluster_shard_map_version:1"); }));
    for (int tag = 0; tag < kSmallTags; ++tag) {
        std::vector<std::string> mset{"MSET"};
        for (int j = 0; j < kPerTag; ++j) {
            mset.push_back(bigKey(tag * kPerTag + j));
            mset.push_back(bigValue(tag * kPerTag + j));
        }
        CHECK(run(a, mset).text == "OK");
    }
    const std::int64_t all = kSmallTags * kPerTag;
    const auto total = [&] { return number(a, {"DBSIZE"}) + number(b, {"DBSIZE"}); };
    const auto intact = [&](const Node& through) {
        for (int i = 0; i < all; i += 3) {
            if (text(through, {"GET", bigKey(i)}) != bigValue(i)) {
                std::cerr << "    " << bigKey(i) << " differs through " << through.name << '\n';
                return false;
            }
        }
        return true;
    };
    CHECK(total() == all);
    const std::int64_t onA = number(a, {"DBSIZE"});
    const std::string range = ownerRange(text(a, {"CLUSTER", "SHARDS"}), a.id);
    CHECK(!range.empty() && onA > 100);

    // Starts the migration and waits for the source to halt at its point.
    const auto migrateUntilHalt = [&] {
        CHECK(contains(text(a, {"CLUSTER", "MIGRATE", range, b.id}), "started"));
        CHECK(a.process->wait(60s) == std::optional<int>(86));
        kill(a); // forget the exited process and its connection
    };

    // 1. Halted after the target confirmed its copy.
    migrateUntilHalt();
    CHECK(start(a, halting("committing")));
    CHECK(waitUntil([&] { return contains(text(a, {"CLUSTER", "MIGRATIONS"}), "phase=failed"); }, 30s));
    CHECK(contains(text(a, {"CLUSTER", "MIGRATIONS"}), "interrupted by a restart before the ownership change"));
    CHECK(waitUntil([&] { return total() == all; }, 30s)); // the target discarded its copy
    CHECK(number(a, {"DBSIZE"}) == onA);
    CHECK(contains(text(a, {"CLUSTER", "INFO"}), "cluster_shard_map_version:1"));
    CHECK(contains(text(b, {"CLUSTER", "INFO"}), "cluster_shard_map_version:1"));
    CHECK(intact(a) && intact(b));

    // 2. Halted with the commit recorded, before the new map was installed.
    CHECK(waitUntil([&] { return contains(text(a, {"CLUSTER", "HEALTH"}), "ok"); }));
    migrateUntilHalt();
    CHECK(start(a, halting("committed")));
    CHECK(waitUntil([&] { return contains(text(a, {"CLUSTER", "MIGRATIONS"}), "phase=failed"); }, 30s));
    CHECK(contains(text(a, {"CLUSTER", "MIGRATIONS"}), "before the new shard map was installed"));
    CHECK(waitUntil([&] { return total() == all; }, 30s));
    CHECK(number(a, {"DBSIZE"}) == onA);
    CHECK(contains(text(a, {"CLUSTER", "INFO"}), "cluster_shard_map_version:1"));
    CHECK(contains(text(b, {"CLUSTER", "INFO"}), "cluster_shard_map_version:1"));
    CHECK(intact(a) && intact(b));

    // 3. Halted after the new map was installed on the source, before it
    // pushed the map or deleted anything.
    CHECK(waitUntil([&] { return contains(text(a, {"CLUSTER", "HEALTH"}), "ok"); }));
    migrateUntilHalt();
    ChildProcess::Environment joinB = fast;
    joinB.emplace_back("MINIREDIS_CLUSTER_PEERS", b.busAddress());
    CHECK(start(a, joinB));
    CHECK(waitUntil([&] { return contains(text(a, {"CLUSTER", "MIGRATIONS"}), "phase=done"); }, 30s));
    CHECK(waitUntil([&] { return contains(text(b, {"CLUSTER", "INFO"}), "cluster_shard_map_version:2"); }, 30s));
    CHECK(contains(text(a, {"CLUSTER", "INFO"}), "cluster_shard_map_version:2"));
    CHECK(waitUntil([&] { return number(a, {"DBSIZE"}) == 0; }));
    CHECK(number(b, {"DBSIZE"}) == all);
    CHECK(intact(a) && intact(b));
    for (Node& node : nodes) {
        kill(node);
    }
}

Reply busCall(const Node& node, const std::vector<std::string>& command)
{
    try {
        Client client("127.0.0.1", node.bus);
        return client.execute(command);
    } catch (const std::exception& error) {
        return Reply::error(std::string("CLIENT ") + error.what());
    }
}

void busAndMapFaults()
{
    std::vector<Node> nodes;
    nodes.emplace_back("x", scratch("x/x"));
    nodes.emplace_back("y", scratch("x/y"));
    Node& x = nodes[0];
    Node& y = nodes[1];
    CHECK(start(x, {}));

    // Whatever arrives on the bus without the handshake is refused, and
    // the node goes on working.
    CHECK(busCall(x, {"GET", "k"}).type == Reply::Type::Error);
    CHECK(busCall(x, {"MRCLUSTER", "99", "HELLO", "x"}).type == Reply::Type::Error);
    CHECK(busCall(x, {"MRCLUSTER", "1", "HEARTBEAT", "x"}).type == Reply::Type::Error);
    CHECK(busCall(x, {"MRCLUSTER", "1", "FORWARD", "1", "FLUSHDB"}).type == Reply::Type::Error);
    CHECK(busCall(x, {"MRCLUSTER", "1", "NOSUCHTYPE"}).type == Reply::Type::Error);
    CHECK(busCall(x, {"MRCLUSTER", "1", "HELLO", std::string(100000, 'z')}).type == Reply::Type::Error);
    CHECK(run(x, {"SET", "k", "v"}).text == "OK");
    CHECK(text(x, {"GET", "k"}) == "v");

    // Two nodes set up apart: both have a version 1 map, with different
    // owners. Joined, neither guesses which is right.
    CHECK(contains(text(x, {"CLUSTER", "SETUP"}), "16384 slots assigned to 1 primaries"));
    CHECK(start(y, {}));
    CHECK(contains(text(y, {"CLUSTER", "SETUP"}), "16384 slots assigned to 1 primaries"));
    kill(y);
    CHECK(start(y, {{"MINIREDIS_CLUSTER_PEERS", x.busAddress()}}));
    for (const Node* node : {&x, &y}) {
        CHECK(waitUntil([&] { return contains(text(*node, {"CLUSTER", "INFO"}), "cluster_shard_map_conflict:1"); }));
    }
    CHECK(contains(text(x, {"GET", "k"}), "CLUSTERDOWN"));
    CHECK(contains(text(y, {"SET", "k", "w"}), "CLUSTERDOWN"));
    CHECK(text(x, {"CLUSTER", "HEALTH"}).rfind("fail", 0) == 0);
    // Stopping the wrong node is not enough: its last report still differs.
    kill(y);
    std::this_thread::sleep_for(1500ms);
    CHECK(contains(text(x, {"CLUSTER", "INFO"}), "cluster_shard_map_conflict:1"));
    // Removing its map (it held no data) and restarting it resolves it.
    CHECK(fs::remove(y.data / "cluster" / "shards.map"));
    CHECK(start(y, {{"MINIREDIS_CLUSTER_PEERS", x.busAddress()}}));
    for (const Node* node : {&x, &y}) {
        CHECK(waitUntil([&] {
            const std::string info = text(*node, {"CLUSTER", "INFO"});
            return contains(info, "cluster_shard_map_conflict:0") && contains(info, "cluster_shard_map_version:1");
        }));
    }
    CHECK(waitUntil([&] { return text(y, {"GET", "k"}) == "v"; }, 5s)); // routed to x
    CHECK(text(x, {"CLUSTER", "HEALTH"}).rfind("ok", 0) == 0);
    for (Node& node : nodes) {
        kill(node);
    }
}

} // namespace

// With an argument, runs only the tests whose name contains it, e.g.
//   cluster_process_tests "concurrent promotions"
int main(int argc, char** argv)
{
    miniredis::testing::TestList tests{
        {"membership, authentication and failure detection", membershipAuthenticationAndFailureDetection},
        {"replication, failover and restarts", replicationFailoverAndRestarts},
        {"promotion refuses a lagging replica", promotionRefusesALaggingReplica},
        {"concurrent promotions elect at most one primary", concurrentPromotionsElectAtMostOnePrimary},
        {"a stale primary stops writing and steps down", stalePrimaryStopsWritingAndStepsDown},
        {"voters: minority partition, restart, lost or damaged state", votersPartitionsRestartsAndLostState},
        {"an interrupted promotion is recovered", interruptedPromotionIsRecovered},
        {"a restarted old primary never writes with its old epoch", restartedOldPrimaryNeverWrites},
        {"min_replicas acknowledgement policy", minReplicasAcknowledgementPolicy},
        {"sharding: routing, CROSSSLOT and migration", shardingRoutingAndMigration},
        {"migration survives a crash of either side", migrationFaults},
        {"migration interrupted at each point of its commit", migrationInterruptedAtTheCommit},
        {"malformed bus messages and shard map conflicts", busAndMapFaults},
    };
    if (argc > 1) {
        const std::string filter = argv[1];
        std::erase_if(tests, [&](const auto& test) { return std::string(test.first).find(filter) == std::string::npos; });
    }
    const int failed = miniredis::testing::runTests(tests);
    // Kept after a failure: the nodes' logs are there.
    if (failed == 0) {
        std::error_code ignored;
        fs::remove_all(scratchRoot(), ignored);
    } else {
        std::cerr << "Node data and logs kept in " << scratchRoot().string() << '\n';
    }
    return failed;
}
