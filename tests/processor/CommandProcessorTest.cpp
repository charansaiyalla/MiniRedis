// Standalone unit tests for CommandProcessor.
//
// Uses the same minimal harness as the storage and parser tests: CHECK
// instead of assert() (which NDEBUG would compile out), one function per test,
// and a non-zero exit code on failure so CTest reports it.

#include "processor/CommandProcessor.hpp"

#include "parser/CommandTable.hpp"
#include "parser/Parser.hpp"
#include "storage/StorageEngine.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <variant>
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
          "Wrong number of arguments for SET: expected 2 (or 4 with EX), got 1.");
    CHECK(processor.execute({CommandType::DELETE, {""}}).message ==
          "DELETE requires a non-empty key.");

    const std::string help = processor.execute({CommandType::HELP, {}}).message;
    CHECK(help.starts_with("Available commands"));
    // One header line plus one line per command; no trailing newline (the
    // CLI adds the final newline when it prints the message).
    CHECK(std::count(help.begin(), help.end(), '\n') ==
          static_cast<std::ptrdiff_t>(miniredis::parser::commandTable().size()));
    CHECK(!help.ends_with("\n"));
}

void argumentCountCheckedBeforeEmptyKey()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    // A command with both problems reports the argument count, which is the
    // more fundamental structural error.
    CHECK(processor.execute({CommandType::SET, {""}}).message ==
          "Wrong number of arguments for SET: expected 2 (or 4 with EX), got 1.");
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

// --- Step 2 commands ---------------------------------------------------------------

CommandResult run(CommandProcessor& processor, CommandType type, std::vector<std::string> args = {})
{
    return processor.execute(Command{type, std::move(args)});
}

void pingRepliesPong()
{
    StorageEngine storage;
    storage.set("a", "1");
    CommandProcessor processor(storage);
    CHECK(isSuccess(run(processor, CommandType::PING), "PONG"));
    CHECK(storage.size() == 1);
    CHECK(storage.version("a") == std::uint64_t{1}); // nothing written
    CHECK(isError(run(processor, CommandType::PING, {"x"}), {"Wrong number of arguments for PING: expected 0, got 1."}));
}

void incrAndDecrUpdateStorage()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    storage.set("page:views", "100");
    CHECK(isSuccess(run(processor, CommandType::INCR, {"page:views"}), "101"));
    CHECK(storage.get("page:views") == "101");
    storage.set("counter", "10");
    CHECK(isSuccess(run(processor, CommandType::DECR, {"counter"}), "9"));
    CHECK(storage.get("counter") == "9");
}

void incrAndDecrMissingKeys()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    CHECK(isSuccess(run(processor, CommandType::INCR, {"new"}), "1"));
    CHECK(isSuccess(run(processor, CommandType::DECR, {"other"}), "-1"));
    CHECK(storage.get("new") == "1");
    CHECK(storage.get("other") == "-1");
}

void incrAndDecrRejectInvalidValues()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    for (const std::string bad : {"abc", "", "1.5", "+1", " 1"}) {
        storage.set("k", bad);
        const auto version = storage.version("k");
        const CommandResult result = run(processor, CommandType::INCR, {"k"});
        CHECK(result.status == CommandStatus::ERROR);
        CHECK(result.message == "Value is not an integer or is out of range.");
        CHECK(storage.get("k") == bad);
        CHECK(storage.version("k") == version); // no mutation at all
        CHECK(run(processor, CommandType::DECR, {"k"}).message == "Value is not an integer or is out of range.");
    }
}

void incrAndDecrNumericBoundaries()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    storage.set("max", "9223372036854775807");
    const CommandResult overflow = run(processor, CommandType::INCR, {"max"});
    CHECK(overflow.status == CommandStatus::ERROR && overflow.message == "Increment or decrement would overflow.");
    CHECK(storage.get("max") == "9223372036854775807");
    CHECK(isSuccess(run(processor, CommandType::DECR, {"max"}), "9223372036854775806"));

    storage.set("min", "-9223372036854775808");
    CHECK(run(processor, CommandType::DECR, {"min"}).message == "Increment or decrement would overflow.");
    CHECK(storage.get("min") == "-9223372036854775808");
    CHECK(isSuccess(run(processor, CommandType::INCR, {"min"}), "-9223372036854775807"));
}

