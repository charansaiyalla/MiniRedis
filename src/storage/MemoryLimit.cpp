#include "storage/MemoryLimit.hpp"

#include <cctype>
#include <charconv>
#include <limits>
#include <system_error>

namespace miniredis::storage {

namespace {

bool isSpace(char c)
{
    return std::isspace(static_cast<unsigned char>(c)) != 0;
}

std::string lowercase(std::string_view text)
{
    std::string result;
    result.reserve(text.size());
    for (const char c : text) {
        result += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return result;
}

MemoryLimitSetting rejected(std::string_view text)
{
    std::string error = "invalid memory limit '";
    error += text;
    error += "': expected a whole number of bytes, optionally followed by kb, mb or gb (0 = no limit)";
    return {false, std::nullopt, std::move(error)};
}

} // namespace

MemoryLimitSetting parseMemoryLimit(std::string_view text)
{
    while (!text.empty() && isSpace(text.front())) {
        text.remove_prefix(1);
    }
    while (!text.empty() && isSpace(text.back())) {
        text.remove_suffix(1);
    }
    if (text.empty()) {
        return {true, std::nullopt, {}};
    }

    std::size_t number = 0;
    const char* const end = text.data() + text.size();
    const auto [ptr, error] = std::from_chars(text.data(), end, number);
    if (ptr == text.data() || error != std::errc{}) {
        return rejected(text);
    }

    const std::string unit = lowercase(std::string_view(ptr, static_cast<std::size_t>(end - ptr)));
    std::size_t multiplier = 0;
    if (unit.empty() || unit == "b") {
        multiplier = 1;
    } else if (unit == "kb") {
        multiplier = 1024;
    } else if (unit == "mb") {
        multiplier = 1024 * 1024;
    } else if (unit == "gb") {
        multiplier = std::size_t{1024} * 1024 * 1024;
    } else {
        return rejected(text);
    }

    constexpr std::size_t kMax = std::numeric_limits<std::size_t>::max();
    if (number > kMax / multiplier) {
        return rejected(text);
    }
    const std::size_t bytes = number * multiplier;
    if (bytes == 0) {
        return {true, std::nullopt, {}};
    }
    return {true, bytes, {}};
}

} // namespace miniredis::storage
