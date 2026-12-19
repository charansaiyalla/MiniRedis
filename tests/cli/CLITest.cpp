// Standalone unit tests for the CLI.
//
// Uses the same minimal CHECK harness as the other module tests. Each test
// drives a real StorageEngine + Parser + CommandProcessor through the CLI
// using std::stringstream for input and output, then checks both the exact
// output and the resulting storage state.

#include "cli/CLI.hpp"

#include "parser/Parser.hpp"
#include "processor/CommandProcessor.hpp"
#include "storage/StorageEngine.hpp"

#include <cstddef>
#include <exception>
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using miniredis::cli::CLI;
using miniredis::parser::Parser;
using miniredis::processor::CommandProcessor;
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

const std::string kBanner =
    "MiniRedis - In-Memory Key-Value Store\n"
    "Type HELP for available commands.\n";

const std::string kPrompt = "miniredis> ";

// Output written when input runs out: a final prompt, then the newline the
// CLI prints on EOF.
const std::string kEofTail = kPrompt + "\n";

// Owns everything one CLI run needs and exposes the storage for inspection.
struct Session {
    StorageEngine storage;
    Parser parser;
    CommandProcessor processor{storage};

    // Runs the CLI over input to completion and returns everything it wrote.
    std::string run(const std::string& input)
    {
        std::istringstream in(input);
        std::ostringstream out;
        CLI cli(parser, processor, in, out);
        cli.run();
        return out.str();
    }
};

// Builds the expected output for a session: banner, then for each response
// a prompt followed by that response, then the tail (EOF or nothing).
std::string transcript(const std::vector<std::string>& responses, const std::string& tail = kEofTail)
{
    std::string expected = kBanner;
    for (const std::string& response : responses) {
        expected += kPrompt + response;
    }
    return expected + tail;
}

bool contains(const std::string& text, const std::string& fragment)
{
    return text.find(fragment) != std::string::npos;
}

// --- Tests -----------------------------------------------------------------

void welcomeMessageAndPrompt()
{
    Session session;
    const std::string output = session.run("");
    CHECK(output == kBanner + kPrompt + "\n");
    // The banner is printed exactly once, even across several commands.
    const std::string longer = session.run("SIZE\nSIZE\n");
    CHECK(longer.find("MiniRedis - In-Memory") == longer.rfind("MiniRedis - In-Memory"));
}

void setThenGet()
{
    Session session;
    const std::string output = session.run("SET name MiniRedis\nGET name\n");
    CHECK(output == transcript({"OK\n", "MiniRedis\n"}));
    CHECK(session.storage.get("name") == "MiniRedis");
}

void getMissingKey()
{
    Session session;
    const std::string output = session.run("GET missing\n");
    CHECK(output == transcript({"(nil)\n"}));
    CHECK(session.storage.size() == 0);
}

void deleteAndExists()
{
    Session session;
    const std::string output =
        session.run("SET a 1\nEXISTS a\nDELETE a\nEXISTS a\nDELETE a\n");
    CHECK(output == transcript({"OK\n", "1\n", "1\n", "0\n", "0\n"}));
    CHECK(!session.storage.exists("a"));
}

void sizeCommand()
{
    Session session;
    const std::string output = session.run("SIZE\nSET a 1\nSET b 2\nSET a 3\nSIZE\n");
    CHECK(output == transcript({"0\n", "OK\n", "OK\n", "OK\n", "2\n"}));
    CHECK(session.storage.size() == 2);
}

void clearCommand()
{
    Session session;
    session.storage.set("x", "1");
    session.storage.set("y", "2");
    const std::string output = session.run("CLEAR\nSIZE\n");
    CHECK(output == transcript({"OK\n", "0\n"}));
    CHECK(session.storage.size() == 0);
}

void help()
{
    Session session;
    const std::string output = session.run("help\n");
    CHECK(output.starts_with(kBanner + kPrompt));
    CHECK(output.ends_with(kEofTail));
    for (const char* syntax : {"SET key value", "GET key", "DELETE key", "EXISTS key", "SIZE",
                               "CLEAR", "HELP", "EXIT"}) {
        CHECK(contains(output, syntax));
    }
    CHECK(!contains(output, "Error:"));
}

void invalidCommands()
{
    Session session;
    const std::string output = session.run("FLY away\nGET\nSET name\nSIZE extra\n");
    CHECK(output == transcript({
                        "Error: Unknown command 'FLY'. Type HELP for a list of commands.\n",
                        "Error: Wrong number of arguments for GET: expected 1, got 0. Usage: GET key\n",
                        "Error: SET requires a value after the key. Usage: SET key value\n",
                        "Error: Wrong number of arguments for SIZE: expected 0, got 1. Usage: SIZE\n",
                    }));
    CHECK(session.storage.size() == 0);
    // The loop keeps going after errors.
    CHECK(contains(session.run("BOGUS\nSET k v\n"), "OK\n"));
    CHECK(session.storage.get("k") == "v");
}