void incrAndDecrArgumentChecks()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    CHECK(run(processor, CommandType::INCR).message == "Wrong number of arguments for INCR: expected 1, got 0.");
    CHECK(run(processor, CommandType::DECR, {"a", "b"}).message == "Wrong number of arguments for DECR: expected 1, got 2.");
    CHECK(run(processor, CommandType::INCR, {""}).message == "INCR requires a non-empty key.");
    CHECK(storage.size() == 0);
}

void mgetReturnsNumberedLinesInOrder()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    storage.set("user:101", "Arjun");
    storage.set("user:102", "Rahul");
    CHECK(isSuccess(run(processor, CommandType::MGET, {"user:101", "user:102", "user:103"}),
                    "1) Arjun\n2) Rahul\n3) (nil)"));
    CHECK(isSuccess(run(processor, CommandType::MGET, {"user:102", "user:101", "user:102"}),
                    "1) Rahul\n2) Arjun\n3) Rahul"));
    CHECK(isSuccess(run(processor, CommandType::MGET, {"user:101"}), "1) Arjun"));
    CHECK(storage.size() == 2);
}

void mgetDistinguishesEmptyFromMissing()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    storage.set("empty", "");
    storage.set("spaced", " two  words ");
    CHECK(isSuccess(run(processor, CommandType::MGET, {"empty", "missing", "spaced"}),
                    "1) \n2) (nil)\n3)  two  words "));
}

void mgetArgumentChecks()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    CHECK(run(processor, CommandType::MGET).message ==
          "Wrong number of arguments for MGET: expected at least 1, got 0.");
    CHECK(run(processor, CommandType::MGET, {"a", ""}).message == "MGET requires a non-empty key.");
}

void mgetManyKeys()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    std::vector<std::string> keys;
    std::string expected;
    for (int i = 0; i < 5'000; ++i) {
        const std::string key = "k" + std::to_string(i);
        if (i % 2 == 0) {
            storage.set(key, "v" + std::to_string(i));
        }
        keys.push_back(key);
        expected += (i > 0 ? "\n" : "") + std::to_string(i + 1) + ") " +
                    (i % 2 == 0 ? "v" + std::to_string(i) : std::string("(nil)"));
    }
    CHECK(isSuccess(run(processor, CommandType::MGET, keys), expected));
}

void msetStoresPairs()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    storage.set("user:101", "old");
    CHECK(isSuccess(run(processor, CommandType::MSET, {"user:101", "Arjun", "user:102", "Rahul"}), "OK"));
    CHECK(storage.get("user:101") == "Arjun");
    CHECK(storage.get("user:102") == "Rahul");
    CHECK(storage.size() == 2);
    CHECK(storage.version("user:101") == std::uint64_t{2});
    CHECK(storage.version("user:102") == std::uint64_t{3});
    // Duplicate keys: the last pair wins.
    CHECK(isSuccess(run(processor, CommandType::MSET, {"d", "1", "d", "2"}), "OK"));
    CHECK(storage.get("d") == "2");
}

void msetRejectsInvalidInputWithoutWriting()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    storage.set("keep", "original");
    CHECK(run(processor, CommandType::MSET, {"keep", "x", "odd"}).message ==
          "Wrong number of arguments for MSET: expected an even number, at least 2, got 3.");
    CHECK(run(processor, CommandType::MSET).message ==
          "Wrong number of arguments for MSET: expected an even number, at least 2, got 0.");
    CHECK(run(processor, CommandType::MSET, {"keep", "x", "", "y"}).message == "MSET requires a non-empty key.");
    CHECK(storage.get("keep") == "original");
    CHECK(storage.size() == 1);
    CHECK(storage.version("keep") == std::uint64_t{1});
}

