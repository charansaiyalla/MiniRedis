#include "server/ServerConfig.hpp"

#include <cctype>
#include <charconv>
#include <string_view>

#include "storage/MemoryLimit.hpp"

namespace miniredis::server {

namespace {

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

std::vector<std::string> splitOrigins(const std::string& list)
{
    std::vector<std::string> origins;
    std::size_t start = 0;
    while (start <= list.size()) {
        const std::size_t comma = list.find(',', start);
        const std::size_t end = comma == std::string::npos ? list.size() : comma;
        std::string origin = trim(std::string_view(list).substr(start, end - start));
        // Browsers send origins without a trailing slash.
        while (!origin.empty() && origin.back() == '/') {
            origin.pop_back();
        }
        if (!origin.empty()) {
            origins.push_back(std::move(origin));
        }
        if (comma == std::string::npos) {
            break;
        }
        start = comma + 1;
    }
    return origins;
}

} // namespace

ConfigResult configFromEnvironment(
    const std::function<std::optional<std::string>(const std::string&)>& lookup)
{
    ServerConfig config;

    if (const auto host = lookup("MINIREDIS_HOST")) {
        const std::string value = trim(*host);
        if (value.empty()) {
            return {std::nullopt, "MINIREDIS_HOST must not be empty"};
        }
        config.host = value;
    }

    if (const auto port = lookup("PORT")) {
        const std::string value = trim(*port);
        int parsed = 0;
        const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
        if (value.empty() || error != std::errc{} || end != value.data() + value.size() || parsed < 0 ||
            parsed > 65535) {
            return {std::nullopt, "PORT must be a number between 0 and 65535, got '" + value + "'"};
        }
        config.port = parsed;
    }

    if (const auto origins = lookup("MINIREDIS_ALLOWED_ORIGINS")) {
        config.allowedOrigins = splitOrigins(*origins);
    }

    if (const auto limit = lookup("MINIREDIS_MAX_MEMORY")) {
        const auto setting = miniredis::storage::parseMemoryLimit(*limit);
        if (!setting.valid) {
            return {std::nullopt, "MINIREDIS_MAX_MEMORY: " + setting.error};
        }
        config.maxMemoryBytes = setting.bytes;
    }

    if (const auto limit = lookup("MINIREDIS_HTTP_RATE_LIMIT")) {
        const std::string value = trim(*limit);
        unsigned parsed = 0;
        const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
        if (value.empty() || error != std::errc{} || end != value.data() + value.size() || parsed > 100000) {
            return {std::nullopt,
                    "MINIREDIS_HTTP_RATE_LIMIT must be a number between 0 and 100000 (requests per second per "
                    "client; 0 = no limit), got '" +
                        value + "'"};
        }
        config.rateLimitPerSecond = parsed;
    }

    if (const auto secure = lookup("MINIREDIS_SECURE_COOKIES")) {
        std::string value = trim(*secure);
        for (char& c : value) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        if (value == "on" || value == "yes" || value == "true" || value == "1") {
            config.secureCookies = true;
        } else if (value == "off" || value == "no" || value == "false" || value == "0") {
            config.secureCookies = false;
        } else {
            return {std::nullopt, "MINIREDIS_SECURE_COOKIES must be on or off, got '" + value + "'"};
        }
    }

    return {config, ""};
}

} // namespace miniredis::server
