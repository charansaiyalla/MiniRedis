#include "storage/StorageEngine.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <iterator>
#include <limits>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>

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

std::string memoryLimitMessage(std::size_t limit, std::size_t needed)
{
    return "StorageEngine: write needs an estimated " + std::to_string(needed) +
           " bytes, more than the memory limit of " + std::to_string(limit) + " bytes";
}

} // namespace

// Flushes the current operation's mutations to the journal when a public
// write ends, whether it returns or throws: evictions that already happened
// must be recorded either way. Declared after the lock_guard, so it runs
// while the lock is still held.
class JournalScope {
public:
    explicit JournalScope(const StorageEngine& engine) noexcept : engine_(engine) {}
    JournalScope(const JournalScope&) = delete;
    JournalScope& operator=(const JournalScope&) = delete;
    ~JournalScope() { engine_.flushJournal(); }

private:
    const StorageEngine& engine_;
};

MemoryLimitError::MemoryLimitError(std::size_t limit, std::size_t needed)
    : std::runtime_error(memoryLimitMessage(limit, needed)), limit_(limit), needed_(needed)
{
}

// --- Construction, copying and moving ---------------------------------------

StorageEngine::StorageEngine() : StorageEngine(TimeSource(&Clock::now)) {}

StorageEngine::StorageEngine(TimeSource now) : now_(std::move(now))
{
    if (!now_) {
        throw std::invalid_argument("StorageEngine: time source must not be empty");
    }
}

// Copying and moving lock the source, which other threads may be using. The
// object under construction cannot be shared yet, so it needs no lock.
// Assignment builds the new contents in a local engine first (locking only
// the source), then swaps them in under this engine's lock: the two locks
// are never held together, so there is no lock order to get wrong.
StorageEngine::StorageEngine(const StorageEngine& other)
{
    const std::lock_guard lock(other.mutex_);
    now_ = other.now_;
    copyFrom(other);
}

StorageEngine& StorageEngine::operator=(const StorageEngine& other)
{
    if (this != &other) {
        // Copy first, then swap: if copying throws, *this is unchanged.
        StorageEngine copy(other);
        const std::lock_guard lock(mutex_);
        swapState(copy);
    }
    return *this;
}

// Moves swap the containers rather than move-constructing them: swap is
// guaranteed to keep iterators and pointers valid, and the entries, the
// expiry index and the recency list hold exactly those into each other.
StorageEngine::StorageEngine(StorageEngine&& other)
{
    const std::lock_guard lock(other.mutex_);
    now_ = other.now_;
    swapState(other);
    other.now_ = now_; // the moved-from engine keeps a working clock
}

StorageEngine& StorageEngine::operator=(StorageEngine&& other)
{
    if (this != &other) {
        StorageEngine taken(std::move(other));
        const std::lock_guard lock(mutex_);
        swapState(taken);
    }
    return *this;
}

void StorageEngine::swapState(StorageEngine& other) noexcept
{
    std::swap(now_, other.now_);
    data_.swap(other.data_);
    expiries_.swap(other.expiries_);
    recency_.swap(other.recency_);
    std::swap(usedBytes_, other.usedBytes_);
    std::swap(dataBytes_, other.dataBytes_);
    std::swap(expiredKeys_, other.expiredKeys_);
    std::swap(evictedKeys_, other.evictedKeys_);
    std::swap(maxMemory_, other.maxMemory_);
    std::swap(lastVersion_, other.lastVersion_);
}

void StorageEngine::copyFrom(const StorageEngine& other)
{
    // The containers cannot simply be copied: entries, the expiry index and
    // the recency list point at each other, and copies would point into
    // other's containers. Rebuild them, least recently used first, so the
    // copy has the same recency order.
    data_.reserve(other.data_.size());
    for (auto r = other.recency_.rbegin(); r != other.recency_.rend(); ++r) {
        const auto& source = *entryIn(other.data_, *r);
        const auto it = insertEntry(source.first, source.second.value);
        it->second.version = source.second.version;
        if (source.second.expiry) {
            setExpiry(it, (*source.second.expiry)->first);
        }
    }
    expiredKeys_ = other.expiredKeys_;
    evictedKeys_ = other.evictedKeys_;
    maxMemory_ = other.maxMemory_;
    lastVersion_ = other.lastVersion_;
}

// --- Memory model ------------------------------------------------------------
//
// A model of libstdc++'s node-based containers on the current platform:
//   - unordered_map node: next pointer + key/Entry pair + cached hash code;
//   - list node: previous and next pointers + the key pointer;
//   - multimap (red-black tree) node: colour, parent, left and right (four
//     words) + the time/key-pointer pair;
//   - a string longer than its inline buffer owns a heap block of length + 1.
// Lengths, not capacities, are used so the figure for an entry can be
// computed before the entry exists (to plan evictions) and is the same when
// it is added and when it is removed.