void msetAllowsEmptyValueThroughTheApi()
{
    // The parser cannot produce an empty MSET value, but the processor and
    // engine treat a value as an arbitrary string, as for SET.
    StorageEngine storage;
    CommandProcessor processor(storage);
    CHECK(isSuccess(run(processor, CommandType::MSET, {"e", ""}), "OK"));
    CHECK(storage.get("e") == "");
}

void dbsizeMatchesSize()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    CHECK(isSuccess(run(processor, CommandType::DBSIZE), "0"));
    storage.set("a", "1");
    storage.set("b", "");
    CHECK(isSuccess(run(processor, CommandType::DBSIZE), "2"));
    CHECK(run(processor, CommandType::DBSIZE).message == run(processor, CommandType::SIZE).message);
    CHECK(isError(run(processor, CommandType::DBSIZE, {"x"}), {"DBSIZE", "expected 0, got 1"}));
}

void flushdbClearsEverything()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    storage.set("a", "1");
    storage.set("b", "2");
    CHECK(isSuccess(run(processor, CommandType::FLUSHDB), "OK"));
    CHECK(storage.size() == 0);
    CHECK(isSuccess(run(processor, CommandType::FLUSHDB), "OK")); // already empty
    // CLEAR still works the same way.
    storage.set("c", "3");
    CHECK(isSuccess(run(processor, CommandType::CLEAR), "OK"));
    CHECK(storage.size() == 0);
    CHECK(isError(run(processor, CommandType::FLUSHDB, {"x"}), {"FLUSHDB", "expected 0, got 1"}));
}

void infoReportsRealFigures()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    storage.set("ab", "xyz");
    const auto memory = storage.memoryEstimate();
    const std::string expected = std::string("name:MiniRedis\nversion:") + MINIREDIS_TEST_VERSION +
                                 "\nkeys:1\nexpiring_keys:0\nexpired_keys:0\nevicted_keys:0\ndata_bytes:5"
                                 "\nestimated_memory_bytes:" +
                                 std::to_string(memory.estimatedBytes) +
                                 "\nmax_memory_bytes:0\neviction_policy:lru\ncommands:" +
                                 std::to_string(miniredis::parser::commandTable().size());
    CHECK(isSuccess(run(processor, CommandType::INFO), expected));
    CHECK(storage.size() == 1);
    CHECK(storage.version("ab") == std::uint64_t{1});
    CHECK(isError(run(processor, CommandType::INFO, {"all"}), {"INFO", "expected 0, got 1"}));
}

void commandsListsEveryUsage()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    const CommandResult result = run(processor, CommandType::COMMANDS);
    CHECK(result.status == CommandStatus::SUCCESS);
    std::string expected;
    for (const auto& info : miniredis::parser::commandTable()) {
        expected += (expected.empty() ? "" : "\n") + std::string(info.usage);
    }
    CHECK(result.message == expected);
    CHECK(result.message.starts_with("SET key value [EX seconds]\nGET key\n"));
    CHECK(result.message.ends_with("\nQUIT\nEXIT"));
}

void helpListsEveryCommand()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    const std::string help = run(processor, CommandType::HELP).message;
    for (const auto& info : miniredis::parser::commandTable()) {
        CHECK(contains(help, "\n  " + std::string(info.usage) + "  "));
        CHECK(contains(help, std::string(info.summary)));
    }
}

void quitEndsTheSessionWithoutTouchingData()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    storage.set("a", "1");
    const CommandResult quit = run(processor, CommandType::QUIT);
    CHECK(quit.status == CommandStatus::EXIT);
    CHECK(quit.message == "Session closed.");
    CHECK(storage.get("a") == "1");
    // EXIT is unchanged.
    const CommandResult exitResult = run(processor, CommandType::EXIT);
    CHECK(exitResult.status == CommandStatus::EXIT && exitResult.message == "Exiting MiniRedis.");
    CHECK(isError(run(processor, CommandType::QUIT, {"now"}), {"QUIT", "expected 0, got 1"}));
}

