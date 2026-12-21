#include "storage/StorageEngine.hpp"

#include <charconv>
#include <limits>
#include <stdexcept>
#include <system_error>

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

// Parses text as a base-10 std::int64_t. std::from_chars accepts an optional
// '-' followed by digits and nothing else (no '+', no whitespace) and reports
// out-of-range values; the whole string must be consumed.
std::optional<std::int64_t> parseInt64(const std::string& text)
{
    std::int64_t value = 0;
    const char* const end = text.data() + text.size();
    const auto [ptr, error] = std::from_chars(text.data(), end, value);
    if (text.empty() || error != std::errc{} || ptr != end) {
        return std::nullopt;
    }
    return value;
}

// current + delta, or nullopt if the result is outside std::int64_t. Checked
// before adding, because signed overflow is undefined behaviour.
std::optional<std::int64_t> checkedAdd(std::int64_t current, std::int64_t delta)
{
    constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
    constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
    if ((delta > 0 && current > kMax - delta) || (delta < 0 && current < kMin - delta)) {
        return std::nullopt;
    }
    return current + delta;
}

} // namespace

void StorageEngine::set(const std::string& key, const std::string& value)
{
    requireValidKey(key);
    // insert_or_assign covers both insert and update with a single lookup.
    data_.insert_or_assign(key, Entry{value, nextVersion()});
}

void StorageEngine::setMany(const std::vector<std::pair<std::string, std::string>>& pairs)
{
    // Validate everything first, so a bad key never leaves a partial write.
    for (const auto& pair : pairs) {
        requireValidKey(pair.first);
    }
    for (const auto& [key, value] : pairs) {
        data_.insert_or_assign(key, Entry{value, nextVersion()});
    }
}

std::optional<std::string> StorageEngine::get(const std::string& key) const
{
    requireValidKey(key);
    // Return by value (a copy): handing out a reference or pointer into the
    // map would dangle after a later set/remove/clear.
    if (const auto it = data_.find(key); it != data_.end()) {
        return it->second.value;
    }
    return std::nullopt;
}

IncrementResult StorageEngine::incrementBy(const std::string& key, std::int64_t delta)
{
    requireValidKey(key);
    const auto it = data_.find(key);

    std::int64_t current = 0; // a missing key counts as 0
    if (it != data_.end()) {
        const std::optional<std::int64_t> parsed = parseInt64(it->second.value);
        if (!parsed) {
            return IncrementError::NotAnInteger;
        }
        current = *parsed;
    }

    const std::optional<std::int64_t> updated = checkedAdd(current, delta);
    if (!updated) {
        return IncrementError::Overflow;
    }

    // Only now is anything written: both failure paths above leave the store
    // (and the version counter) untouched.
    std::string text = std::to_string(*updated);
    if (it != data_.end()) {
        it->second.value = std::move(text);
        it->second.version = nextVersion();
    } else {
        data_.emplace(key, Entry{std::move(text), nextVersion()});
    }
    return *updated;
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

std::optional<std::uint64_t> StorageEngine::version(const std::string& key) const
{
    requireValidKey(key);
    if (const auto it = data_.find(key); it != data_.end()) {
        return it->second.version;
    }
    return std::nullopt;
}

std::size_t StorageEngine::size() const
{
    return data_.size();
}

void StorageEngine::clear()
{
    // lastVersion_ is deliberately kept, so versions are never reused.
    data_.clear();
}

std::vector<std::pair<std::string, std::string>> StorageEngine::entries() const
{
    // Copies, never references: a reference into the map would dangle after a
    // later set/remove/clear or a rehash.
    std::vector<std::pair<std::string, std::string>> result;
    result.reserve(data_.size());
    for (const auto& [key, entry] : data_) {
        result.emplace_back(key, entry.value);
    }
    return result;
}

StorageEngine::MemoryEstimate StorageEngine::memoryEstimate() const
{
    // Model of a node-based std::unordered_map (libstdc++ layout): each entry
    // is one heap node holding a next pointer, the key/Entry pair and a
    // cached hash code. Other standard libraries differ slightly.
    constexpr std::size_t kNodeBytes =
        sizeof(void*) + sizeof(std::pair<const std::string, Entry>) + sizeof(std::size_t);
    // A default-constructed string's capacity is its inline (small-string)
    // capacity; longer strings own a separate heap block of capacity + 1.
    const std::size_t inlineCapacity = std::string().capacity();
    const auto heapBytes = [inlineCapacity](const std::string& text) -> std::size_t {
        return text.capacity() > inlineCapacity ? text.capacity() + 1 : 0;
    };

    MemoryEstimate estimate;
    for (const auto& [key, entry] : data_) {
        estimate.dataBytes += key.size() + entry.value.size();
        estimate.estimatedBytes += kNodeBytes + heapBytes(key) + heapBytes(entry.value);
    }
    // The bucket array: one pointer per bucket. It exists (and is kept after
    // clear()) even when the map is empty.
    estimate.estimatedBytes += data_.bucket_count() * sizeof(void*);
    return estimate;
}

} // namespace miniredis::storage
