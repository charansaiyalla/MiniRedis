#pragma once

#include <string>
#include <variant>
#include <vector>

namespace miniredis::parser {

// The commands MiniRedis understands. Names in user input are matched
// case-insensitively; parser/CommandTable.hpp lists their names, syntax and
// argument rules.
enum class CommandType {
    SET,
    GET,
    DELETE,
    EXISTS,
    SIZE,
    CLEAR,
    HELP,
    EXIT,
    PING,
    INCR,
    DECR,
    MGET,
    MSET,
    DBSIZE,
    FLUSHDB,
    INFO,
    COMMANDS,
    QUIT,
};

// A syntactically valid command. arguments holds exactly the operands the
// command takes: SET -> {key, value}; GET/DELETE/EXISTS/INCR/DECR -> {key};
// MGET -> {key, key, ...}; MSET -> {key, value, key, value, ...};
// others -> {}.
struct Command {
    CommandType type;
    std::vector<std::string> arguments;

    bool operator==(const Command&) const = default;
};

// Why an input line could not be parsed. message is human-readable and
// suitable for showing to the user as-is.
struct ParseError {
    std::string message;

    bool operator==(const ParseError&) const = default;
};

using ParseResult = std::variant<Command, ParseError>;

// Converts one line of raw input into a Command or a ParseError.
//
// Stateless and side-effect free: it does not execute commands, touch the
// storage engine or perform I/O. Ordinary invalid input (unknown commands,
// wrong argument counts, blank lines) yields a ParseError, never an exception.
class Parser {
public:
    [[nodiscard]] ParseResult parse(const std::string& input) const;
};

} // namespace miniredis::parser