std::size_t StorageEngine::stringHeapBytes(std::size_t length)
{
    static const std::size_t inlineCapacity = std::string().capacity();
    return length > inlineCapacity ? length + 1 : 0;
}

std::size_t StorageEngine::entryBytes(std::size_t keyLength, std::size_t valueLength, bool expires)
{
    constexpr std::size_t kMapNodeBytes =
        sizeof(void*) + sizeof(std::pair<const std::string, Entry>) + sizeof(std::size_t);
    constexpr std::size_t kRecencyNodeBytes = 2 * sizeof(void*) + sizeof(const std::string*);
    constexpr std::size_t kExpiryNodeBytes = 4 * sizeof(void*) + sizeof(ExpiryIndex::value_type);
    return kMapNodeBytes + kRecencyNodeBytes + stringHeapBytes(keyLength) + stringHeapBytes(valueLength) +
           (expires ? kExpiryNodeBytes : 0);
}

std::size_t StorageEngine::entryBytes(const Map::value_type& entry)
{
    return entryBytes(entry.first.size(), entry.second.value.size(), entry.second.expiry.has_value());
}

std::size_t StorageEngine::bucketBytes() const
{
    // One pointer per bucket. The array exists (and is kept after clear())
    // even when the map is empty.
    return data_.bucket_count() * sizeof(void*);
}

std::size_t StorageEngine::currentUsage() const
{
    return usedBytes_ + bucketBytes();
}

void StorageEngine::account(const Map::value_type& entry) const
{
    usedBytes_ += entryBytes(entry);
    dataBytes_ += entry.first.size() + entry.second.value.size();
}

void StorageEngine::unaccount(const Map::value_type& entry) const
{
    usedBytes_ -= entryBytes(entry);
    dataBytes_ -= entry.first.size() + entry.second.value.size();
}

// --- Lookup, removal and expiry ---------------------------------------------

StorageEngine::Map::iterator StorageEngine::entryIn(Map& map, const std::string* key)
{
    // Every pointer in the recency list and the expiry index names a stored
    // key (verifyIntegrity checks this), so the lookup cannot miss. If that
    // invariant were ever broken, fail loudly instead of using end().
    const auto it = map.find(*key);
    if (it == map.end()) {
        throw std::logic_error("StorageEngine: index refers to a missing key");
    }
    return it;
}

bool StorageEngine::isExpired(const Entry& entry, TimePoint now)
{
    // A key expires at its expiry time exactly, not one tick later.
    return entry.expiry && (*entry.expiry)->first <= now;
}

void StorageEngine::requireValidTtl(std::chrono::milliseconds ttl)
{
    if (ttl <= std::chrono::milliseconds::zero() || ttl > kMaxTtl) {
        throw std::invalid_argument("StorageEngine: ttl must be positive and at most kMaxTtl");
    }
}

StorageEngine::Map::iterator StorageEngine::findLive(const std::string& key, TimePoint now) const
{
    const auto it = data_.find(key);
    if (it != data_.end() && isExpired(it->second, now)) {
        eraseEntry(it);
        ++expiredKeys_;
        return data_.end();
    }
    return it;
}

void StorageEngine::eraseEntry(Map::iterator it) const
{
    unaccount(*it);
    if (it->second.expiry) {
        expiries_.erase(*it->second.expiry);
    }
    recency_.erase(it->second.recency);
    data_.erase(it);
}

std::size_t StorageEngine::reclaimExpired(TimePoint now, std::size_t maxKeys) const
{
    // The index is ordered by expiry time, so the expired keys are exactly a
    // prefix of it: no scanning of live keys.
    std::size_t removed = 0;
    while (removed < maxKeys && !expiries_.empty() && expiries_.begin()->first <= now) {
        eraseEntry(entryIn(data_, expiries_.begin()->second));
        ++expiredKeys_;
        ++removed;
    }
    return removed;
}

std::size_t StorageEngine::pendingExpiredCount(TimePoint now) const
{
    std::size_t count = 0;
    for (auto it = expiries_.begin(); it != expiries_.end() && it->first <= now; ++it) {
        ++count;
    }
    return count;
}

std::size_t StorageEngine::pendingExpiredDataBytes(TimePoint now) const
{
    std::size_t bytes = 0;
    for (auto it = expiries_.begin(); it != expiries_.end() && it->first <= now; ++it) {
        bytes += it->second->size() + entryIn(data_, it->second)->second.value.size();
    }
    return bytes;
}

void StorageEngine::setExpiry(Map::iterator it, TimePoint expiresAt)
{
    // Allocate the new index node first: if that throws, nothing changed.
    const auto position = expiries_.emplace(expiresAt, &it->first);
    unaccount(*it);
    if (it->second.expiry) {
        expiries_.erase(*it->second.expiry);
    }
    it->second.expiry = position;
    account(*it);
}

