// Standalone unit tests for CommandProcessor.
//
// Uses the same minimal harness as the storage and parser tests: CHECK
// instead of assert() (which NDEBUG would compile out), one function per test,
// and a non-zero exit code on failure so CTest reports it.

#include "processor/CommandProcessor.hpp"

#include "parser/Parser.hpp"
#include "storage/StorageEngine.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <functional>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

using miniredis::parser::Command;
using miniredis::parser::CommandType;
using miniredis::processor::CommandProcessor;
using miniredis::processor::CommandResult;
using miniredis::processor::CommandStatus;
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

// --- Helpers ---------------------------------------------------------------

bool isSuccess(const CommandResult& result, const std::string& message)
{
    return result.status == CommandStatus::SUCCESS && result.message == message;
}

bool contains(const std::string& text, const std::string& fragment)
{
    return text.find(fragment) != std::string::npos;
}

// True if result is an ERROR whose message mentions every given fragment.
bool isError(const CommandResult& result, const std::vector<std::string>& fragments)
{
    if (result.status != CommandStatus::ERROR || result.message.empty()) {
        return false;
    }
    for (const std::string& fragment : fragments) {
        if (!contains(result.message, fragment)) {
            return false;
        }
    }
    return true;
}

// --- Tests -----------------------------------------------------------------

void setInsertsNewKey()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    CHECK(isSuccess(processor.execute({CommandType::SET, {"name", "MiniRedis"}}), "OK"));
    CHECK(storage.get("name") == "MiniRedis");
    CHECK(storage.size() == 1);
}

void setUpdatesExistingKey()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    CHECK(isSuccess(processor.execute({CommandType::SET, {"name", "old"}}), "OK"));
    CHECK(isSuccess(processor.execute({CommandType::SET, {"name", "new"}}), "OK"));
    CHECK(storage.get("name") == "new");
    CHECK(storage.size() == 1);
}

void getRetrievesExistingValue()
{
    StorageEngine storage;
    storage.set("greeting", "hello  world");
    CommandProcessor processor(storage);
    CHECK(isSuccess(processor.execute({CommandType::GET, {"greeting"}}), "hello  world"));
}

void getReturnsNilForMissingKey()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    CHECK(isSuccess(processor.execute({CommandType::GET, {"missing"}}), "(nil)"));
}

void getHandlesEmptyStoredValue()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    CHECK(isSuccess(processor.execute({CommandType::SET, {"empty", ""}}), "OK"));
    const CommandResult result = processor.execute({CommandType::GET, {"empty"}});
    CHECK(isSuccess(result, ""));
    CHECK(result.message != "(nil)");
}

void deleteRemovesExistingKey()
{
    StorageEngine storage;
    storage.set("name", "value");
    CommandProcessor processor(storage);
    CHECK(isSuccess(processor.execute({CommandType::DELETE, {"name"}}), "1"));
    CHECK(!storage.exists("name"));
}

void deleteHandlesMissingKey()
{
    StorageEngine storage;
    storage.set("other", "value");
    CommandProcessor processor(storage);
    CHECK(isSuccess(processor.execute({CommandType::DELETE, {"missing"}}), "0"));
    CHECK(storage.size() == 1);
}

void existsTrueForExistingKey()
{
    StorageEngine storage;
    storage.set("name", "value");
    CommandProcessor processor(storage);
    CHECK(isSuccess(processor.execute({CommandType::EXISTS, {"name"}}), "1"));
}

void existsFalseForMissingKey()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    CHECK(isSuccess(processor.execute({CommandType::EXISTS, {"missing"}}), "0"));
    // Lookups are case-sensitive, as in StorageEngine.
    storage.set("name", "value");
    CHECK(isSuccess(processor.execute({CommandType::EXISTS, {"NAME"}}), "0"));
}

void sizeReturnsCorrectCount()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    CHECK(isSuccess(processor.execute({CommandType::SIZE, {}}), "0"));
    for (int i = 0; i < 12; ++i) {
        storage.set("key" + std::to_string(i), "v");
    }
    CHECK(isSuccess(processor.execute({CommandType::SIZE, {}}), "12"));
}

