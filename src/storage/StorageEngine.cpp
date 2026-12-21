#include "storage/StorageEngine.hpp"

#include <stdexcept>

namespace miniredis::storage {

namespace {

// Every key-taking operation validates its key, not just set(). An empty key
// can never be stored, so treating it as a plain "miss" in get/exists/remove
// would silently hide a caller bug; failing loudly keeps the contract uniform.
void requireValidKey(const std::string& key)
{
    if (key.empty()) {
        throw std::invalid_argument("StorageEngine: key must not be empty");
    }
}

} // namespace

void StorageEngine::set(const std::string& key, const std::string& value)
{
    requireValidKey(key);
    // insert_or_assign covers both insert and update with a single lookup.
    data_.insert_or_assign(key, value);
}

std::optional<std::string> StorageEngine::get(const std::string& key) const
{
    requireValidKey(key);
    // Return by value (a copy): handing out a reference or pointer into the
    // map would dangle after a later set/remove/clear.
    if (const auto it = data_.find(key); it != data_.end()) {
        return it->second;
    }
    return std::nullopt;
}

bool StorageEngine::remove(const std::string& key)
{
    requireValidKey(key);
    return data_.erase(key) > 0;
}

bool StorageEngine::exists(const std::string& key) const
{
    requireValidKey(key);
    return data_.contains(key);
}

std::size_t StorageEngine::size() const
{
    return data_.size();
}

void StorageEngine::clear()
{
    data_.clear();
}

std::vector<std::pair<std::string, std::string>> StorageEngine::entries() const
{
    // Copies, never references: a reference into the map would dangle after a
    // later set/remove/clear or a rehash.
    std::vector<std::pair<std::string, std::string>> result;
    result.reserve(data_.size());
    for (const auto& [key, value] : data_) {
        result.emplace_back(key, value);
    }
    return result;
}

StorageEngine::MemoryEstimate StorageEngine::memoryEstimate() const
{
    // Model of a node-based std::unordered_map (libstdc++ layout): each entry
    // is one heap node holding a next pointer, the key/value pair and a
    // cached hash code. Other standard libraries differ slightly.
    constexpr std::size_t kNodeBytes =
        sizeof(void*) + sizeof(std::pair<const std::string, std::string>) + sizeof(std::size_t);
    // A default-constructed string's capacity is its inline (small-string)
    // capacity; longer strings own a separate heap block of capacity + 1.
    const std::size_t inlineCapacity = std::string().capacity();
    const auto heapBytes = [inlineCapacity](const std::string& text) -> std::size_t {
        return text.capacity() > inlineCapacity ? text.capacity() + 1 : 0;
    };

    MemoryEstimate estimate;
    for (const auto& [key, value] : data_) {
        estimate.dataBytes += key.size() + value.size();
        estimate.estimatedBytes += kNodeBytes + heapBytes(key) + heapBytes(value);
    }
    // The bucket array: one pointer per bucket. It exists (and is kept after
    // clear()) even when the map is empty.
    estimate.estimatedBytes += data_.bucket_count() * sizeof(void*);
    return estimate;
}

} // namespace miniredis::storage
