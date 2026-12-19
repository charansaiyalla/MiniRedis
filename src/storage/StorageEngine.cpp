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

} // namespace miniredis::storage
