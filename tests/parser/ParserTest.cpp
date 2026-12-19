// Standalone unit tests for Parser.
//
// Uses the same minimal harness as tests/storage/StorageEngineTest.cpp:
// CHECK instead of assert() (which NDEBUG would compile out), one function per
// test, and a non-zero exit code on failure so CTest reports it.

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

} // namespace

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
