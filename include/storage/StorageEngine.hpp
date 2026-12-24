#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <mutex>
#include <optional>
#include <string_view>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace miniredis::storage {

// Redis-style glob: * any characters, ? one character, \ escapes the next.
[[nodiscard]] bool globMatch(std::string_view pattern, std::string_view text);

// Why an integer update (incrementBy) was refused. The stored value is
// unchanged in both cases.
enum class IncrementError {
    NotAnInteger, // the stored value is not a base-10 std::int64_t
    Overflow,     // the result would leave the std::int64_t range
};

// The new value after a successful update, or why it failed.
using IncrementResult = std::variant<std::int64_t, IncrementError>;

// What ttl() found for a key.
enum class TtlStatus {
    Missing,  // no such key (or it has expired)
    NoExpiry, // the key exists and never expires
    Expiring, // the key exists and expires after TtlInfo::remaining
};

// remaining is only meaningful for TtlStatus::Expiring, where it is always
// greater than zero: a key whose time is up is already Missing.
struct TtlInfo {
    TtlStatus status = TtlStatus::Missing;
    std::chrono::steady_clock::duration remaining{};
};

// One change to the stored data, as recorded for persistence (see
// StorageEngine::setJournal). A write operation produces a group of them:
// MSET one Set per pair, any write a Delete per key it evicted.
//
//   Set      key = value with `version`; `ttl` is the time left (nullopt:
//            no expiry). Also produced by INCR/DECR, which keep the expiry.
//   Delete   key removed by DELETE or evicted under the memory limit.
//   Clear    every key removed.
//   Expire   key's expiry set to `ttl` from now.
//   Persist  key's expiry removed.
//
// Keys removed because they expired are not recorded: a key's expiry is
// recorded with it, so it expires again on replay.
struct Mutation {
    enum class Kind : std::uint8_t { Set = 1, Delete = 2, Clear = 3, Expire = 4, Persist = 5 };
    Kind kind = Kind::Set;
    std::string key;
    std::string value;
    std::uint64_t version = 0;
    std::optional<std::chrono::milliseconds> ttl;
};

// Receives the mutations of one write operation, in order. Called with the
// engine's lock held, so groups arrive in exactly the order the operations
// took effect. Must not call back into the engine, and should not throw
// (an exception is caught and ignored).
using Journal = std::function<void(std::vector<Mutation>& group)>;

// An entry as stored, for snapshots and restore.
struct SnapshotEntry {
    std::string key;
    std::string value;
    std::uint64_t version = 0;
    std::optional<std::chrono::milliseconds> ttl; // time left; nullopt: no expiry
};

// Thrown by a write that cannot fit within the memory limit even after every
// key the write does not touch has been evicted. The store is unchanged:
// nothing was written and nothing was evicted (expired keys may have been
// removed, and the hash table may have grown for the write, neither of which
// is visible through the data).
class MemoryLimitError : public std::runtime_error {
public:
    MemoryLimitError(std::size_t limit, std::size_t needed);
    [[nodiscard]] std::size_t limit() const noexcept { return limit_; }
    // Estimated bytes the write's own entries (plus the bucket array) need.
    [[nodiscard]] std::size_t needed() const noexcept { return needed_; }

private:
    std::size_t limit_;
    std::size_t needed_;
};

// Thrown by a write that the write guard refused (see
// StorageEngine::setWriteGuard). Nothing was changed. The message is the
// guard's, e.g. a cluster primary's "CLUSTERDOWN ... write lease ..." text.
class WriteRefusedError : public std::runtime_error {
public:
    explicit WriteRefusedError(const std::string& message) : std::runtime_error(message) {}
};

// Decides at a write's commit point whether this store may still change:
// nullopt to allow, or the reason to refuse. Called with the engine's lock
// held, so it must be quick and must not call back into the engine.
using WriteGuard = std::function<std::optional<std::string>()>;