void step2CommandsThroughParser()
{
    // The real flow: Parser -> CommandProcessor -> StorageEngine.
    StorageEngine storage;
    CommandProcessor processor(storage);
    const miniredis::parser::Parser parser;
    const auto exec = [&](const std::string& line) {
        return processor.execute(std::get<Command>(parser.parse(line)));
    };
    CHECK(isSuccess(exec("mset a 1 b 2"), "OK"));
    CHECK(isSuccess(exec("incr a"), "2"));
    CHECK(isSuccess(exec("DECR b"), "1"));
    CHECK(isSuccess(exec("MGET a b c"), "1) 2\n2) 1\n3) (nil)"));
    CHECK(isSuccess(exec("dbsize"), "2"));
    CHECK(isSuccess(exec("FLUSHDB"), "OK"));
    CHECK(isSuccess(exec("SIZE"), "0"));
}


// --- TTL commands (Step 3) -------------------------------------------------

using std::chrono::milliseconds;
using std::chrono::seconds;

void expireTtlPersistReplies()
{
    StorageEngine::TimePoint now{};
    StorageEngine storage([&now] { return now; });
    CommandProcessor processor(storage);
    CHECK(isSuccess(run(processor, CommandType::TTL, {"k"}), "-2"));
    CHECK(isSuccess(run(processor, CommandType::EXPIRE, {"k", "60"}), "0"));
    CHECK(!storage.exists("k")); // EXPIRE never creates a key
    CHECK(isSuccess(run(processor, CommandType::SET, {"k", "v"}), "OK"));
    CHECK(isSuccess(run(processor, CommandType::TTL, {"k"}), "-1"));
    CHECK(isSuccess(run(processor, CommandType::PERSIST, {"k"}), "0"));
    CHECK(isSuccess(run(processor, CommandType::EXPIRE, {"k", "60"}), "1"));
    CHECK(isSuccess(run(processor, CommandType::TTL, {"k"}), "60"));
    CHECK(isSuccess(run(processor, CommandType::PERSIST, {"k"}), "1"));
    CHECK(isSuccess(run(processor, CommandType::TTL, {"k"}), "-1"));
    CHECK(isSuccess(run(processor, CommandType::PERSIST, {"missing"}), "0"));
    CHECK(isSuccess(run(processor, CommandType::EXPIRE, {"k", "2"}), "1"));
    now += seconds{2};
    CHECK(isSuccess(run(processor, CommandType::TTL, {"k"}), "-2"));
    CHECK(isSuccess(run(processor, CommandType::GET, {"k"}), "(nil)"));
}