void clearRemovesAllEntries()
{
    StorageEngine storage;
    storage.set("a", "1");
    storage.set("b", "2");
    CommandProcessor processor(storage);
    CHECK(isSuccess(processor.execute({CommandType::CLEAR, {}}), "OK"));
    CHECK(storage.size() == 0);
    // Clearing an already empty store is still fine.
    CHECK(isSuccess(processor.execute({CommandType::CLEAR, {}}), "OK"));
}

void helpReturnsUsefulMessage()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    const CommandResult result = processor.execute({CommandType::HELP, {}});
    CHECK(result.status == CommandStatus::SUCCESS);
    for (const char* syntax : {"SET key value", "GET key", "DELETE key", "EXISTS key", "SIZE",
                               "CLEAR", "HELP", "EXIT"}) {
        CHECK(contains(result.message, syntax));
    }
    // HELP must not touch storage.
    CHECK(storage.size() == 0);
}

void exitReturnsExitStatus()
{
    StorageEngine storage;
    storage.set("keep", "me");
    CommandProcessor processor(storage);
    const CommandResult result = processor.execute({CommandType::EXIT, {}});
    CHECK(result.status == CommandStatus::EXIT);
    CHECK(!result.message.empty());
    // EXIT does not clear data; the caller decides what happens next.
    CHECK(storage.exists("keep"));
}

void invalidSetArgumentCounts()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    CHECK(isError(processor.execute({CommandType::SET, {}}), {"SET", "expected 2", "got 0"}));
    CHECK(isError(processor.execute({CommandType::SET, {"key"}}), {"SET", "expected 2", "got 1"}));
    CHECK(isError(processor.execute({CommandType::SET, {"k", "v", "x"}}), {"SET", "got 3"}));
    CHECK(storage.size() == 0);
}

void invalidGetArgumentCounts()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    CHECK(isError(processor.execute({CommandType::GET, {}}), {"GET", "expected 1", "got 0"}));
    CHECK(isError(processor.execute({CommandType::GET, {"a", "b"}}), {"GET", "got 2"}));
}

void invalidDeleteArgumentCounts()
{
    StorageEngine storage;
    storage.set("a", "1");
    CommandProcessor processor(storage);
    CHECK(isError(processor.execute({CommandType::DELETE, {}}), {"DELETE", "got 0"}));
    CHECK(isError(processor.execute({CommandType::DELETE, {"a", "b"}}), {"DELETE", "got 2"}));
    CHECK(storage.exists("a"));
}

void invalidExistsArgumentCounts()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    CHECK(isError(processor.execute({CommandType::EXISTS, {}}), {"EXISTS", "got 0"}));
    CHECK(isError(processor.execute({CommandType::EXISTS, {"a", "b"}}), {"EXISTS", "got 2"}));
}

void invalidZeroArgumentCommandCounts()
{
    StorageEngine storage;
    storage.set("a", "1");
    CommandProcessor processor(storage);
    CHECK(isError(processor.execute({CommandType::SIZE, {"x"}}), {"SIZE", "expected 0", "got 1"}));
    CHECK(isError(processor.execute({CommandType::CLEAR, {"x"}}), {"CLEAR", "got 1"}));
    CHECK(isError(processor.execute({CommandType::HELP, {"x", "y"}}), {"HELP", "got 2"}));
    // A malformed EXIT must not be treated as a request to quit.
    CHECK(isError(processor.execute({CommandType::EXIT, {"now"}}), {"EXIT", "got 1"}));
    // The malformed CLEAR must not have cleared anything.
    CHECK(storage.exists("a"));
}

void emptyKeysRejectedSafely()
{
    StorageEngine storage;
    storage.set("a", "1");
    CommandProcessor processor(storage);
    CHECK(isError(processor.execute({CommandType::SET, {"", "value"}}), {"SET", "key"}));
    CHECK(isError(processor.execute({CommandType::GET, {""}}), {"GET", "key"}));
    CHECK(isError(processor.execute({CommandType::DELETE, {""}}), {"DELETE", "key"}));
    CHECK(isError(processor.execute({CommandType::EXISTS, {""}}), {"EXISTS", "key"}));
    CHECK(storage.size() == 1);
}

