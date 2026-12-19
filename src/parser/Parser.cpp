#include "parser/Parser.hpp"

#include <array>
#include <cctype>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace miniredis::parser {

namespace {

struct CommandSpec {
    std::string_view name; // canonical upper-case spelling
    CommandType type;
    std::string_view usage;
};

constexpr std::array<CommandSpec, 8> kCommands{{
    {"SET", CommandType::SET, "SET key value"},
    {"GET", CommandType::GET, "GET key"},
    {"DELETE", CommandType::DELETE, "DELETE key"},
    {"EXISTS", CommandType::EXISTS, "EXISTS key"},
    {"SIZE", CommandType::SIZE, "SIZE"},
    {"CLEAR", CommandType::CLEAR, "CLEAR"},
    {"HELP", CommandType::HELP, "HELP"},
    {"EXIT", CommandType::EXIT, "EXIT"},
}};

// <cctype> functions are undefined for negative char values (e.g. UTF-8
// bytes when char is signed), so always go through unsigned char.
bool isSpace(char c)
{
    return std::isspace(static_cast<unsigned char>(c)) != 0;
}

char toUpper(char c)
{
    return static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
}

std::string toUpper(std::string_view text)
{
    std::string result(text);
    for (char& c : result) {
        c = toUpper(c);
    }
    return result;
}

const CommandSpec* findCommand(std::string_view name)
{
    const std::string upper = toUpper(name);
    for (const CommandSpec& spec : kCommands) {
        if (spec.name == upper) {
            return &spec;
        }
    }
    return nullptr;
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

ParseError usageError(const CommandSpec& spec, std::string_view problem)
{
    std::string message(problem);
    message += " Usage: ";
    message += spec.usage;
    return ParseError{std::move(message)};
}

ParseResult parseSet(const CommandSpec& spec, Scanner& scanner)
{
    const std::string_view key = scanner.nextToken();
    if (key.empty()) {
        return usageError(spec, "SET requires a key and a value.");
    }
    // The value is everything after the single separator that follows the
    // key, kept byte-for-byte. Extra spaces belong to the value rather than
    // being collapsed, so "SET k  v" stores " v" and "SET k " stores "".
    if (scanner.atEnd()) {
        return usageError(spec, "SET requires a value after the key.");
    }
    const std::string_view value = scanner.restAfterSeparator();
    // Built element by element rather than from a braced list: the elements
    // of an initializer_list are const, so the vector would have to copy each
    // string a second time. emplace_back constructs each one once, in place.
    std::vector<std::string> arguments;
    arguments.reserve(2);
    arguments.emplace_back(key);
    arguments.emplace_back(value);
    return Command{spec.type, std::move(arguments)};
}

ParseResult parseFixedArity(const CommandSpec& spec, Scanner& scanner, std::size_t expected)
{
    std::vector<std::string> arguments;
    for (std::string_view token = scanner.nextToken(); !token.empty();
         token = scanner.nextToken()) {
        arguments.emplace_back(token);
    }

    if (arguments.size() != expected) {
        std::string problem = "Wrong number of arguments for ";
        problem += spec.name;
        problem += ": expected ";
        problem += std::to_string(expected);
        problem += ", got ";
        problem += std::to_string(arguments.size());
        problem += '.';
        return usageError(spec, problem);
    }
    return Command{spec.type, std::move(arguments)};
}

} // namespace

ParseResult Parser::parse(const std::string& input) const
{
    Scanner scanner(input);

    const std::string_view name = scanner.nextToken();
    if (name.empty()) {
        return ParseError{"Empty command. Type HELP for a list of commands."};
    }

    const CommandSpec* spec = findCommand(name);
    if (spec == nullptr) {
        std::string message = "Unknown command '";
        message += name;
        message += "'. Type HELP for a list of commands.";
        return ParseError{std::move(message)};
    }

    switch (spec->type) {
    case CommandType::SET:
        return parseSet(*spec, scanner);
    case CommandType::GET:
    case CommandType::DELETE:
    case CommandType::EXISTS:
        return parseFixedArity(*spec, scanner, 1);
    case CommandType::SIZE:
    case CommandType::CLEAR:
    case CommandType::HELP:
    case CommandType::EXIT:
        return parseFixedArity(*spec, scanner, 0);
    }
    // Unreachable: every enumerator is handled above (and -Wswitch checks it).
    return ParseError{"Internal parser error: unhandled command."};
}

} // namespace miniredis::parser