void ttlRoundsUp()
{
    StorageEngine::TimePoint now{};
    StorageEngine storage([&now] { return now; });
    CommandProcessor processor(storage);
    CHECK(isSuccess(run(processor, CommandType::SET, {"k", "v", "EX", "10"}), "OK"));
    CHECK(isSuccess(run(processor, CommandType::TTL, {"k"}), "10"));
    now += milliseconds{1};
    CHECK(isSuccess(run(processor, CommandType::TTL, {"k"}), "10")); // 9.999 s
    now += milliseconds{999};
    CHECK(isSuccess(run(processor, CommandType::TTL, {"k"}), "9")); // exactly 9 s
    now += milliseconds{8'999};
    CHECK(isSuccess(run(processor, CommandType::TTL, {"k"}), "1")); // 1 ms left: never 0
    now += milliseconds{1};
    CHECK(isSuccess(run(processor, CommandType::TTL, {"k"}), "-2"));
}

void setWithExCommand()
{
    StorageEngine::TimePoint now{};
    StorageEngine storage([&now] { return now; });
    CommandProcessor processor(storage);
    CHECK(isSuccess(run(processor, CommandType::SET, {"session", "abc 123", "EX", "300"}), "OK"));
    CHECK(isSuccess(run(processor, CommandType::GET, {"session"}), "abc 123"));
    CHECK(isSuccess(run(processor, CommandType::TTL, {"session"}), "300"));
    // A plain SET drops the TTL.
    CHECK(isSuccess(run(processor, CommandType::SET, {"session", "new"}), "OK"));
    CHECK(isSuccess(run(processor, CommandType::TTL, {"session"}), "-1"));
    // INCR keeps a TTL, MSET drops it.
    CHECK(isSuccess(run(processor, CommandType::SET, {"n", "1", "EX", "50"}), "OK"));
    CHECK(isSuccess(run(processor, CommandType::INCR, {"n"}), "2"));
    CHECK(isSuccess(run(processor, CommandType::DECR, {"n"}), "1"));
    CHECK(isSuccess(run(processor, CommandType::TTL, {"n"}), "50"));
    CHECK(isSuccess(run(processor, CommandType::MSET, {"n", "7"}), "OK"));
    CHECK(isSuccess(run(processor, CommandType::TTL, {"n"}), "-1"));
}

void invalidExpireTimesChangeNothing()
{
    StorageEngine::TimePoint now{};
    StorageEngine storage([&now] { return now; });
    CommandProcessor processor(storage);
    storage.set("k", "v");
    const auto version = storage.version("k");
    const std::string maxPlusOne = std::to_string(StorageEngine::kMaxTtl.count() + 1);
    for (const std::string bad : {"0", "-1", "-100", "abc", "1.5", "+5", " 5", "5s", "", "99999999999999999999",
                                  maxPlusOne.c_str()}) {
        CHECK(isError(run(processor, CommandType::EXPIRE, {"k", bad}), {"Invalid expire time", "seconds"}));
        CHECK(isError(run(processor, CommandType::SET, {"k", "changed", "EX", bad}), {"Invalid expire time"}));
        CHECK(isError(run(processor, CommandType::SET, {"fresh", "x", "EX", bad}), {"Invalid expire time"}));
    }
    CHECK(storage.get("k") == "v");
    CHECK(storage.version("k") == version);
    CHECK(isSuccess(run(processor, CommandType::TTL, {"k"}), "-1"));
    CHECK(!storage.exists("fresh"));
    // An option other than EX (only reachable by building a Command directly).
    CHECK(isError(run(processor, CommandType::SET, {"k", "v", "PX", "5"}), {"Unknown SET option 'PX'"}));
    CHECK(storage.get("k") == "v");
    // The limit itself is accepted.
    const std::string max = std::to_string(StorageEngine::kMaxTtl.count());
    CHECK(isSuccess(run(processor, CommandType::EXPIRE, {"k", max}), "1"));
    CHECK(isSuccess(run(processor, CommandType::TTL, {"k"}), max));
}

void ttlCommandsValidateArguments()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    CHECK(isError(run(processor, CommandType::EXPIRE, {"k"}), {"EXPIRE", "expected 2, got 1"}));
    CHECK(isError(run(processor, CommandType::EXPIRE, {"", "5"}), {"EXPIRE requires a non-empty key."}));
    CHECK(isError(run(processor, CommandType::TTL, {}), {"TTL", "expected 1, got 0"}));
    CHECK(isError(run(processor, CommandType::TTL, {""}), {"TTL requires a non-empty key."}));
    CHECK(isError(run(processor, CommandType::PERSIST, {"a", "b"}), {"PERSIST", "expected 1, got 2"}));
    CHECK(isError(run(processor, CommandType::SET, {"k", "v", "EX"}), {"SET", "expected 2 (or 4 with EX), got 3"}));
    CHECK(isError(run(processor, CommandType::SET, {"", "v", "EX", "5"}), {"SET requires a non-empty key."}));
    CHECK(storage.size() == 0);
}

