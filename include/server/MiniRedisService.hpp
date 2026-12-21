#pragma once

#include <cstddef>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "parser/Parser.hpp"
#include "processor/CommandProcessor.hpp"
#include "storage/StorageEngine.hpp"

namespace miniredis::server {

// A bounded, sorted listing of stored entries.
struct KeyListing {
    std::size_t total = 0;  // number of keys in the store
    bool truncated = false; // true if entries holds fewer than total
    std::vector<std::pair<std::string, std::string>> entries; // sorted by key
};

// Statistics that are genuinely available from the engine and the process.
struct Stats {
    std::size_t keys = 0;
    std::size_t dataBytes = 0;            // exact sum of key and value lengths
    std::size_t estimatedMemoryBytes = 0; // estimate, see StorageEngine::memoryEstimate
    std::optional<std::size_t> processMemoryBytes; // whole process, if the OS reports it
};

// Thread-safe front end to one MiniRedis engine, for servers with several
// concurrent clients.
//
// Owns its StorageEngine, Parser and CommandProcessor, so every access to the
// data goes through this class. Every public method takes one mutex for its
// whole duration: commands from different threads run one at a time, in
// some order, exactly as if they had been typed into the CLI one after
// another. No I/O and no networking.
class MiniRedisService {
public:
    MiniRedisService();

    MiniRedisService(const MiniRedisService&) = delete;
    MiniRedisService& operator=(const MiniRedisService&) = delete;

    // Parses and executes one command line, exactly as the CLI does for a
    // non-blank line. Parse errors are reported as an ERROR result carrying
    // the parser's message; EXIT is reported as an EXIT result (the service
    // itself keeps running).
    [[nodiscard]] miniredis::processor::CommandResult execute(const std::string& commandLine);

    // Returns at most limit entries, sorted by key, plus the total count.
    [[nodiscard]] KeyListing listKeys(std::size_t limit) const;

    [[nodiscard]] Stats stats() const;

private:
    mutable std::mutex mutex_;
    miniredis::storage::StorageEngine storage_;
    miniredis::parser::Parser parser_;
    miniredis::processor::CommandProcessor processor_;
};

// Memory currently used by this process as reported by the operating system
// (working set on Windows, resident set size on Linux), or nullopt if it is
// not available on this platform.
[[nodiscard]] std::optional<std::size_t> processMemoryBytes();

} // namespace miniredis::server
