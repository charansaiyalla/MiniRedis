// Integration tests for RESP over TCP: a real TcpServer speaking RESP on an
// ephemeral loopback port, the real MiniRedisService behind it, and the
// client library (client/Client.hpp) or raw sockets in front. Every wait is
// bounded (client timeouts, waitUntil).

#include "client/Client.hpp"
#include "net/RespProtocol.hpp"
#include "net/Socket.hpp"
#include "net/TcpClient.hpp"
#include "net/TcpServer.hpp"
#include "net/WireProtocol.hpp"
#include "server/MiniRedisService.hpp"

#include "support/TestHarness.hpp"

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace miniredis::net;
using namespace std::chrono_literals;
using miniredis::client::Client;
using miniredis::client::ClientOptions;
using miniredis::client::CommandError;
using miniredis::client::ConnectionError;
using miniredis::client::Reply;
using miniredis::client::TimeoutError;

namespace {

const std::string kBinary = std::string("a\r\nb\0c d\n\xff", 10);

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
    config.workerCount = 4;
    config.maxConnections = 64;
    return config;
}

struct Fixture {
    explicit Fixture(TcpServerConfig config = testConfig())
        : server(makeRespProtocol(config.maxRequestBytes), respServiceHandler(service), config)
    {
        port = server.start();
    }

    std::unique_ptr<Client> connect(ClientOptions options = {})
    {
        return std::make_unique<Client>("127.0.0.1", port, options);
    }

