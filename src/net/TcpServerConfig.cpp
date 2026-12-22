#include "net/TcpServerConfig.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <limits>
#include <string_view>

#include "storage/MemoryLimit.hpp"

namespace miniredis::net {

namespace {

constexpr std::size_t kMaxWorkers = 1024;
constexpr std::size_t kMinLineBytes = 16;
constexpr std::size_t kMaxLineBytesLimit = 64ULL * 1024 * 1024;
constexpr std::size_t kMinRequestBytes = 64;
constexpr std::size_t kMaxRequestBytesLimit = 512ULL * 1024 * 1024;
constexpr std::size_t kMinResponseBytes = 1024;
constexpr std::size_t kMaxResponseBytesLimit = 1024ULL * 1024 * 1024;

std::string trim(std::string_view text)
{
    const auto isSpace = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
    while (!text.empty() && isSpace(text.front())) {
        text.remove_prefix(1);
    }
    while (!text.empty() && isSpace(text.back())) {
        text.remove_suffix(1);
    }
    return std::string(text);
}

std::optional<std::uint64_t> parseNumber(const std::string& text)
{
    std::uint64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || error != std::errc{} || end != text.data() + text.size()) {
        return std::nullopt;
    }
    return value;
}

// 1/0, true/false, on/off, yes/no (any case); empty counts as true.
std::optional<bool> parseFlag(const std::string& raw)
{
    std::string value = trim(raw);
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (value == "0" || value == "false" || value == "off" || value == "no") {
        return false;
    }
    if (value.empty() || value == "1" || value == "true" || value == "on" || value == "yes") {
        return true;
    }
    return std::nullopt;
}

std::optional<std::size_t> parseSize(const std::string& raw)
{
    const auto size = miniredis::storage::parseMemoryLimit(raw);
    if (!size.valid || !size.bytes) {
        return std::nullopt;
    }
    return *size.bytes;
}

} // namespace

std::string validate(const TcpServerConfig& config)
{
    if (config.host.empty()) {
        return "the TCP host must not be empty";
    }
    if (config.workerCount > kMaxWorkers) {
        return "the TCP worker count must be at most " + std::to_string(kMaxWorkers);
    }
    if (config.taskQueueCapacity == 0) {
        return "the TCP task queue capacity must be at least 1";
    }
    if (config.maxConnections == 0) {
        return "the TCP connection limit must be at least 1";
    }
    if (config.maxLineBytes < kMinLineBytes || config.maxLineBytes > kMaxLineBytesLimit) {
        return "the TCP line limit must be between " + std::to_string(kMinLineBytes) + " and " +
               std::to_string(kMaxLineBytesLimit) + " bytes";
    }
    if (config.maxRequestBytes < kMinRequestBytes || config.maxRequestBytes > kMaxRequestBytesLimit) {
        return "the RESP request limit must be between " + std::to_string(kMinRequestBytes) + " and " +
               std::to_string(kMaxRequestBytesLimit) + " bytes";
    }
    if (config.maxResponseBytes < kMinResponseBytes || config.maxResponseBytes > kMaxResponseBytesLimit) {
        return "the TCP response limit must be between " + std::to_string(kMinResponseBytes) + " and " +
               std::to_string(kMaxResponseBytesLimit) + " bytes";
    }
    if (config.idleTimeout.count() < 0) {
        return "the TCP idle timeout must not be negative";
    }
    return "";
}