void expiredKeysAcrossCommands()
{
    StorageEngine::TimePoint now{};
    StorageEngine storage([&now] { return now; });
    CommandProcessor processor(storage);
    CHECK(isSuccess(run(processor, CommandType::MSET, {"a", "1", "b", "2", "c", "3"}), "OK"));
    CHECK(isSuccess(run(processor, CommandType::EXPIRE, {"b", "1"}), "1"));
    CHECK(isSuccess(run(processor, CommandType::SET, {"n", "41", "EX", "1"}), "OK"));
    CHECK(isSuccess(run(processor, CommandType::DBSIZE), "4"));
    now += seconds{1};
    CHECK(isSuccess(run(processor, CommandType::MGET, {"a", "b", "c"}), "1) 1\n2) (nil)\n3) 3"));
    CHECK(isSuccess(run(processor, CommandType::EXISTS, {"b"}), "0"));
    CHECK(isSuccess(run(processor, CommandType::DBSIZE), "2"));
    CHECK(isSuccess(run(processor, CommandType::SIZE), "2"));
    CHECK(isSuccess(run(processor, CommandType::INCR, {"n"}), "1")); // starts again from 0
    CHECK(isSuccess(run(processor, CommandType::DELETE, {"b"}), "0"));
    CHECK(isSuccess(run(processor, CommandType::SET, {"t", "v", "EX", "100"}), "OK"));
    CHECK(isSuccess(run(processor, CommandType::FLUSHDB), "OK"));
    CHECK(isSuccess(run(processor, CommandType::TTL, {"t"}), "-2"));
    CHECK(isSuccess(run(processor, CommandType::DBSIZE), "0"));
}

// --- Memory limit (Step 4) ---------------------------------------------------

void writesOverTheLimitAreRefused()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    CHECK(isSuccess(run(processor, CommandType::SET, {"keep", "v"}), "OK"));
    storage.setMaxMemory(storage.memoryUsage() + 100);
    const std::string huge(5000, 'x');
    for (const auto& [type, args] : std::vector<std::pair<CommandType, std::vector<std::string>>>{
             {CommandType::SET, {"big", huge}},
             {CommandType::SET, {"big", huge, "EX", "10"}},
             {CommandType::SET, {"keep", huge}},
             {CommandType::MSET, {"a", "1", "big", huge}},
         }) {
        CHECK(isError(processor.execute({type, args}),
                      {"Out of memory", "max_memory_bytes", "Nothing was changed."}));
    }
    CHECK(isSuccess(run(processor, CommandType::GET, {"keep"}), "v"));
    CHECK(isSuccess(run(processor, CommandType::DBSIZE), "1"));
    CHECK(isSuccess(run(processor, CommandType::EXISTS, {"a"}), "0"));
    CHECK(storage.stats().evictedKeys == 0);
}

// A write refused at its commit point (StorageEngine::setWriteGuard, used by
// a cluster primary for its write lease) is an error reply, and changes
// nothing; reads still work.
void writesRefusedByTheWriteGuard()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    CHECK(isSuccess(run(processor, CommandType::SET, {"keep", "1"}), "OK"));
    CHECK(isSuccess(run(processor, CommandType::EXPIRE, {"keep", "100"}), "1"));
    storage.setWriteGuard([]() -> std::optional<std::string> { return std::string("CLUSTERDOWN no write lease"); });
    const auto before = storage.snapshot();
    for (const auto& [type, args] : std::vector<std::pair<CommandType, std::vector<std::string>>>{
             {CommandType::SET, {"keep", "2"}},
             {CommandType::SET, {"new", "2", "EX", "10"}},
             {CommandType::DELETE, {"keep"}},
             {CommandType::MSET, {"a", "1", "b", "2"}},
             {CommandType::INCR, {"keep"}},
             {CommandType::DECR, {"keep"}},
             {CommandType::EXPIRE, {"keep", "5"}},
             {CommandType::PERSIST, {"keep"}},
             {CommandType::CLEAR, {}},
             {CommandType::FLUSHDB, {}},
         }) {
        CHECK(isError(processor.execute({type, args}), {"CLUSTERDOWN no write lease"}));
    }
    const auto after = storage.snapshot();
    CHECK(after.lastVersion == before.lastVersion);
    CHECK(after.entries.size() == 1);
    CHECK(storage.get("keep") == "1");
    CHECK(storage.ttl("keep").status == miniredis::storage::TtlStatus::Expiring);
    CHECK(isSuccess(run(processor, CommandType::GET, {"keep"}), "1"));
    storage.setWriteGuard({});
    CHECK(isSuccess(run(processor, CommandType::SET, {"keep", "2"}), "OK"));
}

