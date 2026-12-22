#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace miniredis::storage {

// A memory limit read from text, such as the MINIREDIS_MAX_MEMORY
// environment variable of both executables.
struct MemoryLimitSetting {
    bool valid = false;
    std::optional<std::size_t> bytes; // nullopt = no limit
    std::string error;                // why the text was rejected
};

// Accepts a whole number of bytes with an optional unit: "1048576",
// "512kb", "64mb", "1gb" (units are case-insensitive and 1024-based; "b"
// is allowed too). "0" means no limit, as does empty or all-space text.
// Anything else, including negative numbers, fractions and values too large
// for std::size_t, is rejected.
[[nodiscard]] MemoryLimitSetting parseMemoryLimit(std::string_view text);

} // namespace miniredis::storage
