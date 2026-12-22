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

bool isExKeyword(std::string_view word)
{
    return word.size() == 2 && (word[0] == 'E' || word[0] == 'e') && (word[1] == 'X' || word[1] == 'x');
}

// Result of looking for a trailing "EX <seconds>" in SET's raw value text.
struct ExpiryOption {
    bool matched = false;
    std::string_view value;   // the text before EX, without the spaces before EX
    std::string_view seconds; // the word after EX
};

// Matches text ending in: <whitespace> EX <whitespace> <word> [whitespace].
// EX may also be the very first word (then value is empty, which the caller
// rejects). Works backwards, so whitespace inside the value is untouched.
ExpiryOption splitExpiryOption(std::string_view text)
{
    std::size_t end = text.size();
    while (end > 0 && isSpace(text[end - 1])) {
        --end;
    }
    std::size_t start = end;
    while (start > 0 && !isSpace(text[start - 1])) {
        --start;
    }
    if (start == end || start == 0) {
        return {}; // fewer than two words
    }
    const std::string_view seconds = text.substr(start, end - start);

    std::size_t exEnd = start;
    while (exEnd > 0 && isSpace(text[exEnd - 1])) {
        --exEnd;
    }
    std::size_t exStart = exEnd;
    while (exStart > 0 && !isSpace(text[exStart - 1])) {
        --exStart;
    }
    if (!isExKeyword(text.substr(exStart, exEnd - exStart))) {
        return {};
    }

    std::size_t valueEnd = exStart;
    while (valueEnd > 0 && isSpace(text[valueEnd - 1])) {
        --valueEnd;
    }
    return {true, text.substr(0, valueEnd), seconds};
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

    // The EX option: a line whose last two words are "EX <seconds>" sets a
    // TTL, and the value is the text before them. Anything else is a plain
    // value, exactly as before. The seconds word is checked by the
    // CommandProcessor, so "SET k v EX abc" is an error rather than a value.
    const auto option = splitExpiryOption(value);
    if (option.matched && option.value.empty()) {
        return usageError(info, "SET requires a value before EX.");
    }

    // Built element by element rather than from a braced list: the elements
    // of an initializer_list are const, so the vector would have to copy each
    // string a second time. emplace_back constructs each one once, in place.
    std::vector<std::string> arguments;
    arguments.reserve(option.matched ? 4 : 2);
    arguments.emplace_back(key);
    if (option.matched) {
        arguments.emplace_back(option.value);
        arguments.emplace_back("EX");
        arguments.emplace_back(option.seconds);
    } else {
        arguments.emplace_back(value);
    }
    return Command{info.type, std::move(arguments)};
}

std::string unknownCommandMessage(std::string_view name)
{
    std::string message = "Unknown command '";
    message += name;
    message += "'. Type HELP for a list of commands.";
    return message;
}

constexpr std::string_view kEmptyCommandMessage = "Empty command. Type HELP for a list of commands.";

// Checks an argument count against the command's ArgumentRule.
ParseResult checkedCommand(const CommandInfo& info, std::vector<std::string> arguments)
{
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
    return checkedCommand(info, std::move(arguments));
}

} // namespace

ParseResult Parser::parse(const std::string& input) const
{
    Scanner scanner(input);

    const std::string_view name = scanner.nextToken();
    if (name.empty()) {
        return ParseError{std::string(kEmptyCommandMessage)};
    }

    const CommandInfo* info = findCommand(name);
    if (info == nullptr) {
        return ParseError{unknownCommandMessage(name)};
    }

    if (info->rule == ArgumentRule::KeyAndValue) {
        return parseSet(*info, scanner);
    }
    return parseTokens(*info, scanner);
}

ParseResult Parser::parseArguments(std::vector<std::string> arguments) const
{
    if (arguments.empty()) {
        return ParseError{std::string(kEmptyCommandMessage)};
    }
    const CommandInfo* info = findCommand(arguments.front());
    if (info == nullptr) {
        // The name may hold any bytes; show at most 64 of them, so a huge or
        // binary "name" cannot make a huge error message.
        std::string shown = arguments.front().substr(0, 64);
        for (char& c : shown) {
            if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) {
                c = '?';
            }
        }
        return ParseError{unknownCommandMessage(shown)};
    }
    arguments.erase(arguments.begin());
    if (info->rule == ArgumentRule::KeyAndValue && arguments.size() == 4 && isExKeyword(arguments[2])) {
        arguments[2] = "EX";
    }
    return checkedCommand(*info, std::move(arguments));
}

} // namespace miniredis::parser
