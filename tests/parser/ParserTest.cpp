// Standalone unit tests for Parser.
//
// Uses the same minimal harness as tests/storage/StorageEngineTest.cpp:
// CHECK instead of assert() (which NDEBUG would compile out), one function per
// test, and a non-zero exit code on failure so CTest reports it.

#include "parser/CommandTable.hpp"
#include "parser/Parser.hpp"

#include <cstddef>
#include <exception>
#include <functional>
#include <iostream>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using miniredis::parser::Command;
using miniredis::parser::CommandType;
using miniredis::parser::ParseError;
using miniredis::parser::Parser;
using miniredis::parser::ParseResult;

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

ParseResult parse(const std::string& input)
{
    const Parser parser;
    return parser.parse(input);
}

bool isCommand(const ParseResult& result, CommandType type, const std::vector<std::string>& args)
{
    const auto* command = std::get_if<Command>(&result);
    return command != nullptr && *command == Command{type, args};
}

// True if result is a ParseError with a non-empty message that contains
// every given fragment (so tests check the message is meaningful without
// pinning its exact wording).
bool isError(const ParseResult& result, const std::vector<std::string>& fragments = {})
{
    const auto* error = std::get_if<ParseError>(&result);
    if (error == nullptr || error->message.empty()) {
        return false;
    }
    for (const std::string& fragment : fragments) {
        if (error->message.find(fragment) == std::string::npos) {
            return false;
        }
    }
    return true;
}

// --- Tests -----------------------------------------------------------------

void setNormalValue()
{
    CHECK(isCommand(parse("SET name MiniRedis"), CommandType::SET, {"name", "MiniRedis"}));
}

void setMultiWordValue()
{
    CHECK(isCommand(parse("SET greeting hello big world"), CommandType::SET,
                    {"greeting", "hello big world"}));
    // Internal runs of spaces inside the value are kept exactly.
    CHECK(isCommand(parse("SET k a   b    c"), CommandType::SET, {"k", "a   b    c"}));
}

void setEmptyValue()
{
    CHECK(isCommand(parse("SET name "), CommandType::SET, {"name", ""}));
    CHECK(isCommand(parse("SET name\t"), CommandType::SET, {"name", ""}));
}

void setWithoutKey()
{
    CHECK(isError(parse("SET"), {"SET"}));
    CHECK(isError(parse("SET   "), {"SET"}));
}

void setWithoutValueSeparator()
{
    CHECK(isError(parse("SET name"), {"SET", "value"}));
}

void validGet()
{
    CHECK(isCommand(parse("GET name"), CommandType::GET, {"name"}));
}

void validDelete()
{
    CHECK(isCommand(parse("DELETE name"), CommandType::DELETE, {"name"}));
}

void validExists()
{
    CHECK(isCommand(parse("EXISTS name"), CommandType::EXISTS, {"name"}));
}

void getWithNoArguments()
{
    CHECK(isError(parse("GET"), {"GET", "expected 1", "got 0"}));
    CHECK(isError(parse("DELETE"), {"DELETE"}));
    CHECK(isError(parse("EXISTS"), {"EXISTS"}));
}

void getWithTooManyArguments()
{
    CHECK(isError(parse("GET name extra"), {"GET", "expected 1", "got 2"}));
    CHECK(isError(parse("DELETE a b"), {"DELETE"}));
    CHECK(isError(parse("EXISTS a b c"), {"EXISTS", "got 3"}));
}

void validSize()
{
    CHECK(isCommand(parse("SIZE"), CommandType::SIZE, {}));
}

void validClear()
{
    CHECK(isCommand(parse("CLEAR"), CommandType::CLEAR, {}));
}

void validHelp()
{
    CHECK(isCommand(parse("HELP"), CommandType::HELP, {}));
}

void validExit()
{
    CHECK(isCommand(parse("EXIT"), CommandType::EXIT, {}));
}

void zeroArgumentCommandsWithExtraArguments()
{
    CHECK(isError(parse("SIZE extra"), {"SIZE", "expected 0", "got 1"}));
    CHECK(isError(parse("CLEAR all"), {"CLEAR"}));
    CHECK(isError(parse("HELP me now"), {"HELP", "got 2"}));
    CHECK(isError(parse("EXIT now"), {"EXIT"}));
}

