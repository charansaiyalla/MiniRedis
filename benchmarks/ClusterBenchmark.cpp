// Cluster measurements: the same client workloads against a single node
// (cluster off), a one-node cluster, a three-node sharded cluster and a
// primary with a replica; then replication throughput and lag, initial
// synchronisation time and slot migration throughput. Every node is a real
// MiniRedisTcpServer process on loopback, started by this program with
// persistence off (its cost is measured by miniredis_persistence_bench), so
// the differences are routing, forwarding and replication.
// Measurement only: not registered with CTest, no timing assertions.
//
//   cmake --build build-release --target miniredis_cluster_bench MiniRedisTcpServer
//   build-release/benchmarks/miniredis_cluster_bench --server build-release/MiniRedisTcpServer.exe
//   ... --replication-overhead 5    (only: cluster vs primary + replica, alternating)

#include "client/Client.hpp"
#include "support/Process.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using miniredis::client::Client;
using miniredis::client::Reply;
using miniredis::testing::ChildProcess;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

std::string g_server;
const std::string kSecret = "benchmark-secret-0123456789";

double secondsSince(Clock::time_point start)
{
    return std::chrono::duration<double>(Clock::now() - start).count();
}

double percentile(std::vector<double>& samples, double p)
{
    if (samples.empty()) {
        return 0;
    }
    std::sort(samples.begin(), samples.end());
    const auto index = static_cast<std::size_t>(p * static_cast<double>(samples.size() - 1) + 0.5);
    return samples[std::min(index, samples.size() - 1)];
}

struct Node {
    std::string name;
    fs::path data;
    std::unique_ptr<ChildProcess> process;
    std::uint16_t resp = 0;
    std::uint16_t bus = 0;
    std::string id;

    [[nodiscard]] std::string busAddress() const { return "127.0.0.1:" + std::to_string(bus); }
};

fs::path scratch(const std::string& name)
{
    return fs::temp_directory_path() / ("miniredis_cluster_bench_" + name);
}

void startNode(Node& node, bool cluster, ChildProcess::Environment extra = {})
{
    std::error_code ignored;
    fs::remove_all(node.data, ignored);
    fs::create_directories(node.data);
    ChildProcess::Environment environment{
        {"MINIREDIS_RESP_PORT", "0"},
        {"MINIREDIS_TCP_PORT", "0"},
        {"MINIREDIS_PERSISTENCE", "off"},
        {"MINIREDIS_DATA_DIR", node.data.string()},
        {"MINIREDIS_LOG_LEVEL", "warning"},
        {"MINIREDIS_TCP_WORKERS", "4"},
    };
    if (cluster) {
        environment.insert(environment.end(), {{"MINIREDIS_CLUSTER", "on"},
                                               {"MINIREDIS_CLUSTER_SECRET", kSecret},
                                               {"MINIREDIS_CLUSTER_PORT", "0"},
                                               {"MINIREDIS_CLUSTER_HEARTBEAT", "200"},
                                               {"MINIREDIS_CLUSTER_FAILURE_TIMEOUT", "2000"}});
    }
    for (auto& entry : extra) {
        environment.push_back(std::move(entry));
    }
    const std::string log = (node.data / "node.log").string();
    node.process = std::make_unique<ChildProcess>(g_server, std::vector<std::string>{}, environment, log);
    const std::string started = miniredis::testing::waitForOutput(log, "Press Ctrl+C to stop.", 20s);
    if (started.empty()) {
        throw std::runtime_error("node " + node.name + " did not start:\n" + miniredis::testing::readFile(log));
    }
    node.resp = static_cast<std::uint16_t>(miniredis::testing::portAfter(started, "RESP on "));
    if (cluster) {
        node.bus = static_cast<std::uint16_t>(miniredis::testing::portAfter(started, ", bus "));
        const std::size_t at = started.find("': node ");
        node.id = at == std::string::npos ? std::string() : started.substr(at + 8, 40);
    }
}

void stopNodes(std::vector<Node>& nodes)
{
    for (Node& node : nodes) {
        if (node.process) {
            node.process->kill();
            (void)node.process->wait(10s);
            node.process.reset();
        }
    }
}