// In-memory key-value store backing MiniRedis.
//
// Keys are case-sensitive, non-empty strings. Values are arbitrary strings
// (including empty ones) stored byte-for-byte as given. The engine does no
// I/O and knows nothing about the CLI, parser or command processor.
//
// Versions: every write of a value (set, each pair of setMany, a successful
// incrementBy) stamps the written entry with the next value of one counter
// shared by the whole store, starting at 1. So within one StorageEngine:
//   - a key's version changes every time its value is written, even if the
//     new value equals the old one;
//   - a version number is never reused, also not after remove(), clear(),
//     expiry or eviction, so a re-created key always gets a newer version;
//   - a larger version means a later write.
// Reads never change versions, and neither do expire() and persist(): a
// version identifies a value, and they leave the value as it is.
// Versions start again at 1 in a new StorageEngine (data is not persisted).
// A 64-bit counter cannot wrap in practice (2^64 writes).
//
// Expiry (TTL): a key may carry an expiry time. From that moment on it is
// treated exactly like a missing key by every operation. Times come from a
// monotonic clock (std::chrono::steady_clock by default), so changing the
// system date neither expires nor revives keys. Expired keys are removed
//   - lazily: an operation that looks a key up removes it if it has expired;
//   - actively: every write first removes up to kExpireBatchPerWrite keys
//     whose time is up, and removeExpired() removes a bounded batch on
//     request (for a periodic maintenance task).
// Whole-store reads (size, entries, stats) leave keys that have expired but
// are not yet removed out of their counts; memory figures include them,
// because they still occupy memory until removed.
//
// Memory: the engine keeps a running ESTIMATE of the memory its data uses
// (see memoryUsage). With a limit set (setMaxMemory), a write that would go
// over it first removes expired keys, then evicts the least recently used
// keys it does not itself write, until it fits. If it cannot fit even with
// all of those gone, it throws MemoryLimitError and changes nothing.
// Recency: a successful get() and every successful write of a value make a
// key the most recently used; exists, version, ttl, expire and persist do
// not.
//
// Logical constness: get, exists, version and ttl are const because they do
// not change any key's value, version or expiry as seen through this class.
// They may still update bookkeeping: remove a key whose time is up (which
// was already invisible) and, for get, the key's recency.
//
// Thread safety: one engine may be used from any number of threads at once.
// Every public member function locks one internal std::mutex for its whole
// duration, so each call is atomic: other threads see the store either
// before or after it, never in between. That covers compound operations
// too: incrementBy's read-modify-write, setMany's whole batch (planning,
// evictions and writes), getMany's whole read, clear(), and the expiry,
// recency, memory-accounting and eviction bookkeeping each call does. The
// lock is taken when a call starts, which is its linearization point.
// A plain mutex rather than a reader/writer lock: even get() writes (it
// updates recency and may remove an expired key), so almost no call could
// share the lock. Sequences of calls are not atomic together: GET then SET
// from one thread can interleave with other threads' calls. Results are
// returned as copies, never as references into the store. The time source
// is the only outside code run while the lock is held (expiry decisions
// must use a time consistent with the data); it must be thread-safe, fast,
// and must not call back into the engine. Construction and destruction are
// not synchronised: no other thread may use an engine while it is being
// constructed or destroyed.
class StorageEngine {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    // Returns the current time. Injectable so tests can control time; see
    // the thread-safety notes for its requirements.
    using TimeSource = std::function<TimePoint()>;