void unknownCommand()
{
    CHECK(isError(parse("FLY away"), {"Unknown command", "FLY"}));
    // Prefixes or near-misses of real commands are not accepted.
    CHECK(isError(parse("GE name"), {"Unknown command"}));
    CHECK(isError(parse("SETX a b"), {"Unknown command"}));
}

void lowercaseCommandName()
{
    CHECK(isCommand(parse("set name value"), CommandType::SET, {"name", "value"}));
    CHECK(isCommand(parse("get name"), CommandType::GET, {"name"}));
    CHECK(isCommand(parse("delete name"), CommandType::DELETE, {"name"}));
    CHECK(isCommand(parse("exists name"), CommandType::EXISTS, {"name"}));
    CHECK(isCommand(parse("size"), CommandType::SIZE, {}));
    CHECK(isCommand(parse("clear"), CommandType::CLEAR, {}));
    CHECK(isCommand(parse("help"), CommandType::HELP, {}));
    CHECK(isCommand(parse("exit"), CommandType::EXIT, {}));
}

void mixedCaseCommandName()
{
    CHECK(isCommand(parse("SeT name value"), CommandType::SET, {"name", "value"}));
    CHECK(isCommand(parse("gEt name"), CommandType::GET, {"name"}));
    CHECK(isCommand(parse("Exists name"), CommandType::EXISTS, {"name"}));
    CHECK(isCommand(parse("eXiT"), CommandType::EXIT, {}));
}

void caseSensitiveKeysAndValues()
{
    CHECK(isCommand(parse("set Name Value"), CommandType::SET, {"Name", "Value"}));
    CHECK(isCommand(parse("GET NAME"), CommandType::GET, {"NAME"}));
    CHECK(isCommand(parse("get name"), CommandType::GET, {"name"}));
    CHECK(!isCommand(parse("get Name"), CommandType::GET, {"name"}));
}

void leadingWhitespace()
{
    CHECK(isCommand(parse("   GET name"), CommandType::GET, {"name"}));
    CHECK(isCommand(parse("\t SIZE"), CommandType::SIZE, {}));
    CHECK(isCommand(parse("  SET k v"), CommandType::SET, {"k", "v"}));
}

void multipleWhitespaceSeparators()
{
    CHECK(isCommand(parse("GET    name"), CommandType::GET, {"name"}));
    CHECK(isCommand(parse("GET\t\tname  "), CommandType::GET, {"name"}));
    CHECK(isCommand(parse("SIZE   "), CommandType::SIZE, {}));
    CHECK(isError(parse("GET  a   b"), {"got 2"}));
    // Between SET and its key any amount of whitespace is fine; after the key
    // only the first whitespace character is the separator, the rest is value.
    CHECK(isCommand(parse("SET    key value"), CommandType::SET, {"key", "value"}));
    CHECK(isCommand(parse("SET key   value"), CommandType::SET, {"key", "  value"}));
}

void emptyInput()
{
    CHECK(isError(parse(""), {"Empty"}));
}

void whitespaceOnlyInput()
{
    CHECK(isError(parse("   "), {"Empty"}));
    CHECK(isError(parse(" \t \n "), {"Empty"}));
}

void valuesWithSpecialCharacters()
{
    const std::string value = "\"quoted\" !@#$%^&*() \\path\\ {json: [1,2]} \xC3\xA9";
    CHECK(isCommand(parse("SET special " + value), CommandType::SET, {"special", value}));
    // Trailing spaces in a value are preserved, not trimmed.
    CHECK(isCommand(parse("SET k value  "), CommandType::SET, {"k", "value  "}));
    // Special characters are fine in keys too.
    CHECK(isCommand(parse("GET user:42@x"), CommandType::GET, {"user:42@x"}));
}

// --- Phase 13: boundary and invalid-input tests -----------------------------

void setValueKeepsWhitespaceAfterSeparator()
{
    // Contract: the first whitespace character after the key separates key
    // and value; everything after it, including more whitespace, is value.
    CHECK(isCommand(parse("SET k  hello"), CommandType::SET, {"k", " hello"}));
    CHECK(isCommand(parse("SET k \t x"), CommandType::SET, {"k", "\t x"}));
    CHECK(isCommand(parse("SET k   "), CommandType::SET, {"k", "  "}));
}

