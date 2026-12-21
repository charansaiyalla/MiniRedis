#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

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

    // Returns a copy of every stored key-value pair, in unspecified order.
    // Read-only: the copies are independent of the store, so callers can
    // neither observe later changes through them nor modify the store.
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> entries() const;

    // Approximate heap memory used by the stored data, for monitoring.
    //   dataBytes      - exact sum of key and value lengths (the payload).
    //   estimatedBytes - an ESTIMATE of the memory the container uses: one
    //                    hash node per entry, heap blocks for strings too long
    //                    to be stored inline (from their real capacities) and
    //                    the bucket array. Allocator bookkeeping, alignment
    //                    and memory already freed but kept by the heap are not
    //                    included, so this is not a physical RAM measurement.
    struct MemoryEstimate {
        std::size_t dataBytes = 0;
        std::size_t estimatedBytes = 0;
    };
    [[nodiscard]] MemoryEstimate memoryEstimate() const;

private:
    std::unordered_map<std::string, std::string> data_;
};

} // namespace miniredis::storage
