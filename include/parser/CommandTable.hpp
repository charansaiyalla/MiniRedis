#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <string_view>

#include "parser/Parser.hpp"

namespace miniredis::parser {

// The shape of a command's arguments. Shared by the Parser (to split and
// check input), the CommandProcessor (to validate Commands defensively) and
// the HELP / COMMANDS output, so the rules exist in exactly one place.
enum class ArgumentRule {
    None,           // no arguments:                PING
    Key,            // exactly one key:             GET key
    KeyAndValue,    // key + rest of line as value: SET key value [EX seconds]
    KeyAndArgument, // a key and one more word:     EXPIRE key seconds
    Keys,           // one or more keys:            MGET key [key ...]
    KeyValuePairs,  // one or more key-value pairs: MSET key value [key value ...]
    Subcommand,     // a subcommand and its words:  CLUSTER INFO
};

// Everything MiniRedis knows about one command.
struct CommandInfo {
    std::string_view name;    // canonical upper-case spelling
    CommandType type;
    ArgumentRule rule;
    std::string_view usage;   // e.g. "MGET key [key ...]"
    std::string_view summary; // one-line description for HELP
    // True if the command can change stored data (persistence makes these
    // durable; read-only access refuses them).
    bool writes = false;
};

// Every supported command, in the order HELP and COMMANDS list them.
[[nodiscard]] std::span<const CommandInfo> commandTable();

// Looks a command up by name, case-insensitively. nullptr if unknown.
[[nodiscard]] const CommandInfo* findCommand(std::string_view name);

// Looks a command up by type. nullptr for a value outside the enumeration
// (only reachable through a bad cast).
[[nodiscard]] const CommandInfo* findCommand(CommandType type);

// Checks an argument count against a rule. Returns an empty string if it is
// valid, otherwise the expectation for an error message, e.g. "1",
// "at least 1" or "an even number, at least 2".
[[nodiscard]] std::string describeArgumentMismatch(ArgumentRule rule, std::size_t count);

// True if the rule's arguments start with keys that must be non-empty, and
// which positions those are: Key/KeyAndValue/KeyAndArgument -> {0};
// Keys -> every one;
// KeyValuePairs -> every even position.
[[nodiscard]] bool isKeyPosition(ArgumentRule rule, std::size_t position);

} // namespace miniredis::parser