void tabsAsSeparatorsAndInValues()
{
    CHECK(isCommand(parse("SET\tk\tv"), CommandType::SET, {"k", "v"}));
    CHECK(isCommand(parse("SET k a\tb\t"), CommandType::SET, {"k", "a\tb\t"}));
    CHECK(isCommand(parse("GET\tname\t"), CommandType::GET, {"name"}));
    CHECK(isCommand(parse("\tEXISTS\t\tname"), CommandType::EXISTS, {"name"}));
}

void trailingWhitespaceOnEveryCommand()
{
    const std::string tail = " \t ";
    CHECK(isCommand(parse("GET k" + tail), CommandType::GET, {"k"}));
    CHECK(isCommand(parse("DELETE k" + tail), CommandType::DELETE, {"k"}));
    CHECK(isCommand(parse("EXISTS k" + tail), CommandType::EXISTS, {"k"}));
    CHECK(isCommand(parse("SIZE" + tail), CommandType::SIZE, {}));
    CHECK(isCommand(parse("CLEAR" + tail), CommandType::CLEAR, {}));
    CHECK(isCommand(parse("HELP" + tail), CommandType::HELP, {}));
    CHECK(isCommand(parse("EXIT" + tail), CommandType::EXIT, {}));
    // For SET, trailing whitespace is part of the value.
    CHECK(isCommand(parse("SET k v" + tail), CommandType::SET, {"k", "v" + tail}));
}

void unusualCapitalisation()
{
    CHECK(isCommand(parse("sEt k v"), CommandType::SET, {"k", "v"}));
    CHECK(isCommand(parse("GeT k"), CommandType::GET, {"k"}));
    CHECK(isCommand(parse("DeLeTe k"), CommandType::DELETE, {"k"}));
    CHECK(isCommand(parse("eXiStS k"), CommandType::EXISTS, {"k"}));
    CHECK(isCommand(parse("sIzE"), CommandType::SIZE, {}));
    CHECK(isCommand(parse("cLeAr"), CommandType::CLEAR, {}));
    CHECK(isCommand(parse("hElP"), CommandType::HELP, {}));
    CHECK(isCommand(parse("ExIT"), CommandType::EXIT, {}));
}

void otherWhitespaceCharacters()
{
    // Every std::isspace character separates tokens, not just space and tab.
    CHECK(isCommand(parse("GET\vname"), CommandType::GET, {"name"}));
    CHECK(isCommand(parse("GET\fname"), CommandType::GET, {"name"}));
    CHECK(isCommand(parse("\v\fSIZE"), CommandType::SIZE, {}));
    CHECK(isError(parse("\v\f\r\n"), {"Empty"}));
}

void carriageReturnWhenCalledDirectly()
{
    // The Parser does not strip '\r' itself; the CLI removes it first.
    // Called directly, '\r' is ordinary whitespace for token commands...
    CHECK(isCommand(parse("GET name\r"), CommandType::GET, {"name"}));
    CHECK(isCommand(parse("SIZE\r"), CommandType::SIZE, {}));
    // ...while SET keeps its value byte-for-byte, so '\r' stays in the value,
    CHECK(isCommand(parse("SET k v\r"), CommandType::SET, {"k", "v\r"}));
    // or acts as the key/value separator, giving an empty value.
    CHECK(isCommand(parse("SET k\r"), CommandType::SET, {"k", ""}));
}

void embeddedNulCharacters()
{
    const std::string nulValue("a\0b", 3);
    CHECK(isCommand(parse("SET k " + nulValue), CommandType::SET, {"k", nulValue}));
    const std::string nulKey("x\0y", 3);
    CHECK(isCommand(parse("GET " + nulKey), CommandType::GET, {nulKey}));
    // NUL is not whitespace: a NUL-only line is an unknown command, not blank.
    CHECK(isError(parse(std::string(1, '\0')), {"Unknown command"}));
}

