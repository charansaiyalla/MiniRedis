// Reliability tests: shutdown signals, health checks, the expiry worker's
// heartbeat, restarting servers, fault injection (failing and blocking
// handlers, slow and vanishing clients, connection churn, a full task queue)
// and graceful shutdown of the real server executables on a signal.

#include "client/Client.hpp"
#include "log/Logger.hpp"
#include "net/RespProtocol.hpp"
#include "net/Socket.hpp"
#include "net/TcpClient.hpp"
#include "net/TcpServer.hpp"
#include "net/WireProtocol.hpp"
#include "server/Health.hpp"
#include "server/MiniRedisService.hpp"
#include "server/ShutdownSignal.hpp"
#include "storage/ExpiryWorker.hpp"
#include "storage/StorageEngine.hpp"

#include "support/Process.hpp"
#include "support/TestHarness.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace miniredis::net;
using namespace miniredis::server;
using namespace std::chrono_literals;
using miniredis::client::Client;
using miniredis::processor::Reply;

namespace {

bool waitUntil(const std::function<bool()>& predicate, std::chrono::milliseconds limit = 10s)
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(2ms);
    }
    return predicate();
}

TcpServerConfig testConfig()
{
    TcpServerConfig config;
    config.port = 0;
    config.workerCount = 2;
    config.maxConnections = 64;
    return config;
}

// A gate a handler can block on until the test opens it.
struct Gate {
    std::mutex mutex;
    std::condition_variable changed;
    bool open = false;
    int waiting = 0;
    void wait()
    {
        std::unique_lock lock(mutex);
        ++waiting;
        changed.notify_all();
        changed.wait(lock, [this] { return open; });
    }
    void release()
    {
        const std::lock_guard lock(mutex);
        open = true;
        changed.notify_all();
    }
    bool waitForWaiters(int count)
    {
        std::unique_lock lock(mutex);
        return changed.wait_for(lock, 10s, [&] { return waiting >= count; });
    }
};

// Captures log records for one test.
struct LogCapture {
    LogCapture()
    {
        miniredis::log::logger().setSink([this](std::string_view line) {
            const std::lock_guard lock(mutex);
            lines.emplace_back(line);
        });
    }
    ~LogCapture() { miniredis::log::logger().setSink({}); }
    bool contains(const std::string& text)
    {
        const std::lock_guard lock(mutex);
        for (const auto& line : lines) {
            if (line.find(text) != std::string::npos) {
                return true;
            }
        }
        return false;
    }
    std::mutex mutex;
    std::vector<std::string> lines;
};

// --- Signals ------------------------------------------------------------------------

void signalsSetOnlyAFlag()
{
    ShutdownSignal::install();
    ShutdownSignal::install(); // idempotent
    ShutdownSignal::resetForTesting();
    CHECK(!ShutdownSignal::requested());
    CHECK(ShutdownSignal::reason().empty());

    std::raise(SIGTERM);
    CHECK(ShutdownSignal::requested());
    CHECK(ShutdownSignal::reason() == "SIGTERM");
    std::raise(SIGINT); // the first reason is kept
    CHECK(ShutdownSignal::reason() == "SIGTERM");

    ShutdownSignal::resetForTesting();
    std::raise(SIGINT); // the handler re-armed itself
    CHECK(ShutdownSignal::reason() == "SIGINT");

    ShutdownSignal::resetForTesting();
    ShutdownSignal::request();
    CHECK(ShutdownSignal::reason() == "request");
    ShutdownSignal::resetForTesting();
}

void waitForEndsOnSignalOrCondition()
{
    ShutdownSignal::install();
    ShutdownSignal::resetForTesting();
    CHECK(!ShutdownSignal::waitFor([] { return true; })); // the condition ended it
    std::thread raiser([] {
        std::this_thread::sleep_for(50ms);
        std::raise(SIGTERM);
    });
    const auto start = std::chrono::steady_clock::now();
    CHECK(ShutdownSignal::waitFor([] { return false; }, 5ms));
    CHECK(std::chrono::steady_clock::now() - start < 5s);
    raiser.join();
    ShutdownSignal::resetForTesting();
}

// --- Health -------------------------------------------------------------------------

void healthTakesTheWorstState()
{
    HealthMonitor monitor;
    CHECK(monitor.check().overall == HealthState::Ok);
    monitor.add([] { return ComponentHealth{"a", HealthState::Ok, ""}; });
    monitor.add([] { return ComponentHealth{"b", HealthState::Degraded, "busy"}; });
    HealthReport report = monitor.check();
    CHECK(report.overall == HealthState::Degraded);
    CHECK(report.components.size() == 2);
    monitor.add([]() -> ComponentHealth { throw std::runtime_error("probe bug"); });
    report = monitor.check();
    CHECK(report.overall == HealthState::Down);
    CHECK(report.components.at(2).state == HealthState::Down);
    CHECK(report.components.at(2).detail.find("probe bug") != std::string::npos);
    CHECK(healthStateName(HealthState::Degraded) == "degraded");
}

