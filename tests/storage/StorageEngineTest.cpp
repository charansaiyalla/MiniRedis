// Standalone unit tests for StorageEngine.
//
// GoogleTest is not configured yet, so this uses a minimal self-contained
// harness. CHECK is used instead of assert() because assert() is compiled out
// when NDEBUG is defined (Release builds), which would make tests silently pass.
// The process exits non-zero if any check fails, which CTest reports as failure.

#include "storage/StorageEngine.hpp"

#include <algorithm>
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

} // namespace

int main()
{
    const std::vector<std::pair<const char*, std::function<void()>>> tests = {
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
    };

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