void veryLongInput()
{
    const std::string longValue(1024 * 1024, 'v');
    CHECK(isCommand(parse("SET k " + longValue), CommandType::SET, {"k", longValue}));

    const std::string longKey(64 * 1024, 'k');
    CHECK(isCommand(parse("GET " + longKey), CommandType::GET, {longKey}));

    std::string manyArguments = "GET";
    for (int i = 0; i < 10000; ++i) {
        manyArguments += " a";
    }
    CHECK(isError(parse(manyArguments), {"GET", "expected 1", "got 10000"}));

    CHECK(isError(parse(std::string(100000, 'X')), {"Unknown command"}));
    CHECK(isError(parse(std::string(100000, ' ')), {"Empty"}));
}

void keysNamedLikeCommands()
{
    CHECK(isCommand(parse("GET GET"), CommandType::GET, {"GET"}));
    CHECK(isCommand(parse("SET SET SET"), CommandType::SET, {"SET", "SET"}));
    CHECK(isCommand(parse("DELETE exit"), CommandType::DELETE, {"exit"}));
    CHECK(isCommand(parse("set help HELP me"), CommandType::SET, {"help", "HELP me"}));
}

void malformedInputNeverThrows()
{
    const Parser parser;
    const std::vector<std::string> inputs = {
        "", " ", "\t\n", "???", "SET", "SET ", "GET a b c", "\xFF\xFE", "\x01\x02",
        "SIZE SIZE", std::string(3, '\0'), "EXIT EXIT", "S E T", "DEL name", "123", "-", ";",
    };
    for (const std::string& input : inputs) {
        bool threw = false;
        ParseResult result = ParseError{"not parsed"};
        try {
            result = parser.parse(input);
        } catch (...) {
            threw = true;
        }
        CHECK(!threw);
        CHECK(isError(result));
    }
}

// --- Step 2 commands ---------------------------------------------------------------

bool hasExactError(const ParseResult& result, const std::string& message)
{
    const auto* error = std::get_if<ParseError>(&result);
    return error != nullptr && error->message == message;
}

void validZeroArgumentStep2Commands()
{
    CHECK(isCommand(parse("PING"), CommandType::PING, {}));
    CHECK(isCommand(parse("DBSIZE"), CommandType::DBSIZE, {}));
    CHECK(isCommand(parse("FLUSHDB"), CommandType::FLUSHDB, {}));
    CHECK(isCommand(parse("INFO"), CommandType::INFO, {}));
    CHECK(isCommand(parse("COMMANDS"), CommandType::COMMANDS, {}));
    CHECK(isCommand(parse("QUIT"), CommandType::QUIT, {}));
}

void zeroArgumentStep2CommandsRejectArguments()
{
    CHECK(hasExactError(parse("PING hello"),
                        "Wrong number of arguments for PING: expected 0, got 1. Usage: PING"));
    CHECK(hasExactError(parse("DBSIZE a b"),
                        "Wrong number of arguments for DBSIZE: expected 0, got 2. Usage: DBSIZE"));
    CHECK(isError(parse("FLUSHDB now"), {"FLUSHDB", "expected 0, got 1"}));
    CHECK(isError(parse("INFO all"), {"INFO", "expected 0, got 1"}));
    CHECK(isError(parse("COMMANDS x"), {"COMMANDS", "expected 0, got 1"}));
    CHECK(isError(parse("QUIT now"), {"QUIT", "expected 0, got 1"}));
}

void incrAndDecr()
{
    CHECK(isCommand(parse("INCR page:views"), CommandType::INCR, {"page:views"}));
    CHECK(isCommand(parse("DECR counter"), CommandType::DECR, {"counter"}));
    CHECK(hasExactError(parse("INCR"),
                        "Wrong number of arguments for INCR: expected 1, got 0. Usage: INCR key"));
    CHECK(hasExactError(parse("DECR a b"),
                        "Wrong number of arguments for DECR: expected 1, got 2. Usage: DECR key"));
    // An amount is not part of the syntax (there is no INCRBY).
    CHECK(isError(parse("INCR counter 5"), {"expected 1, got 2"}));
}

