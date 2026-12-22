#include "server/MiniRedisService.hpp"

#include <algorithm>
#include <variant>

namespace miniredis::server {

using miniredis::parser::Command;
using miniredis::parser::ParseError;
using miniredis::processor::CommandResult;
using miniredis::processor::CommandStatus;

MiniRedisService::MiniRedisService() : MiniRedisService(std::nullopt) {}

MiniRedisService::MiniRedisService(std::optional<std::size_t> maxMemoryBytes)
    : processor_(storage_), expiry_(storage_)
{
    // processor_ refers to storage_; members are initialised in declaration
    // order (storage_ before processor_), so the reference is valid.
    storage_.setMaxMemory(maxMemoryBytes);
}

CommandResult MiniRedisService::execute(const std::string& commandLine)
{
    // Same two steps as CLI::handleLine: parse, then execute. No lock here:
    // the parser is stateless and the command is one atomic engine call.
    const auto parsed = parser_.parse(commandLine);
    if (const auto* error = std::get_if<ParseError>(&parsed)) {
        return {CommandStatus::ERROR, error->message};
    }
    return processor_.execute(std::get<Command>(parsed));
}

KeyListing MiniRedisService::listKeys(std::size_t limit) const
{
    // One engine call: a consistent snapshot. Sorting and trimming work on
    // the private copy, outside the engine's lock.
    std::vector<std::pair<std::string, std::string>> all = storage_.entries();
    KeyListing listing;
    listing.total = all.size();
    const std::size_t kept = std::min(limit, all.size());
    const auto byKey = [](const auto& a, const auto& b) { return a.first < b.first; };
    std::partial_sort(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(kept), all.end(), byKey);
    all.resize(kept);
    listing.truncated = kept < listing.total;
    listing.entries = std::move(all);
    return listing;
}

Stats MiniRedisService::stats() const
{
    Stats result;
    {
        // One engine call, so all figures describe the same moment.
        const auto engine = storage_.stats();
        result.keys = engine.keys;
        result.dataBytes = engine.dataBytes;
        result.estimatedMemoryBytes = engine.memoryBytes;
        result.maxMemoryBytes = engine.maxMemoryBytes;
        result.expiringKeys = engine.expiringKeys;
        result.expiredKeys = engine.expiredKeys;
        result.evictedKeys = engine.evictedKeys;
    }
    result.processMemoryBytes = processMemoryBytes();
    return result;
}

} // namespace miniredis::server
