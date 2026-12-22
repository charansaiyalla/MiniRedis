// Unit tests for the pieces of the TCP layer that need no network: the line
// framer, the response encoder/decoder, the connection limiter and the TCP
// configuration. Same minimal harness as the other test files.

#include "net/ConnectionLimiter.hpp"
#include "net/LineProtocol.hpp"
#include "net/TcpServerConfig.hpp"

#include <atomic>
#include <cstddef>
#include <exception>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace miniredis::net;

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

std::vector<std::string> drain(LineFramer& framer)
{
    std::vector<std::string> lines;
    while (auto line = framer.nextLine()) {
        lines.push_back(std::move(*line));
    }
    return lines;
}

using Lines = std::vector<std::string>;

// --- Encoder ----------------------------------------------------------------------

void encodesFrames()
{
    CHECK(encodeResponse(ResponseStatus::Ok, "Charan") == "OK 6\r\nCharan\r\n");
    CHECK(encodeResponse(ResponseStatus::Error, "Unknown command") == "ERR 15\r\nUnknown command\r\n");
    CHECK(encodeResponse(ResponseStatus::Bye, "Session closed.") == "BYE 15\r\nSession closed.\r\n");
    CHECK(encodeResponse(ResponseStatus::Ok, "") == "OK 0\r\n\r\n");
    CHECK(encodeResponse(ResponseStatus::Ok, "1) a\n2) b") == "OK 9\r\n1) a\n2) b\r\n");
    CHECK(statusWord(ResponseStatus::Error) == "ERR");
}

// --- Framer -----------------------------------------------------------------------

void framerSplitsLfAndCrlf()
{
    LineFramer framer;
    CHECK(framer.append("SET a 1\nGET a\r\nSIZE\r\n"));
    CHECK(drain(framer) == (Lines{"SET a 1", "GET a", "SIZE"}));
    CHECK(!framer.hasPartialLine());
    CHECK(framer.bufferedBytes() == 0);
}

void framerStripsOnlyOneCarriageReturn()
{
    LineFramer framer;
    CHECK(framer.append("SET a x\r\r\n\r\n\rGET a\n"));
    CHECK(drain(framer) == (Lines{"SET a x\r", "", "\rGET a"}));
}

void framerHandlesFragments()
{
    LineFramer framer;
    const std::string stream = "SET key value\r\nGET key\n";
    Lines lines;
    for (const char c : stream) {
        CHECK(framer.append(std::string_view(&c, 1)));
        for (auto& line : drain(framer)) {
            lines.push_back(std::move(line));
        }
    }
    CHECK(lines == (Lines{"SET key value", "GET key"}));
    // A CRLF split between reads is still one terminator.
    CHECK(framer.append("PING\r"));
    CHECK(!framer.nextLine().has_value());
    CHECK(framer.hasPartialLine());
    CHECK(framer.append("\n"));
    CHECK(drain(framer) == (Lines{"PING"}));
}

void framerKeepsBlankLinesAndPartialTail()
{
    LineFramer framer;
    CHECK(framer.append("\n\r\nSET a 1\nINCOMPLE"));
    CHECK(drain(framer) == (Lines{"", "", "SET a 1"}));
    CHECK(framer.hasPartialLine());
    CHECK(!framer.hasCompleteLine());
    CHECK(framer.bufferedBytes() == 8);
}

void framerAcceptsLineAtTheLimit()
{
    LineFramer framer(16);
    const std::string exact(16, 'x');
    CHECK(framer.append(exact + "\r\n" + exact + "\n"));
    CHECK(drain(framer) == (Lines{exact, exact}));
    // An unterminated line at the limit plus a CR is still acceptable.
    CHECK(framer.append(exact + "\r"));
    CHECK(!framer.overflowed());
    CHECK(framer.append("\n"));
    CHECK(drain(framer) == (Lines{exact}));
}

void framerRejectsOversizedTail()
{
    LineFramer framer(16);
    // Complete lines before the oversized one survive; the long tail does not.
    CHECK(!framer.append("SET a 1\nGET a\n" + std::string(18, 'x')));
    CHECK(framer.overflowed());
    CHECK(drain(framer) == (Lines{"SET a 1", "GET a"}));
    CHECK(!framer.append("more\n"));
    CHECK(!framer.nextLine().has_value());
}

void framerRejectsOversizedCompleteLine()
{
    LineFramer framer(16);
    CHECK(framer.append("GET a\n" + std::string(17, 'y') + "\nGET b\n"));
    CHECK(drain(framer) == (Lines{"GET a"}));
    CHECK(framer.overflowed());
    CHECK(!framer.append("GET c\n"));
}

void framerOverflowsOnGrowthAcrossReads()
{
    LineFramer framer(1000);
    bool accepted = true;
    for (int i = 0; i < 200 && accepted; ++i) {
        accepted = framer.append("0123456789");
    }
    CHECK(!accepted);
    CHECK(framer.overflowed());
    CHECK(framer.bufferedBytes() == 0);
}