    // A raw socket with a receive timeout, for byte-level tests.
    Socket rawConnect() const
    {
        Socket socket = Socket::connectTo("127.0.0.1", port);
        socket.setReceiveTimeout(10'000);
        return socket;
    }

    miniredis::server::MiniRedisService service;
    TcpServer server;
    std::uint16_t port = 0;
};

// Reads from a blocking socket until the peer closes (or 10 s pass).
std::string readUntilClosed(Socket& socket)
{
    std::string received;
    char buffer[4096];
    for (;;) {
        const IoResult result = socket.receive(buffer, sizeof(buffer));
        if (result.status != IoStatus::Ok) {
            return received;
        }
        received.append(buffer, result.bytes);
    }
}

// Reads replies from a blocking socket until `count` have arrived.
std::vector<Reply> readReplies(Socket& socket, std::size_t count)
{
    RespReplyDecoder decoder;
    std::vector<Reply> replies;
    char buffer[4096];
    while (replies.size() < count) {
        const IoResult result = socket.receive(buffer, sizeof(buffer));
        if (result.status != IoStatus::Ok) {
            break;
        }
        decoder.append(std::string_view(buffer, result.bytes));
        while (auto reply = decoder.next()) {
            replies.push_back(std::move(*reply));
        }
    }
    return replies;
}

// --- Command correctness through the client library --------------------------------

void typedHelpersCoverEveryCommand()
{
    Fixture fixture;
    auto client = fixture.connect();
    client->ping();
    client->set("name", "Charan");
    CHECK(client->get("name") == std::optional<std::string>("Charan"));
    CHECK(client->get("missing") == std::nullopt);
    CHECK(client->exists("name"));
    CHECK(!client->exists("missing"));
    CHECK(client->increment("counter") == 1);
    CHECK(client->increment("counter") == 2);
    CHECK(client->decrement("counter") == 1);
    client->setMany({{"a", "1"}, {"b", ""}});
    const auto values = client->getMany({"a", "b", "zz"});
    CHECK(values.size() == 3);
    CHECK(values.at(0) == std::optional<std::string>("1"));
    CHECK(values.at(1) == std::optional<std::string>(""));
    CHECK(values.at(2) == std::nullopt);
    CHECK(client->ttl("a") == -1);
    CHECK(client->ttl("missing") == -2);
    CHECK(client->expire("a", 100s));
    CHECK(client->ttl("a") == 100);
    CHECK(client->persist("a"));
    CHECK(!client->expire("missing", 10s));
    client->set("t", "v", 50s);
    CHECK(client->ttl("t") == 50);
    CHECK(client->size() == 5);
    CHECK(client->deleteKey("t"));
    CHECK(!client->deleteKey("t"));
    CHECK(client->info().find("keys:4") != std::string::npos);
    client->flush();
    CHECK(client->size() == 0);
    client->quit();
    CHECK(!client->isConnected());
}

void replyTypesAreExact()
{
    Fixture fixture;
    auto client = fixture.connect();
    CHECK(client->execute({"SET", "k", "(nil)"}) == Reply::simple("OK"));
    // A stored "(nil)" and a missing key are distinguishable over RESP.
    CHECK(client->execute({"GET", "k"}) == Reply::bulk("(nil)"));
    CHECK(client->execute({"GET", "missing"}) == Reply::null());
    CHECK(client->execute({"EXISTS", "k"}) == Reply::number(1));
    CHECK(client->execute({"INCR", "n"}) == Reply::number(1));
    CHECK(client->execute({"MGET", "k", "missing"}) ==
          Reply::array({Reply::bulk("(nil)"), Reply::null()}));
    CHECK(client->execute({"help"}).type == Reply::Type::BulkString);
    CHECK(client->execute({"COMMANDS"}).text.find("SET key value [EX seconds]") == 0);
    CHECK(client->execute({"ping"}) == Reply::simple("PONG"));
}

void errorsAreErrorRepliesAndTheSessionContinues()
{
    Fixture fixture;
    auto client = fixture.connect();
    const Reply unknown = client->execute({"NOPE", "x"});
    CHECK(unknown.type == Reply::Type::Error);
    CHECK(unknown.text == "ERR Unknown command 'NOPE'. Type HELP for a list of commands.");
    CHECK(client->execute({"GET"}).text.find("ERR Wrong number of arguments for GET") == 0);
    CHECK(client->execute({"SET", "k", "v", "PX", "10"}).text.find("Unknown SET option 'PX'") != std::string::npos);
    CHECK(client->execute({"SET", "", "v"}).text == "ERR SET requires a non-empty key.");
    client->set("word", "abc");
    CHECK_THROWS_AS(client->increment("word"), CommandError);
    client->ping(); // still connected and usable
}

void valuesAreBinarySafe()
{
    Fixture fixture;
    auto client = fixture.connect();
    client->set(kBinary, kBinary);
    CHECK(client->get(kBinary) == std::optional<std::string>(kBinary));
    client->set("empty", "");
    CHECK(client->get("empty") == std::optional<std::string>(""));
    client->set("spaces", "  several words  EX 10");
    CHECK(client->get("spaces") == std::optional<std::string>("  several words  EX 10"));
    CHECK(client->ttl("spaces") == -1); // "EX 10" inside one argument is part of the value
    client->setMany({{"m1", "a b"}, {"m2", ""}, {"m3", kBinary}});
    CHECK(client->getMany({"m1", "m2", "m3"}).at(2) == std::optional<std::string>(kBinary));
    const std::string big(3 * 1024 * 1024 + 17, 'z');
    client->set("big", big);
    CHECK(client->get("big") == std::optional<std::string>(big));
    // The line protocol and the CLI see the same value.
    CHECK(fixture.service.execute("GET m1").message == "a b");
}

void setExIsCaseInsensitive()
{
    Fixture fixture;
    auto client = fixture.connect();
    CHECK(client->execute({"set", "k", "v", "ex", "30"}) == Reply::simple("OK"));
    CHECK(client->ttl("k") == 30);
}

// --- Framing over the wire --------------------------------------------------------------

void pipelinedBatchKeepsOrder()
{
    Fixture fixture;
    auto client = fixture.connect();
    std::vector<std::vector<std::string>> commands;
    for (int i = 0; i < 500; ++i) {
        commands.push_back({"INCR", "counter"});
    }
    commands.push_back({"GET", "counter"});
    const auto replies = client->executeBatch(commands);
    CHECK(replies.size() == 501);
    bool ordered = true;
    for (int i = 0; i < 500; ++i) {
        ordered = ordered && replies[static_cast<std::size_t>(i)] == Reply::number(i + 1);
    }
    CHECK(ordered);
    CHECK(replies.back() == Reply::bulk("500"));
}

void largePipelineDoesNotDeadlock()
{
    // Requests and replies together exceed the socket buffers: the client
    // must read while it writes.
    Fixture fixture;
    auto client = fixture.connect();
    client->set("v", std::string(64 * 1024, 'q'));
    std::vector<std::vector<std::string>> commands(400, std::vector<std::string>{"GET", "v"});
    const auto replies = client->executeBatch(commands);
    CHECK(replies.size() == 400);
    CHECK(replies.back().text.size() == 64 * 1024);
}

void byteByByteRequestsAndCombinedReads()
{
    Fixture fixture;
    Socket socket = fixture.rawConnect();
    const std::string requests = encodeRespCommand({"SET", "k", kBinary}) + encodeRespCommand({"GET", "k"}) +
                                 encodeRespCommand({"PING"});
    for (const char c : requests) {
        CHECK(socket.sendAll(std::string_view(&c, 1)));
    }
    const auto replies = readReplies(socket, 3);
    CHECK(replies.size() == 3);
    CHECK(replies.at(1) == Reply::bulk(kBinary));
    CHECK(replies.at(2) == Reply::simple("PONG"));
}

void persistentConnectionServesManyCommands()
{
    Fixture fixture;
    auto client = fixture.connect();
    for (int i = 0; i < 2000; ++i) {
        client->set("k" + std::to_string(i % 10), std::to_string(i));
    }
    CHECK(client->get("k9") == std::optional<std::string>("1999"));
    CHECK(fixture.server.acceptedConnections() == 1);
}

void malformedRequestGetsErrorThenClose()
{
    Fixture fixture;
    Socket socket = fixture.rawConnect();
    CHECK(socket.sendAll(encodeRespCommand({"PING"}) + "GET k\r\n"));
    const std::string received = readUntilClosed(socket);
    CHECK(received.rfind("+PONG\r\n-ERR Protocol error: expected '*'", 0) == 0);
    CHECK(waitUntil([&] { return fixture.server.activeConnections() == 0; }));
    auto other = fixture.connect();
    other->ping(); // the server is unaffected
}

void oversizedRequestIsRefused()
{
    TcpServerConfig config = testConfig();
    config.maxRequestBytes = 4096;
    Fixture fixture(config);
    Socket socket = fixture.rawConnect();
    CHECK(socket.sendAll(encodeRespCommand({"SET", "k", std::string(5000, 'x')})));
    const std::string received = readUntilClosed(socket);
    CHECK(received == "-ERR Protocol error: request larger than 4096 bytes\r\n");
    CHECK(fixture.service.execute("EXISTS k").message == "0");
}

void oversizedResponseIsReplacedByAnError()
{
    TcpServerConfig config = testConfig();
    config.maxResponseBytes = 100 * 1024;
    Fixture fixture(config);
    auto client = fixture.connect();
    client->set("v", std::string(60 * 1024, 'a'));
    const Reply reply = client->execute({"MGET", "v", "v"});
    CHECK(reply.type == Reply::Type::Error);
    CHECK(reply.text.find("Response too large") != std::string::npos);
    CHECK(client->get("v")->size() == 60 * 1024); // one value fits
}

// --- Clients and connections ------------------------------------------------------------

void manyClientsConcurrently()
{
    Fixture fixture;
    constexpr int kClients = 16;
    constexpr int kIncrements = 300;
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < kClients; ++t) {
        threads.emplace_back([&, t] {
            try {
                Client client("127.0.0.1", fixture.port);
                for (int i = 0; i < kIncrements; ++i) {
                    client.increment("shared");
                    client.set("own" + std::to_string(t), std::to_string(i));
                }
                if (client.get("own" + std::to_string(t)) != std::to_string(kIncrements - 1)) {
                    ++failures;
                }
            } catch (...) {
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

void lineAndRespShareOneDatabase()
{
    Fixture fixture;
    TcpServerConfig lineConfig = testConfig();
    TcpServer lineServer(serviceLineHandler(fixture.service), lineConfig);
    const std::uint16_t linePort = lineServer.start();
    auto resp = fixture.connect();
    TcpClient line("127.0.0.1", linePort);
    resp->set("from", "resp side");
    CHECK(line.request("GET from").payload == "resp side");
    CHECK(line.request("SET other line value").status == ResponseStatus::Ok);
    CHECK(resp->get("other") == std::optional<std::string>("line value"));
}

void disconnectDuringRequestLeavesServerHealthy()
{
    Fixture fixture;
    {
        Socket socket = fixture.rawConnect();
        CHECK(socket.sendAll("*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$100\r\nonly part"));
    } // closed mid-request
    CHECK(waitUntil([&] { return fixture.server.activeConnections() == 0; }));
    CHECK(fixture.service.execute("EXISTS k").message == "0"); // the incomplete request was dropped
    auto client = fixture.connect();
    client->ping();
}

void disconnectDuringResponseLeavesServerHealthy()
{
    Fixture fixture;
    (void)fixture.service.execute("SET big " + std::string(512 * 1024, 'b'));
    for (int round = 0; round < 5; ++round) {
        Socket socket = fixture.rawConnect();
        std::string requests;
        for (int i = 0; i < 20; ++i) {
            requests += encodeRespCommand({"GET", "big"});
        }
        CHECK(socket.sendAll(requests));
        char first[16];
        (void)socket.receive(first, sizeof(first));
        socket.close(); // 10 MB of replies are still on their way
    }
    CHECK(waitUntil([&] { return fixture.server.activeConnections() == 0; }));
    auto client = fixture.connect();
    CHECK(client->get("big")->size() == 512 * 1024);
}

void clientReconnectsOnlyWhenAsked()
{
    TcpServerConfig config = testConfig();
    config.idleTimeout = 200ms;
    Fixture fixture(config);
    {
        auto client = fixture.connect();
        client->set("k", "1");
        std::this_thread::sleep_for(600ms); // the server closes the idle connection
        // The idle-timeout error (or the close) is reported, never hidden.
        bool reported = false;
        try {
            const Reply reply = client->execute({"GET", "k"});
            reported = reply.type == Reply::Type::Error && reply.text.find("Idle timeout") != std::string::npos;
        } catch (const ConnectionError&) {
            reported = true;
        }
        CHECK(reported);
        if (client->isConnected()) {
            CHECK_THROWS_AS(client->execute({"GET", "k"}), ConnectionError);
        }
        CHECK(!client->isConnected());
        CHECK_THROWS_AS(client->ping(), ConnectionError); // no reconnect by default
        client->connect("127.0.0.1", fixture.port);     // explicit reconnect works
        CHECK(client->get("k") == std::optional<std::string>("1"));
    }
    {
        ClientOptions options;
        options.reconnect = true;
        auto client = fixture.connect(options);
        client->disconnect();
        client->ping(); // reconnected before sending
        CHECK(client->isConnected());
    }
}

void operationTimeoutClosesTheConnection()
{
    // A listener that accepts but never answers.
    NetworkSession network;
    Socket listener = Socket::listenOn("127.0.0.1", 0);
    const std::uint16_t port = listener.localPort();
    ClientOptions options;
    options.operationTimeout = 300ms;
    Client client("127.0.0.1", port, options);
    const auto start = std::chrono::steady_clock::now();
    CHECK_THROWS_AS(client.ping(), TimeoutError);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    CHECK(elapsed >= 250ms && elapsed < 5s);
    CHECK(!client.isConnected());
}

void connectFailureIsAConnectionError()
{
    NetworkSession network;
    std::uint16_t freePort = 0;
    {
        Socket listener = Socket::listenOn("127.0.0.1", 0);
        freePort = listener.localPort();
    } // closed: nothing listens there now
    ClientOptions options;
    options.connectTimeout = 2s;
    CHECK_THROWS_AS(Client("127.0.0.1", freePort, options), ConnectionError);
    Client unconnected;
    CHECK_THROWS_AS(unconnected.ping(), ConnectionError);
}

void quitEndsOnlyThatSession()
{
    Fixture fixture;
    auto first = fixture.connect();
    auto second = fixture.connect();
    Socket raw = fixture.rawConnect();
    CHECK(raw.sendAll(encodeRespCommand({"QUIT"}) + encodeRespCommand({"SET", "after", "quit"})));
    CHECK(readUntilClosed(raw) == "+OK\r\n");
    CHECK(fixture.service.execute("EXISTS after").message == "0"); // not run
    first->quit();
    second->ping();
}

void shutdownNotifiesClients()
{
    auto fixture = std::make_unique<Fixture>();
    Socket socket = fixture->rawConnect();
    CHECK(socket.sendAll(encodeRespCommand({"PING"})));
    CHECK(readReplies(socket, 1).size() == 1);
    fixture->server.stop();
    CHECK(readUntilClosed(socket) == "-ERR Server shutting down\r\n");
}

void connectionLimitAppliesToResp()
{
    TcpServerConfig config = testConfig();
    config.maxConnections = 1;
    Fixture fixture(config);
    auto holder = fixture.connect();
    holder->ping();
    Socket refused = fixture.rawConnect();
    CHECK(readUntilClosed(refused) == "-ERR Server busy: connection limit reached (1 connections)\r\n");
}

} // namespace

int main()
{
    return miniredis::testing::runTests({
        {"typed helpers cover every command", typedHelpersCoverEveryCommand},
        {"reply types are exact", replyTypesAreExact},
        {"errors are error replies and the session continues", errorsAreErrorRepliesAndTheSessionContinues},
        {"values are binary-safe", valuesAreBinarySafe},
        {"SET EX is case-insensitive", setExIsCaseInsensitive},
        {"pipelined batch keeps order", pipelinedBatchKeepsOrder},
        {"large pipeline does not deadlock", largePipelineDoesNotDeadlock},
        {"byte-by-byte requests and combined reads", byteByByteRequestsAndCombinedReads},
        {"persistent connection serves many commands", persistentConnectionServesManyCommands},
        {"malformed request gets an error, then close", malformedRequestGetsErrorThenClose},
        {"oversized request is refused", oversizedRequestIsRefused},
        {"oversized response is replaced by an error", oversizedResponseIsReplacedByAnError},
        {"many clients concurrently", manyClientsConcurrently},
        {"line protocol and RESP share one database", lineAndRespShareOneDatabase},
        {"disconnect during a request leaves the server healthy", disconnectDuringRequestLeavesServerHealthy},
        {"disconnect during a response leaves the server healthy", disconnectDuringResponseLeavesServerHealthy},
        {"client reconnects only when asked", clientReconnectsOnlyWhenAsked},
        {"operation timeout closes the connection", operationTimeoutClosesTheConnection},
        {"connect failure is a connection error", connectFailureIsAConnectionError},
        {"QUIT ends only that session", quitEndsOnlyThatSession},
        {"shutdown notifies clients", shutdownNotifiesClients},
        {"connection limit applies to RESP", connectionLimitAppliesToResp},
    });
}
