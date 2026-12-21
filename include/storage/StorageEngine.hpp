#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace miniredis::storage {

// Why an integer update (incrementBy) was refused. The stored value is
// unchanged in both cases.
enum class IncrementError {
    NotAnInteger, // the stored value is not a base-10 std::int64_t
    Overflow,     // the result would leave the std::int64_t range
};

// The new value after a successful update, or why it failed.
using IncrementResult = std::variant<std::int64_t, IncrementError>;

// In-memory key-value store backing MiniRedis.
//
// Keys are case-sensitive, non-empty strings. Values are arbitrary strings
// (including empty ones) stored byte-for-byte as given. The engine does no
// I/O and knows nothing about the CLI, parser or command processor.
//
// Versions: every write (set, each pair of setMany, a successful
// incrementBy) stamps the written entry with the next value of one counter
// shared by the whole store, starting at 1. So within one StorageEngine:
//   - a key's version changes every time its value is written, even if the
//     new value equals the old one;
//   - a version number is never reused, also not after remove() or clear(),
//     so a deleted and re-created key always gets a newer version;
//   - a larger version means a later write.
// Reads never change versions. Versions start again at 1 in a new
// StorageEngine (data is not persisted). A 64-bit counter cannot wrap in
// practice (2^64 writes).
//
// Not thread-safe: callers must serialise access if that is ever needed.
class StorageEngine {
public:
    // Inserts key or overwrites its existing value.
    // Throws std::invalid_argument if key is empty.
    void set(const std::string& key, const std::string& value);

    // Stores every pair, in order; a key given more than once ends up with
    // its last value. All keys are checked before anything is written, so if
    // any key is empty, std::invalid_argument is thrown and the store is
    // unchanged. An empty list does nothing.
    void setMany(const std::vector<std::pair<std::string, std::string>>& pairs);

    // Returns the value for key, or std::nullopt if key is not present.
    // Throws std::invalid_argument if key is empty.
    [[nodiscard]] std::optional<std::string> get(const std::string& key) const;

    // Adds delta to the integer stored under key and returns the new value.
    // A missing key counts as 0, so it is created with the value delta.
    // The stored value must be a base-10 std::int64_t: an optional '-' and
    // digits, nothing else (no '+', spaces or decimal point; leading zeros
    // are accepted). The result is stored in canonical form, e.g. "007" + 1
    // stores "8". If the value is not such an integer, or the result would
    // overflow, an IncrementError is returned and nothing changes.
    // Throws std::invalid_argument if key is empty.
    [[nodiscard]] IncrementResult incrementBy(const std::string& key, std::int64_t delta);

    // Removes key. Returns true if it was present, false otherwise.
    // Throws std::invalid_argument if key is empty.
    bool remove(const std::string& key);

    // Returns true if key is present.
    // Throws std::invalid_argument if key is empty.
    [[nodiscard]] bool exists(const std::string& key) const;

    // Returns the version of key's current value (see the class comment), or
    // std::nullopt if key is not present.
    // Throws std::invalid_argument if key is empty.
    [[nodiscard]] std::optional<std::uint64_t> version(const std::string& key) const;

    // Returns the number of stored entries.
    [[nodiscard]] std::size_t size() const;

    // Removes all entries. The version counter is not reset.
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
    // What is stored per key. Kept private: callers see values and versions
    // through the public functions only. Room for later metadata (e.g. an
    // expiry time) belongs here.
    struct Entry {
        std::string value;
        std::uint64_t version = 0;
    };

    // Returns the version for the next write.
    std::uint64_t nextVersion() { return ++lastVersion_; }

    std::unordered_map<std::string, Entry> data_;
    std::uint64_t lastVersion_ = 0; // 0 = nothing written yet
};

} // namespace miniredis::storage
