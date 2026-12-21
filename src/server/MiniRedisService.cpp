#include "server/MiniRedisService.hpp"

#include <algorithm>
#include <variant>

namespace miniredis::server {

using miniredis::parser::Command;
using miniredis::parser::ParseError;
using miniredis::processor::CommandResult;
using miniredis::processor::CommandStatus;

MiniRedisService::MiniRedisService() : processor_(storage_)
{
    // processor_ refers to storage_; members are initialised in declaration
    // order (storage_ before processor_), so the reference is valid.
}

CommandResult MiniRedisService::execute(const std::string& commandLine)
{
    const std::lock_guard lock(mutex_);
    // Same two steps as CLI::handleLine: parse, then execute. The parser
    // never touches storage, but it runs under the lock too so a command is
    // one indivisible step.
    const auto parsed = parser_.parse(commandLine);
    if (const auto* error = std::get_if<ParseError>(&parsed)) {
        return {CommandStatus::ERROR, error->message};
    }
    return processor_.execute(std::get<Command>(parsed));
}

KeyListing MiniRedisService::listKeys(std::size_t limit) const
{
    std::vector<std::pair<std::string, std::string>> all;
    {
        const std::lock_guard lock(mutex_);
        all = storage_.entries();
    }
    // Sorting and trimming work on the private copy, outside the lock.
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
        const std::lock_guard lock(mutex_);
        result.keys = storage_.size();
        const auto memory = storage_.memoryEstimate();
        result.dataBytes = memory.dataBytes;
        result.estimatedMemoryBytes = memory.estimatedBytes;
    }
    result.processMemoryBytes = processMemoryBytes();
    return result;
}

} // namespace miniredis::server