void commandsWorkInSequence()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    CHECK(isSuccess(processor.execute({CommandType::SET, {"a", "1"}}), "OK"));
    CHECK(isSuccess(processor.execute({CommandType::SET, {"b", "2"}}), "OK"));
    CHECK(isSuccess(processor.execute({CommandType::SIZE, {}}), "2"));
    CHECK(isSuccess(processor.execute({CommandType::GET, {"a"}}), "1"));
    CHECK(isSuccess(processor.execute({CommandType::SET, {"a", "10"}}), "OK"));
    CHECK(isSuccess(processor.execute({CommandType::GET, {"a"}}), "10"));
    CHECK(isSuccess(processor.execute({CommandType::DELETE, {"b"}}), "1"));
    CHECK(isSuccess(processor.execute({CommandType::DELETE, {"b"}}), "0"));
    CHECK(isSuccess(processor.execute({CommandType::EXISTS, {"b"}}), "0"));
    // An error in the middle leaves state intact and later commands still work.
    CHECK(isError(processor.execute({CommandType::GET, {}}), {"GET"}));
    CHECK(isSuccess(processor.execute({CommandType::SIZE, {}}), "1"));
    CHECK(isSuccess(processor.execute({CommandType::CLEAR, {}}), "OK"));
    CHECK(isSuccess(processor.execute({CommandType::SIZE, {}}), "0"));
    CHECK(isSuccess(processor.execute({CommandType::GET, {"a"}}), "(nil)"));
}

void storageIsSharedThroughInjectedEngine()
{
    StorageEngine storage;
    CommandProcessor first(storage);
    CommandProcessor second(storage);

    // Writes through one processor are visible through the other and directly.
    CHECK(isSuccess(first.execute({CommandType::SET, {"shared", "yes"}}), "OK"));
    CHECK(isSuccess(second.execute({CommandType::GET, {"shared"}}), "yes"));
    CHECK(storage.get("shared") == "yes");

    // Direct changes to the engine are visible through the processor, which
    // proves it references the engine rather than holding a copy.
    storage.set("direct", "value");
    CHECK(isSuccess(first.execute({CommandType::GET, {"direct"}}), "value"));
    CHECK(isSuccess(second.execute({CommandType::SIZE, {}}), "2"));

    CHECK(isSuccess(second.execute({CommandType::CLEAR, {}}), "OK"));
    CHECK(storage.size() == 0);
    CHECK(isSuccess(first.execute({CommandType::EXISTS, {"shared"}}), "0"));
}

// --- Phase 13: behaviour tests ----------------------------------------------

void invalidEnumValueIsRejected()
{
    StorageEngine storage;
    storage.set("a", "1");
    CommandProcessor processor(storage);

    // An enum class has a fixed underlying type (int), so 99 and -1 are valid
    // values of CommandType that name no enumerator. This simulates a
    // corrupted or future Command reaching the processor.
    const CommandResult none = processor.execute({static_cast<CommandType>(99), {}});
    CHECK(none.status == CommandStatus::ERROR);
    CHECK(none.message == "Unknown command type.");
    CHECK(processor.execute({static_cast<CommandType>(99), {"a"}}).status == CommandStatus::ERROR);
    CHECK(processor.execute({static_cast<CommandType>(-1), {"a", "b"}}).status ==
          CommandStatus::ERROR);

    CHECK(storage.size() == 1);
    CHECK(storage.get("a") == "1");
}

void exactResultMessages()
{
    StorageEngine storage;
    CommandProcessor processor(storage);

    CHECK(processor.execute({CommandType::EXIT, {}}).message == "Exiting MiniRedis.");
    CHECK(processor.execute({CommandType::GET, {}}).message ==
          "Wrong number of arguments for GET: expected 1, got 0.");
    CHECK(processor.execute({CommandType::SET, {"k"}}).message ==
          "Wrong number of arguments for SET: expected 2, got 1.");
    CHECK(processor.execute({CommandType::DELETE, {""}}).message ==
          "DELETE requires a non-empty key.");

    const std::string help = processor.execute({CommandType::HELP, {}}).message;
    CHECK(help.starts_with("Available commands"));
    // One header line plus one line per command; no trailing newline (the
    // CLI adds the final newline when it prints the message).
    CHECK(std::count(help.begin(), help.end(), '\n') == 8);
    CHECK(!help.ends_with("\n"));
}

void argumentCountCheckedBeforeEmptyKey()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    // A command with both problems reports the argument count, which is the
    // more fundamental structural error.
    CHECK(processor.execute({CommandType::SET, {""}}).message ==
          "Wrong number of arguments for SET: expected 2, got 1.");
    CHECK(processor.execute({CommandType::GET, {"", ""}}).message ==
          "Wrong number of arguments for GET: expected 1, got 2.");
    CHECK(storage.size() == 0);
}