void StorageEngine::clearExpiry(Map::iterator it) const
{
    if (it->second.expiry) {
        unaccount(*it);
        expiries_.erase(*it->second.expiry);
        it->second.expiry.reset();
        account(*it);
    }
}

// --- Recency and eviction ----------------------------------------------------

void StorageEngine::touch(Map::iterator it) const
{
    // splice relinks the node: O(1), no allocation, the iterator stays valid.
    recency_.splice(recency_.begin(), recency_, it->second.recency);
}

template <typename Done, typename IsWritten>
void StorageEngine::evictUntil(Done done, IsWritten isWritten)
{
    // Walk from the least recently used end. pos is the oldest node known to
    // be written by the current operation (or end()); the candidate is the
    // node just before it, so skipped nodes are never visited twice.
    auto pos = recency_.end();
    while (!done() && pos != recency_.begin()) {
        const auto candidate = std::prev(pos);
        if (isWritten(**candidate)) {
            pos = candidate;
            continue;
        }
        if (journaling()) {
            record({Mutation::Kind::Delete, **candidate, {}, 0, std::nullopt});
        }
        eraseEntry(entryIn(data_, *candidate));
        ++evictedKeys_;
    }
}

void StorageEngine::growForNewKeys(std::size_t newKeys)
{
    if (!maxMemory_ || newKeys == 0) {
        return;
    }
    // The standard guarantees that inserting does not rehash while
    // size() <= max_load_factor() * bucket_count() (for a non-empty table).
    // libstdc++'s initial single bucket is replaced on the first insert, so
    // it counts as no capacity at all.
    const std::size_t buckets = data_.bucket_count();
    const std::size_t capacity =
        buckets <= 1 ? 0
                     : static_cast<std::size_t>(std::floor(static_cast<double>(data_.max_load_factor()) *
                                                           static_cast<double>(buckets)));
    const std::size_t target = data_.size() + newKeys;
    if (target > capacity) {
        // Double like the table's own growth, so rehashing stays amortised.
        data_.reserve(std::max(target, 2 * capacity));
    }
}

template <typename IsWritten>
void StorageEngine::makeRoom(std::size_t added, std::size_t freed, TimePoint now, IsWritten isWritten)
{
    if (!maxMemory_) {
        return;
    }
    const std::size_t limit = *maxMemory_;
    // freed is the cost of entries the write replaces; they are stored and
    // never evicted here, so usedBytes_ >= freed throughout.
    const auto fits = [&] { return usedBytes_ - freed + bucketBytes() + added <= limit; };
    if (fits()) {
        return;
    }
    // With every other key gone, only the bucket array and the write's own
    // entries would be left. If even that is too much, refuse before
    // evicting anything, so a failed write leaves the data as it was.
    const std::size_t needed = bucketBytes() + added;
    if (needed > limit) {
        throw MemoryLimitError(limit, needed);
    }
    // Expired keys are already invisible, so removing them costs nothing.
    while (!fits() && reclaimExpired(now, 1) == 1) {
    }
    evictUntil(fits, isWritten);
}

template <typename IsWritten> void StorageEngine::trimToLimit(TimePoint now, IsWritten isWritten)
{
    if (!maxMemory_) {
        return;
    }
    const auto fits = [this] { return currentUsage() <= *maxMemory_; };
    while (!fits() && reclaimExpired(now, 1) == 1) {
    }
    evictUntil(fits, isWritten);
}

// --- Write helpers -----------------------------------------------------------

StorageEngine::Map::iterator StorageEngine::insertEntry(const std::string& key, std::string value)
{
    // Strong guarantee: the recency node is allocated first and removed again
    // if the map insertion throws.
    recency_.push_front(nullptr);
    Map::iterator it;
    try {
        it = data_.emplace(key, Entry{std::move(value), 0, std::nullopt, recency_.begin()}).first;
    } catch (...) {
        recency_.pop_front();
        throw;
    }
    recency_.front() = &it->first;
    // The version is taken only once nothing can fail any more, so a failed
    // write never uses one.
    it->second.version = nextVersion();
    account(*it);
    return it;
}

StorageEngine::Map::iterator StorageEngine::writeValue(const std::string& key, const std::string& value)
{
    auto it = data_.find(key);
    if (it == data_.end()) {
        return insertEntry(key, value);
    }
    std::string copy = value; // may throw; nothing has changed yet
    unaccount(*it);
    if (it->second.expiry) {
        expiries_.erase(*it->second.expiry);
        it->second.expiry.reset();
    }
    it->second.value.swap(copy);
    it->second.version = nextVersion();
    account(*it);
    touch(it);
    return it;
}

// --- Public operations -------------------------------------------------------

