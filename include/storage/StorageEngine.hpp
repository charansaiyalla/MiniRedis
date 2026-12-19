#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <unordered_map>

namespace miniredis::storage {

// In-memory key-value store backing MiniRedis.
//
// Keys are case-sensitive, non-empty strings. Values are arbitrary strings
// (including empty ones) stored byte-for-byte as given. The engine does no
// I/O and knows nothing about the CLI, parser or command processor.
//
// Not thread-safe: callers must serialise access if that is ever needed.
class StorageEngine {
public:
    // Inserts key or overwrites its existing value.
    // Throws std::invalid_argument if key is empty.
    void set(const std::string& key, const std::string& value);

    // Returns the value for key, or std::nullopt if key is not present.
    // Throws std::invalid_argument if key is empty.
    [[nodiscard]] std::optional<std::string> get(const std::string& key) const;

    // Removes key. Returns true if it was present, false otherwise.
    // Throws std::invalid_argument if key is empty.
    bool remove(const std::string& key);

    // Returns true if key is present.
    // Throws std::invalid_argument if key is empty.
    [[nodiscard]] bool exists(const std::string& key) const;

    // Returns the number of stored entries.
    [[nodiscard]] std::size_t size() const;

    // Removes all entries.
    void clear();

private:
    std::unordered_map<std::string, std::string> data_;
};

} // namespace miniredis::storage