void databaseProbeTakesTheEngineLock()
{
    MiniRedisService service;
    (void)service.execute("SET a 1");
    const ComponentHealth healthy = databaseProbe(service)();
    CHECK(healthy.name == "database");
    CHECK(healthy.state == HealthState::Ok);
    CHECK(healthy.detail.find("1 entries") != std::string::npos);

    // An engine whose lock is held (here: by a call blocked inside the time
    // source, which runs under the lock) is reported unavailable within the
    // timeout instead of blocking the health check.
    Gate gate;
    std::atomic<bool> block{false};
    miniredis::storage::StorageEngine engine([&] {
        if (block.load()) {
            gate.wait();
        }
        return std::chrono::steady_clock::now();
    });
    engine.set("k", "v");
    block = true;
    std::thread holder([&] { (void)engine.get("k"); });
    CHECK(gate.waitForWaiters(1));
    const auto start = std::chrono::steady_clock::now();
    CHECK(!engine.tryProbe(50ms));
    const auto waited = std::chrono::steady_clock::now() - start;
    CHECK(waited >= 45ms && waited < 2s);
    block = false;
    gate.release();
    holder.join();
    CHECK(engine.tryProbe(50ms) == std::optional<std::size_t>(1));
}

void expiryWorkerHeartbeat()
{
    miniredis::storage::StorageEngine engine;
    miniredis::storage::ExpiryWorker::Options options;
    options.interval = 10ms;
    miniredis::storage::ExpiryWorker worker(engine, options);
    CHECK(waitUntil([&] { return worker.status().sweeps >= 3; }));
    auto status = worker.status();
    CHECK(status.running);
    CHECK(status.failures == 0);
    CHECK(std::chrono::steady_clock::now() - status.lastSweep < 2s);
    worker.stop();
    CHECK(!worker.status().running);

    MiniRedisService service;
    CHECK(waitUntil([&] { return service.expiryStatus().sweeps >= 1; }));
    CHECK(expiryProbe(service)().state == HealthState::Ok);
}

