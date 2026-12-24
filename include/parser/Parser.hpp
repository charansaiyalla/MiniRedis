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
    EXPIRE,
    TTL,
    PERSIST,
    CLUSTER,
};

// A syntactically valid command. arguments holds exactly the operands the
// command takes: SET -> {key, value} or {key, value, "EX", seconds};
// GET/DELETE/EXISTS/INCR/DECR/TTL/PERSIST -> {key}; EXPIRE -> {key, seconds};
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
// parse() is const and uses no shared mutable state, so it may be called from
// several threads at once.
class Parser {
public:
    [[nodiscard]] ParseResult parse(const std::string& input) const;

    // Builds a Command from a command that is already split into arguments,
    // name first (as a RESP request carries it). Every argument is taken
    // verbatim, so keys and values may contain spaces, line breaks or any
    // other bytes, and values may be empty: there is nothing to split.
    // The name is matched case-insensitively and the argument count is
    // checked against the same rules as parse(), with the same messages.
    // For SET with four arguments, an "EX" in any case is normalised to "EX";
    // any other third argument is left for the CommandProcessor to reject.
    [[nodiscard]] ParseResult parseArguments(std::vector<std::string> arguments) const;
};

} // namespace miniredis::parser