void StorageEngine::set(const std::string& key, const std::string& value)
{
    const std::lock_guard lock(mutex_);
    checkWriteGuard(); // the commit point: before anything changes
    const JournalScope journal(*this);
    requireValidKey(key);
    const TimePoint current = now();
    reclaimExpired(current, kExpireBatchPerWrite);
    const auto existing = findLive(key, current);
    const bool isNew = existing == data_.end();
    const std::size_t freed = isNew ? 0 : entryBytes(*existing);
    const auto isWritten = [&key](const std::string& candidate) { return candidate == key; };
    growForNewKeys(isNew ? 1 : 0); // may rehash: existing is not used below
    makeRoom(entryBytes(key.size(), value.size(), false), freed, current, isWritten);
    recordSet(writeValue(key, value), current);
    trimToLimit(current, isWritten);
}

void StorageEngine::set(const std::string& key, const std::string& value, std::chrono::milliseconds ttl)
{
    const std::lock_guard lock(mutex_);
    checkWriteGuard(); // the commit point: before anything changes
    const JournalScope journal(*this);
    requireValidKey(key);
    requireValidTtl(ttl);
    const TimePoint current = now();
    reclaimExpired(current, kExpireBatchPerWrite);
    const auto existing = findLive(key, current);
    const bool isNew = existing == data_.end();
    const std::size_t freed = isNew ? 0 : entryBytes(*existing);
    const auto isWritten = [&key](const std::string& candidate) { return candidate == key; };
    growForNewKeys(isNew ? 1 : 0); // may rehash: existing is not used below
    makeRoom(entryBytes(key.size(), value.size(), true), freed, current, isWritten);
    // The expiry node is allocated before the value is written, so an
    // allocation failure cannot leave the new value without its TTL.
    const auto position = expiries_.emplace(current + ttl, nullptr);
    Map::iterator it;
    try {
        it = writeValue(key, value);
    } catch (...) {
        expiries_.erase(position);
        throw;
    }
    unaccount(*it);
    position->second = &it->first;
    it->second.expiry = position;
    account(*it);
    recordSet(it, current);
    trimToLimit(current, isWritten);
}

void StorageEngine::setMany(const std::vector<std::pair<std::string, std::string>>& pairs)
{
    const std::lock_guard lock(mutex_);
    checkWriteGuard(); // the commit point: before anything changes
    const JournalScope journal(*this);
    // Validate everything first, so a bad key never leaves a partial write.
    for (const auto& pair : pairs) {
        requireValidKey(pair.first);
    }
    if (pairs.empty()) {
        return;
    }
    const TimePoint current = now();
    reclaimExpired(current, kExpireBatchPerWrite);

    // Plan the whole batch before touching anything: each distinct key ends
    // up with its last value, replacing its current entry if it has one.
    std::unordered_map<std::string_view, std::size_t> finalLength;
    finalLength.reserve(pairs.size());
    for (const auto& [key, value] : pairs) {
        finalLength.insert_or_assign(std::string_view(key), value.size());
    }
    std::size_t added = 0;
    std::size_t freed = 0;
    std::size_t newKeys = 0;
    for (const auto& [key, length] : finalLength) {
        added += entryBytes(key.size(), length, false);
        if (const auto it = findLive(std::string(key), current); it != data_.end()) {
            freed += entryBytes(*it);
        } else {
            ++newKeys;
        }
    }
    const auto isWritten = [&finalLength](const std::string& candidate) {
        return finalLength.contains(std::string_view(candidate));
    };
    growForNewKeys(newKeys);
    makeRoom(added, freed, current, isWritten);

    // Pair by pair, as before: every pair gets its own version and the last
    // pair becomes the most recently used key.
    for (const auto& [key, value] : pairs) {
        recordSet(writeValue(key, value), current);
    }
    trimToLimit(current, isWritten);
}

std::optional<std::string> StorageEngine::get(const std::string& key) const
{
    const std::lock_guard lock(mutex_);
    requireValidKey(key);
    // Return by value (a copy): handing out a reference or pointer into the
    // map would dangle after a later set/remove/clear.
    if (const auto it = findLive(key, now()); it != data_.end()) {
        touch(it);
        return it->second.value;
    }
    return std::nullopt;
}

std::vector<std::optional<std::string>> StorageEngine::getMany(const std::vector<std::string>& keys) const
{
    for (const std::string& key : keys) {
        requireValidKey(key);
    }
    const std::lock_guard lock(mutex_);
    const TimePoint current = now();
    std::vector<std::optional<std::string>> values;
    values.reserve(keys.size());
    for (const std::string& key : keys) {
        if (const auto it = findLive(key, current); it != data_.end()) {
            touch(it);
            values.emplace_back(it->second.value);
        } else {
            values.emplace_back(std::nullopt);
        }
    }
    return values;
}