void infoReportsTheLimitAndCounters()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    for (int i = 0; i < 4; ++i) {
        storage.set("k" + std::to_string(i), "value");
    }
    storage.setMaxMemory(storage.memoryUsage());
    CHECK(isSuccess(run(processor, CommandType::SET, {"new", "value"}), "OK")); // evicts k0
    const auto stats = storage.stats();
    const auto info = run(processor, CommandType::INFO);
    CHECK(info.status == CommandStatus::SUCCESS);
    CHECK(contains(info.message, "\nkeys:4\n"));
    CHECK(contains(info.message, "\nevicted_keys:1\n"));
    CHECK(contains(info.message, "\nestimated_memory_bytes:" + std::to_string(stats.memoryBytes) + "\n"));
    CHECK(contains(info.message, "\nmax_memory_bytes:" + std::to_string(*stats.maxMemoryBytes) + "\n"));
    // usage / limit, truncated to one decimal.
    const auto tenths = stats.memoryBytes * 1000 / *stats.maxMemoryBytes;
    CHECK(contains(info.message, "\nmemory_usage_percent:" + std::to_string(tenths / 10) + '.' +
                                     std::to_string(tenths % 10) + "\n"));
    CHECK(contains(info.message, "\neviction_policy:lru\n"));
    // Without a limit there is no percentage.
    storage.setMaxMemory(std::nullopt);
    const auto unlimited = run(processor, CommandType::INFO).message;
    CHECK(contains(unlimited, "\nmax_memory_bytes:0\n"));
    CHECK(!contains(unlimited, "memory_usage_percent"));
}

void mgetRefreshesRecencyInOrder()
{
    StorageEngine storage;
    CommandProcessor processor(storage);
    CHECK(isSuccess(run(processor, CommandType::MSET, {"a", "1", "b", "2", "c", "3"}), "OK"));
    storage.setMaxMemory(storage.memoryUsage());
    // Order after MGET (old to new): c, b, a; a missing key changes nothing.
    CHECK(isSuccess(run(processor, CommandType::MGET, {"b", "missing", "a"}), "1) 2\n2) (nil)\n3) 1"));
    CHECK(isSuccess(run(processor, CommandType::SET, {"d", "4"}), "OK"));
    CHECK(isSuccess(run(processor, CommandType::EXISTS, {"c"}), "0"));
    CHECK(isSuccess(run(processor, CommandType::SET, {"e", "5"}), "OK"));
    CHECK(isSuccess(run(processor, CommandType::EXISTS, {"b"}), "0"));
    CHECK(isSuccess(run(processor, CommandType::GET, {"a"}), "1"));
}

// --- Typed replies (executeReply), used by RESP ---------------------------------

void executeReplyReturnsTypedReplies()
{
    using miniredis::processor::Reply;
    StorageEngine storage;
    CommandProcessor processor(storage);
    const auto reply = [&](CommandType type, std::vector<std::string> arguments) {
        return processor.executeReply(Command{type, std::move(arguments)});
    };
    CHECK(reply(CommandType::SET, {"k", "v"}).reply == Reply::simple("OK"));
    CHECK(reply(CommandType::GET, {"k"}).reply == Reply::bulk("v"));
    CHECK(reply(CommandType::GET, {"missing"}).reply == Reply::null());
    CHECK(reply(CommandType::EXISTS, {"k"}).reply == Reply::number(1));
    CHECK(reply(CommandType::INCR, {"n"}).reply == Reply::number(1));
    CHECK(reply(CommandType::DECR, {"n"}).reply == Reply::number(0));
    CHECK(reply(CommandType::SIZE, {}).reply == Reply::number(2));
    CHECK(reply(CommandType::TTL, {"k"}).reply == Reply::number(-1));
    CHECK(reply(CommandType::EXPIRE, {"k", "10"}).reply == Reply::number(1));
    CHECK(reply(CommandType::PERSIST, {"k"}).reply == Reply::number(1));
    CHECK(reply(CommandType::MGET, {"k", "missing"}).reply == Reply::array({Reply::bulk("v"), Reply::null()}));
    CHECK(reply(CommandType::DELETE, {"k"}).reply == Reply::number(1));
    CHECK(reply(CommandType::PING, {}).reply == Reply::simple("PONG"));
    const auto info = reply(CommandType::INFO, {});
    CHECK(info.reply.type == Reply::Type::BulkString && contains(info.reply.text, "keys:1"));
    const auto fresh = reply(CommandType::INCR, {"fresh"});
    CHECK(fresh.reply == Reply::number(1));
    (void)reply(CommandType::SET, {"word", "abc"});
    const auto notInteger = reply(CommandType::INCR, {"word"});
    CHECK(notInteger.status == CommandStatus::ERROR && notInteger.reply.type == Reply::Type::Error);
    const auto exit = reply(CommandType::EXIT, {});
    CHECK(exit.status == CommandStatus::EXIT);
}