void mgetKeysInOrder()
{
    CHECK(isCommand(parse("MGET user:101"), CommandType::MGET, {"user:101"}));
    CHECK(isCommand(parse("MGET user:101 user:102 user:103"), CommandType::MGET,
                    {"user:101", "user:102", "user:103"}));
    // Order and duplicates are kept as typed.
    CHECK(isCommand(parse("MGET b a b"), CommandType::MGET, {"b", "a", "b"}));
    CHECK(hasExactError(parse("MGET"),
                        "Wrong number of arguments for MGET: expected at least 1, got 0. Usage: MGET key [key ...]"));
    CHECK(isError(parse("MGET    "), {"expected at least 1, got 0"}));
}

void msetPairs()
{
    CHECK(isCommand(parse("MSET user:101 Arjun"), CommandType::MSET, {"user:101", "Arjun"}));
    CHECK(isCommand(parse("MSET user:101 Arjun user:102 Rahul"), CommandType::MSET,
                    {"user:101", "Arjun", "user:102", "Rahul"}));
    CHECK(isCommand(parse("MSET k v k w"), CommandType::MSET, {"k", "v", "k", "w"}));
}

void msetRejectsIncompletePairs()
{
    const std::string usage = " Usage: MSET key value [key value ...]";
    CHECK(hasExactError(parse("MSET"),
                        "Wrong number of arguments for MSET: expected an even number, at least 2, got 0." + usage));
    CHECK(hasExactError(parse("MSET onlykey"),
                        "Wrong number of arguments for MSET: expected an even number, at least 2, got 1." + usage));
    CHECK(hasExactError(parse("MSET a 1 b"),
                        "Wrong number of arguments for MSET: expected an even number, at least 2, got 3." + usage));
    // Values are single tokens: a value with a space becomes extra arguments.
    CHECK(isError(parse("MSET greeting hello world"), {"got 3"}));
    // There is no way to write an empty value; a trailing space adds nothing.
    CHECK(isError(parse("MSET key "), {"got 1"}));
}

void step2WhitespaceHandling()
{
    CHECK(isCommand(parse("  MSET\ta 1   b\t\t2  "), CommandType::MSET, {"a", "1", "b", "2"}));
    CHECK(isCommand(parse("MGET  x \t y "), CommandType::MGET, {"x", "y"}));
    CHECK(isCommand(parse("\tINCR   n  "), CommandType::INCR, {"n"}));
    CHECK(isCommand(parse("PING   "), CommandType::PING, {}));
    CHECK(isCommand(parse("QUIT\r"), CommandType::QUIT, {}));
}

void step2CommandNamesAreCaseInsensitive()
{
    CHECK(isCommand(parse("ping"), CommandType::PING, {}));
    CHECK(isCommand(parse("Incr Key"), CommandType::INCR, {"Key"}));
    CHECK(isCommand(parse("dEcR KEY"), CommandType::DECR, {"KEY"}));
    CHECK(isCommand(parse("mget A a"), CommandType::MGET, {"A", "a"}));
    CHECK(isCommand(parse("mSeT K V"), CommandType::MSET, {"K", "V"}));
    CHECK(isCommand(parse("dbsize"), CommandType::DBSIZE, {}));
    CHECK(isCommand(parse("FlushDB"), CommandType::FLUSHDB, {}));
    CHECK(isCommand(parse("info"), CommandType::INFO, {}));
    CHECK(isCommand(parse("Commands"), CommandType::COMMANDS, {}));
    CHECK(isCommand(parse("quit"), CommandType::QUIT, {}));
}

void setRuleUnchangedByStep2()
{
    // SET still takes the rest of the line verbatim, unlike MSET.
    CHECK(isCommand(parse("SET greeting hello world"), CommandType::SET, {"greeting", "hello world"}));
    CHECK(isCommand(parse("SET k  two  spaces "), CommandType::SET, {"k", " two  spaces "}));
    CHECK(isCommand(parse("SET empty "), CommandType::SET, {"empty", ""}));
    CHECK(isCommand(parse("SET mset MSET a b"), CommandType::SET, {"mset", "MSET a b"}));
}