IncrementResult StorageEngine::incrementBy(const std::string& key, std::int64_t delta)
{
    const std::lock_guard lock(mutex_);
    checkWriteGuard(); // the commit point: before anything changes
    const JournalScope journal(*this);
    requireValidKey(key);
    const TimePoint current = now();
    reclaimExpired(current, kExpireBatchPerWrite);
    const auto it = findLive(key, current);

    std::int64_t value = 0; // a missing key counts as 0
    if (it != data_.end()) {
        const std::optional<std::int64_t> parsed = parseInt64(it->second.value);
        if (!parsed) {
            return IncrementError::NotAnInteger;
        }
        value = *parsed;
    }

    const std::optional<std::int64_t> updated = checkedAdd(value, delta);
    if (!updated) {
        return IncrementError::Overflow;
    }

    // Only now is anything written: both failure paths above leave the store
    // (and the version counter) untouched. An existing key keeps its expiry.
    std::string text = std::to_string(*updated);
    const bool exists = it != data_.end();
    const auto isWritten = [&key](const std::string& candidate) { return candidate == key; };
    if (!exists) {
        growForNewKeys(1); // may rehash; it is only used when the key exists
    }
    makeRoom(entryBytes(key.size(), text.size(), exists && it->second.expiry.has_value()),
             exists ? entryBytes(*it) : 0, current, isWritten);
    if (exists) {
        // makeRoom evicts other keys only, so it is still valid.
        unaccount(*it);
        it->second.value.swap(text);
        it->second.version = nextVersion();
        account(*it);
        touch(it);
        recordSet(it, current);
    } else {
        recordSet(insertEntry(key, std::move(text)), current);
    }
    trimToLimit(current, isWritten);
    return *updated;
}

bool StorageEngine::remove(const std::string& key)
{
    const std::lock_guard lock(mutex_);
    checkWriteGuard(); // the commit point: before anything changes
    const JournalScope journal(*this);
    requireValidKey(key);
    const TimePoint current = now();
    reclaimExpired(current, kExpireBatchPerWrite);
    const auto it = findLive(key, current);
    if (it == data_.end()) {
        return false;
    }
    if (journaling()) {
        record({Mutation::Kind::Delete, key, {}, 0, std::nullopt});
    }
    eraseEntry(it);
    return true;
}

bool StorageEngine::exists(const std::string& key) const
{
    const std::lock_guard lock(mutex_);
    requireValidKey(key);
    return findLive(key, now()) != data_.end();
}

std::optional<std::uint64_t> StorageEngine::version(const std::string& key) const
{
    const std::lock_guard lock(mutex_);
    requireValidKey(key);
    if (const auto it = findLive(key, now()); it != data_.end()) {
        return it->second.version;
    }
    return std::nullopt;
}

bool StorageEngine::expire(const std::string& key, std::chrono::milliseconds ttl)
{
    const std::lock_guard lock(mutex_);
    checkWriteGuard(); // the commit point: before anything changes
    const JournalScope journal(*this);
    requireValidKey(key);
    requireValidTtl(ttl);
    const TimePoint current = now();
    reclaimExpired(current, kExpireBatchPerWrite);
    const auto it = findLive(key, current);
    if (it == data_.end()) {
        return false;
    }
    // Metadata only: the value, its version and its recency stay as they
    // are. An expiry record adds memory, so it is planned like a write.
    const auto isWritten = [&key](const std::string& candidate) { return candidate == key; };
    makeRoom(entryBytes(key.size(), it->second.value.size(), true), entryBytes(*it), current, isWritten);
    setExpiry(it, current + ttl);
    if (journaling()) {
        record({Mutation::Kind::Expire, key, {}, 0, ttl});
    }
    trimToLimit(current, isWritten);
    return true;
}

TtlInfo StorageEngine::ttl(const std::string& key) const
{
    const std::lock_guard lock(mutex_);
    requireValidKey(key);
    const TimePoint current = now();
    const auto it = findLive(key, current);
    if (it == data_.end()) {
        return {TtlStatus::Missing, {}};
    }
    if (!it->second.expiry) {
        return {TtlStatus::NoExpiry, {}};
    }
    // findLive removed the key if its time was up, so this is positive.
    return {TtlStatus::Expiring, (*it->second.expiry)->first - current};
}

bool StorageEngine::persist(const std::string& key)
{
    const std::lock_guard lock(mutex_);
    checkWriteGuard(); // the commit point: before anything changes
    const JournalScope journal(*this);
    requireValidKey(key);
    const TimePoint current = now();
    reclaimExpired(current, kExpireBatchPerWrite);
    const auto it = findLive(key, current);
    if (it == data_.end() || !it->second.expiry) {
        return false;
    }
    clearExpiry(it);
    if (journaling()) {
        record({Mutation::Kind::Persist, key, {}, 0, std::nullopt});
    }
    return true;
}

std::size_t StorageEngine::removeExpired(std::size_t maxKeys)
{
    const std::lock_guard lock(mutex_);
    return reclaimExpired(now(), maxKeys);
}

