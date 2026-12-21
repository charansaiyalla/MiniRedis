// Unit tests for the service layer used by the HTTP server: MiniRedisService
// (command execution, key listing, statistics, locking) and ServerConfig.
// No network is involved. Same minimal harness as the other test files.

#include "server/MiniRedisService.hpp"
#include "server/ServerConfig.hpp"

#include <cstddef>
#include <exception>
#include <functional>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using miniredis::processor::CommandResult;
using miniredis::processor::CommandStatus;
using miniredis::server::configFromEnvironment;
using miniredis::server::MiniRedisService;
using miniredis::server::ServerConfig;

namespace {

int g_failedChecks = 0;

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

bool isResult(const CommandResult& result, CommandStatus status, const std::string& message)
{
    return result.status == status && result.message == message;
}

bool isSuccess(const CommandResult& result, const std::string& message)
{
    return isResult(result, CommandStatus::SUCCESS, message);
}

// --- MiniRedisService ---------------------------------------------------------

void setGetDeleteExists()
{
    MiniRedisService service;
    CHECK(isSuccess(service.execute("SET username Charan"), "OK"));
    CHECK(isSuccess(service.execute("GET username"), "Charan"));
    CHECK(isSuccess(service.execute("EXISTS username"), "1"));
    CHECK(isSuccess(service.execute("DELETE username"), "1"));
    CHECK(isSuccess(service.execute("DELETE username"), "0"));
    CHECK(isSuccess(service.execute("EXISTS username"), "0"));
    CHECK(isSuccess(service.execute("GET username"), "(nil)"));
}

void sizeClearHelpExit()
{
    MiniRedisService service;
    CHECK(isSuccess(service.execute("SIZE"), "0"));
    CHECK(isSuccess(service.execute("SET a 1"), "OK"));
    CHECK(isSuccess(service.execute("set b 2"), "OK"));
    CHECK(isSuccess(service.execute("SIZE"), "2"));
    CHECK(isSuccess(service.execute("CLEAR"), "OK"));
    CHECK(isSuccess(service.execute("SIZE"), "0"));

    const CommandResult help = service.execute("HELP");
    CHECK(help.status == CommandStatus::SUCCESS);
    CHECK(help.message.rfind("Available commands", 0) == 0);

    // EXIT is reported, but the service (and its data) keeps working.
    CHECK(isSuccess(service.execute("SET kept 1"), "OK"));
    CHECK(isResult(service.execute("EXIT"), CommandStatus::EXIT, "Exiting MiniRedis."));
    CHECK(isSuccess(service.execute("GET kept"), "1"));
    // QUIT likewise ends only the caller's session.
    CHECK(isResult(service.execute("quit"), CommandStatus::EXIT, "Session closed."));
    CHECK(isSuccess(service.execute("GET kept"), "1"));
}

void step2CommandsThroughService()
{
    miniredis::server::MiniRedisService service;
    CHECK(isSuccess(service.execute("PING"), "PONG"));
    CHECK(isSuccess(service.execute("MSET a 1 b 2"), "OK"));
    CHECK(isSuccess(service.execute("INCR a"), "2"));
    CHECK(isSuccess(service.execute("DECR b"), "1"));
    CHECK(isSuccess(service.execute("MGET a b c"), "1) 2\n2) 1\n3) (nil)"));
    CHECK(isSuccess(service.execute("DBSIZE"), "2"));
    CHECK(isResult(service.execute("SET t x"), CommandStatus::SUCCESS, "OK"));
    CHECK(isResult(service.execute("INCR t"), CommandStatus::ERROR,
                   "Value is not an integer or is out of range."));
    CHECK(isSuccess(service.execute("FLUSHDB"), "OK"));
    CHECK(isSuccess(service.execute("DBSIZE"), "0"));
}

void parseErrorsUseParserMessages()
{
    MiniRedisService service;
    CHECK(isResult(service.execute("FOO bar"), CommandStatus::ERROR,
                   "Unknown command 'FOO'. Type HELP for a list of commands."));
    CHECK(isResult(service.execute("GET"), CommandStatus::ERROR,
                   "Wrong number of arguments for GET: expected 1, got 0. Usage: GET key"));
    CHECK(isResult(service.execute("SET onlykey"), CommandStatus::ERROR,
                   "SET requires a value after the key. Usage: SET key value"));
    CHECK(isResult(service.execute(""), CommandStatus::ERROR,
                   "Empty command. Type HELP for a list of commands."));
    CHECK(isResult(service.execute("   "), CommandStatus::ERROR,
                   "Empty command. Type HELP for a list of commands."));
    CHECK(isSuccess(service.execute("SIZE"), "0")); // errors changed nothing
}

void emptyAndSpacedValues()
{
    MiniRedisService service;
    CHECK(isSuccess(service.execute("SET empty "), "OK"));
    CHECK(isSuccess(service.execute("GET empty"), ""));
    CHECK(isSuccess(service.execute("SET greeting   hello  world"), "OK"));
    CHECK(isSuccess(service.execute("GET greeting"), "  hello  world"));
}

void listKeysSortedWithValues()
{
    MiniRedisService service;
    (void)service.execute("SET username Charan");
    (void)service.execute("SET city Hyderabad");
    (void)service.execute("SET role Developer");
    (void)service.execute("SET empty ");

    const auto listing = service.listKeys(100);
    CHECK(listing.total == 4);
    CHECK(!listing.truncated);
    const std::vector<std::pair<std::string, std::string>> expected = {
        {"city", "Hyderabad"}, {"empty", ""}, {"role", "Developer"}, {"username", "Charan"}};
    CHECK(listing.entries == expected);
}

void listKeysRespectsLimit()
{
    MiniRedisService service;
    for (int i = 0; i < 10; ++i) {
        (void)service.execute("SET key" + std::to_string(i) + " v");
    }
    const auto listing = service.listKeys(3);
    CHECK(listing.total == 10);
    CHECK(listing.truncated);
    CHECK(listing.entries.size() == 3);
    CHECK(listing.entries[0].first == "key0");
    CHECK(listing.entries[2].first == "key2");

    const auto none = service.listKeys(0);
    CHECK(none.total == 10 && none.truncated && none.entries.empty());

    MiniRedisService emptyService;
    const auto empty = emptyService.listKeys(10);
    CHECK(empty.total == 0 && !empty.truncated && empty.entries.empty());
}

void statsReflectData()
{
    MiniRedisService service;
    const auto before = service.stats();
    CHECK(before.keys == 0);
    CHECK(before.dataBytes == 0);

    (void)service.execute("SET ab xyz");
    (void)service.execute("SET long " + std::string(500, 'x'));
    const auto after = service.stats();
    CHECK(after.keys == 2);
    CHECK(after.dataBytes == 5 + 4 + 500);
    CHECK(after.estimatedMemoryBytes > before.estimatedMemoryBytes + 500);
#if defined(_WIN32) || defined(__linux__)
    CHECK(after.processMemoryBytes.has_value() && *after.processMemoryBytes > 0);
#endif
}

void concurrentCommandsAreSerialised()
{
    // Many threads write distinct keys while others read listings and
    // statistics. With the service lock, nothing is lost or corrupted.
    MiniRedisService service;
    constexpr int kWriters = 8;
    constexpr int kPerWriter = 500;
    std::vector<std::thread> threads;
    for (int w = 0; w < kWriters; ++w) {
        threads.emplace_back([&service, w] {
            for (int i = 0; i < kPerWriter; ++i) {
                const std::string key = "w" + std::to_string(w) + "_" + std::to_string(i);
                (void)service.execute("SET " + key + " " + std::to_string(i));
            }
        });
    }
    for (int r = 0; r < 2; ++r) {
        threads.emplace_back([&service] {
            for (int i = 0; i < 50; ++i) {
                (void)service.listKeys(10);
                (void)service.stats();
                (void)service.execute("SIZE");
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    CHECK(isSuccess(service.execute("SIZE"), std::to_string(kWriters * kPerWriter)));
    CHECK(service.listKeys(1).total == static_cast<std::size_t>(kWriters * kPerWriter));
    CHECK(isSuccess(service.execute("GET w3_499"), "499"));
}

// --- ServerConfig -----------------------------------------------------------------

std::function<std::optional<std::string>(const std::string&)> environment(
    std::map<std::string, std::string> variables)
{
    return [variables = std::move(variables)](const std::string& name) -> std::optional<std::string> {
        const auto it = variables.find(name);
        if (it == variables.end()) {
            return std::nullopt;
        }
        return it->second;
    };
}

void configDefaults()
{
    const auto result = configFromEnvironment(environment({}));
    CHECK(result.config.has_value());
    const ServerConfig defaults;
    CHECK(result.config->host == "127.0.0.1");
    CHECK(result.config->port == 8080);
    CHECK(result.config->allowedOrigins == defaults.allowedOrigins);
}

void configFromVariables()
{
    const auto result = configFromEnvironment(environment({
        {"MINIREDIS_HOST", "0.0.0.0"},
        {"PORT", "10000"},
        {"MINIREDIS_ALLOWED_ORIGINS", " https://miniredis.example.com/ , http://localhost:5173,, "},
    }));
    CHECK(result.config.has_value());
    CHECK(result.config->host == "0.0.0.0");
    CHECK(result.config->port == 10000);
    CHECK(result.config->allowedOrigins ==
          (std::vector<std::string>{"https://miniredis.example.com", "http://localhost:5173"}));
}

void configRejectsBadValues()
{
    for (const std::string bad : {"", "abc", "80x", "-1", "65536", "99999999999"}) {
        const auto result = configFromEnvironment(environment({{"PORT", bad}}));
        CHECK(!result.config.has_value());
        CHECK(!result.error.empty());
    }
    CHECK(!configFromEnvironment(environment({{"MINIREDIS_HOST", "  "}})).config.has_value());
    CHECK(configFromEnvironment(environment({{"PORT", "0"}})).config.has_value());
}

} // namespace

int main()
{
    const std::vector<std::pair<const char*, std::function<void()>>> tests = {
        {"SET, GET, DELETE and EXISTS", setGetDeleteExists},
        {"SIZE, CLEAR, HELP and EXIT", sizeClearHelpExit},
        {"Step 2 commands through the service", step2CommandsThroughService},
        {"parse errors use the parser's messages", parseErrorsUseParserMessages},
        {"empty and spaced values", emptyAndSpacedValues},
        {"listKeys is sorted and includes values", listKeysSortedWithValues},
        {"listKeys respects the limit", listKeysRespectsLimit},
        {"stats reflect stored data", statsReflectData},
        {"concurrent commands are serialised", concurrentCommandsAreSerialised},
        {"config defaults", configDefaults},
        {"config from environment variables", configFromVariables},
        {"config rejects invalid values", configRejectsBadValues},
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

    std::cout << '\n' << (tests.size() - failedTests) << '/' << tests.size() << " tests passed\n";
    return failedTests == 0 ? 0 : 1;
}