void briefCommandSequence()
{
    StorageEngine storage;
    CommandProcessor processor(storage);

    CHECK(isSuccess(processor.execute({CommandType::SET, {"name", "MiniRedis"}}), "OK"));
    CHECK(storage.get("name") == "MiniRedis");
    CHECK(isSuccess(processor.execute({CommandType::GET, {"name"}}), "MiniRedis"));
    CHECK(isSuccess(processor.execute({CommandType::EXISTS, {"name"}}), "1"));
    CHECK(isSuccess(processor.execute({CommandType::DELETE, {"name"}}), "1"));
    CHECK(!storage.exists("name"));
    CHECK(isSuccess(processor.execute({CommandType::GET, {"name"}}), "(nil)"));
    CHECK(isSuccess(processor.execute({CommandType::SIZE, {}}), "0"));
    CHECK(isSuccess(processor.execute({CommandType::CLEAR, {}}), "OK"));
    CHECK(storage.size() == 0);
}

void setEmptyValueCountsAsEntry()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    CHECK(isSuccess(processor.execute({CommandType::SET, {"k", ""}}), "OK"));
    CHECK(isSuccess(processor.execute({CommandType::SIZE, {}}), "1"));
    CHECK(isSuccess(processor.execute({CommandType::EXISTS, {"k"}}), "1"));
    CHECK(isSuccess(processor.execute({CommandType::DELETE, {"k"}}), "1"));
    CHECK(isSuccess(processor.execute({CommandType::SIZE, {}}), "0"));
}

void valuesPassThroughUnchanged()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    const std::vector<std::string> values = {
        std::string("a\0b", 3), "trailing\r", "  padded  ", "\t\ttabs", std::string(1024 * 1024, 'x'),
    };
    const std::string nulKey("k\0ey", 4);
    for (const std::string& value : values) {
        CHECK(isSuccess(processor.execute({CommandType::SET, {nulKey, value}}), "OK"));
        const CommandResult result = processor.execute({CommandType::GET, {nulKey}});
        CHECK(result.status == CommandStatus::SUCCESS);
        CHECK(result.message.size() == value.size() && result.message == value);
    }
    CHECK(storage.size() == 1);
}

} // namespace

int main()
{
    const std::vector<std::pair<const char*, std::function<void()>>> tests = {
        {"SET inserts a new key", setInsertsNewKey},
        {"SET updates an existing key", setUpdatesExistingKey},
        {"GET retrieves an existing value", getRetrievesExistingValue},
        {"GET returns (nil) for a missing key", getReturnsNilForMissingKey},
        {"GET handles an empty stored value", getHandlesEmptyStoredValue},
        {"DELETE removes an existing key", deleteRemovesExistingKey},
        {"DELETE handles a missing key", deleteHandlesMissingKey},
        {"EXISTS true for an existing key", existsTrueForExistingKey},
        {"EXISTS false for a missing key", existsFalseForMissingKey},
        {"SIZE returns the correct count", sizeReturnsCorrectCount},
        {"CLEAR removes all entries", clearRemovesAllEntries},
        {"HELP returns a useful message", helpReturnsUsefulMessage},
        {"EXIT returns EXIT status", exitReturnsExitStatus},
        {"invalid SET argument counts", invalidSetArgumentCounts},
        {"invalid GET argument counts", invalidGetArgumentCounts},
        {"invalid DELETE argument counts", invalidDeleteArgumentCounts},
        {"invalid EXISTS argument counts", invalidExistsArgumentCounts},
        {"invalid zero-argument command counts", invalidZeroArgumentCommandCounts},
        {"empty keys are rejected safely", emptyKeysRejectedSafely},
        {"commands work correctly in sequence", commandsWorkInSequence},
        {"storage is shared through the injected engine", storageIsSharedThroughInjectedEngine},
        {"invalid enum value is rejected", invalidEnumValueIsRejected},
        {"exact result messages", exactResultMessages},
        {"argument count checked before empty key", argumentCountCheckedBeforeEmptyKey},
        {"brief command sequence", briefCommandSequence},
        {"SET with empty value counts as an entry", setEmptyValueCountsAsEntry},
        {"values pass through unchanged", valuesPassThroughUnchanged},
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