    // Longest accepted time to live: 100 years of 365 days. Far beyond any
    // real use, and small enough that now + ttl can never overflow.
    static constexpr std::chrono::seconds kMaxTtl{3'153'600'000};

    // How many expired keys a write removes before doing its own work.
    static constexpr std::size_t kExpireBatchPerWrite = 20;

    // Uses std::chrono::steady_clock::now.
    StorageEngine();
    // Uses now for every time reading. Throws std::invalid_argument if now
    // is empty.
    explicit StorageEngine(TimeSource now);

    // Copies are independent snapshots (including the memory limit and
    // counters); a moved-from engine is empty, unlimited and usable.
    StorageEngine(const StorageEngine& other);
    StorageEngine& operator=(const StorageEngine& other);
    StorageEngine(StorageEngine&& other);
    StorageEngine& operator=(StorageEngine&& other);
    ~StorageEngine() = default;

    // Inserts key or overwrites its existing value. Any expiry the key had is
    // removed: the new value does not expire.
    // Throws std::invalid_argument if key is empty, MemoryLimitError if the
    // entry cannot fit within the memory limit.
    void set(const std::string& key, const std::string& value);

    // Like set, but the new value expires after ttl.
    // Throws std::invalid_argument if key is empty or ttl is not in
    // (0, kMaxTtl], MemoryLimitError as set; nothing is changed then.
    void set(const std::string& key, const std::string& value, std::chrono::milliseconds ttl);

    // Stores every pair, in order; a key given more than once ends up with
    // its last value. Like set, every written key loses its expiry.
    // All or nothing: all keys are checked, and the memory needed for the
    // whole batch is planned, before anything is written or evicted. If any
    // key is empty (std::invalid_argument) or the batch cannot fit
    // (MemoryLimitError), the store is unchanged. An empty list does nothing.
    void setMany(const std::vector<std::pair<std::string, std::string>>& pairs);

    // Returns the value for key, or std::nullopt if key is not present.
    // Throws std::invalid_argument if key is empty.
    [[nodiscard]] std::optional<std::string> get(const std::string& key) const;

    // Returns the value of each key, in order (std::nullopt where missing),
    // read under one lock: a concurrent setMany is seen completely or not at
    // all. Each key found becomes the most recently used, in order.
    // Throws std::invalid_argument if any key is empty.
    [[nodiscard]] std::vector<std::optional<std::string>> getMany(const std::vector<std::string>& keys) const;

    // Adds delta to the integer stored under key and returns the new value.
    // A missing key counts as 0, so it is created with the value delta (and
    // no expiry); an existing key keeps its expiry.
    // The stored value must be a base-10 std::int64_t: an optional '-' and
    // digits, nothing else (no '+', spaces or decimal point; leading zeros
    // are accepted). The result is stored in canonical form, e.g. "007" + 1
    // stores "8". If the value is not such an integer, or the result would
    // overflow, an IncrementError is returned and nothing changes.
    // Throws std::invalid_argument if key is empty, MemoryLimitError as set.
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

    // Makes an existing key expire after ttl, replacing any earlier expiry.
    // Returns false (and creates nothing) if key is not present. The value
    // and its version are unchanged.
    // Throws std::invalid_argument if key is empty or ttl is not in
    // (0, kMaxTtl], MemoryLimitError if the expiry record cannot fit;
    // nothing is changed then.
    bool expire(const std::string& key, std::chrono::milliseconds ttl);

    // Reports whether key exists and, if it expires, the time left.
    // Throws std::invalid_argument if key is empty.
    [[nodiscard]] TtlInfo ttl(const std::string& key) const;

    // Removes key's expiry. Returns true if key existed and had one, false
    // otherwise. The value and its version are unchanged.
    // Throws std::invalid_argument if key is empty.
    bool persist(const std::string& key);

    // Active expiry: removes up to maxKeys keys whose time is up, earliest
    // first, and returns how many were removed. Only expired keys are
    // touched, so the cost is bounded by maxKeys whatever the store's size.
    std::size_t removeExpired(std::size_t maxKeys);

    // Returns the number of stored entries.
    [[nodiscard]] std::size_t size() const;

    // Removes all entries. The version counter is not reset, and neither are
    // the memory limit and the expired/evicted counters.
    void clear();

    // Returns a copy of every stored key-value pair, in unspecified order.
    // Read-only: the copies are independent of the store, so callers can
    // neither observe later changes through them nor modify the store.
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> entries() const;

    // One page of keys in byte order, for browsing a large store: the live
    // keys greater than `after` that match the glob `pattern` (* any
    // characters, ? one character, \ escapes; empty = all), at most `limit`
    // of them. Values are cut to `valueLimit` bytes (on a UTF-8 character
    // boundary). One pass under the lock: O(keys x log limit), and only the
    // returned values are copied. Reads do not change the LRU order.
    struct ScanEntry {
        std::string key;
        std::string value;            // at most valueLimit bytes
        std::size_t valueBytes = 0;   // the full size
        std::optional<std::chrono::milliseconds> ttl; // remaining, if the key expires
    };
    struct ScanPage {
        std::size_t total = 0;   // live keys in the store
        std::size_t matched = 0; // live keys matching the pattern (whole store)
        bool more = false;       // more matching keys after the last entry
        std::vector<ScanEntry> entries;
    };
    [[nodiscard]] ScanPage scan(std::string_view after, std::string_view pattern, std::size_t limit,
                                std::size_t valueLimit) const;

    // Sets the memory limit in bytes of estimated usage (see memoryUsage),
    // or removes it with std::nullopt. Lowering the limit below the current
    // usage removes expired keys and then evicts least recently used keys
    // at once until usage fits. Throws std::invalid_argument for 0.
    void setMaxMemory(std::optional<std::size_t> bytes);
    [[nodiscard]] std::optional<std::size_t> maxMemory() const;

    // ESTIMATED bytes used by the stored data: per entry, its hash node, the
    // heap blocks of a key or value too long for the string's inline buffer,
    // its recency-list node and, if it expires, its expiry-index node; plus
    // the hash table's bucket array. Based on a model of libstdc++'s
    // containers and on string lengths, not measured: allocator headers,
    // alignment, spare string capacity and memory the heap keeps after a
    // free are not included. Includes expired keys that are not yet removed.
    // This is the figure the memory limit applies to.
    [[nodiscard]] std::size_t memoryUsage() const;

    //   dataBytes      - exact sum of key and value lengths of live keys.
    //   estimatedBytes - memoryUsage().
    struct MemoryEstimate {
        std::size_t dataBytes = 0;
        std::size_t estimatedBytes = 0;
    };
    [[nodiscard]] MemoryEstimate memoryEstimate() const;

    // Counters for monitoring, read together.
    struct Stats {
        std::size_t keys = 0;             // live keys, as size()
        std::size_t expiringKeys = 0;     // live keys that have an expiry
        std::uint64_t expiredKeys = 0;    // keys removed because they expired
        std::uint64_t evictedKeys = 0;    // keys evicted to respect the limit
        std::size_t dataBytes = 0;        // as MemoryEstimate::dataBytes
        std::size_t memoryBytes = 0;      // as memoryUsage()
        std::optional<std::size_t> maxMemoryBytes; // the limit, if any
    };
    [[nodiscard]] Stats stats() const;

    // Health probe: tries to take the engine's lock for at most `timeout`
    // (retrying try_lock, so a stuck lock cannot block the caller) and
    // returns the number of stored entries, or nullopt if the lock could not
    // be taken in time. Does not touch expiry or recency.
    [[nodiscard]] std::optional<std::size_t> tryProbe(std::chrono::milliseconds timeout) const;

    // --- Persistence support ------------------------------------------------
    //
    // Installs (or, with an empty function, removes) the journal that
    // receives every write's mutations. Not copied or moved with the data.
    void setJournal(Journal journal);

    // A consistent copy of every live entry, least recently used first, and
    // the version counter, taken under one lock. `atomically` (may be empty)
    // runs while that lock is held, so nothing can change between it and the
    // copy: the persistence layer rotates its log there.
    struct Snapshot {
        std::vector<SnapshotEntry> entries;
        std::uint64_t lastVersion = 0;
    };
    [[nodiscard]] Snapshot snapshot(const std::function<void()>& atomically = {}) const;

    // Recovery: re-applies a recorded mutation exactly (a Set keeps its
    // version and becomes the most recently used key). A Set or Expire whose
    // ttl is not positive removes the key instead (it expired while the
    // server was down). Not journaled; not subject to the memory limit.
    // Returns false for a mutation that found nothing to change.
    bool applyMutation(const Mutation& mutation);

    // --- Replication support --------------------------------------------------
    //
    // A second journal that receives every group after the persistence
    // journal, under the same lock (replication streams it to replicas).
    void setObserver(Journal observer);

    // --- Write ownership -------------------------------------------------------
    //
    // Installs (or, with an empty function, removes) the write guard. It is
    // the COMMIT POINT of every write: it runs under the engine's lock at
    // the start of set, setMany, incrementBy, remove, expire, persist and
    // clear, and of applyGroup(..., Ownership::Required), before anything
    // changes. If it refuses, the write throws WriteRefusedError and changes
    // nothing (not even expired keys). If it allows, the write happens in the
    // same critical section: no other write, read, journal append or
    // observer call can come between the check and the change. A cluster
    // primary uses it to tie every write to its write lease (a write that
    // waited for the lock while the lease ran out is refused, not applied).
    // Not guarded: replication and recovery (applyGroup with
    // Ownership::Bypass, replaceAll, applyMutation) and expiry
    // (removeExpired, lazy expiry on reads), which follow decisions already
    // made, and evictions inside an allowed write.
    void setWriteGuard(WriteGuard guard);
    enum class Ownership {
        Bypass,   // replication stream, cleanup of slots this node gave away
        Required, // data this node takes ownership of (a migration import)
    };
    // Applies a group of mutations received from elsewhere (a replication
    // stream, a shard migration) as one operation: atomically with respect
    // to every other call, exactly as applyMutation does each one, and
    // JOURNALED (unlike applyMutation), so this node's persistence keeps
    // them. Not subject to the memory limit. Returns how many changed
    // something. Throws std::invalid_argument for an empty key in a Set,
    // before anything changes.
    std::size_t applyGroup(const std::vector<Mutation>& group, Ownership ownership = Ownership::Bypass);
    // Replaces every entry with `entries` in one operation (a replica's
    // initial synchronisation): readers see either all of the old data or
    // all of the new. Journaled as a Clear followed by one Set per entry.
    void replaceAll(const std::vector<SnapshotEntry>& entries, std::uint64_t lastVersion);
    // Raises the version counter to at least `version` (from a snapshot).
    void restoreLastVersion(std::uint64_t version);
    // Shrinks the hash table's bucket array to what the current keys need
    // (it otherwise never shrinks, and counts toward the memory limit).
    // Recovery calls it after replaying without a limit. Keeps every
    // element in place.
    void shrinkIndex();

    // Checks every internal invariant: the recency list and the expiry index
    // hold exactly the stored keys, and the running memory totals equal a
    // full recount. O(n); for tests and diagnostics.
    [[nodiscard]] bool verifyIntegrity() const;

private:
    // Expiry times, earliest first, each pointing at its key inside data_.
    // Pointers to unordered_map elements stay valid until the element is
    // erased (rehashing does not move nodes), unlike iterators.
    using ExpiryIndex = std::multimap<TimePoint, const std::string*>;
    // Recency order for eviction: most recently used first. The eviction
    // policy lives in four functions (insertion in insertEntry, touch,
    // eraseEntry and evictUntil); FIFO would make touch do nothing,
    // LFU would replace this list with frequency buckets.
    using RecencyList = std::list<const std::string*>;

    // What is stored per key. Kept private: callers see values, versions and
    // expiry through the public functions only.
    struct Entry {
        std::string value;
        std::uint64_t version = 0;
        // Position in expiries_ if the key expires; its key is the expiry time.
        std::optional<ExpiryIndex::iterator> expiry;
        RecencyList::iterator recency;
    };
    using Map = std::unordered_map<std::string, Entry>;

    [[nodiscard]] TimePoint now() const { return now_(); }
    std::uint64_t nextVersion() { return ++lastVersion_; }

    static bool isExpired(const Entry& entry, TimePoint now);
    static void requireValidTtl(std::chrono::milliseconds ttl);
    // Exchanges every member with other.
    void swapState(StorageEngine& other) noexcept;
    // Replaces this engine's data with a deep copy of other's.
    void copyFrom(const StorageEngine& other);

    // --- memory model
    static std::size_t stringHeapBytes(std::size_t length);
    static std::size_t entryBytes(std::size_t keyLength, std::size_t valueLength, bool expires);
    static std::size_t entryBytes(const Map::value_type& entry);
    [[nodiscard]] std::size_t bucketBytes() const;
    // memoryUsage() for callers that already hold the lock.
    [[nodiscard]] std::size_t currentUsage() const;
    // The only two places that change the running totals.
    void account(const Map::value_type& entry) const;
    void unaccount(const Map::value_type& entry) const;

    // --- lookup and removal
    // The entry for key, or data_.end() if it is missing. An expired entry
    // is removed first (lazy expiry) and reported as missing.
    Map::iterator findLive(const std::string& key, TimePoint now) const;
    // The entry that a recency-list or expiry-index pointer refers to.
    static Map::iterator entryIn(Map& map, const std::string* key);
    // Removes an entry with its expiry record, recency node and accounting.
    void eraseEntry(Map::iterator it) const;
    // Removes up to maxKeys expired entries, earliest first.
    std::size_t reclaimExpired(TimePoint now, std::size_t maxKeys) const;
    // Number of entries that have expired at time now but are still stored;
    // whole-store reads leave them out.
    [[nodiscard]] std::size_t pendingExpiredCount(TimePoint now) const;
    [[nodiscard]] std::size_t pendingExpiredDataBytes(TimePoint now) const;

    // --- recency
    void touch(Map::iterator it) const;

    // --- memory limit
    // Under a memory limit, grows the hash table now if inserting newKeys
    // keys could make it rehash, so that makeRoom sees the final bucket array
    // and a successful write never leaves usage above the limit. May rehash:
    // invalidates map iterators (not pointers to keys).
    void growForNewKeys(std::size_t newKeys);
    // Makes room for a write that adds `added` estimated bytes and frees
    // `freed` (its overwritten entries). isWritten(key) is true for keys the
    // write itself stores, which are never evicted for it. Throws
    // MemoryLimitError before changing anything visible if the write cannot
    // fit even with every other key evicted.
    template <typename IsWritten>
    void makeRoom(std::size_t added, std::size_t freed, TimePoint now, IsWritten isWritten);
    // After a write: evicts other keys while usage exceeds the limit (the
    // bucket array can grow during the write itself).
    template <typename IsWritten> void trimToLimit(TimePoint now, IsWritten isWritten);
    // Evicts least recently used keys not written by the current operation
    // until done() is true or no such key is left.
    template <typename Done, typename IsWritten> void evictUntil(Done done, IsWritten isWritten);

    // --- writes
    // Inserts a new entry (key must not be stored) as most recently used.
    Map::iterator insertEntry(const std::string& key, std::string value);
    // Inserts or overwrites key with no expiry, as most recently used.
    Map::iterator writeValue(const std::string& key, const std::string& value);
    void setExpiry(Map::iterator it, TimePoint expiresAt);
    void clearExpiry(Map::iterator it) const;

    // Guards every member below, and now_ against assignment.
    mutable std::mutex mutex_;
    TimeSource now_;
    // mutable: const lookups remove expired keys and update recency (see the
    // class comment), which also changes the running totals.
    mutable Map data_;
    mutable ExpiryIndex expiries_;
    mutable RecencyList recency_;
    mutable std::size_t usedBytes_ = 0; // sum of entryBytes over data_
    mutable std::size_t dataBytes_ = 0; // sum of key + value lengths over data_
    mutable std::uint64_t expiredKeys_ = 0;
    std::uint64_t evictedKeys_ = 0;
    std::optional<std::size_t> maxMemory_;
    std::uint64_t lastVersion_ = 0; // 0 = nothing written yet

    // --- journal
    // The current operation's mutations, flushed to journal_ once it ends
    // (by JournalScope, on success and on failure alike, so evictions that
    // did happen are recorded). Empty unless journal_ is set.
    Journal journal_;
    Journal observer_;
    WriteGuard writeGuard_;
    // With the lock held: throws WriteRefusedError if the guard refuses.
    void checkWriteGuard() const;
    [[nodiscard]] bool journaling() const noexcept { return journal_ || observer_; }
    bool applyLocked(const Mutation& mutation, TimePoint current);
    mutable std::vector<Mutation> journalBuffer_;
    friend class JournalScope;
    void record(Mutation mutation) const;
    void recordSet(Map::iterator it, TimePoint now) const;
    void flushJournal() const noexcept;
};

} // namespace miniredis::storage
