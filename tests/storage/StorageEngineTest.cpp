// Standalone unit tests for StorageEngine.
//
// GoogleTest is not configured yet, so this uses a minimal self-contained
// harness. CHECK is used instead of assert() because assert() is compiled out
// when NDEBUG is defined (Release builds), which would make tests silently pass.
// The process exits non-zero if any check fails, which CTest reports as failure.

#include "storage/StorageEngine.hpp"

#include <cstddef>
#include <exception>
#include <functional>
#include <iostream>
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
