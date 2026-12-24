# Module reference

This is a reference for each module as currently implemented. Signatures are copied from the public headers. Helpers in unnamed namespaces are internal to their `.cpp` file and are described only where they explain behaviour. For how the modules fit together, see [architecture.md](architecture.md); for the user-visible command syntax, see [commands.md](commands.md).

The four modules, the expiry worker and the thread pool are compiled into the static library target `miniredis_core` (see `CMakeLists.txt`); the networking code is in `miniredis_net` ([Networking](#networking)). Include paths are relative to `include/`, for example `#include "storage/StorageEngine.hpp"`.

---

## Storage Engine

| | |
|---|---|
| Headers | `include/storage/StorageEngine.hpp`, `include/storage/ExpiryWorker.hpp`, `include/storage/MemoryLimit.hpp` |
| Sources | `src/storage/StorageEngine.cpp`, `src/storage/ExpiryWorker.cpp`, `src/storage/MemoryLimit.cpp` |
| Namespace | `miniredis::storage` |
| Main types | `class StorageEngine`, `class ExpiryWorker`, `parseMemoryLimit` |
| Dependencies | Standard library only (containers, `<chrono>`, `<mutex>`, `<thread>`, `<functional>`, `<charconv>`); `miniredis_core` links the platform thread library (`Threads::Threads`) |

```cpp
enum class IncrementError { NotAnInteger, Overflow };
using IncrementResult = std::variant<std::int64_t, IncrementError>;
enum class TtlStatus { Missing, NoExpiry, Expiring };
struct TtlInfo { TtlStatus status; std::chrono::steady_clock::duration remaining; };
class MemoryLimitError : public std::runtime_error { /* limit(), needed() */ };

class StorageEngine {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    using TimeSource = std::function<TimePoint()>;
    static constexpr std::chrono::seconds kMaxTtl{3'153'600'000}; // 100 years

    StorageEngine();                          // uses steady_clock::now
    explicit StorageEngine(TimeSource now);   // for tests; throws if empty
    // copyable and movable (each locks the source)

    void set(const std::string& key, const std::string& value);
    void set(const std::string& key, const std::string& value, std::chrono::milliseconds ttl);
    void setMany(const std::vector<std::pair<std::string, std::string>>& pairs);
    [[nodiscard]] std::optional<std::string> get(const std::string& key) const;
    [[nodiscard]] std::vector<std::optional<std::string>> getMany(const std::vector<std::string>& keys) const;
    [[nodiscard]] IncrementResult incrementBy(const std::string& key, std::int64_t delta);
    bool remove(const std::string& key);
    [[nodiscard]] bool exists(const std::string& key) const;
    [[nodiscard]] std::optional<std::uint64_t> version(const std::string& key) const;
    bool expire(const std::string& key, std::chrono::milliseconds ttl);
    [[nodiscard]] TtlInfo ttl(const std::string& key) const;
    bool persist(const std::string& key);
    std::size_t removeExpired(std::size_t maxKeys);
    [[nodiscard]] std::size_t size() const;
    void clear();
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> entries() const;

    void setMaxMemory(std::optional<std::size_t> bytes);
    [[nodiscard]] std::optional<std::size_t> maxMemory() const;
    [[nodiscard]] std::size_t memoryUsage() const;
    [[nodiscard]] MemoryEstimate memoryEstimate() const;   // {dataBytes, estimatedBytes}
    [[nodiscard]] Stats stats() const;   // keys, expiringKeys, expiredKeys, evictedKeys,
                                         // dataBytes, memoryBytes, maxMemoryBytes
    [[nodiscard]] bool verifyIntegrity() const;
private:
    struct Entry {
        std::string value;
        std::uint64_t version = 0;
        std::optional<ExpiryIndex::iterator> expiry;  // position in the expiry index
        RecencyList::iterator recency;                // position in the LRU list
    };
    mutable std::mutex mutex_;
    // data_ (unordered_map), expiries_ (multimap by deadline), recency_ (list),
    // running memory totals, counters, the limit and the version counter
};
```

**Data structure.** All data is held in one `std::unordered_map<std::string, Entry>`, a hash table with average O(1) insert, lookup and erase. An `Entry` is the value, its version number, its position in the expiry index (if it has a TTL) and its position in the LRU list. Both side structures point at the key strings inside the map, which stay valid because `unordered_map` never moves its nodes. `Entry` is private: callers only ever see values, versions and TTLs, never the containers or their nodes. Copying or moving an engine copies or moves its whole contents, including versions, TTLs, LRU order, counters and the limit; the copy rebuilds its own index and list.

| Method | Behaviour |
|---|---|
| `set(key, value)` | Inserts the key, or replaces the value of an existing key, and removes any TTL. Key and value are copied into the map. The entry gets a new version and becomes the most recently used. May evict other keys or throw `MemoryLimitError` (see below). |
| `set(key, value, ttl)` | The same, and gives the key a TTL. `ttl` must be in (0, `kMaxTtl`], otherwise `std::invalid_argument` and nothing changes. |
| `setMany(pairs)` | Checks every key first; if any is empty, throws `std::invalid_argument` and stores nothing. Plans the whole batch (distinct keys, last value wins) and makes room for all of it before writing, so it either stores every pair or throws `MemoryLimitError` having stored none. Each pair gets its own version, in order; every written key loses its TTL. |
| `get(key)` | Returns `std::optional<std::string>` holding a **copy** of the value, or `std::nullopt` if the key is absent or expired. A hit makes the key the most recently used. |
| `getMany(keys)` | `get` for several keys under one lock, so the result is one consistent snapshot (used by MGET). Hits are refreshed in order. |
| `incrementBy(key, delta)` | Reads the value as a signed 64-bit decimal integer (a missing key counts as 0), adds `delta` and stores the result as text with a new version. Returns the new value, or `IncrementError::NotAnInteger` / `IncrementError::Overflow`. On an error nothing changes, not even the version counter. |
| `remove(key)` | Erases the key. Returns `true` if it was present, `false` otherwise. (The user command is `DELETE`; `delete` is a C++ keyword, so the method is called `remove`.) |
| `exists(key)` | Returns `true` if the key is present and not expired. Does not change LRU order. |
| `version(key)` | Returns the entry's version, or `std::nullopt` if the key is absent. |
| `expire(key, ttl)` | Gives an existing key a TTL, replacing any earlier one; returns `false` for a missing key. Value and version are unchanged; LRU order is unchanged. Invalid `ttl`: `std::invalid_argument`. |
| `ttl(key)` | `TtlInfo`: `Missing`, `NoExpiry`, or `Expiring` with the time left (always positive). |
| `persist(key)` | Removes the TTL; returns `true` only if the key existed and had one. |
| `removeExpired(maxKeys)` | Active expiry: removes up to `maxKeys` expired keys, earliest deadline first; returns how many. Cost is bounded by `maxKeys`, not by the store's size. |
| `size()` | Returns the number of live keys: the map's size minus keys that have expired but are not yet removed (O(k) in those keys). |
| `clear()` | Removes all entries and TTLs. The version counter and the expired/evicted counters are kept. |
| `entries()` | A copy of every live key-value pair, in unspecified order (used by the HTTP key listing). |
| `setMaxMemory(bytes)` | Sets (`bytes`) or removes (`std::nullopt`) the memory limit. `0` throws `std::invalid_argument`. Lowering the limit evicts at once until usage fits (as far as possible). |
| `memoryUsage()`, `memoryEstimate()` | The estimated memory (the figure the limit applies to) and the exact data size of live keys. |
| `stats()` | All counters in one consistent snapshot, used by INFO and `/api/stats`. |
| `verifyIntegrity()` | Recomputes the memory totals and cross-checks map, expiry index and LRU list. O(n); for tests. |

**Versions.** The engine has one counter, starting at 0. Every successful write (`set`, each pair of `setMany`, a successful `incrementBy`) increments it and stamps the written entry with the new number, so the first write in a store gets version 1. Reads never change versions, failed writes use no number, and numbers are never reused after `remove` or `clear`. Each engine counts on its own. A 64-bit counter cannot wrap in practice. Versions are not exposed by any command yet; see [design_decisions.md](design_decisions.md#entry-versions).

**Integer parsing for `incrementBy`.** `std::from_chars` must consume the whole string: an optional `-` followed by digits. Empty strings, `+5`, spaces, decimals, exponents, hexadecimal and values outside the 64-bit range are `NotAnInteger`. Leading zeros are accepted (`007` becomes `8`). The addition is checked against the 64-bit limits before it is done, so there is no signed overflow.

- **Empty key handling.** Every key-taking method (`set`, `setMany`, `get`, `incrementBy`, `remove`, `exists`, `version`) calls an internal `requireValidKey`. It throws `std::invalid_argument("StorageEngine: key must not be empty")` for an empty key. An empty key can never be stored. Treating it as an ordinary miss in `get`/`exists`/`remove` would hide a caller bug, so every key-taking method rejects it. A rejected call leaves the store unchanged (tested). `size` and `clear` take no key and never throw for this reason.
- **Empty values** are valid: `set("k", "")` stores an entry, and `get("k")` returns an engaged optional holding `""`. This is distinct from `std::nullopt` (missing key).
- **Keys and values** are arbitrary byte strings. They are case-sensitive, may contain spaces, special characters and embedded NUL bytes, and are stored exactly as given. All of this is covered by tests at the engine level; the CLI imposes extra limits (see [Parser](#parser)).
- **Ownership.** The engine owns copies of all keys and values. `get` returns an independent copy, so modifying the returned string does not affect the store (tested). No caller ever holds a reference into the map, so later `set`/`remove`/`clear` calls or rehashing cannot invalidate anything a caller holds.
- **Expiry.** A key is expired when its deadline `<= now()`. Every read checks this, so an expired key is invisible to every method at once; a read that finds one also removes it (lazy expiry), and each write removes up to 20 expired keys (`kExpireBatchPerWrite`). Removal is counted in `expiredKeys`. Writes keep or clear TTLs as listed in [commands.md](commands.md#expiry-ttl).
- **Memory limit and LRU eviction.** Before a write, the engine computes the memory it would add (minus what it replaces). If that would exceed the limit, it removes expired keys, then evicts keys from the back of the LRU list, skipping the keys being written, and counts them in `evictedKeys`. If the write cannot fit even then, it throws `MemoryLimitError` with nothing written or evicted. `get`, `getMany` and successful writes refresh recency; `exists`, `ttl`, `version`, `expire` and `persist` do not.
- **Memory model.** Per entry: the map node (`sizeof` of the stored pair plus a next pointer and the cached hash), an LRU list node (two links and a key pointer), an expiry-index node if it has a TTL (four tree words and the stored pair), and heap blocks of length + 1 for a key or value longer than the string's inline buffer (15 characters in libstdc++); plus the bucket array (one pointer per bucket). Running totals are updated on every change, so `memoryUsage()` is O(1).
- **Logical constness.** `const` methods never change anything a caller can observe through the API, but they may remove expired keys and update LRU order; those members are `mutable`.
- **Thread safety.** Every public method locks one `std::mutex` for its whole duration, so all of them may be called concurrently and each is atomic, including compound operations (`incrementBy`, `setMany`, `getMany`, eviction, `stats`). Private helpers assume the lock is held. The time source is called with the lock held, so it must be fast, must not throw in practice and must not call back into the engine. Copy and move lock the source; assignment never holds two engine locks at once. Tested in `tests/concurrency/ConcurrencyTest.cpp`.

### ExpiryWorker

`ExpiryWorker(StorageEngine&)` starts a `std::jthread` that, every `interval` (100 ms), calls `removeExpired(batchSize)` (200) up to `maxBatchesPerTick` (10) times, stopping early once a batch comes back short. The engine's lock is released between batches, so a long cleanup does not block other threads. The thread waits on a `std::condition_variable_any` with its stop token, so `stop()` (idempotent) and the destructor end it promptly. Invalid `Options` throw `std::invalid_argument`. The engine must outlive the worker: declare the worker after the engine. Used by `main.cpp` and `MiniRedisService`.

### MemoryLimit

`parseMemoryLimit(std::string_view)` returns `MemoryLimitSetting{valid, bytes, error}` for the value of `MINIREDIS_MAX_MEMORY`: a whole number of bytes with an optional `b`, `kb`, `mb` or `gb` suffix (case-insensitive, 1024-based). Empty, blank or `0` means no limit (`bytes` empty). Anything else, or a value that overflows `std::size_t`, is invalid with an error message. Shared by the CLI and the HTTP server's configuration.

---

## Parser

| | |
|---|---|
| Headers | `include/parser/Parser.hpp`, `include/parser/CommandTable.hpp` |
| Sources | `src/parser/Parser.cpp`, `src/parser/CommandTable.cpp` |
| Namespace | `miniredis::parser` |
| Public types | `enum class CommandType`, `struct Command`, `struct ParseError`, `using ParseResult`, `class Parser`; in the command table `enum class ArgumentRule`, `struct CommandInfo` |
| Dependencies | Standard library only |

```cpp
enum class CommandType {
    SET, GET, DELETE, EXISTS, SIZE, CLEAR, HELP, EXIT,
    PING, INCR, DECR, MGET, MSET, DBSIZE, FLUSHDB, INFO, COMMANDS, QUIT,
    EXPIRE, TTL, PERSIST,
};

struct Command {
    CommandType type;
    std::vector<std::string> arguments;
    bool operator==(const Command&) const = default;
};

struct ParseError {
    std::string message;
    bool operator==(const ParseError&) const = default;
};

using ParseResult = std::variant<Command, ParseError>;

class Parser {
public:
    [[nodiscard]] ParseResult parse(const std::string& input) const;
};
```

`Command::arguments` holds exactly the operands of the command: `{key, value}` for `SET`, or `{key, value, "EX", seconds}` for `SET` with the EX option; `{key, seconds}` for `EXPIRE`; `{key}` for `TTL` and `PERSIST`; `{key}` for `GET`, `DELETE`, `EXISTS`, `INCR` and `DECR`; the keys in order for `MGET`; `{key, value, key, value, ...}` for `MSET`; and an empty vector for the others.

**The command table** (`CommandTable.hpp`). One row per command holds its canonical name, `CommandType`, `ArgumentRule`, usage string and one-line summary. The parser, the processor's validation, `HELP` and `COMMANDS` all read this table, so the rules exist in one place.

```cpp
enum class ArgumentRule { None, Key, KeyAndValue, KeyAndArgument, Keys, KeyValuePairs };

struct CommandInfo {
    std::string_view name;    // canonical upper-case spelling
    CommandType type;
    ArgumentRule rule;
    std::string_view usage;   // e.g. "MGET key [key ...]"
    std::string_view summary; // one-line description for HELP
};

std::span<const CommandInfo> commandTable();          // all 21 rows, in HELP order
const CommandInfo* findCommand(std::string_view name); // case-insensitive, nullptr if unknown
const CommandInfo* findCommand(CommandType type);      // nullptr only for a bad cast
std::string describeArgumentMismatch(ArgumentRule, std::size_t count); // "" if valid
bool isKeyPosition(ArgumentRule, std::size_t position);
```

| Rule | Commands | Valid argument count |
|---|---|---|
| `None` | SIZE, DBSIZE, CLEAR, FLUSHDB, PING, INFO, COMMANDS, HELP, QUIT, EXIT | 0 |
| `Key` | GET, DELETE, EXISTS, INCR, DECR, TTL, PERSIST | 1 |
| `KeyAndValue` | SET | 2 (key, then the rest of the line), or 4 with `EX seconds` |
| `KeyAndArgument` | EXPIRE | 2 (key, then one more token) |
| `Keys` | MGET | at least 1 |
| `KeyValuePairs` | MSET | an even number, at least 2 |

Adding a command means adding a `CommandType`, one table row and its execution in `CommandProcessor::execute`. A test checks that every enumerator has exactly one row.

**Behaviour of `parse`.** The function is stateless and has no side effects. It never throws for ordinary invalid input; a test checks this for a range of malformed lines.

- **Whitespace.** Tokens are separated by any run of characters for which `std::isspace` is true: space, tab, `\v`, `\f`, `\r`, `\n`. Leading whitespace before the command name is skipped, and trailing whitespace after the last argument of a fixed-arity command is ignored.
- **Command recognition.** The first token is compared case-insensitively with the 21 names in the command table, so `set`, `Set` and `SET` are all `CommandType::SET`. Only the command name is case-insensitive.
- **Case-sensitive arguments.** Keys and values are never changed: `GET User` and `GET user` refer to different keys.
- **`SET` arguments.**
  - The token after `SET` is the key.
  - The parser then consumes exactly **one** character, the separator that ended the key, and takes **everything after it, verbatim**, as the value. Extra spaces belong to the value, as do tabs and any later whitespace.

  | Input | Key | Value |
  |---|---|---|
  | `SET k hello world` | `k` | `hello world` |
  | `SET k  v` (two spaces) | `k` | ` v` (leading space kept) |
  | `SET k v ` (trailing space) | `k` | `v ` (trailing space kept) |
  | `SET k ` (one trailing space) | `k` | `` (empty value) |
- **`SET ... EX seconds`.** After taking the value as above, the parser scans it backwards: if its last two whitespace-separated words are `EX` (case-insensitive) and one more word, and some non-blank text comes before them, the value is that text (with its own spacing kept, trailing whitespace before `EX` removed) and the command gets four arguments `{key, value, "EX", seconds}`. If nothing comes before `EX`, the error below is returned. In every other case, including `EX` with no number after it, the whole rest of the line is the value, as before. `seconds` is not checked here; the processor validates it.

  | Input | Arguments |
  |---|---|
  | `SET s abc EX 300` | `{s, abc, EX, 300}` |
  | `SET n meet at noon ex 120` | `{n, meet at noon, EX, 120}` |
  | `SET l value EX` | `{l, value EX}` |
  | `SET p b PX 10` | `{p, b PX 10}` |
- **Empty values.** To store an empty value, follow the key with exactly one whitespace character and nothing else. In practice that is `SET key ` with one trailing space; a single tab also works. `SET key` with nothing after the key is an error.
- **All other commands.** All remaining tokens are collected and their number is checked against the command's `ArgumentRule`. For `MSET` this means a value is a single token: it cannot contain whitespace and cannot be empty (`SET` remains the way to store such values).
- **Keys through the parser** are whitespace-free tokens and therefore never empty. A key cannot contain whitespace when entered through the parser.
- **Lines** are given to `parse` without their `\n`. The CLI also removes one trailing `\r` first. Called directly, a trailing `\r` after a fixed-arity command is treated as whitespace, but after `SET` it would be part of the value (tested as "carriage return when called directly").

**Errors** (`ParseError::message`, exact text):

| Situation | Message |
|---|---|
| Empty or whitespace-only input | `Empty command. Type HELP for a list of commands.` |
| Unknown first token `X` | `Unknown command 'X'. Type HELP for a list of commands.` (the token is quoted as typed) |
| `SET` with no key | `SET requires a key and a value. Usage: SET key value [EX seconds]` |
| `SET key` with nothing after the key | `SET requires a value after the key. Usage: SET key value [EX seconds]` |
| `SET key EX seconds` with no value before `EX` | `SET requires a value before EX. Usage: SET key value [EX seconds]` |
| Wrong argument count for `NAME` | `Wrong number of arguments for NAME: expected N, got M. Usage: <usage>` |

The usage strings come from the command table, for example `GET key`, `MGET key [key ...]` and `MSET key value [key value ...]`. In the wrong-count message, `NAME` is always the canonical upper-case name (`get a b` reports `GET`), and `N` is `0`, `1`, `at least 1` or `an even number, at least 2`, depending on the rule.

**Implementation notes.**
- A private `Scanner` class walks the input as a `std::string_view` and hands out tokens without copying.
- Strings are only allocated for the final `Command` arguments.
- The command table is a `constexpr std::array` of `CommandInfo` rows in `CommandTable.cpp`.

---

## Command Processor

| | |
|---|---|
| Header | `include/processor/CommandProcessor.hpp` |
| Source | `src/processor/CommandProcessor.cpp` |
| Namespace | `miniredis::processor` |
| Public types | `enum class CommandStatus`, `struct CommandResult`, `class CommandProcessor` |
| Dependencies | `parser/Parser.hpp` (for `Command`, `CommandType`), `parser/CommandTable.hpp` (for validation, HELP and COMMANDS), `storage/StorageEngine.hpp` |

```cpp
enum class CommandStatus { SUCCESS, ERROR, EXIT };

struct CommandResult {
    CommandStatus status;
    std::string message;
};

class CommandProcessor {
public:
    explicit CommandProcessor(miniredis::storage::StorageEngine& storage);
    [[nodiscard]] CommandResult execute(const miniredis::parser::Command& command);
private:
    miniredis::storage::StorageEngine& storage_;
};
```

**Construction.** The processor stores a reference to the engine and does not own it. The engine must outlive the processor. Several processors constructed with the same engine share its data (tested).

**`execute` results** (`SUCCESS` unless stated):

| Command | Storage call | `message` |
|---|---|---|
| `SET key value` | `set(key, value)` | `OK` |
| `SET key value EX seconds` | `set(key, value, ttl)` | `OK`; status `ERROR` with `Invalid expire time: must be a whole number of seconds from 1 to 3153600000.` for a bad number, or `Unknown SET option 'X'. Usage: SET key value [EX seconds]` if a hand-built `Command` has an option other than `EX` |
| `EXPIRE key seconds` | `expire(key, ttl)` | `1`, or `0` if the key is missing; the same invalid-time error |
| `TTL key` | `ttl(key)` | Seconds left, rounded up; `-1` without a TTL; `-2` if missing |
| `PERSIST key` | `persist(key)` | `1` if a TTL was removed, otherwise `0` |
| `GET key` | `get(key)` | The stored value (possibly empty), or `(nil)` if the key is missing |
| `DELETE key` | `remove(key)` | `1` if removed, `0` if it was missing |
| `EXISTS key` | `exists(key)` | `1` or `0` |
| `MSET k v [k v ...]` | `setMany(pairs)` | `OK` |
| `MGET k [k ...]` | `getMany(keys)` (one lock, atomic) | One line per key, `N) value` or `N) (nil)`, joined with `\n` |
| `INCR key` / `DECR key` | `incrementBy(key, +1 / -1)` | The new value; or status `ERROR` with `Value is not an integer or is out of range.` or `Increment or decrement would overflow.` |
| `SIZE`, `DBSIZE` | `size()` | The count in decimal, e.g. `3` |
| `CLEAR`, `FLUSHDB` | `clear()` | `OK` |
| `PING` | none | `PONG` |
| `INFO` | `stats()` (one snapshot) | `name`, `version`, `keys`, `expiring_keys`, `expired_keys`, `evicted_keys`, `data_bytes`, `estimated_memory_bytes`, `max_memory_bytes`, `memory_usage_percent` (only with a limit), `eviction_policy` and `commands` lines (see [commands.md](commands.md#info)) |
| `COMMANDS` | none | Every usage string from the command table, one per line |
| `HELP` | none | The help text, generated from the command table (see [commands.md](commands.md#help)) |
| `QUIT` | none | `Session closed.` with status **`EXIT`** |
| `EXIT` | none | `Exiting MiniRedis.` with status **`EXIT`** |

`INFO`'s version comes from the `MINIREDIS_VERSION` compile definition, which CMake sets from `project(VERSION ...)`.

**Validation and error handling.** Before dispatching, `execute` validates the command and returns status `ERROR` instead of calling storage:

| Problem | `message` |
|---|---|
| Wrong number of arguments (checked against the command's `ArgumentRule`) | `Wrong number of arguments for NAME: expected N, got M.` |
| Any empty key (every key position, including each key of MGET and MSET) | `NAME requires a non-empty key.` |
| `CommandType` value outside the enumeration (only possible through a cast) | `Unknown command type.` |

- The argument count is checked before the key.
- The parser already guarantees valid commands, so these errors are not reachable from the CLI. They protect callers who build `Command` values directly, and they ensure that `StorageEngine`'s `std::invalid_argument` never escapes `execute`.
- TTL seconds are parsed with `std::from_chars` (digits only, no sign, no fraction) and checked against 1…3153600000 before the engine is called, so the engine's `std::invalid_argument` for a bad TTL is never reached either.
- A write that cannot fit under the memory limit makes the engine throw `MemoryLimitError`; `execute` catches it and returns status `ERROR` with `Out of memory: this write needs an estimated N bytes, more than max_memory_bytes (M) even after evicting every other key. Nothing was changed.`
- Errors are returned as values; the processor itself throws nothing for these cases.
- The CLI adds the `Error: ` prefix when displaying an `ERROR` result.

**Implementation notes.**
- `PING`, `COMMANDS`, `HELP`, `QUIT` and `EXIT` do not touch storage.
- `QUIT` and `EXIT` both return status `EXIT`. The caller decides what that means: the CLI stops, while the HTTP service ends nothing but reports it to the client.
- `GET` moves the string returned by `StorageEngine::get` into the result instead of copying it again. This was a Phase 14 optimisation, see [bottleneck_analysis.md](bottleneck_analysis.md).

---

## CLI

| | |
|---|---|
| Header | `include/cli/CLI.hpp` |
| Source | `src/cli/CLI.cpp` |
| Namespace | `miniredis::cli` |
| Main type | `class CLI` |
| Dependencies | `parser/Parser.hpp`, `processor/CommandProcessor.hpp`, `<istream>`, `<ostream>` |

```cpp
class CLI {
public:
    CLI(miniredis::parser::Parser& parser,
        miniredis::processor::CommandProcessor& processor,
        std::istream& input,
        std::ostream& output);
    void run();
private:
    bool handleLine(const std::string& line);
    const miniredis::parser::Parser& parser_;
    miniredis::processor::CommandProcessor& processor_;
    std::istream& input_;
    std::ostream& output_;
};
```

- **Stream injection.** The CLI never refers to `std::cin` or `std::cout`. It reads from and writes to the streams passed to its constructor; tests check that nothing else is used. `main` passes `std::cin` and `std::cout`; tests pass string streams. All four constructor arguments are held by reference and must outlive the `CLI` object.
  - Note: the constructor takes a non-const `Parser&`, but stores and uses it only as `const Parser&`, because `Parser::parse` is `const`. This inconsistency in the public signature is harmless, and was left unchanged in this documentation phase.
- **`run()` behaviour.**
  1. Writes the banner `MiniRedis - In-Memory Key-Value Store` and `Type HELP for available commands.`, each on its own line.
  2. Writes the prompt `miniredis> ` (no newline) and **flushes** the output stream, so the prompt is visible before blocking on input. A test verifies the flush before every read.
  3. Reads one line with `std::getline`. If that fails (end of input, or a stream that has already failed), it writes `\n` to finish the prompt line and returns.
  4. Removes **one** trailing `\r`, so CRLF input works when the stream does not translate line endings.
  5. Skips the line if it is empty or contains only whitespace, and goes back to step 2.
  6. Otherwise it calls `handleLine`, which parses and executes:
     - `ParseError`: writes `Error: <message>`, then continues.
     - `SUCCESS`: writes `<message>`, then continues. An empty value produces an empty line.
     - `ERROR`: writes `Error: <message>`, then continues.
     - `EXIT` (from `EXIT` or `QUIT`): writes `<message>` (`Exiting MiniRedis.` or `Session closed.`), then `run()` returns. Any input after it is never read.
- **Exceptions.** The CLI does not catch exceptions. None are expected: the parser does not throw for bad input, and the processor turns invalid commands into `ERROR` results. A failure such as `std::bad_alloc` would propagate out of `run()` and end the program.

---

## Main application

| | |
|---|---|
| Source | `src/main.cpp` (target `MiniRedis`) |

`main()` is the composition root:

```cpp
std::ios::sync_with_stdio(false);
std::cin.tie(nullptr);

// MINIREDIS_MAX_MEMORY, parsed with parseMemoryLimit; invalid -> message on stderr, return 1
miniredis::storage::StorageEngine storage;
storage.setMaxMemory(limit.bytes);
miniredis::storage::ExpiryWorker expiry(storage);   // background expiry thread
miniredis::parser::Parser parser;
miniredis::processor::CommandProcessor processor(storage);
miniredis::cli::CLI cli(parser, processor, std::cin, std::cout);

cli.run();
return 0;
```

- **Stream configuration.** The two stream settings come first, before any I/O, because `sync_with_stdio` must be called before the streams are used.
  - Unsynchronising lets `std::cin`/`std::cout` use their own buffers instead of going through C stdio. MiniRedis never uses C stdio, so output cannot interleave wrongly.
  - Untying `std::cin` from `std::cout` stops every read from forcing a flush. The CLI still flushes the prompt explicitly, so interactive behaviour is unchanged.
  - See [performance.md](performance.md#console-io-optimisation) for the measured effect.
- **Construction order** follows the dependencies: storage, expiry worker (needs storage), parser, processor (needs storage), CLI (needs parser and processor). Locals are destroyed in reverse order, so every referenced object outlives the objects that refer to it; in particular the worker's thread is stopped and joined before the engine is destroyed.
- **Memory limit.** `MINIREDIS_MAX_MEMORY` is read before anything is created; see [commands.md](commands.md#memory-limit-and-eviction) for the format.
- **Exit status.** `main` returns `0` after `EXIT`, after `QUIT` and after end of input, and `1` for an invalid `MINIREDIS_MAX_MEMORY`.

---

## Thread pool

| | |
|---|---|
| Header | `include/concurrency/ThreadPool.hpp` |
| Source | `src/concurrency/ThreadPool.cpp` (in `miniredis_core`) |
| Namespace | `miniredis::concurrency` |
| Tests | `tests/concurrency/ThreadPoolTest.cpp` (18) |

```cpp
class ThreadPoolStopped : public std::runtime_error;

class ThreadPool {
public:
    static constexpr std::size_t kDefaultQueueCapacity = 1024;
    static constexpr std::size_t kMaxDefaultWorkers = 64;
    static constexpr std::size_t kFallbackWorkers = 4;
    static std::size_t defaultWorkerCount() noexcept;

    ThreadPool();                                    // defaultWorkerCount() workers
    explicit ThreadPool(std::size_t workers, std::size_t queueCapacity = kDefaultQueueCapacity);
    ~ThreadPool();                                   // shutdown()

    template <typename F, typename... Args>
    auto submit(F&& f, Args&&... args) -> std::future<...>;                 // blocks while full
    template <typename F, typename... Args>
    auto trySubmit(F&& f, Args&&... args) -> std::optional<std::future<...>>; // nullopt when full

    void shutdown();
    std::size_t workerCount() const noexcept;
    std::size_t queueCapacity() const noexcept;
    std::size_t queuedTasks() const;
    bool isShutDown() const;
};
```

- **Construction.** `workers` threads start at once. Zero workers or a zero capacity throw `std::invalid_argument`. If a thread cannot be started, the ones already running are joined and the error is rethrown. `defaultWorkerCount()` is `hardware_concurrency()` clamped to 1–64, or 4 when it reports 0.
- **Tasks.** `f` and `args` are decayed and moved into a `std::packaged_task`; pass `std::ref(x)` to share an object. The future returns the result, or rethrows the task's exception. A throwing task does not affect its worker.
- **Queue.** One FIFO queue with a fixed capacity. `submit` waits for room (backpressure); `trySubmit` returns `std::nullopt` at once. No accepted task is ever dropped.
- **Shutdown.** `shutdown()` stops accepting tasks, wakes everyone, lets the workers finish every accepted task (queued ones too) and joins them. It is idempotent and safe from several threads. Afterwards `submit`/`trySubmit` throw `ThreadPoolStopped`; a producer blocked on a full queue wakes and gets the same exception. Calling it from one of the pool's own tasks throws `std::logic_error` and leaves the pool unchanged.
- **Threads.** Never detached. Idle workers block on a condition variable.

---

## Networking

All networking code is in the static library `miniredis_net` (links `miniredis_service`, and `ws2_32` on Windows), namespace `miniredis::net`. Behaviour, protocol and limits are described in [networking.md](networking.md); this section lists the interfaces.

### Socket (`include/net/Socket.hpp`)

```cpp
class NetworkError : public std::runtime_error;
class NetworkSession;            // RAII WSAStartup/WSACleanup (no-op on POSIX)
enum class IoStatus { Ok, WouldBlock, Closed, Error };
struct IoResult { IoStatus status; std::size_t bytes; };

class Socket {                   // move-only, closes in its destructor
public:
    static Socket listenOn(const std::string& host, std::uint16_t port, int backlog = 128);
    static Socket connectTo(const std::string& host, std::uint16_t port);
    std::optional<Socket> accept(IoStatus* why = nullptr);  // why: WouldBlock, Closed (client gone) or Error
    void setNonBlocking(bool);  void setNoDelay(bool);  void setReceiveTimeout(int ms);
    std::uint16_t localPort() const;
    IoResult send(const char*, std::size_t) noexcept;   // one call; may be partial
    IoResult receive(char*, std::size_t) noexcept;
    bool sendAll(std::string_view) noexcept;            // blocking sockets
    void shutdownSend() noexcept;  void shutdownBoth() noexcept;  void close() noexcept;
};
int pollSockets(std::vector<PollEntry>& entries, int timeoutMs);   // poll / WSAPoll
std::pair<Socket, Socket> makeLoopbackPair();                       // wake-up channel
```

Addresses are resolved with `getaddrinfo` (IPv4 and IPv6). On Windows the listener uses `SO_EXCLUSIVEADDRUSE`, so a second server cannot take a port in use; on POSIX it uses `SO_REUSEADDR`, for fast restarts. Sends never raise SIGPIPE (`MSG_NOSIGNAL` or `SO_NOSIGPIPE`). Interrupted calls (`EINTR`) are retried.

### Line protocol (`include/net/LineProtocol.hpp`)

```cpp
enum class ResponseStatus { Ok, Error, Bye };
struct Response { ResponseStatus status; std::string payload; };
std::string encodeResponse(ResponseStatus, std::string_view payload); // "<STATUS> <len>\r\n<payload>\r\n"

class LineFramer {               // request side
public:
    explicit LineFramer(std::size_t maxLineBytes = kDefaultMaxLineBytes);  // 1 MiB
    bool append(std::string_view bytes);       // false once overflowed
    std::optional<std::string> nextLine();     // without LF and one trailing CR
    bool overflowed() const;  bool hasCompleteLine() const;  bool hasPartialLine() const;
    std::size_t bufferedBytes() const;
};

class ResponseDecoder {          // client side; throws ProtocolError on bad input
public:
    void append(std::string_view bytes);
    std::optional<Response> next();
};
```

`LineFramer` measures the limit on the unterminated tail only, so earlier complete lines in the same read are not counted against it. When a line is too long, the complete lines before it are still returned; then `overflowed()` is true and nothing more is accepted. Only newly appended bytes are scanned, so feeding a long line in small pieces stays linear.

### ConnectionLimiter (`include/net/ConnectionLimiter.hpp`)

`tryAcquire()` returns a move-only `Slot`, or `std::nullopt` when `maxConnections` slots are taken. Destroying the slot frees it. It is lock-free (compare-and-swap) and thread-safe.

### TcpServerConfig (`include/net/TcpServerConfig.hpp`)

```cpp
struct TcpServerConfig {
    std::string host = "127.0.0.1";
    std::uint16_t port = 6380;
    std::size_t workerCount = 0;          // 0 = ThreadPool::defaultWorkerCount()
    std::size_t taskQueueCapacity = 1024;
    std::size_t maxConnections = 1024;
    std::size_t maxLineBytes = kDefaultMaxLineBytes;
    std::chrono::milliseconds idleTimeout{0};   // 0 = never
    std::size_t maxRequestBytes = 8 MiB;        // RESP requests
    std::size_t maxResponseBytes = 64 MiB;      // both protocols
};
std::string validate(const TcpServerConfig&);   // "" if valid
TcpConfigResult tcpConfigFromEnvironment(lookup);   // MINIREDIS_TCP_* variables
TcpConfigResult respConfigFromEnvironment(lookup);  // the TCP settings, then MINIREDIS_RESP_*
```

### TcpServer (`include/net/TcpServer.hpp`)

```cpp
using LineHandler = std::function<Response(const std::string& line)>;
LineHandler serviceLineHandler(server::MiniRedisService&);  // SUCCESS->OK, ERROR->ERR, EXIT->BYE

class TcpServer {
public:
    TcpServer(LineHandler, TcpServerConfig);   // std::invalid_argument for a bad config
    ~TcpServer();                              // stop()
    std::uint16_t start();                     // bind and serve; NetworkError, or logic_error if repeated
    void stop();                               // idempotent; not from inside the handler
    bool running() const;  std::uint16_t port() const;  std::size_t workerCount() const;
    std::size_t activeConnections() const;
    std::uint64_t acceptedConnections() const, rejectedConnections() const, commandsProcessed() const;
};
```

The line handler runs on worker threads, several at once, so it must be thread-safe. If it throws, the client receives `ERR Internal error: <what>`. Internals (the I/O loop, backpressure, linger on close, shutdown order) are described in [networking.md](networking.md#5-how-the-server-works).

### WireProtocol and RESP (`include/net/WireProtocol.hpp`, `include/net/RespProtocol.hpp`)

```cpp
using Request = std::vector<std::string>;
struct EncodedReply { std::string bytes; bool closeSession = false; };
using RequestHandler = std::function<EncodedReply(Request&)>;

class WireProtocol {             // what TcpServer needs from a protocol
    virtual std::string_view name() const;
    virtual std::unique_ptr<RequestDecoder> makeDecoder() const;   // framing, per connection
    virtual std::size_t maxRequestBytes() const;
    virtual std::string encodeError(std::string_view) const;       // busy, internal error, too large
    virtual std::string encodeClosing(std::string_view) const;     // idle timeout, shutdown
};
std::shared_ptr<const WireProtocol> makeLineProtocol(std::size_t maxLineBytes);
std::shared_ptr<const WireProtocol> makeRespProtocol(std::size_t maxRequestBytes);
RequestHandler respServiceHandler(server::MiniRedisService&);

// TcpServer gains a second constructor:
TcpServer(std::shared_ptr<const WireProtocol>, RequestHandler, TcpServerConfig);
```

`RespProtocol.hpp` holds `encodeRespReply`, `encodeRespCommand`, `RespRequestDecoder` (server side, enforces the request size and argument count limits) and `RespReplyDecoder` (client side, with `RespReplyLimits`). The wire format is in [protocol.md](protocol.md).

### Reply (`include/processor/Reply.hpp`)

`Reply` is the typed result of a command: `SimpleString`, `Error`, `Integer`, `BulkString`, `Null` or `Array` (nested). `CommandProcessor::executeReply` returns it with the status; `execute` returns `renderReply(reply)`, the CLI text.

### Client (`include/client/Client.hpp`)

The RESP client library: `connect`, `disconnect`, `isConnected`, `execute`, `executeBatch` and typed helpers, with `ClientOptions` for timeouts and reconnecting. Exceptions: `ConnectionError`, `TimeoutError`, `CommandError`. It never retries a command. See [protocol.md](protocol.md#6-client-library).

### TcpClient (`include/net/TcpClient.hpp`)

A blocking client: `request(line)` sends one line and returns its `Response`. `sendRaw`, `readResponse` and `waitForClose` support pipelining and protocol tests. An optional receive timeout makes every wait bounded. It is not thread-safe: use one per thread.

## Security

`include/security/Security.hpp`, `src/security/Security.cpp`; full description in [security.md](security.md).

| Class or function | Responsibility |
|---|---|
| `Role`, `Access`, `commandAccess()`, `allows()` | The three roles; the access each command needs. An exhaustive `switch` with no `default`, so an unclassified command is a compiler warning and is denied |
| `hashPassword()`, `verifyPassword()`, `randomToken()`, `constantTimeEquals()` | Thin wrappers over libsodium (Argon2id, `randombytes_buf`, `sodium_memcmp`). At most two hashes run at a time |
| `UserStore` | Users in a text file of hashes; every change is written to a temporary file and atomically replaced first; protects the last admin. Readers–writer lock |
| `LoginThrottle` | Failures per user name and per client address; lockout |
| `SessionStore` | HTTP sessions keyed by a BLAKE2b hash of the token; idle and absolute expiry |
| `Security` | The facade the servers share: opens the users file, creates the first admin, `login()` (the same cost and message for unknown users), `identity()` (the current role) |
| `guardRequest()` | Runs before each TCP or RESP request: answers `AUTH` and the user commands, refuses what the connection may not run |

The TCP server gives each connection a `net::ConnectionContext` (its id, the peer address, and the handler's state, here the logged-in user). It sets `currentConnection()` while that connection's batch runs. `HttpServer` checks the session cookie, the CSRF token and the role in `authorize()`.

## Metrics

`include/metrics/Metrics.hpp`, `src/metrics/Metrics.cpp`; full description in [metrics.md](metrics.md).

| Class or function | Responsibility |
|---|---|
| `Counter`, `Gauge` | Lock-free values, split into 8 cache-line shards (one per thread) and added up when read |
| `Histogram` | Durations in 22 buckets (1 µs to 10 s) plus count, sum, minimum and maximum; `Snapshot::quantileNanos()` estimates percentiles by interpolation; `merge()` |
| `MetricsRegistry` | Families by name and labels; `counter()`, `gauge()`, `histogram()` return a stable reference; `function()` adds a series read at collection and returns a `Registration` that removes it; `collect()`, `renderPrometheus()`, `setEnabled()` |
| `MiniRedisService::metrics()` | The registry every server shares. The service records each command's count, errors and duration, and registers the database and persistence series |
| `net::registerServerMetrics()` | Connection, byte, command and thread-pool series of one TCP server |

`HttpServer` adds request counts, request latency, rate-limit refusals, logins and sessions, and serves `GET /metrics` and `GET /api/metrics`.

## Persistence

Optional; off unless `MINIREDIS_PERSISTENCE=on`. Full design: [persistence.md](persistence.md).

### PersistenceManager (`include/persistence/PersistenceManager.hpp`)

- **Lifetime.** `PersistenceManager(config)` creates and locks the data directory, and checks that it is writable. Then:
  - `recover(engine, maxMemory)` loads `dump.mrdb` and replays the AOF segments. It returns a `RecoveryReport`, or throws `RecoveryError` for corruption, an incompatible format or data over the memory limit.
  - `start(engine)` installs the engine journal and starts the writer and maintenance threads.
  - `snapshotNow()` writes a snapshot and compacts the AOF.
  - `stop()` takes a final snapshot, flushes and closes. It is idempotent.
- **Monitoring.** `status()` reports the policy, segment, sequence numbers, sync and snapshot times, failures and the recovery summary.
- **Write gate.** The manager implements `processor::WriteGate`.
- **Configuration.** `persistenceConfigFromEnvironment` reads `MINIREDIS_PERSISTENCE`, `MINIREDIS_DATA_DIR`, `MINIREDIS_AOF_FSYNC`, `MINIREDIS_SNAPSHOT_INTERVAL`, `MINIREDIS_AOF_REWRITE_SIZE` and `MINIREDIS_AOF_TRUNCATE_CORRUPT`. `describePersistence` gives the start-up line.

### Format and FileIo (`include/persistence/Format.hpp`, `include/persistence/FileIo.hpp`)

- **Format.**
  - `encodeAofHeader` and `appendAofRecord` write the AOF.
  - `scanAof(content, lastSegment)` reads a segment. It reports `Clean`, `TruncatedTail`, `Corrupt` or `Incompatible`, together with the valid prefix.
  - `SnapshotWriter` streams a snapshot with a running CRC.
  - `decodeSnapshot` validates and loads one, throwing `FormatError` if it is invalid.
- **FileIo.**
  - `File` wraps a file with `write` (every byte or `IoError`), `sync`, `truncate` and `readAll`.
  - `replaceFile` is the atomic rename; `syncDirectory` makes it durable.
  - `DirectoryLock` keeps a second process out of the data directory.
  - `crc32` computes the checksums.
  - `injectWriteFailureAfter` simulates a full disk in tests.

### Engine and processor hooks

- `StorageEngine::setJournal(Journal)`: called once per write operation, under the engine lock, with the group of `Mutation`s it made: `Set`, `Delete`, `Clear`, `Expire` or `Persist`.
- `StorageEngine::setWriteGuard(WriteGuard)`: the write **commit point**. Every client write (`set`, `setMany`, `incrementBy`, `remove`, `expire`, `persist`, `clear`, and `applyGroup(group, Ownership::Required)`) calls the guard under the engine lock before it changes anything; a returned reason throws `WriteRefusedError` and nothing changes. The cluster installs a guard that refuses writes without a valid write lease ([replication.md](replication.md#write-leases)). Replication, full synchronisation, recovery (`replaceAll`, `applyMutation`), slot clean-up (`applyGroup` with the default `Ownership::Bypass`) and expiry are not client writes and skip it.
- `StorageEngine::snapshot(atomically)`: copies every live entry, least recently used first, under the lock. It runs `atomically` at the same instant.
- `applyMutation` and `restoreLastVersion`: used by recovery.
- `CommandInfo::writes`: marks the nine write commands.
- `CommandProcessor::setWriteGate(WriteGate*)`: installs the gate.

### Executables

| Target | Source | Notes |
|---|---|---|
| `MiniRedisTcpServer` | `src/tcp_server_main.cpp` | Service + TCP server; `MINIREDIS_TCP_*`, `MINIREDIS_MAX_MEMORY` and the persistence variables; stops on SIGINT/SIGTERM |
| `MiniRedisClient` | `src/client_main.cpp` | `MiniRedisClient [--line] [host] [port]`; RESP by default (6381), `--line` for the line protocol (6380); prompt only when stdin is a terminal; `Error: ` prefix for errors; exits after QUIT/EXIT or `BYE` (status 0), on end of input (0) or on a connection error (1) |
| `MiniRedisServer` | `src/server_main.cpp` | HTTP server and, unless disabled, a line-protocol and a RESP server on the same `MiniRedisService` |

## Cluster

`miniredis_cluster` (`include/cluster/`, `src/cluster/`), used only by the two servers when `MINIREDIS_CLUSTER=on`. Behaviour and commands: [cluster.md](cluster.md), [replication.md](replication.md), [sharding.md](sharding.md); structure, threads and locks: [architecture.md](architecture.md#i-cluster).

### ClusterNode (`include/cluster/ClusterNode.hpp`)

```cpp
class ClusterNode final : public server::CommandRouter, public processor::WriteGate {
public:
    ClusterNode(ClusterConfig config, server::MiniRedisService& service, bool persistence);
    void start();              // binds the bus, starts threads, installs router and write gate
    void stop();               // announces leaving, joins threads; idempotent
    void markCleanShutdown();  // after the final persistence snapshot
    void setClientAddress(std::string host, std::uint16_t respPort, std::uint16_t tcpPort, std::uint16_t httpPort);
    const NodeId& id() const noexcept;
    std::uint16_t busPort() const;
    ClusterStatus status() const;                                  // GET /api/cluster, the GUI
    processor::Reply clusterCommand(const std::vector<std::string>& arguments);
    server::HealthMonitor::Probe healthProbe();                   // component "cluster"
    std::vector<metrics::Registration> registerMetrics(metrics::MetricsRegistry& registry);
    std::optional<processor::ReplyResult> route(const parser::Command&, std::shared_ptr<void>& hold) override;
    std::optional<std::string> beforeWrite() override;
    std::optional<std::string> afterWrite() override;
};
```

- The constructor opens the cluster directory and throws `ClusterError` for another cluster's directory, a node id that differs from the stored one, or a damaged file.
- `route` returns `std::nullopt` to run a command locally (keeping `hold`, a shared lock on the write barrier, alive until it finishes) or the reply to send instead: a `CLUSTER` answer, the owner's reply to a forwarded command, or an error code.
- `status()` returns plain structs (`MemberStatus`, `ReplicationStatus`, `ReplicaLink`, `MigrationStatus`, `ClusterCounters`) with no secrets.

### Building blocks

| Header | Main types and functions |
|---|---|
| `ClusterTypes.hpp` | `NodeId` (40 hex digits; `generateNodeId`, `isValidNodeId`, `shortId`), `NodeState` with `canTransition(from, to)`, `Role`, `ReplicaReads`, `Endpoint` and `parseEndpoint`, `ClusterConfig` and its validation, `NodeInfo` (`decodeNodeInfo`), bus `Message` and `parseMessage` (`kProtocolVersion` 1, field and size limits), `handshakeProof` (HMAC-SHA-256 binding the side, cluster name, both node ids and both nonces), `kMaxMembers` (64) |
| `ShardMap.hpp` | `crc16`, `hashTag`, `keySlot(key)` (CRC16/XMODEM of the key or its `{hash tag}`, mod 16384), `SlotRange`, `parseSlotRange(s)`, `slotRangesText`, `ShardMap` (`owner(slot)`, `assign`, `unassign`, `ranges`, `slotsOwnedBy`, `version`, `hash()`, `encode`/`decode`) |
| `Membership.hpp` | `Membership(self, clusterName, failureTimeout)`: `heard(info, now)` adds or refreshes a member (refused for this node's own id, another cluster's name, or a full table), `failed`, `left`, and `tick(now)`, which turns silence into Unhealthy and Unreachable and returns the transitions |
| `ReplicationLog.hpp` | `ReplicationLog`: `activate(replId, offset)`, appends from the engine's observer, `position()` (offset, first offset, backlog size), `read(replId, after, maxBytes, wait)`, a long-poll that answers `fullSyncNeeded` when the history differs or was trimmed, `close()` |
| `NodeStore.hpp` | `NodeStore`: `loadState`/`saveState` (`PersistedNodeState`: identity, epoch, role, primary, `KnownPeer`s, replication id and offset, clean-shutdown mark), `loadMap`/`saveMap`, `loadMigration`/`saveMigration`/`removeMigration`; each file is written to a temporary file, synced and renamed. `ClusterError` for damaged or foreign files |