void tcpProbeReflectsTheServer()
{
    MiniRedisService service;
    TcpServerConfig config = testConfig();
    config.maxConnections = 2;
    TcpServer server(serviceLineHandler(service), config);
    const auto probe = tcpServerProbe(server, "tcp");
    CHECK(probe().state == HealthState::Down); // not started
    server.start();
    CHECK(probe().state == HealthState::Ok);
    TcpClient a("127.0.0.1", server.port(), 10'000);
    TcpClient b("127.0.0.1", server.port(), 10'000);
    CHECK(a.request("PING").payload == "PONG");
    CHECK(b.request("PING").payload == "PONG");
    CHECK(probe().state == HealthState::Degraded); // every slot taken
    CHECK(probe().detail.find("2/2 connections") != std::string::npos);
    server.stop();
    CHECK(probe().state == HealthState::Down);
}

// --- Restart ------------------------------------------------------------------------

void serverCanBeReplacedOnTheSamePort()
{
    MiniRedisService service;
    TcpServerConfig config = testConfig();
    std::uint16_t port = 0;
    {
        TcpServer first(makeRespProtocol(config.maxRequestBytes), respServiceHandler(service), config);
        port = first.start();
        Client client("127.0.0.1", port);
        client.set("kept", "yes");
    } // stopped and destroyed, with a client that had connected
    config.port = port;
    TcpServer second(makeRespProtocol(config.maxRequestBytes), respServiceHandler(service), config);
    CHECK(second.start() == port);
    Client client("127.0.0.1", port);
    CHECK(client.get("kept") == std::optional<std::string>("yes")); // the database outlives its servers
}

void stopIsIdempotentAndSafeBeforeStart()
{
    MiniRedisService service;
    TcpServer neverStarted(serviceLineHandler(service), testConfig());
    neverStarted.stop();
    TcpServer server(serviceLineHandler(service), testConfig());
    server.start();
    server.stop();
    server.stop();
    CHECK(!server.running());
}

// --- Fault injection ------------------------------------------------------------------

void failingHandlerIsIsolated()
{
    LogCapture logs;
    std::atomic<int> calls{0};
    TcpServer server(makeRespProtocol(kDefaultMaxRequestBytes),
                     [&](Request& request) -> EncodedReply {
                         ++calls;
                         if (request.at(0) == "BOOM") {
                             throw std::runtime_error("injected failure");
                         }
                         return {encodeRespReply(Reply::simple("OK")), false};
                     },
                     testConfig());
    const std::uint16_t port = server.start();
    Client client("127.0.0.1", port);
    const Reply failed = client.execute({"BOOM"});
    CHECK(failed.type == Reply::Type::Error);
    CHECK(failed.text == "ERR Internal error: injected failure");
    CHECK(client.execute({"OK"}) == Reply::simple("OK")); // same session continues
    CHECK(logs.contains("ERROR [tcp/resp] (thread "));
    CHECK(logs.contains(") Command handler failed: injected failure"));
    CHECK(calls.load() == 2);
}

void blockedWorkersDoNotBlockTheIoThread()
{
    Gate gate;
    TcpServerConfig config = testConfig();
    config.workerCount = 1;
    TcpServer server(makeRespProtocol(kDefaultMaxRequestBytes),
                     [&](Request& request) -> EncodedReply {
                         if (request.at(0) == "BLOCK") {
                             gate.wait();
                         }
                         return {encodeRespReply(Reply::simple("DONE")), false};
                     },
                     config);
    const std::uint16_t port = server.start();
    Socket blocker = Socket::connectTo("127.0.0.1", port);
    CHECK(blocker.sendAll(encodeRespCommand({"BLOCK"})));
    CHECK(gate.waitForWaiters(1)); // the only worker is now stuck

    // The I/O thread still accepts, reads, rejects malformed input and
    // answers it, all without a worker.
    Socket other = Socket::connectTo("127.0.0.1", port);
    other.setReceiveTimeout(5000);
    CHECK(other.sendAll("not resp\r\n"));
    char buffer[256];
    const IoResult result = other.receive(buffer, sizeof(buffer));
    CHECK(result.status == IoStatus::Ok);
    CHECK(std::string(buffer, result.bytes).rfind("-ERR Protocol error", 0) == 0);
    CHECK(server.acceptedConnections() == 2);

    // A valid command waits for the worker, then runs.
    Client client("127.0.0.1", port);
    auto pending = std::async(std::launch::async, [&] { return client.execute({"GET"}); });
    CHECK(pending.wait_for(100ms) == std::future_status::timeout);
    gate.release();
    CHECK(pending.get() == Reply::simple("DONE"));
}

void fullQueueAppliesBackpressure()
{
    Gate gate;
    TcpServerConfig config = testConfig();
    config.workerCount = 1;
    config.taskQueueCapacity = 1;
    std::atomic<int> served{0};
    TcpServer server(makeRespProtocol(kDefaultMaxRequestBytes),
                     [&](Request& request) -> EncodedReply {
                         if (request.at(0) == "BLOCK") {
                             gate.wait();
                         }
                         ++served;
                         return {encodeRespReply(Reply::bulk(request.back())), false};
                     },
                     config);
    const std::uint16_t port = server.start();
    Socket blocker = Socket::connectTo("127.0.0.1", port);
    CHECK(blocker.sendAll(encodeRespCommand({"BLOCK"})));
    CHECK(gate.waitForWaiters(1));
    // Eight more clients with requests: one batch fits in the queue, the
    // rest wait in their connections (the server stops reading them).
    std::vector<std::future<Reply>> replies;
    std::vector<std::unique_ptr<Client>> clients;
    for (int i = 0; i < 8; ++i) {
        clients.push_back(std::make_unique<Client>("127.0.0.1", port));
    }
    for (int i = 0; i < 8; ++i) {
        replies.push_back(std::async(std::launch::async, [&, i] {
            return clients[static_cast<std::size_t>(i)]->execute({"ECHO", std::to_string(i)});
        }));
    }
    CHECK(waitUntil([&] { return server.queuedBatches() == 1; }));
    std::this_thread::sleep_for(50ms);
    CHECK(served.load() == 0);
    CHECK(tcpServerProbe(server, "resp")().state == HealthState::Degraded); // queue full
    gate.release();
    for (int i = 0; i < 8; ++i) {
        CHECK(replies[static_cast<std::size_t>(i)].get() == Reply::bulk(std::to_string(i)));
    }
    CHECK(served.load() == 9);
}

void slowClientDoesNotDelayOthers()
{
    MiniRedisService service;
    TcpServer server(makeRespProtocol(kDefaultMaxRequestBytes), respServiceHandler(service), testConfig());
    const std::uint16_t port = server.start();
    std::atomic<bool> stop{false};
    std::thread slow([&] {
        Socket socket = Socket::connectTo("127.0.0.1", port);
        const std::string request = encodeRespCommand({"SET", "slow", std::string(200, 's')});
        for (std::size_t i = 0; i < request.size() && !stop.load(); ++i) {
            (void)socket.sendAll(std::string_view(&request[i], 1));
            std::this_thread::sleep_for(5ms);
        }
    });
    Client client("127.0.0.1", port);
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 200; ++i) {
        client.increment("fast");
    }
    CHECK(std::chrono::steady_clock::now() - start < 3s);
    stop = true;
    slow.join();
}

void nonReadingClientIsDisconnectedByIdleTimeout()
{
    MiniRedisService service;
    (void)service.execute("SET big " + std::string(256 * 1024, 'b'));
    TcpServerConfig config = testConfig();
    config.idleTimeout = 300ms;
    TcpServer server(makeRespProtocol(kDefaultMaxRequestBytes), respServiceHandler(service), config);
    const std::uint16_t port = server.start();
    Socket stuck = Socket::connectTo("127.0.0.1", port);
    std::string requests;
    for (int i = 0; i < 200; ++i) {
        requests += encodeRespCommand({"GET", "big"}); // ~50 MB of replies, never read
    }
    (void)stuck.sendAll(requests.substr(0, 64 * 1024));
    CHECK(waitUntil([&] { return server.activeConnections() == 1; }));
    Client client("127.0.0.1", port);
    client.ping(); // others are served meanwhile
    client.disconnect();
    CHECK(waitUntil([&] { return server.activeConnections() == 0; }, 15s));
}

void connectionChurnLeaksNothing()
{
    MiniRedisService service;
    TcpServerConfig config = testConfig();
    config.maxConnections = 8;
    TcpServer server(makeRespProtocol(kDefaultMaxRequestBytes), respServiceHandler(service), config);
    const std::uint16_t port = server.start();
    for (int i = 0; i < 300; ++i) {
        Socket socket = Socket::connectTo("127.0.0.1", port);
        if (i % 3 == 0) {
            (void)socket.sendAll(encodeRespCommand({"INCR", "n"}));
        } else if (i % 3 == 1) {
            (void)socket.sendAll("*2\r\n$4\r\nINCR"); // incomplete, then gone
        }
        // i % 3 == 2: connect and leave without a word
    }
    CHECK(waitUntil([&] { return server.activeConnections() == 0; }));
    // Clients that vanish before accept() are never counted.
    CHECK(server.acceptedConnections() + server.rejectedConnections() <= 300);
    // At least a third of the churn reached accept(). How it splits between
    // admitted and refused depends on how fast clients come and go: with 8
    // slots, a client that arrives before departed ones were noticed is
    // refused (Linux connects much faster than Windows, so most are).
    CHECK(server.acceptedConnections() + server.rejectedConnections() >= 100);
    CHECK(server.acceptedConnections() >= config.maxConnections);
    Client client("127.0.0.1", port);
    client.ping();
    CHECK(server.running());
}

// --- Real executables on a signal -------------------------------------------------------

std::string scratchFile(const std::string& name)
{
    return (std::filesystem::temp_directory_path() / ("miniredis_lifecycle_" + name)).string();
}

void tcpServerExecutableShutsDownGracefully()
{
    const std::string output = scratchFile("tcp_server.log");
    miniredis::testing::ChildProcess process(MINIREDIS_TCP_SERVER_EXE, {},
                                             {{"MINIREDIS_TCP_PORT", "0"}, {"MINIREDIS_RESP_PORT", "0"}}, output);
    const std::string started = miniredis::testing::waitForOutput(output, "Press Ctrl+C to stop.");
    CHECK(!started.empty());
    const auto linePort = static_cast<std::uint16_t>(miniredis::testing::portAfter(started, "listening on "));
    const auto respPort = static_cast<std::uint16_t>(miniredis::testing::portAfter(started, "RESP on "));
    CHECK(linePort != 0 && respPort != 0);
    if (linePort == 0 || respPort == 0) {
        return;
    }
    TcpClient line("127.0.0.1", linePort, 10'000);
    Client resp("127.0.0.1", respPort);
    resp.set("k", "v");
    CHECK(line.request("GET k").payload == "v");

    if (!process.interrupt()) {
        std::cout << "    note: Ctrl+Break could not be delivered (no shared console); "
                     "graceful shutdown was not tested here\n";
        return;
    }
    // Each client is told, then the process exits with status 0.
    const Response bye = line.readResponse();
    CHECK(bye.status == ResponseStatus::Bye);
    CHECK(bye.payload == "Server shutting down");
    bool respTold = false;
    try {
        const Reply reply = resp.execute({"PING"});
        respTold = reply.type == Reply::Type::Error && reply.text == "ERR Server shutting down";
    } catch (const miniredis::client::ConnectionError&) {
        respTold = true; // the -ERR was read as the reply to nothing, then the close
    }
    CHECK(respTold);
    CHECK(process.wait(10s) == std::optional<int>(0));
    const std::string log = miniredis::testing::readFile(output);
    CHECK(log.find("Shutdown requested") != std::string::npos);
    CHECK(log.find("Shutdown complete") != std::string::npos);
}

#ifdef MINIREDIS_SERVER_EXE
void httpServerExecutableShutsDownGracefully()
{
    const std::string output = scratchFile("http_server.log");
    miniredis::testing::ChildProcess process(
        MINIREDIS_SERVER_EXE, {}, {{"PORT", "0"}, {"MINIREDIS_TCP_PORT", "0"}, {"MINIREDIS_RESP_PORT", "0"}}, output);
    const std::string started = miniredis::testing::waitForOutput(output, "Press Ctrl+C to stop.");
    CHECK(!started.empty());
    const auto linePort = static_cast<std::uint16_t>(miniredis::testing::portAfter(started, "TCP line protocol on "));
    CHECK(linePort != 0);
    if (linePort == 0) {
        return;
    }
    TcpClient line("127.0.0.1", linePort, 10'000);
    CHECK(line.request("PING").payload == "PONG");
    if (!process.interrupt()) {
        std::cout << "    note: Ctrl+Break could not be delivered (no shared console); "
                     "graceful shutdown was not tested here\n";
        return;
    }
    const Response bye = line.readResponse();
    CHECK(bye.status == ResponseStatus::Bye);
    CHECK(process.wait(10s) == std::optional<int>(0));
    CHECK(miniredis::testing::readFile(output).find("Shutdown complete") != std::string::npos);
}
#endif

void crashedProcessIsReportedNotHung()
{
    const std::string output = scratchFile("crash.log");
    miniredis::testing::ChildProcess process(MINIREDIS_TCP_SERVER_EXE, {},
                                             {{"MINIREDIS_TCP_PORT", "0"}, {"MINIREDIS_RESP_PORT", "0"}}, output);
    const std::string started = miniredis::testing::waitForOutput(output, "Press Ctrl+C to stop.");
    const auto respPort = static_cast<std::uint16_t>(miniredis::testing::portAfter(started, "RESP on "));
    CHECK(respPort != 0);
    if (respPort == 0) {
        return;
    }
    miniredis::client::ClientOptions options;
    options.operationTimeout = 5s;
    Client client("127.0.0.1", respPort, options);
    client.ping();
    process.kill();
    CHECK(process.wait(10s).has_value());
    // The client sees a connection error promptly, never a hang.
    CHECK_THROWS_AS(client.ping(), miniredis::client::ConnectionError);
}

} // namespace

int main()
{
    miniredis::testing::TestList tests = {
        {"signals set only a flag", signalsSetOnlyAFlag},
        {"waitFor ends on a signal or the condition", waitForEndsOnSignalOrCondition},
        {"health takes the worst state", healthTakesTheWorstState},
        {"database probe takes the engine lock", databaseProbeTakesTheEngineLock},
        {"expiry worker heartbeat", expiryWorkerHeartbeat},
        {"TCP probe reflects the server", tcpProbeReflectsTheServer},
        {"server can be replaced on the same port", serverCanBeReplacedOnTheSamePort},
        {"stop is idempotent and safe before start", stopIsIdempotentAndSafeBeforeStart},
        {"failing handler is isolated", failingHandlerIsIsolated},
        {"blocked workers do not block the I/O thread", blockedWorkersDoNotBlockTheIoThread},
        {"full queue applies backpressure", fullQueueAppliesBackpressure},
        {"slow client does not delay others", slowClientDoesNotDelayOthers},
        {"non-reading client is disconnected by the idle timeout", nonReadingClientIsDisconnectedByIdleTimeout},
        {"connection churn leaks nothing", connectionChurnLeaksNothing},
        {"TCP server executable shuts down gracefully", tcpServerExecutableShutsDownGracefully},
        {"crashed process is reported, not hung", crashedProcessIsReportedNotHung},
    };
#ifdef MINIREDIS_SERVER_EXE
    tests.push_back({"HTTP server executable shuts down gracefully", httpServerExecutableShutsDownGracefully});
#endif
    return miniredis::testing::runTests(tests);
}