void keysNamedLikeStep2Commands()
{
    CHECK(isCommand(parse("GET PING"), CommandType::GET, {"PING"}));
    CHECK(isCommand(parse("MGET MGET mget QUIT"), CommandType::MGET, {"MGET", "mget", "QUIT"}));
    CHECK(isCommand(parse("MSET INFO COMMANDS"), CommandType::MSET, {"INFO", "COMMANDS"}));
    CHECK(isCommand(parse("INCR INCR"), CommandType::INCR, {"INCR"}));
}

void similarButUnknownNames()
{
    CHECK(hasExactError(parse("PONG"), "Unknown command 'PONG'. Type HELP for a list of commands."));
    CHECK(isError(parse("INCRBY a 5"), {"Unknown command 'INCRBY'"}));
    CHECK(isError(parse("FLUSHALL"), {"Unknown command 'FLUSHALL'"}));
    CHECK(isError(parse("COMMAND"), {"Unknown command 'COMMAND'"}));
    CHECK(isError(parse("M GET a"), {"Unknown command 'M'"}));
}

void largeMgetAndMset()
{
    std::string mget = "MGET";
    std::string mset = "MSET";
    std::vector<std::string> keys;
    std::vector<std::string> pairs;
    for (int i = 0; i < 10'000; ++i) {
        const std::string key = "key" + std::to_string(i);
        mget += ' ' + key;
        mset += ' ' + key + " v" + std::to_string(i);
        keys.push_back(key);
        pairs.push_back(key);
        pairs.push_back("v" + std::to_string(i));
    }
    CHECK(isCommand(parse(mget), CommandType::MGET, keys));
    CHECK(isCommand(parse(mset), CommandType::MSET, pairs));
    CHECK(isError(parse(mset + " dangling"), {"got 20001"}));
}

void commandTableIsConsistent()
{
    using miniredis::parser::commandTable;
    using miniredis::parser::findCommand;
    const auto table = commandTable();
    CHECK(table.size() == 22);
    for (std::size_t i = 0; i < table.size(); ++i) {
        const auto& info = table[i];
        // Every row is reachable by name and by type, and its usage starts
        // with its name.
        CHECK(findCommand(info.name) == &info);
        CHECK(findCommand(info.type) == &info);
        CHECK(info.usage.starts_with(info.name));
        CHECK(!info.summary.empty());
        for (std::size_t j = i + 1; j < table.size(); ++j) {
            CHECK(table[j].type != info.type);
            CHECK(table[j].name != info.name);
        }
        // The parser accepts each usage line, without its optional
        // "[...]" repetition part.
        const std::string required(info.usage.substr(0, info.usage.find(" [")));
        CHECK(std::holds_alternative<Command>(parse(required)));
    }
    // Every enumerator has a row (the enum's last value is QUIT).
    for (int t = 0; t <= static_cast<int>(CommandType::QUIT); ++t) {
        CHECK(findCommand(static_cast<CommandType>(t)) != nullptr);
    }
    CHECK(findCommand(static_cast<CommandType>(999)) == nullptr);
    CHECK(findCommand("nope") == nullptr);
}


// --- TTL commands (Step 3) -------------------------------------------------

void setWithExOption()
{
    using T = CommandType;
    CHECK(isCommand(parse("SET k v EX 10"), T::SET, {"k", "v", "EX", "10"}));
    CHECK(isCommand(parse("set k v ex 10"), T::SET, {"k", "v", "EX", "10"}));
    CHECK(isCommand(parse("SET k v Ex 10"), T::SET, {"k", "v", "EX", "10"}));
    // The value keeps its inner and leading spaces; spaces around EX and
    // after the seconds are separators.
    CHECK(isCommand(parse("SET k hello big world EX 5"), T::SET, {"k", "hello big world", "EX", "5"}));
    CHECK(isCommand(parse("SET k  padded   EX   5  "), T::SET, {"k", " padded", "EX", "5"}));
    CHECK(isCommand(parse("SET k v\tEX\t5"), T::SET, {"k", "v", "EX", "5"}));
    // The seconds word is passed through unchecked; the processor checks it.
    CHECK(isCommand(parse("SET k v EX abc"), T::SET, {"k", "v", "EX", "abc"}));
    CHECK(isCommand(parse("SET k v EX -5"), T::SET, {"k", "v", "EX", "-5"}));
    CHECK(isCommand(parse("SET k EX EX 5"), T::SET, {"k", "EX", "EX", "5"}));
}