void framerBufferStaysSmall()
{
    LineFramer framer;
    for (int i = 0; i < 100'000; ++i) {
        CHECK(framer.append("INCR counter\n"));
        CHECK(framer.nextLine() == std::optional<std::string>("INCR counter"));
    }
    CHECK(framer.bufferedBytes() == 0);
}

// --- Decoder ----------------------------------------------------------------------

void decoderReadsFrames()
{
    ResponseDecoder decoder;
    decoder.append("OK 6\r\nCharan\r\nERR 3\r\nbad\r\nBYE 0\r\n\r\n");
    auto first = decoder.next();
    CHECK(first && first->status == ResponseStatus::Ok && first->payload == "Charan");
    auto second = decoder.next();
    CHECK(second && second->status == ResponseStatus::Error && second->payload == "bad");
    auto third = decoder.next();
    CHECK(third && third->status == ResponseStatus::Bye && third->payload.empty());
    CHECK(!decoder.next().has_value());
    CHECK(decoder.empty());
}

void decoderHandlesFragmentsAndLineBreaksInPayload()
{
    const std::string frame = encodeResponse(ResponseStatus::Ok, "1) a\r\n2) b\n");
    ResponseDecoder decoder;
    for (std::size_t i = 0; i + 1 < frame.size(); ++i) {
        decoder.append(frame.substr(i, 1));
        CHECK(!decoder.next().has_value());
    }
    decoder.append(frame.substr(frame.size() - 1));
    const auto response = decoder.next();
    CHECK(response && response->payload == "1) a\r\n2) b\n");
}

void decoderRejectsMalformedInput()
{
    const auto fails = [](const std::string& bytes, std::size_t maxPayload = 1024) {
        ResponseDecoder decoder(maxPayload);
        decoder.append(bytes);
        try {
            (void)decoder.next();
        } catch (const ProtocolError&) {
            return true;
        }
        return false;
    };
    CHECK(fails("HELLO 1\r\nx\r\n"));
    CHECK(fails("OK\r\n"));
    CHECK(fails("OK -1\r\n"));
    CHECK(fails("OK 1x\r\nx\r\n"));
    CHECK(fails("OK \r\n\r\n"));
    CHECK(fails("OK 1\r\nxy\r\n"));
    CHECK(fails("OK 2000\r\n", 1024));
    CHECK(fails(std::string(64, 'O')));
    CHECK(!fails("OK 1\r\nx"));
}

void encoderAndDecoderRoundTrip()
{
    std::mt19937 random(42);
    std::uniform_int_distribution<int> byte(0, 255);
    std::uniform_int_distribution<int> length(0, 300);
    std::vector<Response> sent;
    std::string stream;
    for (int i = 0; i < 200; ++i) {
        Response response{static_cast<ResponseStatus>(i % 3), {}};
        const int size = length(random);
        for (int j = 0; j < size; ++j) {
            response.payload.push_back(static_cast<char>(byte(random)));
        }
        stream += encodeResponse(response.status, response.payload);
        sent.push_back(std::move(response));
    }
    ResponseDecoder decoder;
    std::vector<Response> received;
    std::uniform_int_distribution<std::size_t> chunk(1, 700);
    for (std::size_t pos = 0; pos < stream.size();) {
        const std::size_t n = std::min(chunk(random), stream.size() - pos);
        decoder.append(std::string_view(stream).substr(pos, n));
        pos += n;
        while (auto response = decoder.next()) {
            received.push_back(std::move(*response));
        }
    }
    CHECK(received.size() == sent.size());
    bool same = received.size() == sent.size();
    for (std::size_t i = 0; same && i < sent.size(); ++i) {
        same = received[i].status == sent[i].status && received[i].payload == sent[i].payload;
    }
    CHECK(same);
}

// --- Connection limiter --------------------------------------------------------------

void limiterEnforcesMaximum()
{
    CHECK_THROWS_AS(ConnectionLimiter(0), std::invalid_argument);
    ConnectionLimiter limiter(2);
    auto a = limiter.tryAcquire();
    auto b = limiter.tryAcquire();
    CHECK(a && b);
    CHECK(limiter.active() == 2);
    CHECK(!limiter.tryAcquire().has_value());
    a.reset();
    CHECK(limiter.active() == 1);
    CHECK(limiter.tryAcquire().has_value()); // acquired and released at once
    CHECK(limiter.active() == 1);
}

void limiterSlotsMove()
{
    ConnectionLimiter limiter(1);
    std::optional<ConnectionLimiter::Slot> slot = limiter.tryAcquire();
    CHECK(slot.has_value());
    ConnectionLimiter::Slot moved = std::move(*slot);
    slot.reset(); // the moved-from slot owns nothing
    CHECK(limiter.active() == 1);
    {
        ConnectionLimiter::Slot other = std::move(moved);
        CHECK(limiter.active() == 1);
    }
    CHECK(limiter.active() == 0);
}