void executeMatchesRenderedReply()
{
    // The CLI text is exactly renderReply(executeReply(...)).
    StorageEngine storage;
    CommandProcessor processor(storage);
    (void)processor.execute(Command{CommandType::MSET, {"a", "1", "b", ""}});
    for (const Command& command : std::vector<Command>{{CommandType::MGET, {"a", "b", "c"}},
                                                       {CommandType::GET, {"b"}},
                                                       {CommandType::INFO, {}},
                                                       {CommandType::COMMANDS, {}},
                                                       {CommandType::TTL, {"a"}}}) {
        const CommandResult text = processor.execute(command);
        const auto typed = processor.executeReply(command);
        CHECK(text.message == miniredis::processor::renderReply(typed.reply) || command.type == CommandType::INFO);
        CHECK(text.status == typed.status);
    }
}
} // namespace

int main()
{
    const std::vector<std::pair<const char*, std::function<void()>>> tests = {
        {"executeReply returns typed replies", executeReplyReturnsTypedReplies},
        {"execute matches the rendered reply", executeMatchesRenderedReply},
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
        {"PING replies PONG", pingRepliesPong},
        {"INCR and DECR update storage", incrAndDecrUpdateStorage},
        {"INCR and DECR on missing keys", incrAndDecrMissingKeys},
        {"INCR and DECR reject invalid values", incrAndDecrRejectInvalidValues},
        {"INCR and DECR numeric boundaries", incrAndDecrNumericBoundaries},
        {"INCR and DECR argument checks", incrAndDecrArgumentChecks},
        {"MGET returns numbered lines in order", mgetReturnsNumberedLinesInOrder},
        {"MGET distinguishes empty from missing", mgetDistinguishesEmptyFromMissing},
        {"MGET argument checks", mgetArgumentChecks},
        {"MGET with many keys", mgetManyKeys},
        {"MSET stores pairs", msetStoresPairs},
        {"MSET rejects invalid input without writing", msetRejectsInvalidInputWithoutWriting},
        {"MSET allows an empty value through the API", msetAllowsEmptyValueThroughTheApi},
        {"DBSIZE matches SIZE", dbsizeMatchesSize},
        {"FLUSHDB clears everything", flushdbClearsEverything},
        {"INFO reports real figures", infoReportsRealFigures},
        {"COMMANDS lists every usage", commandsListsEveryUsage},
        {"EXPIRE, TTL and PERSIST replies", expireTtlPersistReplies},
        {"TTL rounds up", ttlRoundsUp},
        {"SET with EX", setWithExCommand},
        {"invalid expire times change nothing", invalidExpireTimesChangeNothing},
        {"TTL commands validate arguments", ttlCommandsValidateArguments},
        {"expired keys across commands", expiredKeysAcrossCommands},
        {"writes over the limit are refused", writesOverTheLimitAreRefused},
        {"writes refused by the write guard", writesRefusedByTheWriteGuard},
        {"INFO reports the limit and counters", infoReportsTheLimitAndCounters},
        {"MGET refreshes recency in order", mgetRefreshesRecencyInOrder},
        {"HELP lists every command", helpListsEveryCommand},
        {"QUIT ends the session without touching data", quitEndsTheSessionWithoutTouchingData},
        {"Step 2 commands through the parser", step2CommandsThroughParser},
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