std::size_t StorageEngine::size() const
{
    const std::lock_guard lock(mutex_);
    return data_.size() - pendingExpiredCount(now());
}

void StorageEngine::clear()
{
    const std::lock_guard lock(mutex_);
    checkWriteGuard(); // the commit point: before anything changes
    const JournalScope journal(*this);
    if (journaling()) {
        record({Mutation::Kind::Clear, {}, {}, 0, std::nullopt});
    }
    // lastVersion_ is deliberately kept, so versions are never reused.
    // Cleared keys were deleted, not expired or evicted, so those counters
    // are kept too, as is the memory limit.
    expiries_.clear();
    recency_.clear();
    data_.clear();
    usedBytes_ = 0;
    dataBytes_ = 0;
}

std::vector<std::pair<std::string, std::string>> StorageEngine::entries() const
{
    const std::lock_guard lock(mutex_);
    // Copies, never references: a reference into the map would dangle after a
    // later set/remove/clear or a rehash.
    const TimePoint current = now();
    std::vector<std::pair<std::string, std::string>> result;
    result.reserve(data_.size());
    for (const auto& [key, entry] : data_) {
        if (!isExpired(entry, current)) {
            result.emplace_back(key, entry.value);
        }
    }
    return result;
}

bool globMatch(std::string_view pattern, std::string_view text)
{
    // Iterative matcher with one backtrack point for the last '*': linear in
    // practice, no recursion.
    std::size_t p = 0;
    std::size_t t = 0;
    std::size_t starP = std::string_view::npos;
    std::size_t starT = 0;
    while (t < text.size()) {
        if (p < pattern.size() && pattern[p] == '*') {
            starP = p++;
            starT = t;
            continue;
        }
        if (p < pattern.size()) {
            char expected = pattern[p];
            bool any = expected == '?';
            std::size_t width = 1;
            if (expected == '\\' && p + 1 < pattern.size()) {
                expected = pattern[p + 1];
                any = false;
                width = 2;
            }
            if (any || expected == text[t]) {
                p += width;
                ++t;
                continue;
            }
        }
        if (starP == std::string_view::npos) {
            return false;
        }
        p = starP + 1;
        t = ++starT;
    }
    while (p < pattern.size() && pattern[p] == '*') {
        ++p;
    }
    return p == pattern.size();
}

StorageEngine::ScanPage StorageEngine::scan(std::string_view after, std::string_view pattern, std::size_t limit,
                                            std::size_t valueLimit) const
{
    const std::lock_guard lock(mutex_);
    const TimePoint current = now();
    ScanPage page;
    // The `limit` smallest matching keys above `after`, in a max-heap.
    const auto byKey = [](const Map::value_type* a, const Map::value_type* b) { return a->first < b->first; };
    std::vector<const Map::value_type*> heap;
    heap.reserve(std::min(limit, data_.size()) + 1);
    std::size_t candidates = 0;
    for (const auto& item : data_) {
        if (isExpired(item.second, current)) {
            continue;
        }
        ++page.total;
        if (!pattern.empty() && !globMatch(pattern, item.first)) {
            continue;
        }
        ++page.matched;
        if (item.first <= after && !after.empty()) {
            continue;
        }
        ++candidates;
        if (limit == 0) {
            continue;
        }
        if (heap.size() < limit) {
            heap.push_back(&item);
            std::push_heap(heap.begin(), heap.end(), byKey);
        } else if (item.first < heap.front()->first) {
            std::pop_heap(heap.begin(), heap.end(), byKey);
            heap.back() = &item;
            std::push_heap(heap.begin(), heap.end(), byKey);
        }
    }
    std::sort_heap(heap.begin(), heap.end(), byKey);
    page.more = candidates > heap.size();
    page.entries.reserve(heap.size());
    for (const auto* item : heap) {
        ScanEntry entry;
        entry.key = item->first;
        const std::string& value = item->second.value;
        entry.valueBytes = value.size();
        std::size_t cut = std::min(value.size(), valueLimit);
        // Do not split a UTF-8 character: back up over continuation bytes.
        while (cut < value.size() && cut > 0 && (static_cast<unsigned char>(value[cut]) & 0xC0U) == 0x80U) {
            --cut;
        }
        entry.value.assign(value, 0, cut);
        if (item->second.expiry) {
            entry.ttl = std::chrono::duration_cast<std::chrono::milliseconds>((*item->second.expiry)->first - current);
        }
        page.entries.push_back(std::move(entry));
    }
    return page;
}

void StorageEngine::setMaxMemory(std::optional<std::size_t> bytes)
{
    const std::lock_guard lock(mutex_);
    const JournalScope journal(*this);
    if (bytes && *bytes == 0) {
        throw std::invalid_argument("StorageEngine: memory limit must be positive (use nullopt for no limit)");
    }
    maxMemory_ = bytes;
    trimToLimit(now(), [](const std::string&) { return false; });
}