void setWithoutExOptionIsUnchanged()
{
    using T = CommandType;
    // Only "EX <word>" as the last two words is the option.
    CHECK(isCommand(parse("SET k v EX"), T::SET, {"k", "v EX"}));
    CHECK(isCommand(parse("SET k EX"), T::SET, {"k", "EX"}));
    CHECK(isCommand(parse("SET k v EX 1 2"), T::SET, {"k", "v EX 1 2"}));
    CHECK(isCommand(parse("SET k EXPIRE 10"), T::SET, {"k", "EXPIRE 10"}));
    CHECK(isCommand(parse("SET k v EXX 10"), T::SET, {"k", "v EXX 10"}));
    CHECK(isCommand(parse("SET k value with spaces"), T::SET, {"k", "value with spaces"}));
    CHECK(isCommand(parse("SET k "), T::SET, {"k", ""}));
}

void setExRequiresAValue()
{
    CHECK(isError(parse("SET k EX 10"), {"value before EX", "Usage: SET key value [EX seconds]"}));
    CHECK(isError(parse("SET k   EX 10"), {"value before EX"}));
    CHECK(isError(parse("SET k\tEX 10"), {"value before EX"}));
}

void expireTtlPersistArguments()
{
    using T = CommandType;
    CHECK(isCommand(parse("EXPIRE k 10"), T::EXPIRE, {"k", "10"}));
    CHECK(isCommand(parse("expire  k   abc "), T::EXPIRE, {"k", "abc"}));
    CHECK(isError(parse("EXPIRE k"), {"EXPIRE", "expected 2, got 1", "Usage: EXPIRE key seconds"}));
    CHECK(isError(parse("EXPIRE"), {"expected 2, got 0"}));
    CHECK(isError(parse("EXPIRE k 10 20"), {"expected 2, got 3"}));
    CHECK(isCommand(parse("TTL k"), T::TTL, {"k"}));
    CHECK(isCommand(parse("ttl k"), T::TTL, {"k"}));
    CHECK(isError(parse("TTL"), {"TTL", "expected 1, got 0", "Usage: TTL key"}));
    CHECK(isError(parse("TTL a b"), {"expected 1, got 2"}));
    CHECK(isCommand(parse("PERSIST k"), T::PERSIST, {"k"}));
    CHECK(isError(parse("PERSIST"), {"PERSIST", "expected 1, got 0", "Usage: PERSIST key"}));
}
} // namespace

// --- parseArguments (RESP requests) ---

void parseArgumentsBuildsCommands()
{
    const Parser parser;
    const ParseResult set = parser.parseArguments({"set", "my key", "a value\r\nwith lines", "ex", "10"});
    const auto* command = std::get_if<Command>(&set);
    CHECK(command != nullptr);
    if (command != nullptr) {
        CHECK(command->type == CommandType::SET);
        CHECK(command->arguments == (std::vector<std::string>{"my key", "a value\r\nwith lines", "EX", "10"}));
    }
    const ParseResult empty = parser.parseArguments({"SET", "k", ""});
    CHECK(std::get_if<Command>(&empty) != nullptr);
    const ParseResult mset = parser.parseArguments({"MSET", "a", "", "b", "x y"});
    CHECK(std::get_if<Command>(&mset) != nullptr);
    // A third argument other than EX is passed through for the processor.
    const ParseResult option = parser.parseArguments({"SET", "k", "v", "PX", "5"});
    const auto* withOption = std::get_if<Command>(&option);
    CHECK(withOption != nullptr && withOption->arguments.at(2) == "PX");
}