// One kept connection per node for the polling calls (a connection per
// call would pile up sockets in TIME_WAIT during long waits).
Reply call(const Node& node, const std::vector<std::string>& command)
{
    static std::map<std::uint16_t, std::unique_ptr<Client>> cache;
    auto& client = cache[node.resp];
    try {
        if (!client) {
            client = std::make_unique<Client>("127.0.0.1", node.resp);
        }
        return client->execute(command);
    } catch (...) {
        client.reset();
        throw;
    }
}

bool waitFor(const std::function<bool()>& condition, std::chrono::milliseconds timeout = 30s)
{
    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline) {
        if (condition()) {
            return true;
        }
        std::this_thread::sleep_for(20ms);
    }
    return condition();
}

std::string field(const std::string& text, const std::string& name)
{
    // At the start of a line, so "offset" does not match "repl_offset".
    std::size_t at = text.rfind(name + ":", 0) == 0 ? 0 : text.find("\n" + name + ":");
    if (at == std::string::npos) {
        return "";
    }
    if (text[at] == '\n') {
        ++at;
    }
    const std::size_t start = at + name.size() + 1;
    return text.substr(start, text.find('\n', start) - start);
}

std::uint64_t offsetOf(const Node& node)
{
    const std::string value = field(call(node, {"CLUSTER", "REPLICATION"}).text, "repl_offset");
    return value.empty() ? 0 : std::stoull(value);
}

// --- Workloads ----------------------------------------------------------------------

struct Result {
    double opsPerSecond = 0;
    double p50 = 0;
    double p99 = 0;
    std::uint64_t errors = 0;
};

