// Integration tests for the HTTP API. Starts the real HttpServer in-process
// on a free loopback port and talks to it over TCP with cpp-httplib's client,
// exactly as the browser GUI does. One server process (and one database) is
// shared by all tests, like several browser tabs sharing one server; each
// test starts with CLEAR.

#include "cluster/ClusterNode.hpp"
#include "server/HttpServer.hpp"
#include "server/MiniRedisService.hpp"
#include "server/ServerConfig.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <httplib.h>
#include <nlohmann/json.hpp>

using nlohmann::json;

namespace {

int g_failedChecks = 0;

// A string member, or "" when it is missing or not a string. Reads by
// reference, avoiding json::value(), whose inlined conversion trips
// GCC -O3 -Wnull-dereference false positives.
std::string textField(const json& object, const char* key)
{
    if (!object.is_object()) {
        return {};
    }
    const auto it = object.find(key);
    return it != object.end() && it->is_string() ? it->get_ref<const std::string&>() : std::string{};
}


void reportFailure(const char* expr, const char* file, int line)
{
    ++g_failedChecks;
    std::cerr << "    CHECK failed: " << expr << " (" << file << ':' << line << ")\n";
}

#define CHECK(expr)                                        \
    do {                                                   \
        if (!(expr)) {                                     \
            reportFailure(#expr, __FILE__, __LINE__);      \
        }                                                  \
    } while (false)

constexpr const char* kAllowedOrigin = "http://allowed.test";
constexpr std::size_t kKeyListLimit = 5;
constexpr std::size_t kMaxBody = 64 * 1024;

int g_port = 0;

std::unique_ptr<httplib::Client> client()
{
    auto c = std::make_unique<httplib::Client>("127.0.0.1", g_port);
    c->set_connection_timeout(5);
    c->set_read_timeout(10);
    return c;
}

struct Reply {
    int status = -1;
    json body;
    httplib::Headers headers;
};

json keyValues(const Reply& reply); // defined below

Reply toReply(const httplib::Result& result)
{
    Reply reply;
    if (result) {
        reply.status = result->status;
        reply.body = json::parse(result->body, nullptr, false);
        reply.headers = result->headers;
    }
    return reply;
}

Reply get(const std::string& path)
{
    return toReply(client()->Get(path));
}

Reply postRaw(const std::string& body)
{
    return toReply(client()->Post("/api/command", body, "application/json"));
}

Reply command(const std::string& text)
{
    return postRaw(json{{"command", text}}.dump());
}

bool succeeded(const Reply& reply, const std::string& output)
{
    return reply.status == 200 && textField(reply.body, "status") == "success" &&
           reply.body.value("output", "<missing>") == output;
}

bool failedWith(const Reply& reply, const std::string& error)
{
    return reply.status == 200 && textField(reply.body, "status") == "error" &&
           reply.body.value("error", "<missing>") == error;
}

bool badRequest(const Reply& reply, int status = 400)
{
    return reply.status == status && reply.body.is_object() && textField(reply.body, "status") == "error" &&
           !textField(reply.body, "error").empty();
}

void reset()
{
    CHECK(succeeded(command("CLEAR"), "OK"));
}

// --- Tests ----------------------------------------------------------------------

void health()
{
    const Reply reply = get("/api/health");
    CHECK(reply.status == 200);
    // The two original fields are unchanged; components were added.
    CHECK(reply.body.at("status") == "ok");
    CHECK(reply.body.at("service") == "MiniRedis");
    CHECK(reply.body.at("uptimeSeconds").is_number_integer());
    std::vector<std::string> names;
    for (const json& component : reply.body.at("components")) {
        names.push_back(component.at("name").get<std::string>());
        CHECK(component.at("status") == "ok");
        CHECK(component.at("detail").is_string());
    }
    CHECK(names == (std::vector<std::string>{"process", "http", "database", "expiry"}));
}

void setAndGet()
{
    reset();
    CHECK(succeeded(command("SET username Charan"), "OK"));
    CHECK(succeeded(command("GET username"), "Charan"));
    CHECK(succeeded(command("GET missing"), "(nil)"));
    CHECK(succeeded(command("SET username Ravi"), "OK"));
    CHECK(succeeded(command("get username"), "Ravi"));
}

void deleteAndExists()
{
    reset();
    CHECK(succeeded(command("SET city Hyderabad"), "OK"));
    CHECK(succeeded(command("EXISTS city"), "1"));
    CHECK(succeeded(command("DELETE city"), "1"));
    CHECK(succeeded(command("EXISTS city"), "0"));
    CHECK(succeeded(command("DELETE city"), "0"));
}

void sizeAndClear()
{
    reset();
    CHECK(succeeded(command("SIZE"), "0"));
    CHECK(succeeded(command("SET a 1"), "OK"));
    CHECK(succeeded(command("SET b 2"), "OK"));
    CHECK(succeeded(command("SIZE"), "2"));
    CHECK(succeeded(command("CLEAR"), "OK"));
    CHECK(succeeded(command("SIZE"), "0"));
}

void helpAndExit()
{
    reset();
    const Reply help = command("HELP");
    CHECK(help.status == 200 && textField(help.body, "status") == "success");
    CHECK(textField(help.body, "output").rfind("Available commands (command names are case-insensitive):", 0) == 0);

    CHECK(succeeded(command("SET survives 1"), "OK"));
    const Reply exitReply = command("EXIT");
    CHECK(exitReply.status == 200);
    CHECK(exitReply.body == (json{{"status", "exit"}, {"output", "Exiting MiniRedis."}}));
    // The shared server keeps running, with its data.
    CHECK(get("/api/health").status == 200);
    CHECK(succeeded(command("GET survives"), "1"));

    // QUIT is reported the same way and does not stop the server either.
    const Reply quitReply = command("QUIT");
    CHECK(quitReply.status == 200);
    CHECK(quitReply.body == (json{{"status", "exit"}, {"output", "Session closed."}}));
    CHECK(succeeded(command("GET survives"), "1"));
}

void step2CommandsOverHttp()
{
    reset();
    CHECK(succeeded(command("PING"), "PONG"));
    CHECK(succeeded(command("MSET a 1 b 2"), "OK"));
    CHECK(succeeded(command("INCR a"), "2"));
    CHECK(succeeded(command("MGET a b c"), "1) 2\n2) 2\n3) (nil)"));
    CHECK(succeeded(command("DBSIZE"), "2"));
    CHECK(failedWith(command("MSET a"),
                     "Wrong number of arguments for MSET: expected an even number, at least 2, got 1. "
                     "Usage: MSET key value [key value ...]"));
    CHECK(succeeded(command("FLUSHDB"), "OK"));
    CHECK(succeeded(command("DBSIZE"), "0"));
}

void invalidCommands()
{
    reset();
    CHECK(failedWith(command("FOO bar"), "Unknown command 'FOO'. Type HELP for a list of commands."));
    CHECK(failedWith(command("GET"), "Wrong number of arguments for GET: expected 1, got 0. Usage: GET key"));
    CHECK(failedWith(command("SET"), "SET requires a key and a value. Usage: SET key value [EX seconds]"));
    CHECK(failedWith(command("SIZE now"), "Wrong number of arguments for SIZE: expected 0, got 1. Usage: SIZE"));
    CHECK(failedWith(command(""), "Empty command. Type HELP for a list of commands."));
    CHECK(succeeded(command("SIZE"), "0"));
}

void malformedRequests()
{
    CHECK(badRequest(postRaw("{not json")));
    CHECK(badRequest(postRaw("")));
    CHECK(badRequest(postRaw("[\"SET a b\"]")));
    CHECK(badRequest(postRaw("{\"cmd\":\"SIZE\"}")));
    CHECK(badRequest(postRaw("{\"command\":42}")));
    CHECK(badRequest(postRaw("{\"command\":null}")));
    CHECK(badRequest(command("SET a 1\nSET b 2")));
    CHECK(badRequest(command("GET a\r")));
    // Oversized body.
    CHECK(badRequest(command("SET big " + std::string(kMaxBody + 10, 'x')), 413));
    // Unknown route and wrong method.
    const Reply notFound = get("/api/nope");
    CHECK(notFound.status == 404 && textField(notFound.body, "status") == "error");
    const auto wrongMethod = client()->Get("/api/command");
    CHECK(wrongMethod && wrongMethod->status == 405);
    CHECK(wrongMethod && wrongMethod->get_header_value("Allow") == "POST, OPTIONS");
    CHECK(wrongMethod && textField(json::parse(wrongMethod->body, nullptr, false), "status") == "error");
    const auto postToKeys = client()->Post("/api/keys", "{}", "application/json");
    CHECK(postToKeys && postToKeys->status == 405 && postToKeys->get_header_value("Allow") == "GET, OPTIONS");
    // Nothing above changed the data.
    reset();
    CHECK(succeeded(command("SIZE"), "0"));
}

void emptyKeysAndValues()
{
    reset();
    // A key can never be empty: the parser treats it as a missing argument.
    CHECK(failedWith(command("GET "), "Wrong number of arguments for GET: expected 1, got 0. Usage: GET key"));
    CHECK(failedWith(command("SET "), "SET requires a key and a value. Usage: SET key value [EX seconds]"));
    // An empty value is stored and listed as "".
    CHECK(succeeded(command("SET empty "), "OK"));
    CHECK(succeeded(command("GET empty"), ""));
    CHECK(succeeded(command("EXISTS empty"), "1"));
    const Reply keys = get("/api/keys");
    CHECK(keyValues(keys) == (json::array({json{{"key", "empty"}, {"value", ""}}})));
}

// The key and value of each listed entry.
json keyValues(const Reply& reply)
{
    json out = json::array();
    for (const auto& entry : reply.body.at("entries")) {
        out.push_back(json{{"key", entry.at("key")}, {"value", entry.at("value")}});
    }
    return out;
}

void longAndUnicodeValues()
{
    reset();
    const std::string longValue(32 * 1024, 'v');
    CHECK(succeeded(command("SET long " + longValue), "OK"));
    CHECK(succeeded(command("GET long"), longValue));
    const std::string unicode = "Hyderabad \xE2\x80\x94 caf\xC3\xA9 \xE2\x9C\x93";
    CHECK(succeeded(command("SET city " + unicode), "OK"));
    CHECK(succeeded(command("GET city"), unicode));
    CHECK(succeeded(command("SET spaced   two  spaces "), "OK"));
    CHECK(succeeded(command("GET spaced"), "  two  spaces "));
}

void keyEnumeration()
{
    reset();
    CHECK(get("/api/keys").body ==
          (json{{"total", 0}, {"matched", 0}, {"returned", 0}, {"limit", kKeyListLimit}, {"truncated", false},
                {"nextCursor", nullptr}, {"entries", json::array()}}));
    (void)command("SET username Charan");
    (void)command("SET city Hyderabad");
    (void)command("SET role Developer");
    const Reply keys = get("/api/keys");
    CHECK(keys.status == 200);
    CHECK(keys.body["total"] == 3 && keys.body["returned"] == 3 && keys.body["truncated"] == false);
    // Without parameters: full values, and the fields added for paging.
    CHECK(keys.body["entries"][0] == (json{{"key", "city"}, {"value", "Hyderabad"}, {"valueBytes", 9},
                                           {"valueTruncated", false}, {"ttlMs", nullptr}}));
    CHECK(keyValues(keys) == (json::array({json{{"key", "city"}, {"value", "Hyderabad"}},
                                                json{{"key", "role"}, {"value", "Developer"}},
                                                json{{"key", "username"}, {"value", "Charan"}}})));
    // More keys than the listing limit.
    for (int i = 0; i < 10; ++i) {
        (void)command("SET k" + std::to_string(i) + " v");
    }
    const Reply many = get("/api/keys");
    CHECK(many.body["total"] == 13 && many.body["returned"] == kKeyListLimit && many.body["truncated"] == true);
    CHECK(many.body["entries"][0]["key"] == "city");
}

void statistics()
{
    reset();
    const Reply empty = get("/api/stats");
    CHECK(empty.status == 200);
    CHECK(empty.body["keys"] == 0 && empty.body["dataBytes"] == 0);
    CHECK(empty.body.contains("estimatedMemoryBytes") && empty.body.contains("processMemoryBytes"));

    (void)command("SET ab xyz");
    const Reply one = get("/api/stats");
    CHECK(one.body["keys"] == 1 && one.body["dataBytes"] == 5);
    CHECK(one.body["estimatedMemoryBytes"].get<std::size_t>() > empty.body["estimatedMemoryBytes"].get<std::size_t>());
#if defined(_WIN32) || defined(__linux__)
    CHECK(one.body["processMemoryBytes"].is_number_unsigned());
#endif
    (void)command("DELETE ab");
    CHECK(get("/api/stats").body["keys"] == 0);
}

void ttlCommandsAndCountersOverHttp()
{
    reset();
    CHECK(succeeded(command("SET session abc EX 300"), "OK"));
    CHECK(succeeded(command("TTL session"), "300"));
    CHECK(succeeded(command("SET plain v"), "OK"));
    CHECK(succeeded(command("TTL plain"), "-1"));
    CHECK(succeeded(command("TTL missing"), "-2"));
    CHECK(succeeded(command("EXPIRE plain 60"), "1"));
    CHECK(succeeded(command("PERSIST plain"), "1"));
    CHECK(failedWith(command("EXPIRE plain abc"),
                     "Invalid expire time: must be a whole number of seconds from 1 to 3153600000."));
    CHECK(failedWith(command("SET k EX 10"), "SET requires a value before EX. Usage: SET key value [EX seconds]"));

    const Reply stats = get("/api/stats");
    CHECK(stats.status == 200);
    CHECK(stats.body["keys"] == 2);
    CHECK(stats.body["expiringKeys"] == 1);
    CHECK(stats.body["expiredKeys"].is_number_unsigned());
    CHECK(stats.body["evictedKeys"] == 0);
    CHECK(stats.body["maxMemoryBytes"].is_null()); // this server has no limit

    const Reply info = command("INFO");
    CHECK(textField(info.body, "status") == "success");
    const std::string text = textField(info.body, "output");
    CHECK(text.find("\nexpiring_keys:1\n") != std::string::npos);
    CHECK(text.find("\nmax_memory_bytes:0\n") != std::string::npos);
    CHECK(text.find("\neviction_policy:lru\n") != std::string::npos);
}

void sharedStateAcrossClients()
{
    // Separate clients (connections) see one database, as do browser tabs
    // and a reloaded page while the server keeps running.
    reset();
    auto tabA = client();
    auto tabB = client();
    CHECK(tabA->Post("/api/command", R"({"command":"SET shared from-a"})", "application/json"));
    const auto fromB = tabB->Post("/api/command", R"({"command":"GET shared"})", "application/json");
    CHECK(fromB && json::parse(fromB->body)["output"] == "from-a");
    auto reloaded = client();
    const auto keys = reloaded->Get("/api/keys");
    CHECK(keys && json::parse(keys->body)["total"] == 1);
}

void concurrentRequests()
{
    reset();
    constexpr int kThreads = 8;
    constexpr int kPerThread = 50;
    std::vector<std::thread> threads;
    std::vector<int> failures(kThreads, 0);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([t, &failures] {
            auto c = client(); // one keep-alive connection per thread
            for (int i = 0; i < kPerThread; ++i) {
                const std::string body =
                    json{{"command", "SET t" + std::to_string(t) + "_" + std::to_string(i) + " " + std::to_string(i)}}.dump();
                const auto result = c->Post("/api/command", body, "application/json");
                if (!result || result->status != 200 || json::parse(result->body)["output"] != "OK") {
                    ++failures[static_cast<std::size_t>(t)];
                }
                if (!c->Get("/api/stats")) {
                    ++failures[static_cast<std::size_t>(t)];
                }
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    for (const int f : failures) {
        CHECK(f == 0);
    }
    CHECK(succeeded(command("SIZE"), std::to_string(kThreads * kPerThread)));
    CHECK(succeeded(command("GET t7_49"), "49"));
}

void corsHeaders()
{
    auto c = client();
    const auto allowed = c->Get("/api/health", httplib::Headers{{"Origin", kAllowedOrigin}});
    CHECK(allowed && allowed->get_header_value("Access-Control-Allow-Origin") == kAllowedOrigin);

    const auto other = c->Get("/api/health", httplib::Headers{{"Origin", "http://evil.test"}});
    CHECK(other && other->status == 200 && !other->has_header("Access-Control-Allow-Origin"));

    const auto preflight = c->Options("/api/command", httplib::Headers{{"Origin", kAllowedOrigin},
                                                                       {"Access-Control-Request-Method", "POST"}});
    CHECK(preflight && preflight->status == 204);
    CHECK(preflight && preflight->get_header_value("Access-Control-Allow-Methods").find("POST") != std::string::npos);
    CHECK(preflight && preflight->get_header_value("Access-Control-Allow-Headers") == "Content-Type, X-CSRF-Token");

    const auto deniedPreflight = c->Options("/api/command", httplib::Headers{{"Origin", "http://evil.test"}});
    CHECK(deniedPreflight && deniedPreflight->status == 403);
}

void metricsEndpoints()
{
    auto c = client();
    CHECK(c->Post("/api/command", R"({"command":"SET metric 1"})", "application/json"));
    CHECK(c->Post("/api/command", R"({"command":"GET metric"})", "application/json"));
    const auto text = c->Get("/metrics");
    CHECK(text && text->status == 200);
    CHECK(text->get_header_value("Content-Type").rfind("text/plain; version=0.0.4", 0) == 0);
    const std::string& body = text->body;
    CHECK(body.find("# TYPE miniredis_commands_total counter\n") != std::string::npos);
    CHECK(body.find("miniredis_commands_total{command=\"set\"} ") != std::string::npos);
    CHECK(body.find("miniredis_http_requests_total{code=\"2xx\"} ") != std::string::npos);
    CHECK(body.find("miniredis_command_duration_seconds_bucket{le=\"+Inf\"} ") != std::string::npos);
    CHECK(body.find("miniredis_keys ") != std::string::npos);
    CHECK(body.find("metric 1") == std::string::npos); // no keys or values in metrics

    const auto json = get("/api/metrics");
    CHECK(json.status == 200);
    CHECK(json.body["timestampMs"].is_number());
    CHECK(json.body["metrics"]["miniredis_keys"]["type"] == "gauge");
    CHECK(json.body["metrics"]["miniredis_command_duration_seconds"]["type"] == "histogram");
    const auto& latency = json.body["commandLatency"];
    CHECK(latency["count"].get<double>() >= 2);
    CHECK(latency["minMicros"].get<double>() <= latency["p50Micros"].get<double>());
    CHECK(latency["p50Micros"].get<double>() <= latency["p95Micros"].get<double>());
    CHECK(latency["p95Micros"].get<double>() <= latency["p99Micros"].get<double>());
    CHECK(latency["p99Micros"].get<double>() <= latency["maxMicros"].get<double>());
    CHECK(latency["counts"].size() == latency["boundsMicros"].size() + 1);
    const auto& sets = json.body["metrics"]["miniredis_commands_total"]["series"];
    bool found = false;
    for (const auto& series : sets) {
        if (series["labels"]["command"] == "set") {
            found = series["value"].get<double>() >= 1;
        }
    }
    CHECK(found);
}

void keyPages()
{
    for (int i = 0; i < 25; ++i) {
        const std::string key = "page:" + std::string(i < 10 ? "0" : "") + std::to_string(i);
        CHECK(command("SET " + key + " value-" + std::to_string(i)).body["status"] == "success");
    }
    CHECK(command("SET page:long " + std::string(300, 'x')).body["status"] == "success");
    CHECK(command("EXPIRE page:long 100").body["status"] == "success");

    // Walk all pages of "page:*" ten at a time.
    std::vector<std::string> seen;
    std::string after;
    int pages = 0;
    while (true) {
        const auto reply = get("/api/keys?match=page:*&limit=5&valueLimit=64" +
                               (after.empty() ? std::string() : "&after=" + after));
        CHECK(reply.status == 200);
        CHECK(reply.body["matched"] == 26);
        CHECK(reply.body["limit"] == 5);
        for (const auto& entry : reply.body["entries"]) {
            seen.push_back(entry["key"].get<std::string>());
        }
        ++pages;
        if (reply.body["nextCursor"].is_null()) {
            CHECK(reply.body["truncated"] == false);
            break;
        }
        CHECK(reply.body["truncated"] == true);
        after = reply.body["nextCursor"].get<std::string>();
        if (pages > 8) {
            break;
        }
    }
    CHECK(pages == 6);
    CHECK(seen.size() == 26);
    CHECK(std::is_sorted(seen.begin(), seen.end()));
    CHECK(std::adjacent_find(seen.begin(), seen.end()) == seen.end());

    // Value previews, sizes and TTLs.
    const auto one = get("/api/keys?match=page:lon?&valueLimit=64");
    CHECK(one.body["returned"] == 1);
    const auto& entry = one.body["entries"][0];
    CHECK(entry["value"].get<std::string>().size() == 64);
    CHECK(entry["valueBytes"] == 300);
    CHECK(entry["valueTruncated"] == true);
    CHECK(entry["ttlMs"].get<long long>() > 90'000);
    const auto plain = get("/api/keys?match=page:07");
    CHECK(plain.body["entries"][0]["value"] == "value-7");
    CHECK(plain.body["entries"][0]["valueTruncated"] == false);
    CHECK(plain.body["entries"][0]["ttlMs"].is_null());
    CHECK(get("/api/keys?match=nothing-matches-*").body["returned"] == 0);

    // Bad parameters.
    CHECK(get("/api/keys?limit=0").status == 400);
    CHECK(get("/api/keys?limit=abc").status == 400);
    CHECK(get("/api/keys?limit=100000").status == 400);
    CHECK(get("/api/keys?valueLimit=-1").status == 400);
    CHECK(get("/api/keys?match=" + std::string(300, 'a')).status == 400);
    CHECK(command("DELETE page:long").body["status"] == "success");
}

void serverInfo()
{
    const auto reply = get("/api/info");
    CHECK(reply.status == 200);
    CHECK(reply.body["service"] == "MiniRedis");
    CHECK(!reply.body["version"].get<std::string>().empty());
    CHECK(reply.body["compiler"].is_string());
    CHECK(reply.body["http"]["port"].get<int>() > 0);
    CHECK(reply.body["authEnabled"] == false);
    CHECK(reply.body["commands"].get<int>() > 10);
    CHECK(reply.body["configuration"].is_array()); // authentication off: shown
    CHECK(reply.body["components"].is_array());
}

// This server runs without a cluster: GET /api/cluster says so, and the
// CLUSTER command answers like a standalone Redis.
void clusterDisabled()
{
    const auto reply = get("/api/cluster");
    CHECK(reply.status == 200);
    CHECK((reply.body == json{{"enabled", false}}));
    const auto info = command("CLUSTER INFO");
    CHECK(textField(info.body, "status") == "success");
    CHECK(textField(info.body, "output").find("cluster_enabled:0") != std::string::npos);
}

// A one-node cluster behind its own HttpServer: /api/cluster reports the
// real node, CLUSTER SETUP over /api/command assigns every slot to it, and
// writes still work through the routing layer.
void singleNodeCluster()
{
    const auto directory = std::filesystem::temp_directory_path() / "miniredis_http_cluster_test";
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);

    miniredis::cluster::ClusterConfig settings;
    settings.enabled = true;
    settings.name = "http-test";
    settings.port = 0; // any free port
    settings.secret = "http-test-secret-0123456789";
    settings.dataDirectory = directory;
    settings.heartbeatInterval = std::chrono::milliseconds{200};

    miniredis::server::ServerConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.rateLimitPerSecond = 0;

    miniredis::server::MiniRedisService service;
    {
        miniredis::cluster::ClusterNode node(settings, service, false);
        node.start();
        miniredis::server::HttpServer server(service, config);
        server.setCluster(&node);
        const int port = server.bind();
        CHECK(port > 0);
        std::thread thread([&server] { server.listen(); });
        server.waitUntilReady();

        httplib::Client http("127.0.0.1", port);
        http.set_read_timeout(10);
        const auto ask = [&http](const std::string& line) {
            return toReply(http.Post("/api/command", json{{"command", line}}.dump(), "application/json"));
        };

        auto reply = toReply(http.Get("/api/cluster"));
        CHECK(reply.status == 200);
        CHECK(reply.body["enabled"] == true);
        CHECK(reply.body["name"] == "http-test");
        CHECK(reply.body["self"] == node.id());
        CHECK(reply.body["members"].size() == 1);
        CHECK(reply.body["members"][0]["self"] == true);
        CHECK(reply.body["replication"]["role"] == "primary");
        CHECK(reply.body["shards"]["version"] == 0);
        CHECK(reply.body["shards"]["slotCount"] == 16384);
        CHECK(reply.body["migrations"].is_array());
        CHECK(reply.body["counters"].is_object());

        const auto setup = ask("CLUSTER SETUP");
        CHECK(textField(setup.body, "status") == "success");
        CHECK(textField(setup.body, "output").find("16384 slots") != std::string::npos);
        reply = toReply(http.Get("/api/cluster"));
        CHECK(reply.body["shards"]["version"] == 1);
        CHECK(reply.body["shards"]["slotsAssigned"] == 16384);
        CHECK(reply.body["shards"]["ranges"].size() == 1);

        CHECK(textField(ask("SET user:1 Alice").body, "output") == "OK");
        CHECK(textField(ask("GET user:1").body, "output") == "Alice");
        CHECK(textField(ask("CLUSTER KEYSLOT user:1").body, "status") == "success");

        server.stop();
        thread.join();
        node.stop();
    }
    std::filesystem::remove_all(directory, ignored);
}

} // namespace

int main()
{
    miniredis::server::ServerConfig config;
    config.host = "127.0.0.1";
    config.port = 0; // any free port
    config.allowedOrigins = {kAllowedOrigin};
    config.keyListLimit = kKeyListLimit;
    config.maxRequestBodyBytes = kMaxBody;
    config.rateLimitPerSecond = 0; // the concurrency test sends hundreds of requests at once

    miniredis::server::MiniRedisService service;
    miniredis::server::HttpServer server(service, config);
    g_port = server.bind();
    if (g_port <= 0) {
        std::cerr << "could not bind a loopback port\n";
        return 1;
    }
    std::thread serverThread([&server] { server.listen(); });
    server.waitUntilReady();

    const std::vector<std::pair<const char*, std::function<void()>>> tests = {
        {"health endpoint", health},
        {"SET and GET", setAndGet},
        {"DELETE and EXISTS", deleteAndExists},
        {"SIZE and CLEAR", sizeAndClear},
        {"HELP and EXIT", helpAndExit},
        {"Step 2 commands over HTTP", step2CommandsOverHttp},
        {"invalid commands return the engine's errors", invalidCommands},
        {"malformed requests are rejected", malformedRequests},
        {"empty keys and empty values", emptyKeysAndValues},
        {"long and Unicode values", longAndUnicodeValues},
        {"key enumeration", keyEnumeration},
        {"statistics endpoint", statistics},
        {"TTL commands and counters over HTTP", ttlCommandsAndCountersOverHttp},
        {"shared state across clients", sharedStateAcrossClients},
        {"concurrent requests", concurrentRequests},
        {"CORS headers and preflight", corsHeaders},
        {"metrics endpoints", metricsEndpoints},
        {"key pages", keyPages},
        {"server info", serverInfo},
        {"cluster endpoint without a cluster", clusterDisabled},
        {"single-node cluster over HTTP", singleNodeCluster},
    };

    std::size_t failedTests = 0;
    for (const auto& [name, test] : tests) {
        const int failuresBefore = g_failedChecks;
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
        std::cout << (passed ? "[PASS] " : "[FAIL] ") << name << '\n';
    }

    server.stop();
    serverThread.join();

    std::cout << '\n' << (tests.size() - failedTests) << '/' << tests.size() << " tests passed\n";
    return failedTests == 0 ? 0 : 1;
}