void parseArgumentsReportsErrorsLikeParse()
{
    const Parser parser;
    const auto message = [&](std::vector<std::string> arguments) {
        const ParseResult result = parser.parseArguments(std::move(arguments));
        const auto* error = std::get_if<ParseError>(&result);
        return error != nullptr ? error->message : std::string("<no error>");
    };
    const auto lineMessage = [&](const std::string& line) {
        const ParseResult result = parser.parse(line);
        const auto* error = std::get_if<ParseError>(&result);
        return error != nullptr ? error->message : std::string("<no error>");
    };
    CHECK(message({}) == lineMessage(""));
    CHECK(message({"NOPE"}) == lineMessage("NOPE"));
    CHECK(message({"GET"}) == lineMessage("GET"));
    CHECK(message({"GET", "a", "b"}) == lineMessage("GET a b"));
    CHECK(message({"SET", "k", "v", "EX"}).find("expected 2 (or 4 with EX), got 3") != std::string::npos);
    CHECK(message({"PING", "x"}) == lineMessage("PING x"));
    // A long or binary "name" is shortened and made printable.
    const std::string shown = message({std::string(200, 'Z') + std::string("\n\0", 2)});
    CHECK(shown.size() < 120);
    CHECK(shown.find('\n') == std::string::npos);
}

int main()
{
    const std::vector<std::pair<const char*, std::function<void()>>> tests = {
        {"SET with a normal value", setNormalValue},
        {"SET with a multi-word value", setMultiWordValue},
        {"SET with an empty value", setEmptyValue},
        {"SET without a key", setWithoutKey},
        {"SET without a value separator", setWithoutValueSeparator},
        {"valid GET", validGet},
        {"valid DELETE", validDelete},
        {"valid EXISTS", validExists},
        {"GET with no arguments", getWithNoArguments},
        {"GET with too many arguments", getWithTooManyArguments},
        {"valid SIZE", validSize},
        {"valid CLEAR", validClear},
        {"valid HELP", validHelp},
        {"valid EXIT", validExit},
        {"zero-argument commands with extra arguments", zeroArgumentCommandsWithExtraArguments},
        {"unknown command", unknownCommand},
        {"lowercase command name", lowercaseCommandName},
        {"mixed-case command name", mixedCaseCommandName},
        {"keys and values are case-sensitive", caseSensitiveKeysAndValues},
        {"leading whitespace", leadingWhitespace},
        {"multiple whitespace separators", multipleWhitespaceSeparators},
        {"empty input", emptyInput},
        {"whitespace-only input", whitespaceOnlyInput},
        {"values containing special characters", valuesWithSpecialCharacters},
        {"SET value keeps whitespace after separator", setValueKeepsWhitespaceAfterSeparator},
        {"tabs as separators and in values", tabsAsSeparatorsAndInValues},
        {"trailing whitespace on every command", trailingWhitespaceOnEveryCommand},
        {"unusual capitalisation", unusualCapitalisation},
        {"other whitespace characters", otherWhitespaceCharacters},
        {"carriage return when called directly", carriageReturnWhenCalledDirectly},
        {"embedded NUL characters", embeddedNulCharacters},
        {"very long input", veryLongInput},
        {"keys named like commands", keysNamedLikeCommands},
        {"malformed input never throws", malformedInputNeverThrows},
        {"valid zero-argument Step 2 commands", validZeroArgumentStep2Commands},
        {"zero-argument Step 2 commands reject arguments", zeroArgumentStep2CommandsRejectArguments},
        {"INCR and DECR", incrAndDecr},
        {"MGET keys in order", mgetKeysInOrder},
        {"MSET pairs", msetPairs},
        {"MSET rejects incomplete pairs", msetRejectsIncompletePairs},
        {"Step 2 whitespace handling", step2WhitespaceHandling},
        {"Step 2 command names are case-insensitive", step2CommandNamesAreCaseInsensitive},
        {"SET rule unchanged by Step 2", setRuleUnchangedByStep2},
        {"keys named like Step 2 commands", keysNamedLikeStep2Commands},
        {"similar but unknown names", similarButUnknownNames},
        {"large MGET and MSET", largeMgetAndMset},
        {"command table is consistent", commandTableIsConsistent},
        {"SET with the EX option", setWithExOption},
        {"SET without the EX option is unchanged", setWithoutExOptionIsUnchanged},
        {"SET EX requires a value", setExRequiresAValue},
        {"EXPIRE, TTL and PERSIST arguments", expireTtlPersistArguments},
        {"parseArguments builds commands", parseArgumentsBuildsCommands},
        {"parseArguments reports errors like parse", parseArgumentsReportsErrorsLikeParse},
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