// `clients` threads, each with its own connection to one of `nodes` (round
// robin), each running `perClient` operations produced by `make`.
Result runLoad(const std::vector<Node*>& nodes, int clients, int perClient,
               const std::function<std::vector<std::string>(int client, int i)>& make)
{
    std::vector<std::vector<double>> latencies(static_cast<std::size_t>(clients));
    std::atomic<std::uint64_t> errors{0};
    std::vector<std::thread> threads;
    const auto start = Clock::now();
    for (int c = 0; c < clients; ++c) {
        threads.emplace_back([&, c] {
            Client client("127.0.0.1", nodes[static_cast<std::size_t>(c) % nodes.size()]->resp);
            auto& mine = latencies[static_cast<std::size_t>(c)];
            mine.reserve(static_cast<std::size_t>(perClient));
            for (int i = 0; i < perClient; ++i) {
                const auto command = make(c, i);
                const auto before = Clock::now();
                const Reply reply = client.execute(command);
                mine.push_back(std::chrono::duration<double, std::micro>(Clock::now() - before).count());
                if (reply.type == Reply::Type::Error) {
                    ++errors;
                }
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    const double seconds = secondsSince(start);
    std::vector<double> all;
    for (auto& list : latencies) {
        all.insert(all.end(), list.begin(), list.end());
    }
    Result result;
    result.opsPerSecond = static_cast<double>(all.size()) / seconds;
    result.p50 = percentile(all, 0.50);
    result.p99 = percentile(all, 0.99);
    result.errors = errors.load();
    return result;
}

// Pipelined: batches of `batch` SETs per round trip, one client.
Result runPipelined(const Node& node, int batches, int batch)
{
    Client client("127.0.0.1", node.resp);
    std::uint64_t errors = 0;
    const auto start = Clock::now();
    for (int b = 0; b < batches; ++b) {
        std::vector<std::vector<std::string>> commands;
        for (int i = 0; i < batch; ++i) {
            commands.push_back({"SET", "pipe:" + std::to_string(b * batch + i), "value"});
        }
        for (const Reply& reply : client.executeBatch(commands)) {
            errors += reply.type == Reply::Type::Error ? 1 : 0;
        }
    }
    Result result;
    result.opsPerSecond = static_cast<double>(batches) * batch / secondsSince(start);
    result.errors = errors;
    return result;
}

void row(const std::string& topology, const std::string& workload, const Result& r)
{
    std::cout << "| " << topology << " | " << workload << " | " << std::fixed << std::setprecision(0) << r.opsPerSecond
              << " | " << std::setprecision(1) << r.p50 << " | " << r.p99 << " | " << r.errors << " |\n";
}

const std::string kValue64(64, 'v');
const std::string kValue16k(16 * 1024, 'L');

std::string key(int client, int i)
{
    return "k:" + std::to_string(client) + ":" + std::to_string(i);
}

void workloads(const std::string& topology, const std::vector<Node*>& entry)
{
    constexpr int kOps = 20000;
    const int few = 4000;
    row(topology, "SET 64 B, 1 client", runLoad(entry, 1, kOps, [](int c, int i) {
            return std::vector<std::string>{"SET", key(c, i), kValue64};
        }));
    row(topology, "GET, 1 client", runLoad(entry, 1, kOps, [](int c, int i) {
            return std::vector<std::string>{"GET", key(c, i)};
        }));
    row(topology, "SET 64 B, 8 clients", runLoad(entry, 8, kOps / 4, [](int c, int i) {
            return std::vector<std::string>{"SET", key(c, i), kValue64};
        }));
    row(topology, "GET, 8 clients", runLoad(entry, 8, kOps / 4, [](int c, int i) {
            return std::vector<std::string>{"GET", key(c, i)};
        }));
    row(topology, "80% GET / 20% SET, 8 clients", runLoad(entry, 8, kOps / 4, [](int c, int i) {
            return i % 5 == 0 ? std::vector<std::string>{"SET", key(c, i), kValue64}
                              : std::vector<std::string>{"GET", key(c, i)};
        }));
    row(topology, "DELETE, 8 clients", runLoad(entry, 8, kOps / 4, [](int c, int i) {
            return std::vector<std::string>{"DELETE", key(c, i)};
        }));
    row(topology, "SET 16 KiB, 1 client", runLoad(entry, 1, few, [](int c, int i) {
            return std::vector<std::string>{"SET", "big:" + key(c, i), kValue16k};
        }));
    row(topology, "SET pipelined x100, 1 client", runPipelined(*entry.front(), 200, 100));
}

void header()
{
    std::cout << "| Topology | Workload | ops/s | p50 µs | p99 µs | errors |\n"
              << "|---|---|---:|---:|---:|---:|\n";
}

// --- Topologies -----------------------------------------------------------------------

void singleNode()
{
    std::vector<Node> nodes(1);
    nodes[0] = Node{"single", scratch("single"), nullptr, 0, 0, {}};
    startNode(nodes[0], false);
    workloads("single node, cluster off", {&nodes[0]});
    stopNodes(nodes);
}

void oneNodeCluster()
{
    std::vector<Node> nodes(1);
    nodes[0] = Node{"one", scratch("one"), nullptr, 0, 0, {}};
    startNode(nodes[0], true);
    (void)call(nodes[0], {"CLUSTER", "SETUP"});
    workloads("1-node cluster (all slots local)", {&nodes[0]});
    stopNodes(nodes);
}

std::vector<Node> threePrimaries(const std::string& prefix)
{
    std::vector<Node> nodes(3);
    for (int i = 0; i < 3; ++i) {
        nodes[static_cast<std::size_t>(i)] =
            Node{prefix + std::to_string(i), scratch(prefix + std::to_string(i)), nullptr, 0, 0, {}};
    }
    startNode(nodes[0], true);
    startNode(nodes[1], true, {{"MINIREDIS_CLUSTER_PEERS", nodes[0].busAddress()}});
    startNode(nodes[2], true, {{"MINIREDIS_CLUSTER_PEERS", nodes[0].busAddress()}});
    if (!waitFor([&] { return field(call(nodes[0], {"CLUSTER", "INFO"}).text, "cluster_healthy_nodes") == "3"; })) {
        throw std::runtime_error("the three nodes did not find each other");
    }
    (void)call(nodes[0], {"CLUSTER", "SETUP"});
    for (const Node& node : nodes) {
        if (!waitFor([&] { return field(call(node, {"CLUSTER", "INFO"}).text, "cluster_shard_map_version") == "1"; })) {
            throw std::runtime_error("the shard map did not reach every node");
        }
    }
    return nodes;
}

void sharded()
{
    auto nodes = threePrimaries("shard");
    workloads("3 shards, clients on one node", {&nodes[0]});
    workloads("3 shards, clients spread", {&nodes[0], &nodes[1], &nodes[2]});
    stopNodes(nodes);
}

std::vector<Node> primaryAndReplica(const std::string& prefix, ChildProcess::Environment primaryExtra = {})
{
    std::vector<Node> nodes(2);
    nodes[0] = Node{prefix + "p", scratch(prefix + "p"), nullptr, 0, 0, {}};
    nodes[1] = Node{prefix + "r", scratch(prefix + "r"), nullptr, 0, 0, {}};
    startNode(nodes[0], true, std::move(primaryExtra));
    startNode(nodes[1], true,
              {{"MINIREDIS_CLUSTER_PEERS", nodes[0].busAddress()},
               {"MINIREDIS_CLUSTER_ROLE", "replica"},
               {"MINIREDIS_REPLICA_OF", nodes[0].busAddress()}});
    if (!waitFor([&] { return field(call(nodes[1], {"CLUSTER", "REPLICATION"}).text, "synced") == "1"; })) {
        throw std::runtime_error("the replica did not synchronise");
    }
    return nodes;
}

void replicated()
{
    {
        auto nodes = primaryAndReplica("async");
        workloads("primary + 1 replica, min_replicas 0", {&nodes[0]});
        stopNodes(nodes);
    }
    {
        auto nodes = primaryAndReplica("sync", {{"MINIREDIS_MIN_REPLICAS", "1"}});
        workloads("primary + 1 replica, min_replicas 1", {&nodes[0]});
        stopNodes(nodes);
    }
}

// Writes as fast as 8 clients can, then measures how far the replica is
// behind at the end and how long it takes to catch up.
void replicationLag()
{
    auto nodes = primaryAndReplica("lag");
    constexpr int kClients = 8;
    constexpr int kPerClient = 25000;
    std::atomic<bool> writing{true};
    std::uint64_t maxLag = 0;
    std::thread sampler([&] {
        while (writing.load()) {
            const std::uint64_t primary = offsetOf(nodes[0]);
            const std::uint64_t replica = offsetOf(nodes[1]);
            maxLag = std::max(maxLag, primary > replica ? primary - replica : 0);
            std::this_thread::sleep_for(10ms);
        }
    });
    const auto start = Clock::now();
    const Result writes = runLoad({&nodes[0]}, kClients, kPerClient, [](int c, int i) {
        return std::vector<std::string>{"SET", key(c, i), kValue64};
    });
    const double writeSeconds = secondsSince(start);
    writing = false;
    sampler.join();
    const std::uint64_t target = offsetOf(nodes[0]);
    const std::uint64_t lagAtEnd = target - std::min(target, offsetOf(nodes[1]));
    const auto catchUpStart = Clock::now();
    (void)waitFor([&] { return offsetOf(nodes[1]) >= target; }, 120s);
    const double catchUp = secondsSince(catchUpStart);
    std::cout << "| " << kClients * kPerClient << " SETs (64 B) by " << kClients << " clients | " << std::fixed
              << std::setprecision(0) << writes.opsPerSecond << " | " << maxLag << " | " << lagAtEnd << " | "
              << std::setprecision(1) << catchUp * 1000 << " | "
              << std::setprecision(0) << static_cast<double>(target) / (writeSeconds + catchUp) << " |\n";
    stopNodes(nodes);
}

// Time for a new replica to copy a primary's data set.
void initialSync(int keys, std::size_t valueBytes)
{
    std::vector<Node> nodes(2);
    nodes[0] = Node{"isp", scratch("isp"), nullptr, 0, 0, {}};
    nodes[1] = Node{"isr", scratch("isr"), nullptr, 0, 0, {}};
    startNode(nodes[0], true);
    {
        Client client("127.0.0.1", nodes[0].resp);
        const std::string value(valueBytes, 'x');
        std::vector<std::vector<std::string>> batch;
        for (int i = 0; i < keys; ++i) {
            batch.push_back({"SET", "sync:" + std::to_string(i), value});
            if (batch.size() == 1000) {
                (void)client.executeBatch(batch);
                batch.clear();
            }
        }
        if (!batch.empty()) {
            (void)client.executeBatch(batch);
        }
    }
    const auto start = Clock::now();
    startNode(nodes[1], true,
              {{"MINIREDIS_CLUSTER_PEERS", nodes[0].busAddress()},
               {"MINIREDIS_CLUSTER_ROLE", "replica"},
               {"MINIREDIS_REPLICA_OF", nodes[0].busAddress()}});
    const bool synced =
        waitFor([&] { return field(call(nodes[1], {"CLUSTER", "REPLICATION"}).text, "synced") == "1"; }, 300s);
    const double seconds = secondsSince(start);
    const double megabytes = static_cast<double>(keys) * static_cast<double>(valueBytes) / (1024.0 * 1024.0);
    const auto copied = call(nodes[1], {"DBSIZE"}).integer;
    std::cout << "| " << keys << " keys x " << valueBytes << " B (" << std::fixed << std::setprecision(1) << megabytes
              << " MiB of values) | " << (synced ? "" : "not synced: ") << std::setprecision(2) << seconds << " | "
              << std::setprecision(1) << megabytes / seconds << " | " << copied << " |\n";
    stopNodes(nodes);
}

// Moves a third of the slots (and so about a third of the keys) between
// two primaries of a three-node cluster.
void migration(int keys, std::size_t valueBytes)
{
    auto nodes = threePrimaries("mig");
    {
        Client client("127.0.0.1", nodes[0].resp);
        const std::string value(valueBytes, 'm');
        for (int i = 0; i < keys; i += 100) {
            std::vector<std::string> mset{"MSET"};
            for (int j = i; j < std::min(keys, i + 100); ++j) {
                mset.push_back("{m" + std::to_string(j / 100) + "}:" + std::to_string(j));
                mset.push_back(value);
            }
            (void)client.execute(mset);
        }
    }
    const std::string shards = call(nodes[0], {"CLUSTER", "SHARDS"}).text;
    std::string range;
    std::istringstream lines(shards);
    for (std::string line; std::getline(lines, line);) {
        if (line.find(" " + nodes[0].id + " ") != std::string::npos) {
            range = line.substr(0, line.find(' '));
            break;
        }
    }
    const auto before = call(nodes[0], {"DBSIZE"}).integer;
    const auto start = Clock::now();
    (void)call(nodes[0], {"CLUSTER", "MIGRATE", range, nodes[1].id});
    const bool done = waitFor(
        [&] { return call(nodes[0], {"CLUSTER", "MIGRATIONS"}).text.find("phase=done") != std::string::npos; }, 600s);
    const double seconds = secondsSince(start);
    const double megabytes = static_cast<double>(before) * static_cast<double>(valueBytes) / (1024.0 * 1024.0);
    std::cout << "| " << range << " (" << before << " keys x " << valueBytes << " B) | " << (done ? "" : "not done: ")
              << std::fixed << std::setprecision(2) << seconds << " | " << std::setprecision(0)
              << static_cast<double>(before) / seconds << " | " << std::setprecision(1) << megabytes / seconds
              << " | " << call(nodes[0], {"DBSIZE"}).integer << " |\n";
    stopNodes(nodes);
}

} // namespace

// --replication-overhead N: N alternating rounds of the same write and read
// workloads on a one-node cluster and on a primary with one replica, so
// both see the same machine conditions; one row per round and topology.
void overheadHeader()
{
    std::cout << "| Round | Topology | SET 64 B, 1 client | SET 64 B, 8 clients | GET, 1 client | SET pipelined x100 |"
                 " errors |\n|---:|---|---:|---:|---:|---:|---:|\n";
}

// One row of the overhead comparisons: the same write and read workloads.
void measure(int round, const std::string& topology, Node& entry)
{
    const auto set1 = runLoad({&entry}, 1, 20000, [](int c, int i) {
        return std::vector<std::string>{"SET", key(c, i), kValue64};
    });
    const auto set8 = runLoad({&entry}, 8, 5000, [](int c, int i) {
        return std::vector<std::string>{"SET", key(c, i), kValue64};
    });
    const auto get1 = runLoad({&entry}, 1, 20000, [](int c, int i) {
        return std::vector<std::string>{"GET", key(c, i)};
    });
    const auto piped = runPipelined(entry, 200, 100);
    std::cout << "| " << round << " | " << topology << " | " << std::fixed << std::setprecision(0)
              << set1.opsPerSecond << " | " << set8.opsPerSecond << " | " << get1.opsPerSecond << " | "
              << piped.opsPerSecond << " | " << set1.errors + set8.errors + get1.errors + piped.errors << " |\n"
              << std::flush;
}

// --coordination-overhead N: N alternating rounds on a one-node cluster
// without voters and on a one-node cluster that is its own (single) voter,
// so every write passes the write-lease commit point. Same machine
// conditions for both; one row per round and topology.
void coordinationOverhead(int rounds)
{
    overheadHeader();
    const std::string id(40, 'c');
    for (int round = 1; round <= rounds; ++round) {
        {
            std::vector<Node> nodes(1);
            nodes[0] = Node{"coplain", scratch("coplain"), nullptr, 0, 0, {}};
            startNode(nodes[0], true);
            measure(round, "1-node cluster, no voters", nodes[0]);
            stopNodes(nodes);
        }
        {
            std::vector<Node> nodes(1);
            nodes[0] = Node{"covoter", scratch("covoter"), nullptr, 0, 0, {}};
            startNode(nodes[0], true, {{"MINIREDIS_NODE_ID", id}, {"MINIREDIS_CLUSTER_VOTERS", id}});
            if (!waitFor([&] { return call(nodes[0], {"SET", "warm-up", "x"}).text == "OK"; }, 10s)) {
                throw std::runtime_error("the single-voter node never got its write lease");
            }
            measure(round, "1-node cluster, its own voter (write lease)", nodes[0]);
            stopNodes(nodes);
        }
    }
}

void replicationOverhead(int rounds)
{
    overheadHeader();
    for (int round = 1; round <= rounds; ++round) {
        {
            std::vector<Node> nodes(1);
            nodes[0] = Node{"ovone", scratch("ovone"), nullptr, 0, 0, {}};
            startNode(nodes[0], true);
            measure(round, "1-node cluster", nodes[0]);
            stopNodes(nodes);
        }
        {
            auto nodes = primaryAndReplica("ov");
            measure(round, "primary + 1 replica, min_replicas 0", nodes[0]);
            stopNodes(nodes);
        }
    }
    std::cout << "\n| Load | Write ops/s | Max lag (records) | Lag at end (records) | Catch-up ms | "
                 "Replicated records/s |\n|---|---:|---:|---:|---:|---:|\n";
    for (int round = 1; round <= rounds; ++round) {
        replicationLag();
    }
}

int main(int argc, char** argv)
{
    int overheadRounds = 0;
    int coordinationRounds = 0;
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::string(argv[i]) == "--coordination-overhead") {
            coordinationRounds = std::max(1, std::atoi(argv[i + 1]));
        }
        if (std::string(argv[i]) == "--server") {
            g_server = fs::absolute(argv[i + 1]).make_preferred().string();
        }
        if (std::string(argv[i]) == "--replication-overhead") {
            overheadRounds = std::max(1, std::atoi(argv[i + 1]));
        }
    }
    if (!g_server.empty() && coordinationRounds > 0) {
        try {
            coordinationOverhead(coordinationRounds);
        } catch (const std::exception& error) {
            std::cerr << "benchmark failed: " << error.what() << '\n';
            return 1;
        }
        return 0;
    }
    if (!g_server.empty() && overheadRounds > 0) {
        try {
            replicationOverhead(overheadRounds);
        } catch (const std::exception& error) {
            std::cerr << "benchmark failed: " << error.what() << '\n';
            return 1;
        }
        return 0;
    }
    if (g_server.empty()) {
        std::cerr << "usage: miniredis_cluster_bench --server path/to/MiniRedisTcpServer\n";
        return 2;
    }
    try {
        std::cout << "MiniRedis cluster benchmark (" << MINIREDIS_BENCH_BUILD_TYPE << " build), "
                  << std::thread::hardware_concurrency() << " hardware threads; every node a separate process on "
                  << "loopback, persistence off, 4 workers per node.\n\n";
        std::cout << "## Client workloads\n\n";
        header();
        singleNode();
        oneNodeCluster();
        sharded();
        replicated();

        std::cout << "\n## Replication throughput and lag\n\n"
                  << "| Load | Write ops/s | Max lag (records) | Lag at end (records) | Catch-up ms | "
                     "Replicated records/s |\n|---|---:|---:|---:|---:|---:|\n";
        replicationLag();

        std::cout << "\n## Initial synchronisation (full sync of a new replica)\n\n"
                  << "| Data set | Seconds to synced | MiB/s | Keys on the replica |\n|---|---:|---:|---:|\n";
        initialSync(100000, 256);
        initialSync(20000, 16 * 1024);

        std::cout << "\n## Slot migration\n\n"
                  << "| Slots moved | Seconds | Keys/s | MiB/s | Keys left on source |\n|---|---:|---:|---:|---:|\n";
        migration(150000, 256);
        migration(30000, 16 * 1024);
    } catch (const std::exception& error) {
        std::cerr << "benchmark failed: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
