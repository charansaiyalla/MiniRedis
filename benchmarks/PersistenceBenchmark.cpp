// Persistence benchmark: the cost of each AOF sync policy for SET commands
// (one thread and several), compared with persistence off; then snapshot
// and recovery time for a data set of a given size.
//
//   miniredis_persistence_bench [keys-for-snapshot] [data-dir]
//
// Writes go through CommandProcessor with the PersistenceManager as its
// write gate, as in the servers, but without the network, so the numbers
// show the persistence cost itself. Results depend heavily on the disk:
// "always" measures the device's flush latency.

#include "parser/Parser.hpp"
#include "persistence/PersistenceManager.hpp"
#include "processor/CommandProcessor.hpp"
#include "storage/StorageEngine.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <variant>
#include <vector>

using namespace miniredis::persistence;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

namespace {

struct Run {
    double opsPerSecond = 0;
    double averageMicros = 0;
    double p99Micros = 0;
};

Run measure(std::optional<FsyncPolicy> policy, int threads, int perThread, const fs::path& directory)
{
    std::error_code ignored;
    fs::remove_all(directory, ignored);
    miniredis::storage::StorageEngine engine;
    miniredis::processor::CommandProcessor processor(engine);
    std::unique_ptr<PersistenceManager> manager;
    if (policy) {
        PersistenceConfig config;
        config.enabled = true;
        config.dataDirectory = directory;
        config.fsync = *policy;
        config.snapshotInterval = std::chrono::seconds(0);
        config.rewriteBytes = 0;
        config.snapshotOnShutdown = false;
        manager = std::make_unique<PersistenceManager>(config);
        (void)manager->recover(engine, std::nullopt);
        manager->start(engine);
        processor.setWriteGate(manager.get());
    }
    std::vector<std::vector<double>> latencies(static_cast<std::size_t>(threads));
    const auto started = Clock::now();
    std::vector<std::thread> workers;
    for (int t = 0; t < threads; ++t) {
        workers.emplace_back([&, t] {
            miniredis::parser::Parser parser;
            auto& mine = latencies[static_cast<std::size_t>(t)];
            mine.reserve(static_cast<std::size_t>(perThread));
            for (int i = 0; i < perThread; ++i) {
                const auto parsed =
                    parser.parse("SET key:" + std::to_string(t) + ':' + std::to_string(i % 10000) + " value-" +
                                 std::to_string(i));
                const auto before = Clock::now();
                (void)processor.execute(std::get<miniredis::parser::Command>(parsed));
                mine.push_back(std::chrono::duration<double, std::micro>(Clock::now() - before).count());
            }
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    const double seconds = std::chrono::duration<double>(Clock::now() - started).count();
    if (manager) {
        processor.setWriteGate(nullptr);
        manager->stop();
    }
    std::vector<double> all;
    for (auto& part : latencies) {
        all.insert(all.end(), part.begin(), part.end());
    }
    std::sort(all.begin(), all.end());
    Run run;
    const double total = static_cast<double>(all.size());
    run.opsPerSecond = total / seconds;
    double sum = 0;
    for (const double value : all) {
        sum += value;
    }
    run.averageMicros = sum / total;
    if (all.empty()) {
        return run;
    }
    run.p99Micros = all[static_cast<std::size_t>(total * 0.99)];
    return run;
}

std::string name(std::optional<FsyncPolicy> policy)
{
    return policy ? std::string(fsyncPolicyName(*policy)) : std::string("off");
}

} // namespace

int main(int argc, char** argv)
{
    const int snapshotKeys = argc > 1 ? std::stoi(argv[1]) : 200000;
    const fs::path directory =
        argc > 2 ? fs::path(argv[2]) : fs::temp_directory_path() / "miniredis_persistence_bench";

    std::cout << "Persistence: SET through CommandProcessor (no network)\n"
              << "policy     threads   ops/s        avg us    p99 us\n";
    const std::vector<std::optional<FsyncPolicy>> policies{std::nullopt, FsyncPolicy::No, FsyncPolicy::EverySecond,
                                                           FsyncPolicy::Always};
    for (const int threads : {1, 8}) {
        for (const auto& policy : policies) {
            // "always" waits for the disk; fewer operations keep it short.
            const int perThread = policy == FsyncPolicy::Always ? 2000 : 100000 / threads;
            const Run run = measure(policy, threads, perThread, directory);
            std::cout << std::left << std::setw(11) << name(policy) << std::setw(10) << threads << std::setw(13)
                      << static_cast<long long>(run.opsPerSecond) << std::setw(10) << std::fixed
                      << std::setprecision(2) << run.averageMicros << run.p99Micros << '\n';
        }
    }

    // Snapshot and recovery of a larger data set.
    std::error_code ignored;
    fs::remove_all(directory, ignored);
    PersistenceConfig config;
    config.enabled = true;
    config.dataDirectory = directory;
    config.fsync = FsyncPolicy::No;
    config.snapshotInterval = std::chrono::seconds(0);
    config.rewriteBytes = 0;
    config.snapshotOnShutdown = false;
    std::uint64_t aofBytes = 0;
    {
        miniredis::storage::StorageEngine engine;
        PersistenceManager manager(config);
        (void)manager.recover(engine, std::nullopt);
        manager.start(engine);
        const std::string value(64, 'v');
        for (int i = 0; i < snapshotKeys; ++i) {
            engine.set("key:" + std::to_string(i), value);
        }
        aofBytes = manager.status().aofBytes;
        const auto started = Clock::now();
        manager.snapshotNow();
        const auto took = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
        const auto status = manager.status();
        std::cout << "\nSnapshot of " << snapshotKeys << " keys (64-byte values): " << std::fixed
                  << std::setprecision(1) << took << " ms, " << status.lastSnapshotBytes / 1024 << " KiB\n";
        // Leave an AOF behind too: replayed on top of the snapshot.
        for (int i = 0; i < snapshotKeys / 10; ++i) {
            engine.set("key:" + std::to_string(i), "updated");
        }
        manager.stop();
    }
    {
        miniredis::storage::StorageEngine engine;
        PersistenceManager manager(config);
        const auto report = manager.recover(engine, std::nullopt);
        std::cout << "Recovery: " << report.keys << " keys (snapshot " << report.snapshotEntries << " + "
                  << report.recordsReplayed << " AOF records) in " << report.duration.count() << " ms\n";
    }
    {
        // Recovery from the AOF alone (no snapshot), for comparison.
        fs::remove(directory / "dump.mrdb", ignored);
        fs::remove_all(directory, ignored);
        miniredis::storage::StorageEngine engine;
        {
            PersistenceManager manager(config);
            (void)manager.recover(engine, std::nullopt);
            manager.start(engine);
            const std::string value(64, 'v');
            for (int i = 0; i < snapshotKeys; ++i) {
                engine.set("key:" + std::to_string(i), value);
            }
            manager.stop();
        }
        miniredis::storage::StorageEngine restored;
        PersistenceManager manager(config);
        const auto report = manager.recover(restored, std::nullopt);
        std::cout << "Recovery from the AOF only: " << report.keys << " keys, " << aofBytes / 1024 << " KiB of AOF, "
                  << report.recordsReplayed << " records in " << report.duration.count() << " ms\n";
    }
    fs::remove_all(directory, ignored);
    return 0;
}
