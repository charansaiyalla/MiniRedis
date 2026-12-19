// Standalone unit tests for StorageEngine.
//
// GoogleTest is not configured yet, so this uses a minimal self-contained
// harness. CHECK is used instead of assert() because assert() is compiled out
// when NDEBUG is defined (Release builds), which would make tests silently pass.
// The process exits non-zero if any check fails, which CTest reports as failure.

#include "storage/StorageEngine.hpp"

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
