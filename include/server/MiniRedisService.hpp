#pragma once

#include <cstddef>
#include <cstdint>

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "parser/Parser.hpp"
#include "processor/CommandProcessor.hpp"
#include "storage/ExpiryWorker.hpp"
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
    std::size_t estimatedMemoryBytes = 0; // estimate, see StorageEngine::memoryUsage
    std::optional<std::size_t> maxMemoryBytes; // the engine's limit, if any
    std::size_t expiringKeys = 0;         // keys with a TTL
    std::uint64_t expiredKeys = 0;        // removed because their TTL ran out
    std::uint64_t evictedKeys = 0;        // removed to stay within the limit
    std::optional<std::size_t> processMemoryBytes; // whole process, if the OS reports it
};

// Thread-safe front end to one MiniRedis engine, for servers with several
// concurrent clients.
//
// Owns its StorageEngine, Parser, CommandProcessor and an ExpiryWorker, so
// every access to the data goes through this class. Shared by every front end
// of one server process (the HTTP API and the TCP server), so they all see
// the same data.
//
// Thread safety: every public method may be called from any number of
// threads at once, without a lock of its own. The Parser is stateless, the
// CommandProcessor holds nothing but its engine reference, and every command
// is exactly one call into the thread-safe engine, so each command is atomic
// and concurrent commands behave as if they ran one after another in some
// order. No I/O and no networking.
class MiniRedisService {
public:
    // An engine without a memory limit.
    MiniRedisService();
    // An engine whose estimated memory usage is limited to maxMemoryBytes
    // (nullopt = no limit); see StorageEngine::setMaxMemory.
    explicit MiniRedisService(std::optional<std::size_t> maxMemoryBytes);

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
    miniredis::storage::StorageEngine storage_;
    miniredis::parser::Parser parser_;
    miniredis::processor::CommandProcessor processor_;
    // Background active expiry for storage_. Declared last, so it is
    // stopped before the members it uses are destroyed.
    miniredis::storage::ExpiryWorker expiry_;
};

// Memory currently used by this process as reported by the operating system
// (working set on Windows, resident set size on Linux), or nullopt if it is
// not available on this platform.
[[nodiscard]] std::optional<std::size_t> processMemoryBytes();

} // namespace miniredis::server
