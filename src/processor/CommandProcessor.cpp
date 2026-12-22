#include "processor/CommandProcessor.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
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
using miniredis::storage::StorageEngine;
using miniredis::storage::TtlStatus;

constexpr std::string_view kNil = "(nil)";

// Parses an expiry argument (EXPIRE key seconds, SET ... EX seconds): a
// base-10 whole number from 1 to StorageEngine::kMaxTtl seconds, nothing
// else. Zero and negative values are rejected rather than deleting the key,
// so a mistyped number never destroys data.
std::optional<std::chrono::seconds> parseTtlSeconds(const std::string& text)
{
    std::int64_t value = 0;
    const char* const end = text.data() + text.size();
    const auto [ptr, error] = std::from_chars(text.data(), end, value);
    if (text.empty() || error != std::errc{} || ptr != end || value < 1 ||
        value > StorageEngine::kMaxTtl.count()) {
        return std::nullopt;
    }
    return std::chrono::seconds{value};
}

std::string invalidTtlMessage()
{
    return "Invalid expire time: must be a whole number of seconds from 1 to " +
           std::to_string(StorageEngine::kMaxTtl.count()) + '.';
}

// used / limit as a percentage with one decimal ("12.5"), in integer
// arithmetic so the output never depends on locale or float formatting.
// Truncated, not rounded: 99.96 % shows as 99.9 rather than 100.0.
std::string percentText(std::size_t used, std::size_t limit)
{
    const auto tenths = static_cast<std::uint64_t>(used) * 1000U / static_cast<std::uint64_t>(limit);
    return std::to_string(tenths / 10U) + '.' + std::to_string(tenths % 10U);
}

std::string memoryLimitMessage(const miniredis::storage::MemoryLimitError& e)
{
    return "Out of memory: this write needs an estimated " + std::to_string(e.needed()) +
           " bytes, more than max_memory_bytes (" + std::to_string(e.limit()) +
           ") even after evicting every other key. Nothing was changed.";
}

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
    // A write the memory limit cannot accommodate is an expected outcome,
    // reported like any other refused command. The engine guarantees it
    // changed nothing.
    try {
        return dispatch(command);
    } catch (const miniredis::storage::MemoryLimitError& e) {
        return error(memoryLimitMessage(e));
    }
}

CommandResult CommandProcessor::dispatch(const Command& command)
{
    // From here on the argument count is known to be correct, so indexing
    // the arguments vector is safe.
    const auto& args = command.arguments;

    switch (command.type) {
    case CommandType::SET:
        if (args.size() == 4) {
            // SET key value EX seconds. Everything is checked before the
            // write, so a bad option never creates or changes the key.
            if (args[2] != "EX") {
                return error("Unknown SET option '" + args[2] + "'. Usage: SET key value [EX seconds]");
            }
            const auto ttl = parseTtlSeconds(args[3]);
            if (!ttl) {
                return error(invalidTtlMessage());
            }
            storage_.set(args[0], args[1], *ttl);
            return success("OK");
        }
        storage_.set(args[0], args[1]);
        return success("OK");

    case CommandType::EXPIRE: {
        const auto ttl = parseTtlSeconds(args[1]);
        if (!ttl) {
            return error(invalidTtlMessage());
        }
        return success(storage_.expire(args[0], *ttl) ? "1" : "0");
    }

    case CommandType::TTL: {
        const auto info = storage_.ttl(args[0]);
        switch (info.status) {
        case TtlStatus::Missing:
            return success("-2");
        case TtlStatus::NoExpiry:
            return success("-1");
        case TtlStatus::Expiring:
            // Rounded up: a key that still exists always reports at least 1,
            // and right after EXPIRE k 60 it reports 60.
            return success(std::to_string(std::chrono::ceil<std::chrono::seconds>(info.remaining).count()));
        }
        return error("Unknown TTL status.");
    }

    case CommandType::PERSIST:
        return success(storage_.persist(args[0]) ? "1" : "0");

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
        // key shows (nil); an empty value shows nothing after "N) ". All
        // values are read in one engine call, so they belong together even
        // while other threads write.
        const auto values = storage_.getMany(args);
        std::string text;
        for (std::size_t i = 0; i < values.size(); ++i) {
            if (i > 0) {
                text += '\n';
            }
            text += std::to_string(i + 1);
            text += ") ";
            if (values[i]) {
                text += *values[i];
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
        // Only figures the engine really tracks, read in one stats() call so
        // they belong together. Memory figures are estimates, as their field
        // names say; see StorageEngine::memoryUsage.
        const auto stats = storage_.stats();
        std::string text = "name:MiniRedis\nversion:";
        text += MINIREDIS_VERSION;
        text += "\nkeys:" + std::to_string(stats.keys);
        text += "\nexpiring_keys:" + std::to_string(stats.expiringKeys);
        text += "\nexpired_keys:" + std::to_string(stats.expiredKeys);
        text += "\nevicted_keys:" + std::to_string(stats.evictedKeys);
        text += "\ndata_bytes:" + std::to_string(stats.dataBytes);
        text += "\nestimated_memory_bytes:" + std::to_string(stats.memoryBytes);
        // 0 means no limit.
        text += "\nmax_memory_bytes:" + std::to_string(stats.maxMemoryBytes.value_or(0));
        if (stats.maxMemoryBytes) {
            text += "\nmemory_usage_percent:" + percentText(stats.memoryBytes, *stats.maxMemoryBytes);
        }
        text += "\neviction_policy:lru";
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