std::optional<std::size_t> StorageEngine::maxMemory() const
{
    const std::lock_guard lock(mutex_);
    return maxMemory_;
}

std::size_t StorageEngine::memoryUsage() const
{
    const std::lock_guard lock(mutex_);
    return currentUsage();
}

StorageEngine::MemoryEstimate StorageEngine::memoryEstimate() const
{
    const std::lock_guard lock(mutex_);
    return {dataBytes_ - pendingExpiredDataBytes(now()), currentUsage()};
}

// --- Persistence support -----------------------------------------------------

void StorageEngine::record(Mutation mutation) const
{
    journalBuffer_.push_back(std::move(mutation));
}

void StorageEngine::recordSet(Map::iterator it, TimePoint current) const
{
    if (!journaling()) {
        return;
    }
    std::optional<std::chrono::milliseconds> ttl;
    if (it->second.expiry) {
        // Rounded up: a key must not be replayed as already expired while
        // it still has time left.
        ttl = std::chrono::ceil<std::chrono::milliseconds>((*it->second.expiry)->first - current);
    }
    record({Mutation::Kind::Set, it->first, it->second.value, it->second.version, ttl});
}

void StorageEngine::flushJournal() const noexcept
{
    if (journalBuffer_.empty()) {
        return;
    }
    // Persistence first, then the observer (replication): the group is
    // durable-or-failed before anyone else sees it.
    try {
        if (journal_) {
            journal_(journalBuffer_);
        }
    } catch (...) {
        // The journal reports its own failures; the engine's data is
        // already changed and stays consistent.
    }
    try {
        if (observer_) {
            observer_(journalBuffer_);
        }
    } catch (...) {
        // Same: the observer reports its own failures.
    }
    journalBuffer_.clear();
}

void StorageEngine::setJournal(Journal journal)
{
    const std::lock_guard lock(mutex_);
    journal_ = std::move(journal);
    journalBuffer_.clear();
}

void StorageEngine::setWriteGuard(WriteGuard guard)
{
    const std::lock_guard lock(mutex_);
    writeGuard_ = std::move(guard);
}

void StorageEngine::checkWriteGuard() const
{
    if (!writeGuard_) {
        return;
    }
    if (auto refused = writeGuard_()) {
        throw WriteRefusedError(*refused);
    }
}

void StorageEngine::setObserver(Journal observer)
{
    const std::lock_guard lock(mutex_);
    observer_ = std::move(observer);
    journalBuffer_.clear();
}

StorageEngine::Snapshot StorageEngine::snapshot(const std::function<void()>& atomically) const
{
    const std::lock_guard lock(mutex_);
    if (atomically) {
        atomically();
    }
    const TimePoint current = now();
    Snapshot result;
    result.lastVersion = lastVersion_;
    result.entries.reserve(data_.size());
    // The recency list runs from most to least recently used.
    for (auto node = recency_.rbegin(); node != recency_.rend(); ++node) {
        const auto it = entryIn(data_, *node);
        if (isExpired(it->second, current)) {
            continue;
        }
        std::optional<std::chrono::milliseconds> ttl;
        if (it->second.expiry) {
            ttl = std::chrono::ceil<std::chrono::milliseconds>((*it->second.expiry)->first - current);
        }
        result.entries.push_back({it->first, it->second.value, it->second.version, ttl});
    }
    return result;
}

bool StorageEngine::applyMutation(const Mutation& mutation)
{
    const std::lock_guard lock(mutex_);
    return applyLocked(mutation, now());
}

std::size_t StorageEngine::applyGroup(const std::vector<Mutation>& group, Ownership ownership)
{
    for (const Mutation& mutation : group) {
        if (mutation.kind == Mutation::Kind::Set) {
            requireValidKey(mutation.key); // before anything changes
        }
    }
    const std::lock_guard lock(mutex_);
    if (ownership == Ownership::Required) {
        checkWriteGuard();
    }
    const JournalScope journal(*this);
    const TimePoint current = now();
    std::size_t changed = 0;
    for (const Mutation& mutation : group) {
        if (applyLocked(mutation, current)) {
            ++changed;
        }
        if (journaling()) {
            // Recorded as given (a Set keeps its version and its expiry), so
            // this node's own log and its observers reproduce it exactly.
            record(mutation);
        }
    }
    return changed;
}

