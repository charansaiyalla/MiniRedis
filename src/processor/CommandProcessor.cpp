#include "processor/CommandProcessor.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace miniredis::processor {

namespace {

using miniredis::parser::Command;
using miniredis::parser::CommandType;

constexpr std::string_view kNil = "(nil)";

constexpr std::string_view kHelpText =
    "Available commands (command names are case-insensitive):\n"
    "  SET key value   Store value under key, replacing any existing value.\n"
    "  GET key         Return the value stored under key, or (nil) if missing.\n"
    "  DELETE key      Remove key. Returns 1 if it was removed, 0 if missing.\n"
    "  EXISTS key      Returns 1 if key exists, 0 otherwise.\n"
    "  SIZE            Return the number of stored keys.\n"
    "  CLEAR           Remove all keys.\n"
    "  HELP            Show this help message.\n"
    "  EXIT            Quit MiniRedis.";

CommandResult success(std::string message)
{
    return {CommandStatus::SUCCESS, std::move(message)};
}

CommandResult error(std::string message)
{
    return {CommandStatus::ERROR, std::move(message)};
}

std::string_view commandName(CommandType type)
{
    switch (type) {
    case CommandType::SET:    return "SET";
    case CommandType::GET:    return "GET";
    case CommandType::DELETE: return "DELETE";
    case CommandType::EXISTS: return "EXISTS";
    case CommandType::SIZE:   return "SIZE";
    case CommandType::CLEAR:  return "CLEAR";
    case CommandType::HELP:   return "HELP";
    case CommandType::EXIT:   return "EXIT";
    }
    return "UNKNOWN";
}

// Number of arguments each command requires, or nullopt for a CommandType
// value outside the enumeration (only reachable via a bad cast).
std::optional<std::size_t> expectedArgumentCount(CommandType type)
{
    switch (type) {
    case CommandType::SET:
        return 2;
    case CommandType::GET:
    case CommandType::DELETE:
    case CommandType::EXISTS:
        return 1;
    case CommandType::SIZE:
    case CommandType::CLEAR:
    case CommandType::HELP:
    case CommandType::EXIT:
        return 0;
    }
    return std::nullopt;
}

// Checks argument count and, for key-taking commands, that the key is
// non-empty. Returns an ERROR result if the command is malformed.
//
// Empty keys are rejected here rather than by catching the
// std::invalid_argument StorageEngine would throw: it is an expected input
// problem, not an exceptional one, and checking first keeps execute() free of
// try/catch.
std::optional<CommandResult> validate(const Command& command)
{
    const std::optional<std::size_t> expected = expectedArgumentCount(command.type);
    if (!expected) {
        return error("Unknown command type.");
    }

    const std::string name(commandName(command.type));
    const std::size_t actual = command.arguments.size();
    if (actual != *expected) {
        return error("Wrong number of arguments for " + name + ": expected " +
                     std::to_string(*expected) + ", got " + std::to_string(actual) + '.');
    }

    if (*expected > 0 && command.arguments.front().empty()) {
        return error(name + " requires a non-empty key.");
    }
    return std::nullopt;
}

} // namespace

CommandProcessor::CommandProcessor(miniredis::storage::StorageEngine& storage)
    : storage_(storage)
{
}

CommandResult CommandProcessor::execute(const Command& command)
{
    if (auto problem = validate(command)) {
        return std::move(*problem);
    }

    // From here on the argument count is known to be correct, so indexing
    // the arguments vector is safe.
    const auto& args = command.arguments;

    switch (command.type) {
    case CommandType::SET:
        storage_.set(args[0], args[1]);
        return success("OK");

    case CommandType::GET:
        // An empty stored value comes back as an engaged optional holding "",
        // so it is reported as "" and never confused with a missing key.
        // Not const, so the string returned by get() can be moved into the
        // result instead of being copied a second time.
        if (auto value = storage_.get(args[0])) {
            return success(std::move(*value));
        }
        return success(std::string(kNil));

    case CommandType::DELETE:
        return success(storage_.remove(args[0]) ? "1" : "0");

    case CommandType::EXISTS:
        return success(storage_.exists(args[0]) ? "1" : "0");

    case CommandType::SIZE:
        return success(std::to_string(storage_.size()));

    case CommandType::CLEAR:
        storage_.clear();
        return success("OK");

    case CommandType::HELP:
        return success(std::string(kHelpText));

    case CommandType::EXIT:
        return {CommandStatus::EXIT, "Exiting MiniRedis."};
    }

    // Unreachable: validate() already rejected values outside the enum.
    return error("Unknown command type.");
}

} // namespace miniredis::processor