void emptyInput()
{
    Session session;
    // Empty lines are skipped silently: just a fresh prompt, no output.
    const std::string output = session.run("\n\nSET a 1\n\n");
    CHECK(output == kBanner + kPrompt + kPrompt + kPrompt + "OK\n" + kPrompt + kEofTail);
    CHECK(!contains(output, "Error:"));
    CHECK(session.storage.get("a") == "1");
}

void whitespaceOnlyInput()
{
    Session session;
    const std::string output = session.run("   \n\t \n \r\n");
    CHECK(output == kBanner + kPrompt + kPrompt + kPrompt + kEofTail);
    CHECK(!contains(output, "Error:"));
    CHECK(session.storage.size() == 0);
}

void multipleCommandsInSequence()
{
    Session session;
    const std::string output = session.run(
        "set user alice\n"
        "SET greeting hello   world\n"
        "GET greeting\n"
        "Get user\n"
        "SIZE\n"
        "nope\n"
        "DELETE user\n"
        "SIZE\n");
    CHECK(output == transcript({
                        "OK\n",
                        "OK\n",
                        "hello   world\n",
                        "alice\n",
                        "2\n",
                        "Error: Unknown command 'nope'. Type HELP for a list of commands.\n",
                        "1\n",
                        "1\n",
                    }));
    CHECK(session.storage.size() == 1);
    CHECK(session.storage.get("greeting") == "hello   world");
    CHECK(!session.storage.exists("user"));
}

void exitStopsProcessing()
{
    Session session;
    const std::string output = session.run("SET a 1\nEXIT\nSET b 2\nCLEAR\n");
    // No trailing prompt and no EOF newline after EXIT's message.
    CHECK(output == transcript({"OK\n", "Exiting MiniRedis.\n"}, ""));
    // Commands after EXIT were never executed.
    CHECK(session.storage.get("a") == "1");
    CHECK(!session.storage.exists("b"));
    CHECK(session.storage.size() == 1);

    // Case-insensitive exit works too.
    Session other;
    CHECK(other.run("exit\nSET z 1\n") == transcript({"Exiting MiniRedis.\n"}, ""));
    CHECK(other.storage.size() == 0);
}

void eofTerminatesGracefully()
{
    Session session;
    // Last line has no trailing newline: it is still executed, then EOF ends
    // the loop (run() returning at all proves there is no infinite loop).
    const std::string output = session.run("SET a 1\nGET a");
    CHECK(output == transcript({"OK\n", "1\n"}));
    CHECK(session.storage.get("a") == "1");

    // Input that is already at EOF.
    Session empty;
    CHECK(empty.run("") == kBanner + kEofTail);
}

void windowsCrlfInput()
{
    Session session;
    const std::string output =
        session.run("SET name MiniRedis\r\nGET name\r\nSET empty \r\nEXISTS name\r\n\r\nSIZE\r\n");
    CHECK(output == transcript({"OK\n", "MiniRedis\n", "OK\n", "1\n"}, kPrompt + kPrompt + "2\n" + kEofTail));
    // The '\r' must not leak into stored keys or values.
    CHECK(session.storage.get("name") == "MiniRedis");
    CHECK(session.storage.get("empty") == "");
    CHECK(!session.storage.exists("name\r"));
    // A CRLF EXIT still exits.
    Session other;
    CHECK(other.run("EXIT\r\nSET a 1\r\n") == transcript({"Exiting MiniRedis.\n"}, ""));
    CHECK(other.storage.size() == 0);
}

} // namespace

int main()
{
    const std::vector<std::pair<const char*, std::function<void()>>> tests = {
        {"welcome message and prompt", welcomeMessageAndPrompt},
        {"SET followed by GET", setThenGet},
        {"GET for a missing key", getMissingKey},
        {"DELETE and EXISTS", deleteAndExists},
        {"SIZE", sizeCommand},
        {"CLEAR", clearCommand},
        {"HELP", help},
        {"invalid command handling", invalidCommands},
        {"empty input", emptyInput},
        {"whitespace-only input", whitespaceOnlyInput},
        {"multiple commands in sequence", multipleCommandsInSequence},
        {"EXIT stops processing subsequent commands", exitStopsProcessing},
        {"EOF terminates gracefully", eofTerminatesGracefully},
        {"Windows-style CRLF input", windowsCrlfInput},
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
