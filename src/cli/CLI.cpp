#include "cli/CLI.hpp"

#include <algorithm>
#include <cctype>
#include <istream>
#include <ostream>
#include <string>
#include <variant>

namespace miniredis::cli {

namespace {

using miniredis::parser::Command;
using miniredis::parser::ParseError;
using miniredis::parser::ParseResult;
using miniredis::processor::CommandResult;
using miniredis::processor::CommandStatus;

constexpr const char* kPrompt = "miniredis> ";

// Removes one trailing '\r' left behind when CRLF input is read with
// std::getline (which only strips '\n'). Without this, the '\r' would end up
// inside keys and SET values.
void stripTrailingCarriageReturn(std::string& line)
{
    if (!line.empty() && line.back() == '\r') {
        line.pop_back();
    }
}

bool isBlank(const std::string& line)
{
    return std::all_of(line.begin(), line.end(), [](char c) {
        return std::isspace(static_cast<unsigned char>(c)) != 0;
    });
}

} // namespace

CLI::CLI(miniredis::parser::Parser& parser,
         miniredis::processor::CommandProcessor& processor,
         std::istream& input,
         std::ostream& output)
    : parser_(parser), processor_(processor), input_(input), output_(output)
{
}

void CLI::run()
{
    output_ << "MiniRedis - In-Memory Key-Value Store\n"
            << "Type HELP for available commands.\n";

    std::string line;
    while (true) {
        // Flush so the prompt is visible before we block waiting for input.
        output_ << kPrompt << std::flush;

        if (!std::getline(input_, line)) {
            // EOF (e.g. Ctrl+D / Ctrl+Z or end of piped input): end the
            // prompt line so the caller's next output starts cleanly.
            output_ << '\n';
            return;
        }

        stripTrailingCarriageReturn(line);
        if (isBlank(line)) {
            continue;
        }
        if (!handleLine(line)) {
            return;
        }
    }
}

bool CLI::handleLine(const std::string& line)
{
    const ParseResult parsed = parser_.parse(line);
    if (const auto* error = std::get_if<ParseError>(&parsed)) {
        output_ << "Error: " << error->message << '\n';
        return true;
    }

    const CommandResult result = processor_.execute(std::get<Command>(parsed));
    switch (result.status) {
    case CommandStatus::SUCCESS:
        output_ << result.message << '\n';
        return true;
    case CommandStatus::ERROR:
        // Processor errors are reported the same way as parse errors.
        output_ << "Error: " << result.message << '\n';
        return true;
    case CommandStatus::EXIT:
        output_ << result.message << '\n';
        return false;
    }
    return true;
}

} // namespace miniredis::cli