void StorageEngine::replaceAll(const std::vector<SnapshotEntry>& entries, std::uint64_t lastVersion)
{
    for (const SnapshotEntry& entry : entries) {
        requireValidKey(entry.key);
    }
    const std::lock_guard lock(mutex_);
    const JournalScope journal(*this);
    const TimePoint current = now();
    const Mutation clearAll{Mutation::Kind::Clear, {}, {}, 0, std::nullopt};
    (void)applyLocked(clearAll, current);
    if (journaling()) {
        record(clearAll);
    }
    // Journaled in groups of at most about 64 MiB, so a large data set does
    // not become one append-only-file record larger than recovery accepts
    // (1 GiB). Readers still see all old or all new data (the lock is held
    // throughout); a crash in the middle leaves a partial copy on disk, and
    // the replica, which then has no synchronised position, syncs again.
    constexpr std::size_t kJournalGroupBytes = 64 * 1024 * 1024;
    std::size_t groupBytes = 0;
    for (const SnapshotEntry& entry : entries) {
        Mutation set{Mutation::Kind::Set, entry.key, entry.value, entry.version, entry.ttl};
        (void)applyLocked(set, current);
        if (journaling()) {
            groupBytes += entry.key.size() + entry.value.size() + 32;
            record(std::move(set));
            if (groupBytes >= kJournalGroupBytes) {
                flushJournal();
                groupBytes = 0;
            }
        }
    }
    lastVersion_ = std::max(lastVersion_, lastVersion);
}

bool StorageEngine::applyLocked(const Mutation& mutation, TimePoint current)
{
    const bool expiredAlready = mutation.ttl && *mutation.ttl <= std::chrono::milliseconds::zero();
    switch (mutation.kind) {
    case Mutation::Kind::Set: {
        requireValidKey(mutation.key);
        if (expiredAlready) {
            const auto it = data_.find(mutation.key);
            if (it != data_.end()) {
                eraseEntry(it);
            }
            return false;
        }
        const std::uint64_t before = lastVersion_;
        const auto it = writeValue(mutation.key, mutation.value);
        if (mutation.ttl) {
            setExpiry(it, current + *mutation.ttl);
        }
        it->second.version = mutation.version;
        lastVersion_ = std::max(before, mutation.version);
        return true;
    }
    case Mutation::Kind::Delete: {
        const auto it = data_.find(mutation.key);
        if (it == data_.end()) {
            return false;
        }
        eraseEntry(it);
        return true;
    }
    case Mutation::Kind::Clear:
        expiries_.clear();
        recency_.clear();
        data_.clear();
        usedBytes_ = 0;
        dataBytes_ = 0;
        return true;
    case Mutation::Kind::Expire: {
        const auto it = data_.find(mutation.key);
        if (it == data_.end() || !mutation.ttl) {
            return false;
        }
        if (expiredAlready) {
            eraseEntry(it);
            return true;
        }
        setExpiry(it, current + *mutation.ttl);
        return true;
    }
    case Mutation::Kind::Persist: {
        const auto it = data_.find(mutation.key);
        if (it == data_.end() || !it->second.expiry) {
            return false;
        }
        clearExpiry(it);
        return true;
    }
    }
    return false;
}

void StorageEngine::restoreLastVersion(std::uint64_t version)
{
    const std::lock_guard lock(mutex_);
    lastVersion_ = std::max(lastVersion_, version);
}

void StorageEngine::shrinkIndex()
{
    const std::lock_guard lock(mutex_);
    // Rehashing moves no element: the key pointers held by the recency
    // list and the expiry index stay valid.
    data_.rehash(0);
}

std::optional<std::size_t> StorageEngine::tryProbe(std::chrono::milliseconds timeout) const
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        std::unique_lock lock(mutex_, std::try_to_lock);
        if (lock.owns_lock()) {
            return data_.size();
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return std::nullopt;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

StorageEngine::Stats StorageEngine::stats() const
{
    const std::lock_guard lock(mutex_);
    const TimePoint current = now();
    const std::size_t pending = pendingExpiredCount(current);
    Stats result;
    result.keys = data_.size() - pending;
    result.expiringKeys = expiries_.size() - pending;
    result.expiredKeys = expiredKeys_;
    result.evictedKeys = evictedKeys_;
    result.dataBytes = dataBytes_ - pendingExpiredDataBytes(current);
    result.memoryBytes = currentUsage();
    result.maxMemoryBytes = maxMemory_;
    return result;
}

bool StorageEngine::verifyIntegrity() const
{
    const std::lock_guard lock(mutex_);
    if (recency_.size() != data_.size()) {
        return false;
    }
    std::size_t used = 0;
    std::size_t data = 0;
    std::size_t expiring = 0;
    for (const auto& entry : data_) {
        if (*entry.second.recency != &entry.first) {
            return false;
        }
        if (entry.second.expiry) {
            if ((*entry.second.expiry)->second != &entry.first) {
                return false;
            }
            ++expiring;
        }
        used += entryBytes(entry);
        data += entry.first.size() + entry.second.value.size();
    }
    for (const std::string* key : recency_) {
        const auto it = data_.find(*key);
        if (it == data_.end() || &it->first != key) {
            return false;
        }
    }
    return expiring == expiries_.size() && used == usedBytes_ && data == dataBytes_;
}

} // namespace miniredis::storage
