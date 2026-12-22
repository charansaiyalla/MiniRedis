#include <cstdlib>
#include <iostream>

#include "cli/CLI.hpp"
#include "parser/Parser.hpp"
#include "processor/CommandProcessor.hpp"
#include "storage/ExpiryWorker.hpp"
#include "storage/MemoryLimit.hpp"
#include "storage/StorageEngine.hpp"

int main()
{
    // Console I/O is the dominant cost when commands are piped in (see
    // docs/bottleneck_analysis.md). These must run before any stream I/O:
    // - Unsynchronising C++ streams from C stdio lets std::cin/std::cout use
    //   their own buffers instead of going through C stdio per character.
    //   MiniRedis never uses C stdio (printf, puts, ...), so nothing can
    //   interleave incorrectly.
    // - Untying std::cin from std::cout stops every read from flushing
    //   std::cout. The CLI still flushes the prompt explicitly before each
    //   read, so the prompt is always visible while waiting for input.
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);

    // Optional memory limit, e.g. MINIREDIS_MAX_MEMORY=64mb. Unset or 0
    // means no limit, as before.
    miniredis::storage::MemoryLimitSetting limit;
    limit.valid = true;
    if (const char* text = std::getenv("MINIREDIS_MAX_MEMORY")) {
        limit = miniredis::storage::parseMemoryLimit(text);
        if (!limit.valid) {
            std::cerr << "MiniRedis: MINIREDIS_MAX_MEMORY: " << limit.error << '\n';
            return 1;
        }
    }

    // Declaration order matters: the CLI and processor hold references to the
    // objects above them, and locals are destroyed in reverse order, so every
    // dependency outlives the objects that use it.
    miniredis::storage::StorageEngine storage;
    storage.setMaxMemory(limit.bytes);
    // Removes expired keys in the background (the engine is thread-safe).
    // Declared after storage, so it is stopped before storage is destroyed.
    miniredis::storage::ExpiryWorker expiry(storage);
    miniredis::parser::Parser parser;
    miniredis::processor::CommandProcessor processor(storage);
    miniredis::cli::CLI cli(parser, processor, std::cin, std::cout);

    cli.run();
    return 0;
}
