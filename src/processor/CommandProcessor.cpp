#include "processor/CommandProcessor.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "parser/CommandTable.hpp"

#ifndef MINIREDIS_VERSION
#define MINIREDIS_VERSION "unknown"
#endif

namespace miniredis::processor {

namespace {

using miniredis::parser::Command;
using miniredis::parser::CommandInfo;
using miniredis::parser::CommandType;
using miniredis::storage::IncrementError;
using miniredis::storage::IncrementResult;

constexpr std::string_view kNil = "(nil)";

CommandResult success(std::string message)
{
    return {CommandStatus::SUCCESS, std::move(message)};
}

CommandResult error(std::string message)
{
    return {CommandStatus::ERROR, std::move(message)};
}

// HELP: one line per command from the shared table, the usage padded so the
// descriptions line up.
std::string helpText()
{
    const auto table = miniredis::parser::commandTable();
    std::size_t width = 0;
    for (const CommandInfo& info : table) {
        width = std::max(width, info.usage.size());
    }
    std::string text = "Available commands (command names are case-insensitive):";
    for (const CommandInfo& info : table) {
        text += "\n  ";
        text += info.usage;
        text.append(width - info.usage.size() + 3, ' ');
        text += info.summary;
    }
    return text;
}

// COMMANDS: the usage line of every command, from the same table.
std::string commandList()
{
    std::string text;
    for (const CommandInfo& info : miniredis::parser::commandTable()) {
        if (!text.empty()) {
            text += '\n';
        }
        text += info.usage;
    }
    return text;
}

// INCR/DECR: the new value, or the reason nothing was changed.
CommandResult incrementResult(const IncrementResult& result)
{
    if (const auto* value = std::get_if<std::int64_t>(&result)) {
        return success(std::to_string(*value));
    }
    switch (std::get<IncrementError>(result)) {
    case IncrementError::NotAnInteger:
        return error("Value is not an integer or is out of range.");
    case IncrementError::Overflow:
        return error("Increment or decrement would overflow.");
    }
    return error("Unknown increment error.");
}

// Checks the argument count against the command's rule (from the shared
// command table) and that every key is non-empty. Returns an ERROR result if
// the command is malformed.
//
// Empty keys are rejected here rather than by catching the
// std::invalid_argument StorageEngine would throw: it is an expected input
// problem, not an exceptional one, and checking first keeps execute() free of
// try/catch.
std::optional<CommandResult> validate(const Command& command)
{
    const CommandInfo* info = miniredis::parser::findCommand(command.type);
    if (info == nullptr) {
        return error("Unknown command type.");
    }

    const std::string name(info->name);
    const std::size_t actual = command.arguments.size();
    const std::string expected = miniredis::parser::describeArgumentMismatch(info->rule, actual);
    if (!expected.empty()) {
        return error("Wrong number of arguments for " + name + ": expected " + expected + ", got " +
                     std::to_string(actual) + '.');
    }

    for (std::size_t i = 0; i < actual; ++i) {
        if (miniredis::parser::isKeyPosition(info->rule, i) && command.arguments[i].empty()) {
            return error(name + " requires a non-empty key.");
        }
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
    case CommandType::DBSIZE:
        return success(std::to_string(storage_.size()));

    case CommandType::CLEAR:
    case CommandType::FLUSHDB:
        storage_.clear();
        return success("OK");

    case CommandType::HELP:
        return success(helpText());

    case CommandType::EXIT:
        return {CommandStatus::EXIT, "Exiting MiniRedis."};

    case CommandType::QUIT:
        // Ends the requesting session. In the native CLI the session is the
        // whole program, so this stops it like EXIT; a server keeps running
        // for its other clients.
        return {CommandStatus::EXIT, "Session closed."};

    case CommandType::PING:
        return success("PONG");

    case CommandType::INCR:
        return incrementResult(storage_.incrementBy(args[0], 1));

    case CommandType::DECR:
        return incrementResult(storage_.incrementBy(args[0], -1));

    case CommandType::MGET: {
        // One numbered line per requested key, in the order given. A missing
        // key shows (nil); an empty value shows nothing after "N) ".
        std::string text;
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (i > 0) {
                text += '\n';
            }
            text += std::to_string(i + 1);
            text += ") ";
            if (const auto value = storage_.get(args[i])) {
                text += *value;
            } else {
                text += kNil;
            }
        }
        return success(std::move(text));
    }

    case CommandType::MSET: {
        std::vector<std::pair<std::string, std::string>> pairs;
        pairs.reserve(args.size() / 2);
        for (std::size_t i = 0; i + 1 < args.size(); i += 2) {
            pairs.emplace_back(args[i], args[i + 1]);
        }
        // All keys were validated above; setMany checks again before writing.
        storage_.setMany(pairs);
        return success("OK");
    }

    case CommandType::INFO: {
        // Only figures the engine really has; the memory figure is labelled
        // as an estimate in its field name.
        const auto memory = storage_.memoryEstimate();
        std::string text = "name:MiniRedis\nversion:";
        text += MINIREDIS_VERSION;
        text += "\nkeys:" + std::to_string(storage_.size());
        text += "\ndata_bytes:" + std::to_string(memory.dataBytes);
        text += "\nestimated_memory_bytes:" + std::to_string(memory.estimatedBytes);
        text += "\ncommands:" + std::to_string(miniredis::parser::commandTable().size());
        return success(std::move(text));
    }

    case CommandType::COMMANDS:
        return success(commandList());
    }

    // Unreachable: validate() already rejected values outside the enum.
    return error("Unknown command type.");
}

} // namespace miniredis::processor
