// Integration tests for the TCP server: real sockets on 127.0.0.1, ephemeral
// ports (port 0), the real MiniRedisService unless a test needs a special
// line handler. Waits are bounded (client receive timeout, waitUntil), so a
// broken server fails a check instead of hanging; the CTest timeout is the
// last resort.

#include "net/LineProtocol.hpp"
#include "net/Socket.hpp"
#include "net/TcpClient.hpp"
#include "net/TcpServer.hpp"
#include "server/MiniRedisService.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <exception>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace miniredis::net;
using miniredis::processor::CommandStatus;
using miniredis::server::MiniRedisService;
using namespace std::chrono_literals;

namespace {

int g_failedChecks = 0;
std::mutex g_reportMutex;

void reportFailure(const char* expr, const char* file, int line)
{
    const std::lock_guard lock(g_reportMutex);
    ++g_failedChecks;
    std::cerr << "    CHECK failed: " << expr << " (" << file << ':' << line << ")\n";
}

#define CHECK(expr)                                        \
    do {                                                   \
        if (!(expr)) {                                     \
            reportFailure(#expr, __FILE__, __LINE__);      \
        }                                                  \
    } while (false)

#define CHECK_THROWS_AS(expr, exception)                   \
    do {                                                   \
        bool macroCaught = false;                          \
        try {                                              \
            [&] { return expr; }();                        \
        } catch (const exception&) {                       \
            macroCaught = true;                            \
        } catch (...) {                                    \
        }                                                  \
        if (!macroCaught) {                                \
            reportFailure(#expr " throws " #exception, __FILE__, __LINE__); \
        }                                                  \
    } while (false)

constexpr int kClientTimeoutMs = 10'000;

bool waitUntil(const std::function<bool()>& pred, std::chrono::milliseconds limit = 10s)
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!pred()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

TcpServerConfig testConfig()
{
    TcpServerConfig config;
    config.port = 0;
    config.workerCount = 4;
    return config;
}

// A service plus a started server on an ephemeral port.
struct Fixture {
    explicit Fixture(TcpServerConfig config = testConfig())
        : server(serviceLineHandler(service), config), port(server.start())
    {
    }
    std::unique_ptr<TcpClient> connect() const
    {
        return std::make_unique<TcpClient>("127.0.0.1", port, kClientTimeoutMs);
    }

    MiniRedisService service;
    TcpServer server;
    std::uint16_t port;
};

bool isOk(const Response& response, const std::string& payload)
{
    return response.status == ResponseStatus::Ok && response.payload == payload;
}

bool isError(const Response& response)
{
    return response.status == ResponseStatus::Error && !response.payload.empty();
}

// Reads exactly n bytes from a raw socket (blocking, with the client timeout).
std::string readBytes(TcpClient& client, std::size_t n)
{
    std::string data;
    char buffer[4096];
    while (data.size() < n) {
        const IoResult result = client.socket().receive(buffer, std::min(sizeof(buffer), n - data.size()));
        if (result.status != IoStatus::Ok) {
            break;
        }
        data.append(buffer, result.bytes);
    }
    return data;
}

// --- Lifecycle ----------------------------------------------------------------------

void startAndStop()
{
    MiniRedisService service;
    TcpServer server(serviceLineHandler(service), testConfig());
    CHECK(!server.running());
    CHECK(server.port() == 0);
    const std::uint16_t port = server.start();
    CHECK(port != 0);
    CHECK(server.port() == port);
    CHECK(server.running());
    CHECK(server.workerCount() == 4);
    server.stop();
    CHECK(!server.running());
    CHECK_THROWS_AS(TcpClient("127.0.0.1", port, 2000), NetworkError);
}

void ephemeralPortsAndBindFailure()
{
    Fixture first;
    Fixture second;
    CHECK(first.port != second.port);
    TcpServerConfig taken = testConfig();
    taken.port = first.port;
    MiniRedisService service;
    TcpServer clash(serviceLineHandler(service), taken);
    CHECK_THROWS_AS(clash.start(), NetworkError);
    CHECK(!clash.running());
}

void invalidConfigurationIsRejected()
{
    MiniRedisService service;
    auto withConfig = [&](const std::function<void(TcpServerConfig&)>& change) {
        TcpServerConfig config = testConfig();
        change(config);
        return TcpServer(serviceLineHandler(service), config);
    };
    CHECK_THROWS_AS(withConfig([](TcpServerConfig& c) { c.maxConnections = 0; }), std::invalid_argument);
    CHECK_THROWS_AS(withConfig([](TcpServerConfig& c) { c.maxLineBytes = 1; }), std::invalid_argument);
    CHECK_THROWS_AS(withConfig([](TcpServerConfig& c) { c.host.clear(); }), std::invalid_argument);
    CHECK_THROWS_AS(TcpServer(LineHandler{}, testConfig()), std::invalid_argument);
    TcpServerConfig badHost = testConfig();
    badHost.host = "no-such-host.invalid";
    TcpServer server(serviceLineHandler(service), badHost);
    CHECK_THROWS_AS(server.start(), NetworkError);
}

void startTwiceAndStopTwice()
{
    Fixture fixture;
    CHECK_THROWS_AS(fixture.server.start(), std::logic_error);
    fixture.server.stop();
    fixture.server.stop(); // idempotent
    CHECK(!fixture.server.running());
    MiniRedisService service;
    TcpServer neverStarted(serviceLineHandler(service), testConfig());
    neverStarted.stop(); // nothing to do
    // Concurrent stop() calls are safe too.
    Fixture other;
    std::thread a([&] { other.server.stop(); });
    std::thread b([&] { other.server.stop(); });
    a.join();
    b.join();
    CHECK(!other.server.running());
}

// --- Commands and protocol ------------------------------------------------------------

void singleClientCommands()
{
    Fixture fixture;
    auto client = fixture.connect();
    CHECK(isOk(client->request("SET username Charan"), "OK"));
    CHECK(isOk(client->request("GET username"), "Charan"));
    CHECK(isOk(client->request("EXISTS username"), "1"));
    CHECK(isOk(client->request("INCR visits"), "1"));
    CHECK(isOk(client->request("INCR visits"), "2"));
    CHECK(isOk(client->request("DELETE username"), "1"));
    CHECK(isOk(client->request("GET username"), "(nil)"));
    CHECK(isOk(client->request("SET greeting   hello  world"), "OK"));
    CHECK(isOk(client->request("GET greeting"), "  hello  world"));
    CHECK(isOk(client->request("SIZE"), "2"));
}

void exactBytesOnTheWire()
{
    Fixture fixture;
    auto client = fixture.connect();
    client->sendRaw("SET k Charan\nGET k\nGET missing\nINCR k\n");
    const std::string expected = "OK 2\r\nOK\r\nOK 6\r\nCharan\r\nOK 5\r\n(nil)\r\n"
                                 "ERR 43\r\nValue is not an integer or is out of range.\r\n";
    CHECK(readBytes(*client, expected.size()) == expected);
}

void lfAndCrlfTerminators()
{
    Fixture fixture;
    auto client = fixture.connect();
    client->sendRaw("SET a 1\r\nSET b 2\nGET a\r\nGET b\n");
    CHECK(isOk(client->readResponse(), "OK"));
    CHECK(isOk(client->readResponse(), "OK"));
    CHECK(isOk(client->readResponse(), "1"));
    CHECK(isOk(client->readResponse(), "2"));
    // Only one CR is a terminator; a second one is part of the value.
    client->sendRaw("SET c x\r\r\nGET c\n");
    CHECK(isOk(client->readResponse(), "OK"));
    CHECK(isOk(client->readResponse(), "x\r"));
}

void errorsKeepTheSessionOpen()
{
    Fixture fixture;
    auto client = fixture.connect();
    const Response empty = client->request("");
    CHECK(empty.status == ResponseStatus::Error);
    CHECK(empty.payload == "Empty command. Type HELP for a list of commands.");
    CHECK(isError(client->request("   ")));
    CHECK(isError(client->request("FLY away")));
    CHECK(isError(client->request("GET")));
    CHECK(isError(client->request("SET onlykey")));
    CHECK(isError(client->request("EXPIRE k notanumber")));
    CHECK(isOk(client->request("SET still works"), "OK"));
    CHECK_THROWS_AS(client->request("GET a\nGET b"), std::invalid_argument);
}

void multiLinePayloads()
{
    Fixture fixture;
    auto client = fixture.connect();
    CHECK(isOk(client->request("MSET a 1 b 2"), "OK"));
    CHECK(isOk(client->request("MGET a b c"), "1) 1\n2) 2\n3) (nil)"));
    const Response info = client->request("INFO");
    CHECK(info.status == ResponseStatus::Ok);
    CHECK(info.payload.find("keys:2") != std::string::npos);
    CHECK(info.payload.find('\n') != std::string::npos);
    const Response help = client->request("HELP");
    CHECK(help.status == ResponseStatus::Ok && help.payload.find("EXPIRE") != std::string::npos);
    CHECK(isOk(client->request("SIZE"), "2")); // still in step after long payloads
}

void fragmentedRequests()
{
    Fixture fixture;
    auto client = fixture.connect();
    for (const char* piece : {"SE", "T fr", "ag value", "\r", "\nGET", " frag", "\n"}) {
        client->sendRaw(piece);
        std::this_thread::sleep_for(5ms);
    }
    CHECK(isOk(client->readResponse(), "OK"));
    CHECK(isOk(client->readResponse(), "value"));
}

void pipelinedRequestsStayInOrder()
{
    Fixture fixture;
    auto client = fixture.connect();
    constexpr int kCommands = 1000; // several worker batches
    std::string stream;
    for (int i = 0; i < kCommands; ++i) {
        stream += "INCR counter\n";
    }
    client->sendRaw(stream);
    bool inOrder = true;
    for (int i = 1; i <= kCommands; ++i) {
        inOrder = isOk(client->readResponse(), std::to_string(i)) && inOrder;
    }
    CHECK(inOrder);
}

void arbitrarySplitsOfAPipeline()
{
    Fixture fixture;
    auto client = fixture.connect();
    std::string stream;
    for (int i = 0; i < 300; ++i) {
        stream += "SET key" + std::to_string(i) + " value" + std::to_string(i) + (i % 2 ? "\r\n" : "\n");
        stream += "GET key" + std::to_string(i) + "\n";
    }
    std::mt19937 random(7);
    std::uniform_int_distribution<std::size_t> chunk(1, 40);
    for (std::size_t pos = 0; pos < stream.size();) {
        const std::size_t n = std::min(chunk(random), stream.size() - pos);
        client->sendRaw(std::string_view(stream).substr(pos, n));
        pos += n;
    }
    bool correct = true;
    for (int i = 0; i < 300; ++i) {
        correct = isOk(client->readResponse(), "OK") && correct;
        correct = isOk(client->readResponse(), "value" + std::to_string(i)) && correct;
    }
    CHECK(correct);
}

void largeValuesRoundTrip()
{
    Fixture fixture;
    auto client = fixture.connect();
    std::string value(900 * 1024, 'v'); // within the 1 MiB line limit
    for (std::size_t i = 0; i < value.size(); i += 997) {
        value[i] = static_cast<char>('a' + static_cast<char>(i % 26));
    }
    CHECK(isOk(client->request("SET big " + value), "OK"));
    CHECK(isOk(client->request("GET big"), value));
    // A multi-megabyte response must arrive whole even if the client reads
    // it slowly (the server's send buffer fills: partial sends).
    CHECK(isOk(client->request("MSET b1 " + value), "OK"));
    CHECK(isOk(client->request("MSET b2 " + value), "OK"));
    CHECK(isOk(client->request("MSET b3 " + value), "OK"));
    client->sendRaw("MGET big b1 b2 b3\n");
    std::this_thread::sleep_for(200ms);
    const Response all = client->readResponse();
    CHECK(all.status == ResponseStatus::Ok);
    CHECK(all.payload.size() == 4 * value.size() + 4 * 3 + 3);
    CHECK(all.payload.rfind("4) " + value) == all.payload.size() - value.size() - 3);
}

void lineAtTheLimitIsAccepted()
{
    TcpServerConfig config = testConfig();
    config.maxLineBytes = 64;
    Fixture fixture(config);
    auto client = fixture.connect();
    const std::string line = "SET k " + std::string(58, 'x'); // exactly 64 bytes
    CHECK(line.size() == 64);
    CHECK(isOk(client->request(line), "OK"));
    CHECK(isOk(client->request("GET k"), std::string(58, 'x')));
}

void oversizedLineIsRejected()
{
    TcpServerConfig config = testConfig();
    config.maxLineBytes = 64;
    Fixture fixture(config);
    auto other = fixture.connect();
    auto client = fixture.connect();
    // Lines before the oversized one are answered, then ERR, then close.
    client->sendRaw("SET before 1\nGET before\nSET k " + std::string(100, 'x') + "\nSET after 1\n");
    CHECK(isOk(client->readResponse(), "OK"));
    CHECK(isOk(client->readResponse(), "1"));
    const Response rejected = client->readResponse();
    CHECK(rejected.status == ResponseStatus::Error);
    CHECK(rejected.payload.find("too long") != std::string::npos);
    CHECK(client->waitForClose());
    CHECK(fixture.service.execute("EXISTS after").message == "0");
    // An unterminated oversized line is rejected too, without waiting for LF.
    auto third = fixture.connect();
    third->sendRaw(std::string(200, 'y'));
    CHECK(third->readResponse().status == ResponseStatus::Error);
    CHECK(third->waitForClose());
    CHECK(isOk(other->request("GET before"), "1")); // others unaffected
}

// --- Sessions -----------------------------------------------------------------------

void quitAndExitEndOnlyThatSession()
{
    Fixture fixture;
    auto quitter = fixture.connect();
    auto exiter = fixture.connect();
    auto stayer = fixture.connect();
    CHECK(isOk(quitter->request("SET shared 1"), "OK"));
    const Response bye = quitter->request("QUIT");
    CHECK(bye.status == ResponseStatus::Bye && bye.payload == "Session closed.");
    CHECK(quitter->waitForClose());
    const Response exitBye = exiter->request("exit");
    CHECK(exitBye.status == ResponseStatus::Bye && exitBye.payload == "Exiting MiniRedis.");
    CHECK(exiter->waitForClose());
    CHECK(fixture.server.running());
    CHECK(isOk(stayer->request("GET shared"), "1"));
    CHECK(waitUntil([&] { return fixture.server.activeConnections() == 1; }));
    auto newcomer = fixture.connect();
    CHECK(isOk(newcomer->request("GET shared"), "1"));
}

void linesAfterQuitAreNotRun()
{
    Fixture fixture;
    auto client = fixture.connect();
    client->sendRaw("SET before 1\nQUIT\nSET after 1\n");
    CHECK(isOk(client->readResponse(), "OK"));
    CHECK(client->readResponse().status == ResponseStatus::Bye);
    CHECK(client->waitForClose());
    CHECK(fixture.service.execute("EXISTS before").message == "1");
    CHECK(fixture.service.execute("EXISTS after").message == "0");
}

// A web page can make a browser send an HTTP request to this port, with
// commands in its body. The request line closes the connection before any
// later line runs.
void httpRequestsAreRefused()
{
    Fixture fixture;
    {
        auto client = fixture.connect();
        client->sendRaw("POST / HTTP/1.1\r\nHost: 127.0.0.1:6380\r\nContent-Length: 13\r\n\r\nSET hijack 1\n");
        CHECK(client->readResponse().status == ResponseStatus::Bye);
        CHECK(client->waitForClose());
    }
    {
        auto client = fixture.connect();
        client->sendRaw("Host: localhost\r\nSET hijack 2\n");
        CHECK(client->readResponse().status == ResponseStatus::Bye);
        CHECK(client->waitForClose());
    }
    CHECK(fixture.service.execute("EXISTS hijack").message == "0");
    // Ordinary commands that merely start like a method still work.
    auto client = fixture.connect();
    client->sendRaw("SET get 1\nGET get\n");
    CHECK(isOk(client->readResponse(), "OK"));
    CHECK(isOk(client->readResponse(), "1"));
}

void incompleteCommandAtDisconnectIsDiscarded()
{
    Fixture fixture;
    {
        auto client = fixture.connect();
        CHECK(isOk(client->request("SET complete 1"), "OK"));
        client->sendRaw("SET partial 1"); // no line break
        std::this_thread::sleep_for(50ms);
    } // closed
    CHECK(waitUntil([&] { return fixture.server.activeConnections() == 0; }));
    CHECK(fixture.service.execute("EXISTS complete").message == "1");
    CHECK(fixture.service.execute("EXISTS partial").message == "0");
}

void halfClosedClientIsStillAnswered()
{
    Fixture fixture;
    auto client = fixture.connect();
    client->sendRaw("SET a 1\nGET a\nINCR a\nGET partial-line-without-break");
    client->shutdownSend();
    CHECK(isOk(client->readResponse(), "OK"));
    CHECK(isOk(client->readResponse(), "1"));
    CHECK(isOk(client->readResponse(), "2"));
    CHECK(client->waitForClose());
    CHECK(waitUntil([&] { return fixture.server.activeConnections() == 0; }));
}

void abruptDisconnectsDoNotHurtTheServer()
{
    Fixture fixture;
    CHECK(isOk(fixture.connect()->request("SET big " + std::string(800 * 1024, 'z')), "OK"));
    for (int i = 0; i < 20; ++i) {
        auto client = fixture.connect();
        client->sendRaw("MGET big big big big\nMGET big big big big\n");
        client->close(); // without reading: the server's sends fail
    }
    CHECK(waitUntil([&] { return fixture.server.activeConnections() == 0; }));
    auto survivor = fixture.connect();
    CHECK(isOk(survivor->request("EXISTS big"), "1"));
}

// --- Concurrency ----------------------------------------------------------------------

void manyConcurrentClients()
{
    Fixture fixture;
    constexpr int kClients = 24;
    constexpr int kOps = 200;
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int c = 0; c < kClients; ++c) {
        threads.emplace_back([&, c] {
            try {
                auto client = fixture.connect();
                for (int i = 0; i < kOps; ++i) {
                    const std::string key = "c" + std::to_string(c) + "_" + std::to_string(i);
                    if (!isOk(client->request("SET " + key + " " + std::to_string(i)), "OK") ||
                        !isOk(client->request("GET " + key), std::to_string(i))) {
                        ++failures;
                    }
                }
            } catch (const std::exception&) {
                ++failures;
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    CHECK(failures.load() == 0);
    CHECK(fixture.service.execute("SIZE").message == std::to_string(kClients * kOps));
    CHECK(fixture.server.commandsProcessed() >= static_cast<std::uint64_t>(2 * kClients * kOps));
}

void concurrentIncrementsAreExact()
{
    Fixture fixture;
    constexpr int kClients = 8;
    constexpr int kIncrements = 500;
    std::vector<std::thread> threads;
    std::atomic<int> failures{0};
    for (int c = 0; c < kClients; ++c) {
        threads.emplace_back([&] {
            try {
                auto client = fixture.connect();
                std::string stream;
                for (int i = 0; i < kIncrements; ++i) {
                    stream += "INCR shared\n";
                }
                client->sendRaw(stream); // pipelined
                long long last = 0;
                for (int i = 0; i < kIncrements; ++i) {
                    const Response r = client->readResponse();
                    const long long value = std::stoll(r.payload);
                    if (r.status != ResponseStatus::Ok || value <= last) {
                        ++failures; // a client's own increments are ordered
                    }
                    last = value;
                }
            } catch (const std::exception&) {
                ++failures;
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    CHECK(failures.load() == 0);
    CHECK(fixture.service.execute("GET shared").message == std::to_string(kClients * kIncrements));
}

void sharesTheDatabaseWithOtherFrontEnds()
{
    // The HTTP API and the TCP server share one MiniRedisService; here the
    // service is called directly, as the HTTP server does.
    Fixture fixture;
    auto client = fixture.connect();
    CHECK(isOk(client->request("SET fromTcp 1"), "OK"));
    CHECK(fixture.service.execute("GET fromTcp").message == "1");
    (void)fixture.service.execute("SET fromHttp 2");
    CHECK(isOk(client->request("GET fromHttp"), "2"));
    CHECK(fixture.service.listKeys(10).total == 2);
}

void idleConnectionsDoNotOccupyWorkers()
{
    TcpServerConfig config = testConfig();
    config.workerCount = 2;
    Fixture fixture(config);
    std::vector<std::unique_ptr<TcpClient>> idle;
    for (int i = 0; i < 50; ++i) {
        idle.push_back(fixture.connect());
    }
    CHECK(waitUntil([&] { return fixture.server.activeConnections() == 50; }));
    auto active = fixture.connect();
    CHECK(isOk(active->request("SET k v"), "OK")); // served at once
    bool allServed = true;
    for (auto& client : idle) {
        allServed = isOk(client->request("GET k"), "v") && allServed;
    }
    CHECK(allServed);
}

void fullWorkerQueueAppliesBackpressure()
{
    // One worker, room for one waiting task, a slow handler, many clients
    // pipelining: requests wait for the queue, none is lost or reordered.
    MiniRedisService service;
    const LineHandler inner = serviceLineHandler(service);
    TcpServerConfig config = testConfig();
    config.workerCount = 1;
    config.taskQueueCapacity = 1;
    TcpServer server([&inner](const std::string& line) {
        // ~100 us of work (a spin: sleeps are far coarser on some systems).
        const auto until = std::chrono::steady_clock::now() + 100us;
        while (std::chrono::steady_clock::now() < until) {
        }
        return inner(line);
    }, config);
    const std::uint16_t port = server.start();
    constexpr int kClients = 12;
    constexpr int kPerClient = 40;
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int c = 0; c < kClients; ++c) {
        threads.emplace_back([&, c] {
            try {
                TcpClient client("127.0.0.1", port, kClientTimeoutMs);
                std::string stream;
                for (int i = 0; i < kPerClient; ++i) {
                    stream += "INCR client" + std::to_string(c) + "\n";
                }
                client.sendRaw(stream);
                for (int i = 1; i <= kPerClient; ++i) {
                    if (!isOk(client.readResponse(), std::to_string(i))) {
                        ++failures;
                    }
                }
            } catch (const std::exception&) {
                ++failures;
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    CHECK(failures.load() == 0);
}

void clientThatNeverReadsDoesNotBlockOthers()
{
    Fixture fixture;
    CHECK(isOk(fixture.connect()->request("SET big " + std::string(512 * 1024, 'q')), "OK"));
    const auto memoryBefore = miniredis::server::processMemoryBytes();
    auto greedy = fixture.connect();
    std::string stream;
    for (int i = 0; i < 400; ++i) {
        stream += "GET big\n"; // ~200 MB of responses it will never read
    }
    std::thread sender([&] {
        try {
            greedy->sendRaw(stream); // may block once the server stops reading
        } catch (const std::exception&) {
        }
    });
    std::this_thread::sleep_for(200ms);
    auto polite = fixture.connect();
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 20; ++i) {
        CHECK(isOk(polite->request("INCR polite"), std::to_string(i + 1)));
    }
    CHECK(std::chrono::steady_clock::now() - start < 5s);
    // The server stopped producing responses for the greedy client once a
    // megabyte was waiting: it did not buffer 200 MB.
    const auto memoryAfter = miniredis::server::processMemoryBytes();
    if (memoryBefore && memoryAfter && *memoryAfter > *memoryBefore) {
        CHECK(*memoryAfter - *memoryBefore < 64U * 1024 * 1024);
    }
    greedy->socket().shutdownBoth();
    sender.join();
    greedy.reset();
    CHECK(waitUntil([&] { return fixture.server.activeConnections() == 1; }));
}

// --- Limits and timeouts --------------------------------------------------------------

void connectionLimitIsEnforced()
{
    TcpServerConfig config = testConfig();
    config.maxConnections = 3;
    Fixture fixture(config);
    std::vector<std::unique_ptr<TcpClient>> clients;
    for (int i = 0; i < 3; ++i) {
        clients.push_back(fixture.connect());
        CHECK(isOk(clients.back()->request("SIZE"), "0"));
    }
    auto refused = fixture.connect(); // TCP accepts; the server says no
    const Response busy = refused->readResponse();
    CHECK(busy.status == ResponseStatus::Error);
    CHECK(busy.payload.find("connection limit") != std::string::npos);
    CHECK(refused->waitForClose());
    CHECK(fixture.server.rejectedConnections() == 1);
    CHECK(fixture.server.activeConnections() == 3);
    // Closing a connection frees its slot.
    clients.front().reset();
    CHECK(waitUntil([&] { return fixture.server.activeConnections() == 2; }));
    auto admitted = fixture.connect();
    CHECK(isOk(admitted->request("SIZE"), "0"));
    CHECK(fixture.server.acceptedConnections() == 4);
}

void slotsAreReleasedWhicheverWayAConnectionEnds()
{
    TcpServerConfig config = testConfig();
    config.maxConnections = 4;
    config.maxLineBytes = 32;
    Fixture fixture(config);
    // These clients never close their side, so each round also waits out the
    // server's linger time (about a second).
    for (int round = 0; round < 2; ++round) {
        auto quitter = fixture.connect();
        auto closer = fixture.connect();
        auto overflower = fixture.connect();
        auto halfCloser = fixture.connect();
        CHECK(quitter->request("QUIT").status == ResponseStatus::Bye);
        closer->close();
        overflower->sendRaw(std::string(100, 'x') + "\n");
        halfCloser->shutdownSend();
        CHECK(waitUntil([&] { return fixture.server.activeConnections() == 0; }));
    }
    CHECK(fixture.server.rejectedConnections() == 0);
}

void idleTimeoutClosesQuietClients()
{
    TcpServerConfig config = testConfig();
    config.idleTimeout = 300ms;
    Fixture fixture(config);
    auto quiet = fixture.connect();
    auto busy = fixture.connect();
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < 800ms) {
        CHECK(isOk(busy->request("SIZE"), "0"));
        std::this_thread::sleep_for(50ms);
    }
    const Response bye = quiet->readResponse();
    CHECK(bye.status == ResponseStatus::Bye && bye.payload.find("Idle timeout") != std::string::npos);
    CHECK(quiet->waitForClose());
    CHECK(isOk(busy->request("SIZE"), "0")); // kept alive by its traffic
}

void idleTimeoutDropsAClientThatNeverReads()
{
    // Its responses pile up unread: the idle timeout (no bytes moving in
    // either direction) ends it, so it cannot hold its slot forever.
    TcpServerConfig config = testConfig();
    config.idleTimeout = 300ms;
    Fixture fixture(config);
    CHECK(isOk(fixture.connect()->request("SET big " + std::string(512 * 1024, 'q')), "OK"));
    auto greedy = fixture.connect();
    CHECK(waitUntil([&] { return fixture.server.activeConnections() == 1; }));
    // About 200 MB of responses: more than the operating system buffers for
    // the client (Windows took about 96 MB on loopback), so sending stalls.
    std::string stream;
    for (int i = 0; i < 400; ++i) {
        stream += "GET big\n";
    }
    greedy->sendRaw(stream);
    CHECK(waitUntil([&] { return fixture.server.activeConnections() == 0; }, 5s));
    auto other = fixture.connect();
    CHECK(isOk(other->request("EXISTS big"), "1"));
}

void slowReaderIsNotIdle()
{
    // A client that keeps reading a large response is making progress.
    // The response (about 43 MB) must outlast what the operating system
    // buffers on loopback (Linux takes the whole of a 5 MB one at once), so
    // the server is still sending while the client reads: once every byte is
    // in the kernel, the server cannot see the client read, and a client that
    // then sends nothing is idle. The server sees progress only when the
    // socket accepts more bytes, which on Linux comes in bursts (about 0.4 s
    // apart at this reading speed), so the timeout is the smallest one a user
    // can configure, 1 s, not a shorter one.
    TcpServerConfig config = testConfig();
    config.idleTimeout = 1s;
    Fixture fixture(config);
    auto client = fixture.connect();
    CHECK(isOk(client->request("SET big " + std::string(900 * 1024, 'r')), "OK"));
    std::string mget = "MGET";
    for (int i = 0; i < 48; ++i) {
        mget += " big";
    }
    client->sendRaw(mget + "\n");
    std::string received;
    char buffer[16 * 1024];
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < 2500ms) {
        const IoResult result = client->socket().receive(buffer, sizeof(buffer));
        if (result.status != IoStatus::Ok) {
            break;
        }
        received.append(buffer, result.bytes);
        std::this_thread::sleep_for(5ms); // about 3 MB/s
    }
    CHECK(received.rfind("BYE", 0) == std::string::npos); // not cut off at the start
    CHECK(fixture.server.activeConnections() == 1);
}

void refusedClientThatSendsFirstStillGetsTheError()
{
    TcpServerConfig config = testConfig();
    config.maxConnections = 1;
    Fixture fixture(config);
    auto holder = fixture.connect();
    CHECK(isOk(holder->request("SIZE"), "0"));
    bool allGotIt = true;
    for (int i = 0; i < 10; ++i) {
        auto refused = fixture.connect();
        refused->sendRaw(std::string(20'000, 'x') + "\nSET k v\n"); // unread input at the server
        std::this_thread::sleep_for(20ms);
        const Response busy = refused->readResponse();
        allGotIt = busy.status == ResponseStatus::Error && busy.payload.find("connection limit") != std::string::npos &&
                   allGotIt;
    }
    CHECK(allGotIt);
    CHECK(fixture.service.execute("EXISTS k").message == "0");
    CHECK(fixture.server.rejectedConnections() == 10);
}

// --- Shutdown -------------------------------------------------------------------------

void stopSaysByeToConnectedClients()
{
    Fixture fixture;
    std::vector<std::unique_ptr<TcpClient>> clients;
    for (int i = 0; i < 10; ++i) {
        clients.push_back(fixture.connect());
        CHECK(isOk(clients.back()->request("INCR n"), std::to_string(i + 1)));
    }
    const auto start = std::chrono::steady_clock::now();
    fixture.server.stop();
    CHECK(std::chrono::steady_clock::now() - start < 5s);
    bool allGotBye = true;
    for (auto& client : clients) {
        const Response bye = client->readResponse();
        allGotBye = bye.status == ResponseStatus::Bye && bye.payload == "Server shutting down" && allGotBye;
        allGotBye = client->waitForClose() && allGotBye;
    }
    CHECK(allGotBye);
    CHECK(fixture.server.activeConnections() == 0);
}

void stopFinishesCommandsInProgress()
{
    MiniRedisService service;
    std::atomic<bool> started{false};
    TcpServer server([&](const std::string& line) {
        started = true;
        std::this_thread::sleep_for(300ms);
        return serviceLineHandler(service)(line);
    }, testConfig());
    const std::uint16_t port = server.start();
    TcpClient client("127.0.0.1", port, kClientTimeoutMs);
    client.sendRaw("SET slow done\n");
    CHECK(waitUntil([&] { return started.load(); }));
    server.stop(); // waits for the running command
    CHECK(isOk(client.readResponse(), "OK"));
    CHECK(client.readResponse().status == ResponseStatus::Bye);
    CHECK(service.execute("GET slow").message == "done");
}

void stoppingTcpLeavesTheServiceRunning()
{
    MiniRedisService service;
    {
        TcpServer first(serviceLineHandler(service), testConfig());
        TcpClient client("127.0.0.1", first.start(), kClientTimeoutMs);
        CHECK(isOk(client.request("SET survives yes"), "OK"));
        first.stop();
    }
    // The service (and so the HTTP API that uses it) keeps working, and a new
    // TCP server can serve the same data.
    CHECK(service.execute("GET survives").message == "yes");
    TcpServer second(serviceLineHandler(service), testConfig());
    TcpClient client("127.0.0.1", second.start(), kClientTimeoutMs);
    CHECK(isOk(client.request("GET survives"), "yes"));
}

void handlerExceptionsBecomeErrors()
{
    TcpServer server([](const std::string& line) -> Response {
        if (line == "boom") {
            throw std::runtime_error("kaboom");
        }
        return {ResponseStatus::Ok, line};
    }, testConfig());
    TcpClient client("127.0.0.1", server.start(), kClientTimeoutMs);
    const Response failed = client.request("boom");
    CHECK(failed.status == ResponseStatus::Error && failed.payload == "Internal error: kaboom");
    CHECK(isOk(client.request("echo"), "echo"));
}

void destructorStopsARunningServer()
{
    MiniRedisService service;
    std::uint16_t port = 0;
    std::unique_ptr<TcpClient> client;
    {
        TcpServer server(serviceLineHandler(service), testConfig());
        port = server.start();
        client = std::make_unique<TcpClient>("127.0.0.1", port, kClientTimeoutMs);
        CHECK(isOk(client->request("SIZE"), "0"));
    } // ~TcpServer
    CHECK(client->readResponse().status == ResponseStatus::Bye);
    CHECK_THROWS_AS(TcpClient("127.0.0.1", port, 2000), NetworkError);
}

} // namespace

int main()
{
    const std::vector<std::pair<const char*, std::function<void()>>> tests = {
        {"start and stop", startAndStop},
        {"ephemeral ports and bind failure", ephemeralPortsAndBindFailure},
        {"invalid configuration is rejected", invalidConfigurationIsRejected},
        {"start twice and stop twice", startTwiceAndStopTwice},
        {"single client commands", singleClientCommands},
        {"exact bytes on the wire", exactBytesOnTheWire},
        {"LF and CRLF terminators", lfAndCrlfTerminators},
        {"errors keep the session open", errorsKeepTheSessionOpen},
        {"multi-line payloads", multiLinePayloads},
        {"fragmented requests", fragmentedRequests},
        {"pipelined requests stay in order", pipelinedRequestsStayInOrder},
        {"arbitrary splits of a pipeline", arbitrarySplitsOfAPipeline},
        {"large values and partial sends", largeValuesRoundTrip},
        {"line at the limit is accepted", lineAtTheLimitIsAccepted},
        {"oversized line is rejected", oversizedLineIsRejected},
        {"QUIT and EXIT end only that session", quitAndExitEndOnlyThatSession},
        {"lines after QUIT are not run", linesAfterQuitAreNotRun},
        {"HTTP requests are refused", httpRequestsAreRefused},
        {"incomplete command at disconnect is discarded", incompleteCommandAtDisconnectIsDiscarded},
        {"half-closed client is still answered", halfClosedClientIsStillAnswered},
        {"abrupt disconnects do not hurt the server", abruptDisconnectsDoNotHurtTheServer},
        {"many concurrent clients", manyConcurrentClients},
        {"concurrent increments are exact", concurrentIncrementsAreExact},
        {"shares the database with other front ends", sharesTheDatabaseWithOtherFrontEnds},
        {"idle connections do not occupy workers", idleConnectionsDoNotOccupyWorkers},
        {"full worker queue applies backpressure", fullWorkerQueueAppliesBackpressure},
        {"client that never reads does not block others", clientThatNeverReadsDoesNotBlockOthers},
        {"connection limit is enforced", connectionLimitIsEnforced},
        {"slots are released whichever way a connection ends", slotsAreReleasedWhicheverWayAConnectionEnds},
        {"idle timeout closes quiet clients", idleTimeoutClosesQuietClients},
        {"idle timeout drops a client that never reads", idleTimeoutDropsAClientThatNeverReads},
        {"a slow reader is not idle", slowReaderIsNotIdle},
        {"refused client that sends first still gets the error", refusedClientThatSendsFirstStillGetsTheError},
        {"stop says BYE to connected clients", stopSaysByeToConnectedClients},
        {"stop finishes commands in progress", stopFinishesCommandsInProgress},
        {"stopping TCP leaves the service running", stoppingTcpLeavesTheServiceRunning},
        {"handler exceptions become errors", handlerExceptionsBecomeErrors},
        {"destructor stops a running server", destructorStopsARunningServer},
    };

    std::size_t failedTests = 0;
    for (const auto& [name, test] : tests) {
        const int failuresBefore = g_failedChecks;
        const auto start = std::chrono::steady_clock::now();
        try {
            test();
        } catch (const std::exception& e) {
            reportFailure(e.what(), "unexpected exception", 0);
        } catch (...) {
            reportFailure("unknown exception", "unexpected exception", 0);
        }
        const bool passed = g_failedChecks == failuresBefore;
        if (!passed) {
            ++failedTests;
        }
        const auto ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        std::cout << (passed ? "[PASS] " : "[FAIL] ") << name << " (" << ms << " ms)\n";
    }
    std::cout << '\n' << (tests.size() - failedTests) << '/' << tests.size() << " tests passed\n";
    return failedTests == 0 ? 0 : 1;
}