TcpConfigResult tcpConfigFromEnvironment(
    const std::function<std::optional<std::string>(const std::string&)>& lookup)
{
    TcpServerConfig config;
    bool enabled = true;
    const auto fail = [](std::string message) { return TcpConfigResult{std::nullopt, true, std::move(message)}; };

    if (const auto raw = lookup("MINIREDIS_TCP_ENABLED")) {
        const auto flag = parseFlag(*raw);
        if (!flag) {
            return fail("MINIREDIS_TCP_ENABLED must be 1/0, true/false, on/off or yes/no, got '" + trim(*raw) + "'");
        }
        enabled = *flag;
    }
    if (const auto raw = lookup("MINIREDIS_TCP_HOST")) {
        config.host = trim(*raw);
        if (config.host.empty()) {
            return fail("MINIREDIS_TCP_HOST must not be empty");
        }
    }
    if (const auto raw = lookup("MINIREDIS_TCP_PORT")) {
        const std::string value = trim(*raw);
        const auto port = parseNumber(value);
        if (!port || *port > std::numeric_limits<std::uint16_t>::max()) {
            return fail("MINIREDIS_TCP_PORT must be a number between 0 and 65535, got '" + value + "'");
        }
        config.port = static_cast<std::uint16_t>(*port);
    }
    if (const auto raw = lookup("MINIREDIS_TCP_WORKERS")) {
        const std::string value = trim(*raw);
        const auto workers = parseNumber(value);
        if (!workers || *workers > kMaxWorkers) {
            return fail("MINIREDIS_TCP_WORKERS must be a number between 0 and " + std::to_string(kMaxWorkers) +
                        ", got '" + value + "'");
        }
        config.workerCount = static_cast<std::size_t>(*workers);
    }
    if (const auto raw = lookup("MINIREDIS_TCP_MAX_CONNECTIONS")) {
        const std::string value = trim(*raw);
        const auto limit = parseNumber(value);
        if (!limit || *limit == 0 || *limit > 1'000'000) {
            return fail("MINIREDIS_TCP_MAX_CONNECTIONS must be a number between 1 and 1000000, got '" + value + "'");
        }
        config.maxConnections = static_cast<std::size_t>(*limit);
    }
    if (const auto raw = lookup("MINIREDIS_TCP_MAX_LINE")) {
        const auto size = parseSize(*raw);
        if (!size) {
            return fail("MINIREDIS_TCP_MAX_LINE must be a size such as 65536, 64kb or 1mb, got '" + trim(*raw) + "'");
        }
        config.maxLineBytes = *size;
    }
    if (const auto raw = lookup("MINIREDIS_TCP_MAX_RESPONSE")) {
        const auto size = parseSize(*raw);
        if (!size) {
            return fail("MINIREDIS_TCP_MAX_RESPONSE must be a size such as 64mb, got '" + trim(*raw) + "'");
        }
        config.maxResponseBytes = *size;
    }
    if (const auto raw = lookup("MINIREDIS_TCP_IDLE_TIMEOUT")) {
        const std::string value = trim(*raw);
        const auto seconds = parseNumber(value);
        if (!seconds || *seconds > 7ULL * 24 * 3600) {
            return fail("MINIREDIS_TCP_IDLE_TIMEOUT must be a number of seconds between 0 and 604800, got '" +
                        value + "'");
        }
        config.idleTimeout = std::chrono::seconds(static_cast<std::chrono::seconds::rep>(*seconds));
    }
    if (std::string error = validate(config); !error.empty()) {
        return fail(std::move(error));
    }
    return TcpConfigResult{config, enabled, ""};
}

TcpConfigResult respConfigFromEnvironment(
    const std::function<std::optional<std::string>(const std::string&)>& lookup)
{
    // The shared settings (workers, connections, idle timeout, response
    // limit, host) come from the MINIREDIS_TCP_* variables.
    TcpConfigResult result = tcpConfigFromEnvironment(lookup);
    if (!result.config) {
        return result;
    }
    const auto fail = [](std::string message) { return TcpConfigResult{std::nullopt, true, std::move(message)}; };
    TcpServerConfig& config = *result.config;
    config.port = kDefaultRespPort;
    result.enabled = true;

    if (const auto raw = lookup("MINIREDIS_RESP_ENABLED")) {
        const auto flag = parseFlag(*raw);
        if (!flag) {
            return fail("MINIREDIS_RESP_ENABLED must be 1/0, true/false, on/off or yes/no, got '" + trim(*raw) +
                        "'");
        }
        result.enabled = *flag;
    }
    if (const auto raw = lookup("MINIREDIS_RESP_HOST")) {
        config.host = trim(*raw);
        if (config.host.empty()) {
            return fail("MINIREDIS_RESP_HOST must not be empty");
        }
    }
    if (const auto raw = lookup("MINIREDIS_RESP_PORT")) {
        const std::string value = trim(*raw);
        const auto port = parseNumber(value);
        if (!port || *port > std::numeric_limits<std::uint16_t>::max()) {
            return fail("MINIREDIS_RESP_PORT must be a number between 0 and 65535, got '" + value + "'");
        }
        config.port = static_cast<std::uint16_t>(*port);
    }
    if (const auto raw = lookup("MINIREDIS_RESP_MAX_REQUEST")) {
        const auto size = parseSize(*raw);
        if (!size) {
            return fail("MINIREDIS_RESP_MAX_REQUEST must be a size such as 8mb, got '" + trim(*raw) + "'");
        }
        config.maxRequestBytes = *size;
    }
    if (std::string error = validate(config); !error.empty()) {
        return fail(std::move(error));
    }
    return result;
}

} // namespace miniredis::net
