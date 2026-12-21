#include "parser/Parser.hpp"

#include <cctype>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "parser/CommandTable.hpp"

namespace miniredis::parser {

namespace {

// <cctype> functions are undefined for negative char values (e.g. UTF-8
// bytes when char is signed), so always go through unsigned char.
bool isSpace(char c)
{
    return std::isspace(static_cast<unsigned char>(c)) != 0;
}

// Walks the input left to right, handing out whitespace-separated tokens.
// Positions are tracked so SET can take the raw remainder as its value.
class Scanner {
public:
    explicit Scanner(std::string_view input) : input_(input) {}

    void skipSpaces()
    {
        while (pos_ < input_.size() && isSpace(input_[pos_])) {
            ++pos_;
        }
    }

    // Skips leading whitespace, then returns the next token (empty if none).
    std::string_view nextToken()
    {
        skipSpaces();
        const std::size_t start = pos_;
        while (pos_ < input_.size() && !isSpace(input_[pos_])) {
            ++pos_;
        }
        return input_.substr(start, pos_ - start);
    }

    [[nodiscard]] bool atEnd() const { return pos_ >= input_.size(); }

    // Consumes exactly one character (the separator) and returns everything
    // after it verbatim.
    std::string_view restAfterSeparator()
    {
        ++pos_;
        const std::string_view rest = input_.substr(pos_);
        pos_ = input_.size();
        return rest;
    }

private:
    std::string_view input_;
    std::size_t pos_ = 0;
};

ParseError usageError(const CommandInfo& info, std::string_view problem)
{
    std::string message(problem);
    message += " Usage: ";
    message += info.usage;
    return ParseError{std::move(message)};
}

ParseResult parseSet(const CommandInfo& info, Scanner& scanner)
{
    const std::string_view key = scanner.nextToken();
    if (key.empty()) {
        return usageError(info, "SET requires a key and a value.");
    }
    // The value is everything after the single separator that follows the
    // key, kept byte-for-byte. Extra spaces belong to the value rather than
    // being collapsed, so "SET k  v" stores " v" and "SET k " stores "".
    if (scanner.atEnd()) {
        return usageError(info, "SET requires a value after the key.");
    }
    const std::string_view value = scanner.restAfterSeparator();
    // Built element by element rather than from a braced list: the elements
    // of an initializer_list are const, so the vector would have to copy each
    // string a second time. emplace_back constructs each one once, in place.
    std::vector<std::string> arguments;
    arguments.reserve(2);
    arguments.emplace_back(key);
    arguments.emplace_back(value);
    return Command{info.type, std::move(arguments)};
}

// Every command except SET: the arguments are the whitespace-separated
// tokens after the name, so they are never empty and never contain
// whitespace. Their number is checked against the command's ArgumentRule.
ParseResult parseTokens(const CommandInfo& info, Scanner& scanner)
{
    std::vector<std::string> arguments;
    for (std::string_view token = scanner.nextToken(); !token.empty();
         token = scanner.nextToken()) {
        arguments.emplace_back(token);
    }

    const std::string expected = describeArgumentMismatch(info.rule, arguments.size());
    if (!expected.empty()) {
        std::string problem = "Wrong number of arguments for ";
        problem += info.name;
        problem += ": expected ";
        problem += expected;
        problem += ", got ";
        problem += std::to_string(arguments.size());
        problem += '.';
        return usageError(info, problem);
    }
    return Command{info.type, std::move(arguments)};
}

} // namespace

ParseResult Parser::parse(const std::string& input) const
{
    Scanner scanner(input);

    const std::string_view name = scanner.nextToken();
    if (name.empty()) {
        return ParseError{"Empty command. Type HELP for a list of commands."};
    }

    const CommandInfo* info = findCommand(name);
    if (info == nullptr) {
        std::string message = "Unknown command '";
        message += name;
        message += "'. Type HELP for a list of commands.";
        return ParseError{std::move(message)};
    }

    if (info->rule == ArgumentRule::KeyAndValue) {
        return parseSet(*info, scanner);
    }
    return parseTokens(*info, scanner);
}

} // namespace miniredis::parser
