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
