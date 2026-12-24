// Standalone unit tests for StorageEngine.
//
// GoogleTest is not configured yet, so this uses a minimal self-contained
// harness. CHECK is used instead of assert() because assert() is compiled out
// when NDEBUG is defined (Release builds), which would make tests silently pass.
// The process exits non-zero if any check fails, which CTest reports as failure.

#include "storage/StorageEngine.hpp"
#include "storage/MemoryLimit.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <thread>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using miniredis::storage::StorageEngine;
using miniredis::storage::WriteRefusedError;

namespace {

int g_failedChecks = 0;

void reportFailure(const char* expr, const char* file, int line)
{
    ++g_failedChecks;
    std::cerr << "    CHECK failed: " << expr << " (" << file << ':' << line << ")\n";
}

#define CHECK(expr)                                        \
    do {                                                   \
        if (!(expr)) {                                     \
            reportFailure(#expr, __FILE__, __LINE__);      \
        }                                                  \
    } while (false)

#define CHECK_THROWS_AS(stmt, ExceptionType)                                  \
    do {                                                                      \
        bool caughtExpected = false;                                          \
        try {                                                                 \
            stmt;                                                             \
        } catch (const ExceptionType&) {                                      \
            caughtExpected = true;                                            \
        } catch (...) {                                                       \
        }                                                                     \
        if (!caughtExpected) {                                                \
            reportFailure(#stmt " throws " #ExceptionType, __FILE__, __LINE__); \
        }                                                                     \
    } while (false)

// --- Tests -----------------------------------------------------------------

void insertNewKey()
{
    StorageEngine store;
    store.set("name", "MiniRedis");
    CHECK(store.exists("name"));
    CHECK(store.size() == 1);
}

void retrieveExistingKey()
{
    StorageEngine store;
    store.set("name", "MiniRedis");
    const auto value = store.get("name");
    CHECK(value.has_value());
    CHECK(value == "MiniRedis");
}

void updateExistingKey()
{
    StorageEngine store;
    store.set("name", "old");
    store.set("name", "new");
    CHECK(store.get("name") == "new");
    CHECK(store.size() == 1);
}

void retrieveMissingKey()
{
    const StorageEngine store;
    CHECK(store.get("missing") == std::nullopt);
}

void deleteExistingKey()
{
    StorageEngine store;
    store.set("name", "MiniRedis");
    CHECK(store.remove("name"));
    CHECK(!store.exists("name"));
    CHECK(store.get("name") == std::nullopt);
}

void deleteMissingKey()
{
    StorageEngine store;
    store.set("other", "value");
    CHECK(!store.remove("missing"));
    CHECK(store.size() == 1);
}

void checkExistingAndMissingKeys()
{
    StorageEngine store;
    store.set("present", "1");
    CHECK(store.exists("present"));
    CHECK(!store.exists("absent"));
}

void sizeAfterInsertionsAndDeletions()
{
    StorageEngine store;
    CHECK(store.size() == 0);
    store.set("a", "1");
    store.set("b", "2");
    store.set("c", "3");
    CHECK(store.size() == 3);
    store.set("b", "updated");
    CHECK(store.size() == 3);
    store.remove("a");
    CHECK(store.size() == 2);
    store.remove("missing");
    CHECK(store.size() == 2);
}

void clearPopulatedStore()
{
    StorageEngine store;
    store.set("a", "1");
    store.set("b", "2");
    store.clear();
    CHECK(store.size() == 0);
    CHECK(!store.exists("a"));
    CHECK(!store.exists("b"));
}

void clearEmptyStore()
{
    StorageEngine store;
    store.clear();
    CHECK(store.size() == 0);
}

void emptyValue()
{
    StorageEngine store;
    store.set("empty", "");
    CHECK(store.exists("empty"));
    const auto value = store.get("empty");
    CHECK(value.has_value());
    CHECK(value == "");
}

void preserveSpacesAndSpecialCharacters()
{
    StorageEngine store;
    const std::string value = "  hello   world \t\"quoted\" !@#$%^&*()\n\\ \xC3\xA9 ";
    store.set("special", value);
    CHECK(store.get("special") == value);

    // Embedded NUL bytes must survive too, since values are std::string.
    const std::string withNul("a\0b", 3);
    store.set("nul", withNul);
    const auto stored = store.get("nul");
    CHECK(stored.has_value() && stored->size() == 3 && *stored == withNul);
}

void caseSensitiveKeys()
{
    StorageEngine store;
    store.set("key", "lower");
    store.set("KEY", "upper");
    store.set("Key", "mixed");
    CHECK(store.size() == 3);
    CHECK(store.get("key") == "lower");
    CHECK(store.get("KEY") == "upper");
    CHECK(store.get("Key") == "mixed");
    store.remove("KEY");
    CHECK(store.exists("key"));
    CHECK(!store.exists("KEY"));
}

void rejectEmptyKey()
{
    StorageEngine store;
    CHECK_THROWS_AS(store.set("", "value"), std::invalid_argument);
    CHECK_THROWS_AS((void)store.get(""), std::invalid_argument);
    CHECK_THROWS_AS(store.remove(""), std::invalid_argument);
    CHECK_THROWS_AS((void)store.exists(""), std::invalid_argument);
    CHECK(store.size() == 0);
}

// --- Phase 13: edge-case tests ----------------------------------------------

// Small deterministic pseudo-random generator (fixed seed, no <random>
// distribution differences between standard libraries), so model-based
// tests run the identical operation sequence on every platform.
class Lcg {
public:
    explicit Lcg(std::uint32_t seed) : state_(seed) {}

    std::uint32_t next(std::uint32_t bound)
    {
        state_ = state_ * 1664525u + 1013904223u;
        return (state_ >> 8) % bound;
    }

private:
    std::uint32_t state_;
};

void emptyDatabaseBehaviour()
{
    StorageEngine store;
    CHECK(store.size() == 0);
    CHECK(store.get("any") == std::nullopt);
    CHECK(!store.exists("any"));
    CHECK(!store.remove("any"));
    store.clear();
    CHECK(store.size() == 0);
}

void keysWithSpacesAndSpecialCharacters()
{
    StorageEngine store;
    const std::vector<std::string> keys = {
        "my key",
        " leading",
        "trailing ",
        "tab\tkey",
        "new\nline",
        "\"quoted\"",
        "\xD0\xBA\xD0\xBB\xD1\x8E\xD1\x87", // UTF-8 Cyrillic word
        "\xF0\x9F\x94\x91",                 // UTF-8 4-byte sequence (emoji)
        " ",                                 // a single space is non-empty
    };
    for (std::size_t i = 0; i < keys.size(); ++i) {
        store.set(keys[i], "v" + std::to_string(i));
    }
    CHECK(store.size() == keys.size());
    for (std::size_t i = 0; i < keys.size(); ++i) {
        CHECK(store.get(keys[i]) == "v" + std::to_string(i));
    }
    // Whitespace inside keys is significant.
    CHECK(!store.exists("mykey"));
    CHECK(!store.exists("leading"));
    CHECK(!store.exists("trailing"));
}

void keysWithEmbeddedNul()
{
    StorageEngine store;
    const std::string nulKey("a\0b", 3);
    const std::string otherNulKey("a\0c", 3);
    store.set(nulKey, "first");
    store.set(otherNulKey, "second");
    store.set("a", "plain");
    CHECK(store.size() == 3);
    CHECK(store.get(nulKey) == "first");
    CHECK(store.get(otherNulKey) == "second");
    CHECK(store.get("a") == "plain");

    // A key consisting of a single NUL byte is non-empty, so it is valid.
    const std::string onlyNul(1, '\0');
    store.set(onlyNul, "nul");
    CHECK(store.get(onlyNul) == "nul");

    CHECK(store.remove(nulKey));
    CHECK(!store.exists(nulKey));
    CHECK(store.exists(otherNulKey));
    CHECK(store.size() == 3);
}

void veryLongKeysAndValues()
{
    StorageEngine store;
    const std::string longKey(64 * 1024, 'k');
    std::string similarKey = longKey;
    similarKey.back() = 'K'; // differs only in the last of 65,536 bytes

    std::string longValue(1024 * 1024, '\0');
    for (std::size_t i = 0; i < longValue.size(); ++i) {
        longValue[i] = static_cast<char>('a' + static_cast<int>(i % 26));
    }

    store.set(longKey, longValue);
    store.set(similarKey, "short");
    CHECK(store.size() == 2);
    const auto stored = store.get(longKey);
    CHECK(stored.has_value() && stored->size() == longValue.size() && *stored == longValue);
    CHECK(store.get(similarKey) == "short");
    CHECK(store.remove(longKey));
    CHECK(store.size() == 1);
}

void repeatedOverwrites()
{
    StorageEngine store;
    for (int i = 0; i < 1000; ++i) {
        store.set("counter", std::to_string(i));
    }
    CHECK(store.size() == 1);
    CHECK(store.get("counter") == "999");

    store.set("counter", "");
    CHECK(store.get("counter") == "");
    CHECK(store.exists("counter"));
    store.set("counter", "back");
    CHECK(store.get("counter") == "back");
    CHECK(store.size() == 1);
}

void independentInstances()
{
    StorageEngine first;
    StorageEngine second;
    first.set("name", "first");
    CHECK(!second.exists("name"));
    second.set("name", "second");
    CHECK(first.get("name") == "first");
    CHECK(second.get("name") == "second");

    first.clear();
    CHECK(first.size() == 0);
    CHECK(second.size() == 1);

    // StorageEngine is implicitly copyable; a copy is an independent snapshot.
    StorageEngine copy = second;
    copy.set("only-in-copy", "x");
    CHECK(!second.exists("only-in-copy"));
    CHECK(copy.get("name") == "second");
}

void reinsertAfterDeleteAndClear()
{
    StorageEngine store;
    store.set("k", "1");
    CHECK(store.remove("k"));
    store.set("k", "2");
    CHECK(store.get("k") == "2");
    CHECK(store.size() == 1);

    store.clear();
    store.set("k", "3");
    CHECK(store.get("k") == "3");
    CHECK(store.size() == 1);
}

void rejectedKeyLeavesStateUnchanged()
{
    StorageEngine store;
    store.set("a", "1");
    store.set("b", "2");

    try {
        store.set("", "x");
    } catch (const std::invalid_argument&) {
    }
    try {
        (void)store.remove("");
    } catch (const std::invalid_argument&) {
    }
    CHECK(store.size() == 2);
    CHECK(store.get("a") == "1");
    CHECK(store.get("b") == "2");

    // The exception explains the problem.
    bool caught = false;
    try {
        store.set("", "x");
    } catch (const std::invalid_argument& e) {
        caught = true;
        CHECK(std::string(e.what()).find("empty") != std::string::npos);
    }
    CHECK(caught);
}

void returnedValueIsIndependentCopy()
{
    StorageEngine store;
    store.set("k", "original");

    auto value = store.get("k");
    CHECK(value.has_value());
    if (value) {
        *value = "modified";
    }
    CHECK(store.get("k") == "original");

    // A value obtained earlier stays valid after the key changes or vanishes.
    const auto before = store.get("k");
    store.set("k", "new");
    store.remove("k");
    CHECK(before == "original");

    // Read-only operations work through a const reference.
    const StorageEngine& view = store;
    store.set("c", "const");
    CHECK(view.get("c") == "const");
    CHECK(view.exists("c"));
    CHECK(view.size() == 1);
}

void mixedOperationsMatchReferenceModel()
{
    // Runs 20,000 deterministic random operations against both the engine
    // and a std::map reference model and checks they always agree.
    StorageEngine store;
    std::map<std::string, std::string> model;
    Lcg rng(12345);

    for (int step = 0; step < 20000; ++step) {
        const std::string key = "key" + std::to_string(rng.next(200));
        switch (rng.next(6)) {
        case 0:
        case 1: {
            const std::string value = "v" + std::to_string(step);
            store.set(key, value);
            model[key] = value;
            break;
        }
        case 2:
            CHECK(store.remove(key) == (model.erase(key) > 0));
            break;
        case 3:
            CHECK(store.exists(key) == model.contains(key));
            break;
        case 4: {
            const auto it = model.find(key);
            const std::optional<std::string> expected =
                it == model.end() ? std::nullopt : std::optional<std::string>(it->second);
            CHECK(store.get(key) == expected);
            break;
        }
        default:
            if (rng.next(500) == 0) {
                store.clear();
                model.clear();
            }
            break;
        }
        if (store.size() != model.size()) {
            CHECK(store.size() == model.size());
            break; // stop after the first divergence to keep output readable
        }
    }

    for (const auto& [key, value] : model) {
        CHECK(store.get(key) == value);
    }
}

using Entries = std::vector<std::pair<std::string, std::string>>;

// entries() order is unspecified, so tests compare sorted copies.
Entries sortedEntries(const StorageEngine& store)
{
    Entries result = store.entries();
    std::sort(result.begin(), result.end());
    return result;
}

void entriesOfEmptyStore()
{
    const StorageEngine store;
    CHECK(store.entries().empty());
}

void entriesListEveryPair()
{
    StorageEngine store;
    store.set("username", "Charan");
    store.set("city", "Hyderabad");
    store.set("empty", "");
    store.set("spaced key", "  two  spaces ");
    store.set("city", "Delhi"); // overwrite: listed once, with the new value

    const Entries expected = {
        {"city", "Delhi"}, {"empty", ""}, {"spaced key", "  two  spaces "}, {"username", "Charan"}};
    CHECK(sortedEntries(store) == expected);
    CHECK(store.entries().size() == store.size());
}

void entriesAreIndependentCopies()
{
    StorageEngine store;
    store.set("a", "1");
    Entries snapshot = store.entries();

    // Later changes to the store do not affect an earlier snapshot...
    store.set("a", "changed");
    store.set("b", "2");
    store.remove("a");
    CHECK(snapshot == (Entries{{"a", "1"}}));

    // ...and changing the snapshot does not affect the store.
    snapshot[0].second = "tampered";
    CHECK(sortedEntries(store) == (Entries{{"b", "2"}}));
}

void entriesFollowDeleteAndClear()
{
    StorageEngine store;
    for (int i = 0; i < 100; ++i) {
        store.set("key" + std::to_string(i), "value" + std::to_string(i));
    }
    CHECK(store.entries().size() == 100);
    store.remove("key7");
    const Entries afterDelete = store.entries();
    CHECK(afterDelete.size() == 99);
    CHECK(std::none_of(afterDelete.begin(), afterDelete.end(),
                       [](const auto& entry) { return entry.first == "key7"; }));
    store.clear();
    CHECK(store.entries().empty());
}

void memoryEstimateTracksData()
{
    StorageEngine store;
    const auto empty = store.memoryEstimate();
    CHECK(empty.dataBytes == 0);

    store.set("ab", "xyz");
    const auto small = store.memoryEstimate();
    CHECK(small.dataBytes == 5);
    // At least one node holding two std::string objects was added.
    CHECK(small.estimatedBytes >= empty.estimatedBytes + 2 * sizeof(std::string));

    // A value too long to be stored inline adds its own heap block.
    const std::string longValue(1000, 'v');
    store.set("ab", longValue);
    const auto large = store.memoryEstimate();
    CHECK(large.dataBytes == 2 + 1000);
    CHECK(large.estimatedBytes >= small.estimatedBytes + 1000);

    // Empty values count as entries but add no payload.
    store.set("empty", "");
    CHECK(store.memoryEstimate().dataBytes == 2 + 1000 + 5);

    store.clear();
    CHECK(store.memoryEstimate().dataBytes == 0);
    CHECK(store.memoryEstimate().estimatedBytes < large.estimatedBytes);
}

// --- Entry versions -------------------------------------------------------------------

void newEntryGetsFirstVersion()
{
    StorageEngine store;
    CHECK(!store.version("missing").has_value());
    store.set("a", "1");
    CHECK(store.version("a") == std::uint64_t{1});
    CHECK(store.get("a") == "1");
    CHECK_THROWS_AS((void)store.version(""), std::invalid_argument);
}

void everyWriteGetsANewerVersion()
{
    StorageEngine store;
    store.set("a", "1");
    store.set("b", "2");
    CHECK(store.version("a") == std::uint64_t{1});
    CHECK(store.version("b") == std::uint64_t{2});

    // An update, even to the same value, gets the next version; other keys
    // keep theirs.
    store.set("a", "1");
    CHECK(store.version("a") == std::uint64_t{3});
    CHECK(store.version("b") == std::uint64_t{2});
    CHECK(store.get("a") == "1");
}

void readsDoNotChangeVersions()
{
    StorageEngine store;
    store.set("a", "x");
    (void)store.get("a");
    (void)store.exists("a");
    (void)store.size();
    (void)store.entries();
    (void)store.memoryEstimate();
    (void)store.get("missing");
    CHECK(store.version("a") == std::uint64_t{1});
    store.set("b", "y");
    CHECK(store.version("b") == std::uint64_t{2}); // no number was used by the reads
}

void versionsAreNeverReused()
{
    StorageEngine store;
    store.set("a", "1"); // 1
    store.set("b", "2"); // 2
    CHECK(store.remove("a"));
    CHECK(!store.version("a").has_value());
    store.set("a", "1"); // re-created: newer than anything before
    CHECK(store.version("a") == std::uint64_t{3});

    store.clear();
    CHECK(!store.version("a").has_value());
    store.set("a", "1"); // the counter survives clear()
    CHECK(store.version("a") == std::uint64_t{4});
}

void failedWritesUseNoVersion()
{
    StorageEngine store;
    store.set("text", "abc");                                      // 1
    CHECK_THROWS_AS(store.set("", "v"), std::invalid_argument);
    CHECK_THROWS_AS(store.setMany({{"k", "v"}, {"", "v"}}), std::invalid_argument);
    (void)store.incrementBy("text", 1);                            // not an integer
    store.set("big", "9223372036854775807");                       // 2
    (void)store.incrementBy("big", 1);                             // overflow
    store.set("c", "x");
    CHECK(store.version("c") == std::uint64_t{3});
    CHECK(store.version("big") == std::uint64_t{2});
}

void independentStoresHaveIndependentVersions()
{
    StorageEngine first;
    StorageEngine second;
    first.set("a", "1");
    first.set("a", "2");
    second.set("a", "1");
    CHECK(first.version("a") == std::uint64_t{2});
    CHECK(second.version("a") == std::uint64_t{1});
}

// --- incrementBy ----------------------------------------------------------------------

using miniredis::storage::IncrementError;
using miniredis::storage::IncrementResult;

bool isValue(const IncrementResult& result, std::int64_t expected)
{
    const auto* value = std::get_if<std::int64_t>(&result);
    return value != nullptr && *value == expected;
}

bool isError(const IncrementResult& result, IncrementError expected)
{
    const auto* error = std::get_if<IncrementError>(&result);
    return error != nullptr && *error == expected;
}

void incrementExistingInteger()
{
    StorageEngine store;
    store.set("page:views", "100");
    CHECK(isValue(store.incrementBy("page:views", 1), 101));
    CHECK(store.get("page:views") == "101");
    CHECK(store.version("page:views") == std::uint64_t{2});
}

void decrementExistingInteger()
{
    StorageEngine store;
    store.set("counter", "10");
    CHECK(isValue(store.incrementBy("counter", -1), 9));
    CHECK(store.get("counter") == "9");
    store.set("zero", "0");
    CHECK(isValue(store.incrementBy("zero", -1), -1));
    CHECK(store.get("zero") == "-1");
}

void incrementOrDecrementMissingKey()
{
    StorageEngine store;
    CHECK(isValue(store.incrementBy("up", 1), 1));
    CHECK(store.get("up") == "1");
    CHECK(isValue(store.incrementBy("down", -1), -1));
    CHECK(store.get("down") == "-1");
    CHECK(store.size() == 2);
    CHECK(store.version("up") == std::uint64_t{1});
    CHECK(store.version("down") == std::uint64_t{2});
}

void acceptedIntegerFormats()
{
    StorageEngine store;
    store.set("neg", "-5");
    CHECK(isValue(store.incrementBy("neg", 1), -4));
    store.set("zeros", "007"); // leading zeros accepted, result is canonical
    CHECK(isValue(store.incrementBy("zeros", 1), 8));
    CHECK(store.get("zeros") == "8");
    store.set("negzero", "-0");
    CHECK(isValue(store.incrementBy("negzero", 1), 1));
}

void rejectsNonIntegers()
{
    StorageEngine store;
    for (const std::string bad : {"", "abc", "12abc", "1.5", "+5", " 5", "5 ", "-", "1e3", "0x10", "--1"}) {
        store.set("k", bad);
        CHECK(isError(store.incrementBy("k", 1), IncrementError::NotAnInteger));
        CHECK(isError(store.incrementBy("k", -1), IncrementError::NotAnInteger));
        CHECK(store.get("k") == bad); // unchanged
    }
    // Out of the std::int64_t range is not a (supported) integer either.
    store.set("huge", "9223372036854775808");
    CHECK(isError(store.incrementBy("huge", -1), IncrementError::NotAnInteger));
    CHECK(store.get("huge") == "9223372036854775808");
}

void detectsOverflowAndUnderflow()
{
    StorageEngine store;
    store.set("max", "9223372036854775807");
    CHECK(isError(store.incrementBy("max", 1), IncrementError::Overflow));
    CHECK(store.get("max") == "9223372036854775807");
    CHECK(isValue(store.incrementBy("max", -1), 9223372036854775806));

    store.set("min", "-9223372036854775808");
    CHECK(isError(store.incrementBy("min", -1), IncrementError::Overflow));
    CHECK(store.get("min") == "-9223372036854775808");
    CHECK(isValue(store.incrementBy("min", 1), -9223372036854775807));

    store.set("nearMax", "9223372036854775806");
    CHECK(isValue(store.incrementBy("nearMax", 1), 9223372036854775807));
    CHECK(store.get("nearMax") == "9223372036854775807");
}

void incrementRejectsEmptyKey()
{
    StorageEngine store;
    CHECK_THROWS_AS((void)store.incrementBy("", 1), std::invalid_argument);
    CHECK(store.size() == 0);
}

void repeatedIncrementsMatchModel()
{
    StorageEngine store;
    std::int64_t model = 0;
    for (int i = 0; i < 1000; ++i) {
        const std::int64_t delta = (i % 3 == 0) ? -1 : 1;
        model += delta;
        CHECK(isValue(store.incrementBy("n", delta), model));
    }
    CHECK(store.get("n") == std::to_string(model));
    CHECK(store.version("n") == std::uint64_t{1000});
}

// --- setMany --------------------------------------------------------------------------

void setManyInsertsAndUpdates()
{
    StorageEngine store;
    store.set("user:101", "old");
    store.setMany({{"user:101", "Arjun"}, {"user:102", "Rahul"}, {"empty", ""}});
    CHECK(store.size() == 3);
    CHECK(store.get("user:101") == "Arjun");
    CHECK(store.get("user:102") == "Rahul");
    CHECK(store.get("empty") == "");
    // One version per pair, in order.
    CHECK(store.version("user:101") == std::uint64_t{2});
    CHECK(store.version("user:102") == std::uint64_t{3});
    CHECK(store.version("empty") == std::uint64_t{4});
}

void setManyLastDuplicateWins()
{
    StorageEngine store;
    store.setMany({{"k", "first"}, {"other", "x"}, {"k", "last"}});
    CHECK(store.size() == 2);
    CHECK(store.get("k") == "last");
    CHECK(store.version("k") == std::uint64_t{3});
}

void setManyRejectsWholeBatch()
{
    StorageEngine store;
    store.set("keep", "original");
    CHECK_THROWS_AS(store.setMany({{"keep", "changed"}, {"new", "v"}, {"", "bad"}}), std::invalid_argument);
    // Nothing from the batch was written, even the pairs before the bad key.
    CHECK(store.get("keep") == "original");
    CHECK(!store.exists("new"));
    CHECK(store.size() == 1);
}

void setManyEmptyAndLarge()
{
    StorageEngine store;
    store.setMany({});
    CHECK(store.size() == 0);

    std::vector<std::pair<std::string, std::string>> pairs;
    for (int i = 0; i < 10'000; ++i) {
        pairs.emplace_back("key" + std::to_string(i), std::string(static_cast<std::size_t>(i % 50), 'v'));
    }
    pairs.emplace_back("big", std::string(1 << 20, 'x'));
    store.setMany(pairs);
    CHECK(store.size() == 10'001);
    CHECK(store.get("key9999") == std::string(9999 % 50, 'v'));
    CHECK(store.get("big") == std::string(1 << 20, 'x'));
}


// --- TTL and expiration (Step 3) -------------------------------------------
//
// These tests never sleep: the engine reads time from a lambda over a local
// TimePoint that the test moves forward by hand.

using std::chrono::milliseconds;
using std::chrono::seconds;
using miniredis::storage::TtlStatus;
using TimePoint = StorageEngine::TimePoint;

void expireExistingAndMissingKeys()
{
    TimePoint now{};
    StorageEngine store([&now] { return now; });
    store.set("k", "v");
    CHECK(store.expire("k", seconds{10}));
    CHECK(store.ttl("k").status == TtlStatus::Expiring);
    // A missing key is not created.
    CHECK(!store.expire("missing", seconds{10}));
    CHECK(!store.exists("missing"));
    CHECK(store.size() == 1);
}

void ttlReportsStatusAndRemainingTime()
{
    TimePoint now{};
    StorageEngine store([&now] { return now; });
    CHECK(store.ttl("missing").status == TtlStatus::Missing);
    store.set("permanent", "v");
    CHECK(store.ttl("permanent").status == TtlStatus::NoExpiry);
    store.set("temp", "v", seconds{60});
    auto info = store.ttl("temp");
    CHECK(info.status == TtlStatus::Expiring);
    CHECK(info.remaining == seconds{60});
    now += milliseconds{59'500};
    info = store.ttl("temp");
    CHECK(info.status == TtlStatus::Expiring);
    CHECK(info.remaining == milliseconds{500});
    now += milliseconds{500};
    CHECK(store.ttl("temp").status == TtlStatus::Missing);
}

void keyExpiresExactlyAtItsDeadline()
{
    TimePoint now{};
    StorageEngine store([&now] { return now; });
    store.set("k", "v", seconds{5});
    now += seconds{5} - std::chrono::nanoseconds{1};
    CHECK(store.get("k") == "v"); // one tick before: still there
    now += std::chrono::nanoseconds{1};
    CHECK(store.get("k") == std::nullopt); // at the deadline: gone
    CHECK(!store.exists("k"));
}

void expiredKeysBehaveAsMissingEverywhere()
{
    TimePoint now{};
    StorageEngine store([&now] { return now; });
    store.set("live", "1");
    for (const char* key : {"a", "b", "c", "d", "e", "f"}) {
        store.set(key, "5", seconds{1});
    }
    now += seconds{1};
    CHECK(store.get("a") == std::nullopt);
    CHECK(!store.exists("b"));
    CHECK(store.version("c") == std::nullopt);
    CHECK(!store.remove("d"));
    CHECK(store.ttl("e").status == TtlStatus::Missing);
    CHECK(!store.expire("f", seconds{10}));
    CHECK(!store.persist("f"));
    CHECK(store.size() == 1);
    CHECK(store.entries() == (std::vector<std::pair<std::string, std::string>>{{"live", "1"}}));
    CHECK(store.memoryEstimate().dataBytes == 5);
    const auto stats = store.stats();
    CHECK(stats.keys == 1);
    CHECK(stats.expiringKeys == 0);
}

void persistRemovesExpiry()
{
    TimePoint now{};
    StorageEngine store([&now] { return now; });
    store.set("temp", "v", seconds{10});
    store.set("permanent", "v");
    CHECK(store.persist("temp"));
    CHECK(store.ttl("temp").status == TtlStatus::NoExpiry);
    CHECK(!store.persist("temp"));      // no expiry any more
    CHECK(!store.persist("permanent")); // never had one
    CHECK(!store.persist("missing"));
    CHECK(!store.exists("missing"));
    now += seconds{3600};
    CHECK(store.get("temp") == "v");
}

void setWithTtlAndPlainWritesClearingIt()
{
    TimePoint now{};
    StorageEngine store([&now] { return now; });
    store.set("k", "v1", seconds{10});
    CHECK(store.get("k") == "v1");
    // A plain SET replaces the value and drops the expiry.
    store.set("k", "v2");
    CHECK(store.ttl("k").status == TtlStatus::NoExpiry);
    // SET with a TTL replaces an earlier TTL.
    store.set("k", "v3", seconds{10});
    store.set("k", "v4", seconds{20});
    CHECK(store.ttl("k").remaining == seconds{20});
    // setMany drops expiries too.
    store.set("m", "1", seconds{10});
    store.setMany({{"m", "2"}, {"n", "3"}});
    CHECK(store.ttl("m").status == TtlStatus::NoExpiry);
    CHECK(store.stats().expiringKeys == 1); // only k
    // EXPIRE replaces the deadline.
    CHECK(store.expire("k", seconds{5}));
    CHECK(store.ttl("k").remaining == seconds{5});
    CHECK(store.stats().expiringKeys == 1);
}

void invalidTtlsAreRejectedWithoutChanges()
{
    TimePoint now{};
    StorageEngine store([&now] { return now; });
    store.set("k", "v");
    const auto versionBefore = store.version("k");
    CHECK_THROWS_AS(store.set("k", "new", milliseconds{0}), std::invalid_argument);
    CHECK_THROWS_AS(store.set("k", "new", milliseconds{-1}), std::invalid_argument);
    CHECK_THROWS_AS(store.set("k", "new", StorageEngine::kMaxTtl + milliseconds{1}), std::invalid_argument);
    CHECK_THROWS_AS(store.set("fresh", "new", seconds{0}), std::invalid_argument);
    CHECK_THROWS_AS(store.expire("k", seconds{0}), std::invalid_argument);
    CHECK_THROWS_AS(store.expire("k", seconds{-5}), std::invalid_argument);
    CHECK_THROWS_AS(store.expire("", seconds{5}), std::invalid_argument);
    CHECK_THROWS_AS((void)store.ttl(""), std::invalid_argument);
    CHECK_THROWS_AS(store.persist(""), std::invalid_argument);
    CHECK(store.get("k") == "v");
    CHECK(!store.exists("fresh"));
    CHECK(store.ttl("k").status == TtlStatus::NoExpiry);
    CHECK(store.version("k") == versionBefore);
    // The largest accepted TTL works.
    store.set("long", "v", StorageEngine::kMaxTtl);
    CHECK(store.ttl("long").remaining == StorageEngine::kMaxTtl);
    CHECK(store.expire("k", StorageEngine::kMaxTtl));
}

void incrementKeepsExpiryAndRestartsExpiredKeys()
{
    TimePoint now{};
    StorageEngine store([&now] { return now; });
    store.set("counter", "10", seconds{10});
    CHECK(store.incrementBy("counter", 1) == IncrementResult{std::int64_t{11}});
    CHECK(store.incrementBy("counter", -2) == IncrementResult{std::int64_t{9}});
    CHECK(store.ttl("counter").remaining == seconds{10}); // expiry kept
    now += seconds{10};
    // Expired: counts as missing, so it starts again from 0 with no TTL.
    CHECK(store.incrementBy("counter", 1) == IncrementResult{std::int64_t{1}});
    CHECK(store.ttl("counter").status == TtlStatus::NoExpiry);
}

void lazyExpiryRemovesOnAccess()
{
    TimePoint now{};
    StorageEngine store([&now] { return now; });
    store.set("a", "1", seconds{1});
    store.set("b", "2", seconds{1});
    store.set("c", "3", seconds{1});
    now += seconds{2};
    CHECK(store.stats().expiredKeys == 0); // nothing removed yet
    CHECK(store.get("a") == std::nullopt);
    CHECK(store.stats().expiredKeys == 1); // removed by the lookup
    CHECK(!store.exists("b"));
    CHECK(store.stats().expiredKeys == 2);
    CHECK(store.stats().keys == 0); // c is left out although still stored
}

void activeExpiryIsBoundedAndOrdered()
{
    TimePoint now{};
    StorageEngine store([&now] { return now; });
    for (int i = 0; i < 100; ++i) {
        store.set("k" + std::to_string(i), "v", seconds{1 + i});
    }
    store.set("permanent", "v");
    now += seconds{50}; // k0..k49 have expired
    CHECK(store.removeExpired(10) == 10);
    CHECK(store.stats().expiredKeys == 10);
    // Earliest first: k0..k9 are gone and k10 is still stored (expired).
    CHECK(store.removeExpired(1000) == 40);
    CHECK(store.removeExpired(1000) == 0); // only expired keys are touched
    CHECK(store.stats().expiredKeys == 50);
    CHECK(store.size() == 51);
    CHECK(store.get("k50") == "v");
    CHECK(store.removeExpired(0) == 0);
}

void writesReclaimABatchOfExpiredKeys()
{
    TimePoint now{};
    StorageEngine store([&now] { return now; });
    for (int i = 0; i < 50; ++i) {
        store.set("k" + std::to_string(i), "v", seconds{1});
    }
    now += seconds{1};
    store.set("other", "v"); // any write removes a bounded batch first
    CHECK(store.stats().expiredKeys == StorageEngine::kExpireBatchPerWrite);
    store.setMany({{"x", "1"}});
    CHECK(store.stats().expiredKeys == 2 * StorageEngine::kExpireBatchPerWrite);
    CHECK(store.size() == 2);
}

void expiryAndClear()
{
    TimePoint now{};
    StorageEngine store([&now] { return now; });
    store.set("a", "1", seconds{10});
    store.set("b", "2");
    store.clear();
    CHECK(store.size() == 0);
    CHECK(store.stats().expiringKeys == 0);
    CHECK(store.stats().expiredKeys == 0); // cleared, not expired
    CHECK(store.removeExpired(100) == 0);
    store.set("a", "again");
    now += seconds{20};
    CHECK(store.get("a") == "again"); // the old expiry did not survive
}

void expiryVersionPolicy()
{
    TimePoint now{};
    StorageEngine store([&now] { return now; });
    store.set("k", "v");
    const auto v1 = *store.version("k");
    // EXPIRE and PERSIST change metadata only.
    CHECK(store.expire("k", seconds{10}));
    CHECK(store.version("k") == v1);
    CHECK(store.persist("k"));
    CHECK(store.version("k") == v1);
    // Failed operations use no version: the next write gets v1 + 1.
    CHECK(!store.expire("missing", seconds{10}));
    CHECK(!store.persist("missing"));
    CHECK_THROWS_AS(store.expire("k", seconds{0}), std::invalid_argument);
    store.set("k", "v2", seconds{5}); // SET EX is a write
    CHECK(store.version("k") == v1 + 1);
    // An expired and re-created key gets a newer version, never a reused one.
    now += seconds{5};
    CHECK(store.version("k") == std::nullopt);
    store.set("k", "v3");
    CHECK(store.version("k") == v1 + 2);
}

void copiesAndMovesKeepExpiry()
{
    TimePoint now{};
    StorageEngine store([&now] { return now; });
    store.set("temp", "v", seconds{10});
    store.set("permanent", "v");

    StorageEngine copy = store;
    CHECK(copy.ttl("temp").remaining == seconds{10});
    CHECK(copy.persist("temp")); // the copy's index is its own
    CHECK(store.ttl("temp").status == TtlStatus::Expiring);

    StorageEngine moved = std::move(store);
    CHECK(moved.ttl("temp").remaining == seconds{10});
    CHECK(store.size() == 0); // NOLINT(bugprone-use-after-move): moved-from is empty and usable
    store.set("again", "v", seconds{1});
    CHECK(store.exists("again"));

    StorageEngine assigned;
    assigned = moved;
    now += seconds{10};
    CHECK(!assigned.exists("temp"));
    CHECK(assigned.exists("permanent"));
    CHECK(copy.exists("temp"));
    assigned = std::move(copy);
    CHECK(assigned.ttl("temp").status == TtlStatus::NoExpiry);
}

void emptyTimeSourceIsRejected()
{
    CHECK_THROWS_AS(StorageEngine(StorageEngine::TimeSource{}), std::invalid_argument);
    // The default engine uses the real steady clock.
    StorageEngine store;
    store.set("k", "v", seconds{100});
    const auto info = store.ttl("k");
    CHECK(info.status == TtlStatus::Expiring);
    CHECK(info.remaining > seconds{99});
    CHECK(info.remaining <= seconds{100});
}

// --- Memory accounting and eviction (Step 4) --------------------------------
//
// Byte figures are estimates from the engine's model, so these tests check
// relations (what grows, what returns to an earlier figure, what fits under
// a limit) rather than platform-specific constants. verifyIntegrity()
// recounts everything from scratch, so calling it after operations proves
// the running totals, the recency list and the expiry index have not
// drifted from the data.

using miniredis::storage::MemoryLimitError;

// A store filled with keys k0..k(count-1), inserted in order (so k0 is the
// least recently used), and its limit set to exactly the usage at that
// point: one more entry of the same size cannot fit without an eviction.
StorageEngine fullStore(int count)
{
    StorageEngine store;
    for (int i = 0; i < count; ++i) {
        store.set("k" + std::to_string(i), "value");
    }
    store.setMaxMemory(store.memoryUsage());
    return store;
}

void memoryOfEmptyStore()
{
    const StorageEngine store;
    const auto stats = store.stats();
    CHECK(stats.keys == 0);
    CHECK(stats.dataBytes == 0);
    CHECK(stats.memoryBytes == store.memoryUsage());
    CHECK(store.memoryEstimate().estimatedBytes == store.memoryUsage());
    CHECK(store.memoryUsage() < 1024); // the bucket array only
    CHECK(!store.maxMemory());
    CHECK(store.verifyIntegrity());
}

void memoryFollowsWritesAndDeletes()
{
    StorageEngine store;
    store.set("a", "1");
    const std::size_t oneKey = store.memoryUsage();
    store.set("b", "2");
    const std::size_t twoKeys = store.memoryUsage();
    CHECK(twoKeys > oneKey);
    // Same-sized entries cost the same.
    store.set("c", "3");
    CHECK(store.memoryUsage() - twoKeys == twoKeys - oneKey);
    CHECK(store.remove("c"));
    CHECK(store.memoryUsage() == twoKeys);
    // A value too long for the inline buffer adds its own block.
    store.set("b", std::string(1000, 'x'));
    CHECK(store.memoryUsage() >= twoKeys + 1000);
    CHECK(store.memoryEstimate().dataBytes == 2 + 1 + 1000);
    // Replacing it with a short value returns to the earlier figure.
    store.set("b", "2");
    CHECK(store.memoryUsage() == twoKeys);
    CHECK(store.remove("b"));
    CHECK(store.memoryUsage() == oneKey);
    CHECK(store.verifyIntegrity());
}

void memoryFollowsMetadataAndCounters()
{
    StorageEngine::TimePoint now{};
    StorageEngine store([&now] { return now; });
    store.set("n", "9");
    const std::size_t base = store.memoryUsage();
    // EXPIRE adds an expiry record, PERSIST removes it again.
    CHECK(store.expire("n", std::chrono::seconds{10}));
    const std::size_t withTtl = store.memoryUsage();
    CHECK(withTtl > base);
    CHECK(store.persist("n"));
    CHECK(store.memoryUsage() == base);
    // INCR from 9 to 10 changes the data size by one byte.
    CHECK(store.incrementBy("n", 1) == IncrementResult{std::int64_t{10}});
    CHECK(store.memoryEstimate().dataBytes == 1 + 2);
    CHECK(store.memoryUsage() == base); // both lengths fit inline
    // GET, EXISTS and failed writes change nothing.
    (void)store.get("n");
    (void)store.exists("n");
    store.set("text", "abc");
    const std::size_t before = store.memoryUsage();
    CHECK(store.incrementBy("text", 1) == IncrementResult{IncrementError::NotAnInteger});
    CHECK(store.memoryUsage() == before);
    // MSET adds and replaces.
    store.setMany({{"n", "1"}, {"m", "2"}});
    CHECK(store.memoryEstimate().dataBytes == 2 + 2 + 7);
    CHECK(store.verifyIntegrity());
}

void memoryAfterClearAndFlush()
{
    StorageEngine store;
    const std::size_t empty = store.memoryUsage();
    for (int i = 0; i < 1000; ++i) {
        store.set("key" + std::to_string(i), std::string(100, 'v'), std::chrono::seconds{100});
    }
    CHECK(store.memoryUsage() > 1000 * 100);
    store.clear();
    const auto stats = store.stats();
    CHECK(stats.dataBytes == 0);
    CHECK(stats.expiringKeys == 0);
    // Only the bucket array is left (it keeps its grown size).
    CHECK(store.memoryUsage() >= empty);
    CHECK(store.memoryUsage() < 100 * 1000);
    CHECK(store.verifyIntegrity());
}

void memoryAfterExpiry()
{
    StorageEngine::TimePoint now{};
    StorageEngine store([&now] { return now; });
    store.set("keep", "v");
    const std::size_t base = store.memoryUsage();
    store.set("a", std::string(500, 'a'), std::chrono::seconds{1});
    store.set("b", std::string(500, 'b'), std::chrono::seconds{1});
    CHECK(store.memoryUsage() > base + 1000);
    now += std::chrono::seconds{1};
    // Not yet removed: still counted as memory, no longer as data.
    CHECK(store.memoryUsage() > base + 1000);
    CHECK(store.memoryEstimate().dataBytes == 4 + 1);
    CHECK(store.get("a") == std::nullopt); // lazy removal frees a
    CHECK(store.memoryUsage() > base + 500);
    CHECK(store.removeExpired(10) == 1); // active removal frees b
    CHECK(store.memoryUsage() == base);
    CHECK(store.verifyIntegrity());
}

void unlimitedByDefaultAndLimitValidation()
{
    StorageEngine store;
    CHECK(!store.maxMemory());
    store.set("big", std::string(1 << 20, 'x'));
    CHECK(store.exists("big"));
    CHECK_THROWS_AS(store.setMaxMemory(0), std::invalid_argument);
    CHECK(!store.maxMemory());
    store.setMaxMemory(std::size_t{100'000'000});
    CHECK(store.maxMemory() == std::size_t{100'000'000});
    store.setMaxMemory(std::nullopt);
    CHECK(!store.maxMemory());
    CHECK(store.stats().evictedKeys == 0);
}

void evictsLeastRecentlyUsedFirst()
{
    StorageEngine store = fullStore(5);
    store.set("new", "value");
    CHECK(!store.exists("k0")); // the oldest key went
    for (const char* key : {"k1", "k2", "k3", "k4", "new"}) {
        CHECK(store.exists(key));
    }
    CHECK(store.stats().evictedKeys == 1);
    CHECK(store.memoryUsage() <= *store.maxMemory());
    store.set("newer", "value");
    CHECK(!store.exists("k1"));
    CHECK(store.stats().evictedKeys == 2);
    CHECK(store.verifyIntegrity());
}

void getMakesAKeyRecent()
{
    StorageEngine store = fullStore(5);
    CHECK(store.get("k0") == "value"); // k0 becomes the most recent
    store.set("new", "value");
    CHECK(store.exists("k0"));
    CHECK(!store.exists("k1"));
    // EXISTS, TTL and version do not refresh recency: k2 is evicted next.
    CHECK(store.exists("k2"));
    (void)store.ttl("k2");
    (void)store.version("k2");
    store.set("newer", "value");
    CHECK(!store.exists("k2"));
    CHECK(store.verifyIntegrity());
}

void writesMakeAKeyRecentWithoutDuplicates()
{
    StorageEngine store = fullStore(5);
    store.set("k0", "VALUE"); // same size: overwrite in place, now most recent
    CHECK(store.size() == 5);
    CHECK(store.verifyIntegrity()); // one recency node per key
    CHECK(store.stats().evictedKeys == 0);
    store.set("new", "value");
    CHECK(store.get("k0") == "VALUE");
    CHECK(!store.exists("k1"));
    // A failed write does not refresh recency.
    store.set("k2", "text!");
    store.set("k3", "value");
    store.set("k4", "value");
    store.set("new", "value");
    store.set("k0", "value"); // order now (old to new): k2 k3 k4 new k0
    CHECK(store.incrementBy("k2", 1) == IncrementResult{IncrementError::NotAnInteger});
    store.set("newer", "value");
    CHECK(!store.exists("k2"));
    CHECK(store.verifyIntegrity());
}

void deletedAndExpiredKeysLeaveTheRecencyList()
{
    StorageEngine::TimePoint now{};
    StorageEngine store([&now] { return now; });
    store.set("a", "value", std::chrono::seconds{1});
    store.set("b", "value");
    store.set("c", "value");
    store.set("d", "value");
    store.setMaxMemory(store.memoryUsage());
    CHECK(store.remove("d"));
    CHECK(store.verifyIntegrity());
    now += std::chrono::seconds{1};
    // a has expired: removing it (not evicting b) makes room.
    store.set("e", "value");
    store.set("f", "value");
    CHECK(store.exists("b"));
    CHECK(store.stats().expiredKeys == 1);
    CHECK(store.stats().evictedKeys == 0);
    CHECK(store.verifyIntegrity());
    store.clear();
    CHECK(store.verifyIntegrity());
    CHECK(store.size() == 0);
}

void oversizedEntryIsRejectedUnchanged()
{
    StorageEngine store = fullStore(5);
    const std::size_t limit = *store.maxMemory();
    const auto version = store.version("k0");
    bool thrown = false;
    try {
        store.set("huge", std::string(limit, 'x'));
    } catch (const MemoryLimitError& e) {
        thrown = true;
        CHECK(e.limit() == limit);
        CHECK(e.needed() > limit);
    }
    CHECK(thrown);
    // Nothing was written and nothing was evicted.
    CHECK(!store.exists("huge"));
    CHECK(store.size() == 5);
    CHECK(store.stats().evictedKeys == 0);
    CHECK(store.version("k0") == version);
    // An oversized update keeps the old value.
    CHECK_THROWS_AS(store.set("k0", std::string(limit, 'x')), MemoryLimitError);
    CHECK(store.get("k0") == "value");
    CHECK_THROWS_AS(store.set("k1", std::string(limit, 'x'), std::chrono::seconds{5}), MemoryLimitError);
    CHECK(store.ttl("k1").status == TtlStatus::NoExpiry);
    CHECK(store.size() == 5);
    CHECK(store.verifyIntegrity());
    // A later write still works and uses the next version.
    store.set("k0", "other");
    CHECK(store.version("k0") > version);
}

void updatedKeyIsNeverEvictedForItself()
{
    StorageEngine store = fullStore(5);
    // k0 is the least recently used key and grows: others go, not k0.
    store.set("k0", std::string(200, 'x'));
    CHECK(store.get("k0") == std::string(200, 'x'));
    CHECK(store.stats().evictedKeys >= 1);
    CHECK(!store.exists("k1"));
    CHECK(store.memoryUsage() <= *store.maxMemory());
    CHECK(store.verifyIntegrity());
}

void msetIsAllOrNothingUnderTheLimit()
{
    StorageEngine store = fullStore(5);
    const std::size_t limit = *store.maxMemory();
    // A batch that cannot fit even alone: nothing written, nothing evicted.
    CHECK_THROWS_AS(store.setMany({{"x", "1"}, {"y", std::string(limit, 'y')}}), MemoryLimitError);
    CHECK(!store.exists("x"));
    CHECK(store.size() == 5);
    CHECK(store.stats().evictedKeys == 0);
    CHECK(store.verifyIntegrity());
    // A batch that fits after evictions: it never evicts its own keys, even
    // the least recently used one (k0).
    store.setMany({{"k0", "value"}, {"x", "value"}, {"y", "value"}});
    CHECK(store.exists("k0") && store.exists("x") && store.exists("y"));
    CHECK(!store.exists("k1") && !store.exists("k2"));
    CHECK(store.stats().evictedKeys == 2);
    // Duplicate keys are planned once, with their last value.
    store.setMany({{"z", std::string(limit, 'z')}, {"z", "value"}});
    CHECK(store.get("z") == "value");
    CHECK(store.memoryUsage() <= limit);
    CHECK(store.verifyIntegrity());
}

void incrementAndExpireUnderTheLimit()
{
    StorageEngine::TimePoint now{};
    StorageEngine store([&now] { return now; });
    for (int i = 0; i < 5; ++i) {
        store.set("k" + std::to_string(i), "1");
    }
    store.setMaxMemory(store.memoryUsage());
    // A new counter needs a new entry: the least recently used key goes.
    CHECK(store.incrementBy("counter", 1) == IncrementResult{std::int64_t{1}});
    CHECK(!store.exists("k0"));
    // An expiry record needs memory too.
    CHECK(store.expire("k4", std::chrono::seconds{10}));
    CHECK(!store.exists("k1"));
    CHECK(store.ttl("k4").status == TtlStatus::Expiring);
    CHECK(store.stats().evictedKeys == 2);
    CHECK(store.memoryUsage() <= *store.maxMemory());
    CHECK(store.verifyIntegrity());
}

void loweringTheLimitEvictsAtOnce()
{
    StorageEngine store;
    for (int i = 0; i < 10; ++i) {
        store.set("k" + std::to_string(i), "value");
    }
    const std::size_t full = store.memoryUsage();
    store.setMaxMemory(full - 1);
    CHECK(store.size() == 9);
    CHECK(!store.exists("k0"));
    CHECK(store.memoryUsage() <= full - 1);
    store.setMaxMemory(1); // below the bucket array: every key goes
    CHECK(store.size() == 0);
    CHECK(store.stats().evictedKeys == 10);
    CHECK_THROWS_AS(store.set("a", "b"), MemoryLimitError);
    store.setMaxMemory(std::nullopt);
    store.set("a", "b");
    CHECK(store.verifyIntegrity());
}

void copiesKeepRecencyAndLimit()
{
    StorageEngine store = fullStore(5);
    CHECK(store.get("k0") == "value"); // order: k1 k2 k3 k4 k0
    StorageEngine copy = store;
    CHECK(copy.maxMemory() == store.maxMemory());
    CHECK(copy.verifyIntegrity());
    copy.set("new", "value");
    CHECK(!copy.exists("k1"));
    CHECK(copy.exists("k0"));
    CHECK(store.exists("k1")); // the original is independent
    StorageEngine moved = std::move(copy);
    CHECK(moved.verifyIntegrity());
    CHECK(copy.verifyIntegrity()); // NOLINT(bugprone-use-after-move): empty and usable
    CHECK(!copy.maxMemory());
}

void randomOperationsKeepInvariants()
{
    // Deterministic pseudo-random mix of every operation under a tight
    // limit, checking all invariants after each step.
    StorageEngine::TimePoint now{};
    StorageEngine store([&now] { return now; });
    store.setMaxMemory(std::size_t{6000});
    std::uint32_t seed = 12345;
    const auto next = [&seed](std::uint32_t bound) {
        seed = seed * 1103515245U + 12345U;
        return (seed >> 16U) % bound;
    };
    std::uint64_t lastVersion = 0;
    bool ok = true;
    for (int step = 0; step < 20'000 && ok; ++step) {
        const std::string key = "k" + std::to_string(next(60));
        const std::string value(next(40), 'v');
        try {
            switch (next(10)) {
            case 0: store.set(key, value); break;
            case 1: store.set(key, value, std::chrono::seconds{1 + next(5)}); break;
            case 2: store.setMany({{key, value}, {"k" + std::to_string(next(60)), value}}); break;
            case 3: (void)store.get(key); break;
            case 4: (void)store.incrementBy(key, 1); break;
            case 5: store.remove(key); break;
            case 6: store.expire(key, std::chrono::seconds{1 + next(5)}); break;
            case 7: store.persist(key); break;
            case 8: now += std::chrono::milliseconds{next(1500)}; break;
            default: store.removeExpired(next(5)); break;
            }
        } catch (const MemoryLimitError&) {
            // Possible only for entries larger than the limit; not here.
            ok = false;
        }
        if (const auto version = store.version(key); version && *version > lastVersion) {
            lastVersion = *version;
        }
        ok = ok && store.verifyIntegrity() && store.memoryUsage() <= 6000;
    }
    CHECK(ok);
    CHECK(store.stats().evictedKeys > 0);
    CHECK(store.stats().expiredKeys > 0);
}

// Inserting can grow the hash table's bucket array, which counts toward the
// limit. A write that succeeds must never leave usage above the limit, even
// for limits so small that only the written keys and the buckets fit.
void successfulWritesNeverExceedTheLimit()
{
    using namespace std::chrono_literals;
    std::size_t violations = 0;
    std::size_t successes = 0;
    for (std::size_t limit = 40; limit < 4000; limit += 13) {
        for (int kind = 0; kind < 4; ++kind) {
            StorageEngine store;
            store.setMaxMemory(limit);
            for (int i = 0; i < 60; ++i) {
                const std::string key = "k" + std::to_string(i);
                try {
                    switch (kind) {
                    case 0: store.set(key, "v"); break;
                    case 1: store.set(key, "v", 60s); break;
                    case 2: store.setMany({{key + "a", "1"}, {key + "b", "2"}, {key + "c", "3"}}); break;
                    default: (void)store.incrementBy(key, 1); break;
                    }
                } catch (const MemoryLimitError&) {
                    continue;
                }
                ++successes;
                if (store.memoryUsage() > limit) {
                    ++violations;
                }
            }
            CHECK(store.verifyIntegrity());
        }
    }
    CHECK(violations == 0);
    CHECK(successes > 0);
}

void parsesMemoryLimitSettings()
{
    using miniredis::storage::parseMemoryLimit;
    const auto bytes = [](const std::string& text) { return parseMemoryLimit(text).bytes; };
    CHECK(parseMemoryLimit("1048576").valid);
    CHECK(bytes("1048576") == std::size_t{1048576});
    CHECK(bytes("100b") == std::size_t{100});
    CHECK(bytes("512kb") == std::size_t{512 * 1024});
    CHECK(bytes("64MB") == std::size_t{64} * 1024 * 1024);
    CHECK(bytes(" 1gb ") == std::size_t{1024} * 1024 * 1024);
    // No limit.
    for (const char* none : {"0", "", "   ", "0mb"}) {
        CHECK(parseMemoryLimit(none).valid);
        CHECK(!parseMemoryLimit(none).bytes);
    }
    for (const char* bad : {"-1", "1.5mb", "ten", "10 mb", "10tb", "mb", "+5", "99999999999999999999",
                            "18446744073709551615gb"}) {
        const auto setting = parseMemoryLimit(bad);
        CHECK(!setting.valid);
        CHECK(!setting.error.empty());
    }
}
void globPatterns()
{
    using miniredis::storage::globMatch;
    CHECK(globMatch("", ""));
    CHECK(!globMatch("", "a"));
    CHECK(globMatch("*", ""));
    CHECK(globMatch("*", "anything"));
    CHECK(globMatch("user:*", "user:1"));
    CHECK(!globMatch("user:*", "users:1"));
    CHECK(globMatch("*:name", "user:1:name"));
    CHECK(globMatch("u?er", "user"));
    CHECK(!globMatch("u?er", "uer"));
    CHECK(globMatch("a*b*c", "aXXbYYc"));
    CHECK(!globMatch("a*b*c", "aXXbYY"));
    CHECK(globMatch("*a*a*a*", "banana a"));
    CHECK(globMatch("star\\*", "star*"));
    CHECK(!globMatch("star\\*", "starX"));
    CHECK(globMatch("q\\?", "q?"));
    CHECK(globMatch("trailing\\", "trailing\\"));
    // Long pattern against long text: no exponential backtracking.
    CHECK(!globMatch(std::string(30, '*') + "b", std::string(5000, 'a')));
}

void scanPages()
{
    TimePoint now{};
    StorageEngine store([&now] { return now; });
    for (int i = 0; i < 50; ++i) {
        store.set("k" + std::string(i < 10 ? "0" : "") + std::to_string(i), "v" + std::to_string(i));
    }
    store.set("other", "x");
    store.set("ttl-key", "caf\xC3\xA9");
    CHECK(store.expire("ttl-key", seconds{10}));

    std::vector<std::string> seen;
    std::string after;
    for (int page = 0; page < 20; ++page) {
        const auto result = store.scan(after, "k*", 7, 100);
        CHECK(result.total == 52);
        CHECK(result.matched == 50);
        for (const auto& entry : result.entries) {
            seen.push_back(entry.key);
        }
        if (!result.more) {
            break;
        }
        after = result.entries.back().key;
    }
    CHECK(seen.size() == 50);
    CHECK(std::is_sorted(seen.begin(), seen.end()));
    CHECK(seen.front() == "k00" && seen.back() == "k49");

    // Values cut on a character boundary; sizes and TTLs.
    const auto ttl = store.scan("", "ttl-key", 10, 4);
    CHECK(ttl.entries.size() == 1);
    CHECK(ttl.entries[0].value == "caf"); // "é" is two bytes: not split
    CHECK(ttl.entries[0].valueBytes == 5);
    CHECK(ttl.entries[0].ttl == milliseconds{10000});
    CHECK(!store.scan("", "other", 10, 100).entries[0].ttl);
    // Expired keys are not listed; scanning does not remove or touch them.
    now += seconds{11};
    CHECK(store.scan("", "", 100, 0).total == 51);
    CHECK(store.scan("", "ttl-key", 10, 4).entries.empty());
    // limit 0 counts only.
    const auto counts = store.scan("", "k1*", 0, 0);
    CHECK(counts.entries.empty() && counts.matched == 10 && counts.more);
    // After the last key: nothing.
    CHECK(store.scan("zzz", "", 10, 10).entries.empty());
}

// --- Write guard (the commit point) -------------------------------------------

// Every client write is refused by the guard without changing anything,
// even expired keys, and without journaling; replication and recovery paths
// are not guarded.
void writeGuardRefusesEveryWriteWithoutChanges()
{
    auto clock = std::chrono::steady_clock::time_point{} + std::chrono::hours(1);
    StorageEngine store([&clock] { return clock; });
    store.set("keep", "1");
    store.set("ttl", "2", std::chrono::milliseconds(100));
    store.set("gone", "3", std::chrono::milliseconds(10));
    clock += std::chrono::milliseconds(50); // "gone" has expired, not yet reclaimed
    std::size_t journaled = 0;
    store.setJournal([&journaled](std::vector<miniredis::storage::Mutation>& group) { journaled += group.size(); });
    std::size_t guardCalls = 0;
    store.setWriteGuard([&guardCalls]() -> std::optional<std::string> {
        ++guardCalls;
        return std::string("CLUSTERDOWN no lease");
    });
    const auto before = store.snapshot();
    const std::uint64_t expiredBefore = store.stats().expiredKeys;
    CHECK_THROWS_AS(store.set("keep", "x"), WriteRefusedError);
    CHECK_THROWS_AS(store.set("new", "x", std::chrono::milliseconds(5)), WriteRefusedError);
    CHECK_THROWS_AS(store.setMany({{"keep", "x"}, {"other", "y"}}), WriteRefusedError);
    CHECK_THROWS_AS((void)store.incrementBy("keep", 1), WriteRefusedError);
    CHECK_THROWS_AS((void)store.remove("keep"), WriteRefusedError);
    CHECK_THROWS_AS((void)store.expire("keep", std::chrono::milliseconds(1)), WriteRefusedError);
    CHECK_THROWS_AS((void)store.persist("ttl"), WriteRefusedError);
    CHECK_THROWS_AS(store.clear(), WriteRefusedError);
    const miniredis::storage::Mutation imported{miniredis::storage::Mutation::Kind::Set, "imported", "v", 99,
                                                std::nullopt};
    CHECK_THROWS_AS((void)store.applyGroup({imported}, StorageEngine::Ownership::Required), WriteRefusedError);
    CHECK(guardCalls == 9);
    try {
        store.set("keep", "x");
    } catch (const WriteRefusedError& e) {
        CHECK(std::string(e.what()) == "CLUSTERDOWN no lease");
    }
    const auto after = store.snapshot();
    CHECK(after.lastVersion == before.lastVersion);
    CHECK(after.entries.size() == before.entries.size());
    for (std::size_t i = 0; i < after.entries.size() && i < before.entries.size(); ++i) {
        CHECK(after.entries[i].key == before.entries[i].key);
        CHECK(after.entries[i].value == before.entries[i].value);
        CHECK(after.entries[i].version == before.entries[i].version);
    }
    CHECK(store.stats().expiredKeys == expiredBefore); // the expired key was not even reclaimed
    CHECK(journaled == 0);
    CHECK(store.verifyIntegrity());

    // Not guarded: a replication stream, a full sync, recovery and expiry.
    CHECK(store.applyGroup({imported}) == 1);
    CHECK(store.get("imported") == "v");
    CHECK(store.applyMutation({miniredis::storage::Mutation::Kind::Delete, "imported", {}, 0, std::nullopt}));
    CHECK(store.removeExpired(10) == 1);
    store.replaceAll({{"only", "1", 7, std::nullopt}}, 7);
    CHECK(store.get("only") == "1");
    CHECK(guardCalls == 10); // only the refused set above

    // Removing the guard allows writes again.
    store.setWriteGuard({});
    store.set("keep", "x");
    CHECK(store.get("keep") == "x");
}

// The guard runs under the engine's lock, in the same critical section as
// the change: a write that started while the store was owned, but reached
// the lock after ownership was lost, is refused and changes nothing.
void writeWaitingForTheLockIsRefusedAfterOwnershipLoss()
{
    StorageEngine store;
    std::atomic<bool> owned{true};
    std::atomic<bool> guardRanWhileOwned{false};
    store.setWriteGuard([&]() -> std::optional<std::string> {
        if (owned.load()) {
            guardRanWhileOwned = true;
            return std::nullopt;
        }
        return std::string("CLUSTERDOWN lease expired");
    });
    std::promise<void> lockHeld;
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
    // Thread A holds the engine's lock (snapshot's callback runs under it).
    std::thread holder([&] {
        (void)store.snapshot([&] {
            lockHeld.set_value();
            released.wait();
        });
    });
    lockHeld.get_future().wait();
    // Thread B starts a write while the store is still owned; it must wait
    // for the lock.
    std::promise<void> writerStarted;
    std::atomic<int> outcome{0}; // 1 written, 2 refused, 3 other
    std::thread writer([&] {
        writerStarted.set_value();
        try {
            store.set("late", "value");
            outcome = 1;
        } catch (const WriteRefusedError&) {
            outcome = 2;
        } catch (...) {
            outcome = 3;
        }
    });
    writerStarted.get_future().wait();
    std::this_thread::sleep_for(std::chrono::milliseconds(50)); // let B block on the lock
    CHECK(outcome.load() == 0);                                 // still waiting
    owned = false;                                              // the lease runs out meanwhile
    release.set_value();
    holder.join();
    writer.join();
    CHECK(outcome.load() == 2);
    CHECK(!guardRanWhileOwned.load());
    CHECK(!store.exists("late"));
    CHECK(store.snapshot().lastVersion == 0);
}

// Writers keep writing while ownership is lost: every write that changed
// the store was acknowledged, every refused write changed nothing, and
// nothing changes after the loss.
void ownershipLossDuringConcurrentWrites()
{
    for (int round = 0; round < 20; ++round) {
        StorageEngine store;
        std::atomic<bool> owned{true};
        store.setWriteGuard([&]() -> std::optional<std::string> {
            return owned.load() ? std::nullopt : std::optional<std::string>("CLUSTERDOWN lost");
        });
        std::atomic<std::size_t> journaled{0};
        store.setJournal([&](std::vector<miniredis::storage::Mutation>& group) { journaled += group.size(); });
        constexpr int kWriters = 4;
        std::atomic<bool> stop{false};
        std::atomic<std::size_t> acknowledged{0};
        std::atomic<std::size_t> refused{0};
        std::vector<std::thread> writers;
        for (int w = 0; w < kWriters; ++w) {
            writers.emplace_back([&, w] {
                for (std::uint64_t i = 0; !stop.load(); ++i) {
                    const std::string key = "w" + std::to_string(w) + ":" + std::to_string(i % 64);
                    try {
                        if (i % 3 == 0) {
                            (void)store.incrementBy("counter" + std::to_string(w), 1);
                        } else {
                            store.set(key, std::to_string(i));
                        }
                        ++acknowledged;
                    } catch (const WriteRefusedError&) {
                        ++refused;
                    }
                }
            });
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        owned = false;
        // Every write that reaches its commit point from now on is refused.
        const auto atLoss = store.snapshot();
        const std::size_t acknowledgedAtLoss = acknowledged.load();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        stop = true;
        for (std::thread& writer : writers) {
            writer.join();
        }
        const auto end = store.snapshot();
        CHECK(end.lastVersion == atLoss.lastVersion);
        CHECK(end.entries.size() == atLoss.entries.size());
        CHECK(refused.load() > 0);
        // A write acknowledged after the snapshot committed before it (at
        // most one per writer was between its commit and its return).
        CHECK(acknowledged.load() <= acknowledgedAtLoss + kWriters);
        CHECK(journaled.load() == acknowledged.load()); // one mutation per acknowledged write, none otherwise
        CHECK(end.lastVersion == acknowledged.load());  // every acknowledged write, and only those, got a version
        CHECK(store.verifyIntegrity());
    }
}

} // namespace

int main()
{
    std::vector<std::pair<const char*, std::function<void()>>> tests = {
        {"insert new key", insertNewKey},
        {"retrieve existing key", retrieveExistingKey},
        {"update existing key", updateExistingKey},
        {"retrieve missing key", retrieveMissingKey},
        {"delete existing key", deleteExistingKey},
        {"delete missing key", deleteMissingKey},
        {"check existing and missing keys", checkExistingAndMissingKeys},
        {"size after insertions and deletions", sizeAfterInsertionsAndDeletions},
        {"clear populated store", clearPopulatedStore},
        {"clear empty store", clearEmptyStore},
        {"store and retrieve empty value", emptyValue},
        {"preserve spaces and special characters", preserveSpacesAndSpecialCharacters},
        {"keys are case-sensitive", caseSensitiveKeys},
        {"reject empty key", rejectEmptyKey},
        {"empty database behaviour", emptyDatabaseBehaviour},
        {"keys with spaces and special characters", keysWithSpacesAndSpecialCharacters},
        {"keys with embedded NUL", keysWithEmbeddedNul},
        {"very long keys and values", veryLongKeysAndValues},
        {"repeated overwrites", repeatedOverwrites},
        {"independent instances", independentInstances},
        {"re-insert after delete and clear", reinsertAfterDeleteAndClear},
        {"rejected key leaves state unchanged", rejectedKeyLeavesStateUnchanged},
        {"returned value is an independent copy", returnedValueIsIndependentCopy},
        {"mixed operations match reference model", mixedOperationsMatchReferenceModel},
        {"entries of an empty store", entriesOfEmptyStore},
        {"entries list every pair", entriesListEveryPair},
        {"entries are independent copies", entriesAreIndependentCopies},
        {"entries follow delete and clear", entriesFollowDeleteAndClear},
        {"memory estimate tracks stored data", memoryEstimateTracksData},
        {"new entry gets the first version", newEntryGetsFirstVersion},
        {"every write gets a newer version", everyWriteGetsANewerVersion},
        {"reads do not change versions", readsDoNotChangeVersions},
        {"versions are never reused", versionsAreNeverReused},
        {"failed writes use no version", failedWritesUseNoVersion},
        {"independent stores have independent versions", independentStoresHaveIndependentVersions},
        {"increment an existing integer", incrementExistingInteger},
        {"decrement an existing integer", decrementExistingInteger},
        {"increment or decrement a missing key", incrementOrDecrementMissingKey},
        {"accepted integer formats", acceptedIntegerFormats},
        {"non-integers are rejected unchanged", rejectsNonIntegers},
        {"overflow and underflow are detected", detectsOverflowAndUnderflow},
        {"increment rejects an empty key", incrementRejectsEmptyKey},
        {"repeated increments match a model", repeatedIncrementsMatchModel},
        {"setMany inserts and updates", setManyInsertsAndUpdates},
        {"setMany: last duplicate wins", setManyLastDuplicateWins},
        {"setMany rejects the whole batch", setManyRejectsWholeBatch},
        {"setMany with no pairs and many pairs", setManyEmptyAndLarge},
        {"expire existing and missing keys", expireExistingAndMissingKeys},
        {"ttl reports status and remaining time", ttlReportsStatusAndRemainingTime},
        {"key expires exactly at its deadline", keyExpiresExactlyAtItsDeadline},
        {"expired keys behave as missing everywhere", expiredKeysBehaveAsMissingEverywhere},
        {"persist removes expiry", persistRemovesExpiry},
        {"set with ttl, plain writes clear it", setWithTtlAndPlainWritesClearingIt},
        {"invalid ttls are rejected without changes", invalidTtlsAreRejectedWithoutChanges},
        {"increment keeps expiry, expired key restarts", incrementKeepsExpiryAndRestartsExpiredKeys},
        {"lazy expiry removes on access", lazyExpiryRemovesOnAccess},
        {"active expiry is bounded and ordered", activeExpiryIsBoundedAndOrdered},
        {"writes reclaim a batch of expired keys", writesReclaimABatchOfExpiredKeys},
        {"expiry and clear", expiryAndClear},
        {"expiry version policy", expiryVersionPolicy},
        {"copies and moves keep expiry", copiesAndMovesKeepExpiry},
        {"empty time source is rejected", emptyTimeSourceIsRejected},
        {"memory of an empty store", memoryOfEmptyStore},
        {"memory follows writes and deletes", memoryFollowsWritesAndDeletes},
        {"memory follows metadata and failed writes", memoryFollowsMetadataAndCounters},
        {"memory after clear", memoryAfterClearAndFlush},
        {"memory after expiry", memoryAfterExpiry},
        {"unlimited by default, limit validation", unlimitedByDefaultAndLimitValidation},
        {"evicts least recently used first", evictsLeastRecentlyUsedFirst},
        {"get makes a key recent", getMakesAKeyRecent},
        {"writes make a key recent without duplicates", writesMakeAKeyRecentWithoutDuplicates},
        {"deleted and expired keys leave the recency list", deletedAndExpiredKeysLeaveTheRecencyList},
        {"oversized entry is rejected unchanged", oversizedEntryIsRejectedUnchanged},
        {"updated key is never evicted for itself", updatedKeyIsNeverEvictedForItself},
        {"MSET is all or nothing under the limit", msetIsAllOrNothingUnderTheLimit},
        {"increment and expire under the limit", incrementAndExpireUnderTheLimit},
        {"lowering the limit evicts at once", loweringTheLimitEvictsAtOnce},
        {"copies keep recency and limit", copiesKeepRecencyAndLimit},
        {"random operations keep invariants", randomOperationsKeepInvariants},
        {"successful writes never exceed the limit", successfulWritesNeverExceedTheLimit},
        {"parses memory limit settings", parsesMemoryLimitSettings},
        {"glob patterns", globPatterns},
        {"scan pages", scanPages},
    };

    tests.push_back({"write guard refuses every write without changes", writeGuardRefusesEveryWriteWithoutChanges});
    tests.push_back({"write waiting for the lock is refused after ownership loss",
                     writeWaitingForTheLockIsRefusedAfterOwnershipLoss});
    tests.push_back({"ownership loss during concurrent writes", ownershipLossDuringConcurrentWrites});
    std::size_t failedTests = 0;
    for (const auto& [name, test] : tests) {
        const int failuresBefore = g_failedChecks;
        try {
            test();
        } catch (const std::exception& e) {
            reportFailure(e.what(), "unexpected exception", 0);
        } catch (...) {
            reportFailure("unknown exception", "unexpected exception", 0);
        }
        const bool passed = g_failedChecks == failuresBefore;
        if (!passed) {
            ++failedTests;
        }
        std::cout << (passed ? "[PASS] " : "[FAIL] ") << name << '\n';
    }

    std::cout << '\n'
              << (tests.size() - failedTests) << '/' << tests.size() << " tests passed\n";
    return failedTests == 0 ? 0 : 1;
}
