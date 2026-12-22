#include <exception>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "cli/CLI.hpp"
#include "config/Config.hpp"
#include "log/Logger.hpp"
#include "parser/Parser.hpp"
#include "persistence/PersistenceManager.hpp"
#include "processor/CommandProcessor.hpp"
#include "storage/ExpiryWorker.hpp"
#include "storage/StorageEngine.hpp"

int main(int argc, char** argv)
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

    // Settings: memory limit, persistence, logging (docs/configuration.md):
    // command line > MINIREDIS_* environment > --config file > default.
    namespace config = miniredis::config;
    const std::vector<std::string> arguments(argv + 1, argv + argc);
    const config::Startup startup =
        config::loadForStartup(config::Program::Cli, arguments, config::processEnvironment,
                               config::processEnvironmentNames(), std::cout, std::cerr);
    if (!startup.config) {
        return startup.exitCode;
    }
    const config::Config& settings = *startup.config;
    if (const std::string problem = config::applyLogging(settings.log); !problem.empty()) {
        miniredis::log::error("config", problem + "; logging to standard error only");
    }
    for (const std::string& warning : startup.warnings) {
        miniredis::log::warning("config", warning);
    }

    // Declaration order matters: the CLI and processor hold references to the
    // objects above them, and locals are destroyed in reverse order, so every
    // dependency outlives the objects that use it.
    miniredis::storage::StorageEngine storage;
    miniredis::processor::CommandProcessor processor(storage);
    // Recovers the stored data before anything else touches the engine,
    // and from then on records every write. Declared after storage and
    // processor, so it is closed (final snapshot) before they go.
    std::unique_ptr<miniredis::persistence::PersistenceManager> manager;
    if (settings.persistence.enabled) {
        try {
            manager = std::make_unique<miniredis::persistence::PersistenceManager>(settings.persistence);
            (void)manager->recover(storage, settings.maxMemoryBytes);
            manager->start(storage);
        } catch (const std::exception& error) {
            miniredis::log::fatal("main", error.what());
            return 1;
        }
        processor.setWriteGate(manager.get());
    } else {
        storage.setMaxMemory(settings.maxMemoryBytes);
    }
    // Removes expired keys in the background (the engine is thread-safe).
    // Declared after storage, so it is stopped before storage is destroyed.
    miniredis::storage::ExpiryWorker expiry(storage);
    miniredis::parser::Parser parser;
    miniredis::cli::CLI cli(parser, processor, std::cin, std::cout);

    cli.run();
    if (manager) {
        manager->stop(); // final snapshot and flush
    }
    return 0;
}