void limiterIsThreadSafe()
{
    ConnectionLimiter limiter(5);
    std::atomic<std::size_t> peak{0};
    std::atomic<std::size_t> inside{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < 5000; ++i) {
                if (auto slot = limiter.tryAcquire()) {
                    const std::size_t now = ++inside;
                    std::size_t seen = peak.load();
                    while (now > seen && !peak.compare_exchange_weak(seen, now)) {
                    }
                    --inside;
                }
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    CHECK(peak.load() <= 5);
    CHECK(limiter.active() == 0);
}

// --- Configuration ------------------------------------------------------------------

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
    const TcpServerConfig config;
    CHECK(config.host == "127.0.0.1");
    CHECK(config.port == 6380);
    CHECK(config.workerCount == 0);
    CHECK(config.maxConnections == 1024);
    CHECK(config.maxLineBytes == 1024 * 1024);
    CHECK(config.idleTimeout.count() == 0);
    CHECK(validate(config).empty());
    const auto result = tcpConfigFromEnvironment(environment({}));
    CHECK(result.config && result.enabled && result.error.empty());
}

void configFromVariables()
{
    const auto result = tcpConfigFromEnvironment(environment({
        {"MINIREDIS_TCP_HOST", " 0.0.0.0 "},
        {"MINIREDIS_TCP_PORT", "7000"},
        {"MINIREDIS_TCP_WORKERS", "3"},
        {"MINIREDIS_TCP_MAX_CONNECTIONS", "50"},
        {"MINIREDIS_TCP_MAX_LINE", "64kb"},
        {"MINIREDIS_TCP_IDLE_TIMEOUT", "30"},
        {"MINIREDIS_TCP_ENABLED", "Off"},
    }));
    CHECK(result.config.has_value());
    if (result.config) {
        CHECK(result.config->host == "0.0.0.0");
        CHECK(result.config->port == 7000);
        CHECK(result.config->workerCount == 3);
        CHECK(result.config->maxConnections == 50);
        CHECK(result.config->maxLineBytes == 64 * 1024);
        CHECK(result.config->idleTimeout == std::chrono::seconds(30));
    }
    CHECK(!result.enabled);
    CHECK(tcpConfigFromEnvironment(environment({{"MINIREDIS_TCP_ENABLED", "yes"}})).enabled);
    CHECK(tcpConfigFromEnvironment(environment({{"MINIREDIS_TCP_PORT", "0"}})).config->port == 0);
}

void configRejectsBadValues()
{
    const std::vector<std::pair<std::string, std::string>> bad = {
        {"MINIREDIS_TCP_HOST", "  "},          {"MINIREDIS_TCP_PORT", "65536"},
        {"MINIREDIS_TCP_PORT", "-1"},          {"MINIREDIS_TCP_PORT", "80x"},
        {"MINIREDIS_TCP_WORKERS", "many"},     {"MINIREDIS_TCP_WORKERS", "5000"},
        {"MINIREDIS_TCP_MAX_CONNECTIONS", "0"}, {"MINIREDIS_TCP_MAX_LINE", "0"},
        {"MINIREDIS_TCP_MAX_LINE", "8"},       {"MINIREDIS_TCP_MAX_LINE", "1gb"},
        {"MINIREDIS_TCP_IDLE_TIMEOUT", "-5"},  {"MINIREDIS_TCP_ENABLED", "maybe"},
    };
    for (const auto& [name, value] : bad) {
        const auto result = tcpConfigFromEnvironment(environment({{name, value}}));
        CHECK(!result.config.has_value());
        CHECK(!result.error.empty());
    }
    TcpServerConfig config;
    config.taskQueueCapacity = 0;
    CHECK(!validate(config).empty());
}

} // namespace

int main()
{
    const std::vector<std::pair<const char*, std::function<void()>>> tests = {
        {"encodes response frames", encodesFrames},
        {"framer splits LF and CRLF lines", framerSplitsLfAndCrlf},
        {"framer strips only one carriage return", framerStripsOnlyOneCarriageReturn},
        {"framer handles fragmented input", framerHandlesFragments},
        {"framer keeps blank lines and a partial tail", framerKeepsBlankLinesAndPartialTail},
        {"framer accepts a line at the limit", framerAcceptsLineAtTheLimit},
        {"framer rejects an oversized unterminated line", framerRejectsOversizedTail},
        {"framer rejects an oversized complete line", framerRejectsOversizedCompleteLine},
        {"framer overflows on growth across reads", framerOverflowsOnGrowthAcrossReads},
        {"framer buffer stays small", framerBufferStaysSmall},
        {"decoder reads frames", decoderReadsFrames},
        {"decoder handles fragments and line breaks in payloads", decoderHandlesFragmentsAndLineBreaksInPayload},
        {"decoder rejects malformed input", decoderRejectsMalformedInput},
        {"encoder and decoder round trip", encoderAndDecoderRoundTrip},
        {"limiter enforces the maximum", limiterEnforcesMaximum},
        {"limiter slots move", limiterSlotsMove},
        {"limiter is thread-safe", limiterIsThreadSafe},
        {"TCP config defaults", configDefaults},
        {"TCP config from environment variables", configFromVariables},
        {"TCP config rejects invalid values", configRejectsBadValues},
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
