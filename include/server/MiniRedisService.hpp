#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "metrics/Metrics.hpp"
#include "parser/Parser.hpp"
#include "persistence/PersistenceManager.hpp"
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

// Decides where a parsed command runs. Installed by the cluster layer
// (cluster/ClusterNode.hpp); without one, every command runs on this node.
class CommandRouter {
public:
    virtual ~CommandRouter() = default;
    // nullopt: execute the command here. Otherwise the reply to send
    // instead (a CLUSTER subcommand's answer, the reply of the node that
    // owns the key, or an error such as CROSSSLOT, TRYAGAIN or READONLY).
    // When the command runs here, `hold` is kept alive until it has
    // finished (the cluster holds a lock there, so a slot migration can
    // wait for writes already admitted). Called on server worker threads,
    // several at once.
    [[nodiscard]] virtual std::optional<miniredis::processor::ReplyResult> route(
        const miniredis::parser::Command& command, std::shared_ptr<void>& hold) = 0;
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
    // With persistence enabled in `persistence`: locks the data directory,
    // recovers the stored data (before the expiry worker starts) and
    // journals every write from then on. Throws IoError or RecoveryError if
    // the data cannot be loaded; the server must not start then.
    MiniRedisService(std::optional<std::size_t> maxMemoryBytes,
                     const miniredis::persistence::PersistenceConfig& persistence);
    ~MiniRedisService();

    MiniRedisService(const MiniRedisService&) = delete;
    MiniRedisService& operator=(const MiniRedisService&) = delete;

    // Parses and executes one command line, exactly as the CLI does for a
    // non-blank line. Parse errors are reported as an ERROR result carrying
    // the parser's message; EXIT is reported as an EXIT result (the service
    // itself keeps running).
    [[nodiscard]] miniredis::processor::CommandResult execute(const std::string& commandLine);

    // Executes a command already split into arguments, name first (a RESP
    // request), and returns its typed reply. Arguments are taken verbatim
    // (binary-safe); see Parser::parseArguments.
    [[nodiscard]] miniredis::processor::ReplyResult executeArguments(std::vector<std::string> arguments);

    // Executes a parsed command on THIS node, without asking the router
    // (the cluster layer runs forwarded commands and local reads with it).
    [[nodiscard]] miniredis::processor::ReplyResult executeLocal(const miniredis::parser::Command& command);

    // Installs the router (nullptr removes it). The router must outlive its
    // installation; install it before the servers start.
    void setRouter(CommandRouter* router) noexcept { router_.store(router); }

    // Adds a gate consulted around every write command, after the
    // persistence gate (replication: refuse writes on a replica, wait for
    // replica acknowledgements). Install before the servers start; the
    // gate must outlive the service's use of it.
    void addWriteGate(miniredis::processor::WriteGate* gate);
    void removeWriteGate(miniredis::processor::WriteGate* gate);

    // The engine itself, for the cluster layer (snapshots for replicas,
    // applying replicated mutations, shard migration). Thread-safe like
    // every engine method.
    [[nodiscard]] miniredis::storage::StorageEngine& storage() noexcept { return storage_; }
    [[nodiscard]] const miniredis::storage::StorageEngine& storage() const noexcept { return storage_; }
    // Takes a persistence snapshot now (no-op without persistence).
    void snapshotNow();
    // Makes every write so far durable now (PersistenceManager::syncAll).
    // nullopt when it is, or when persistence is disabled (then the data
    // lives in memory only); otherwise the reason.
    [[nodiscard]] std::optional<std::string> syncPersistence();

    // Returns at most limit entries, sorted by key, plus the total count.
    [[nodiscard]] KeyListing listKeys(std::size_t limit) const;

    // One page of keys for browsing; see StorageEngine::scan.
    [[nodiscard]] miniredis::storage::StorageEngine::ScanPage scanKeys(std::string_view after, std::string_view pattern,
                                                                      std::size_t limit, std::size_t valueLimit) const
    {
        return storage_.scan(after, pattern, limit, valueLimit);
    }

    [[nodiscard]] Stats stats() const;

    // For health checks: the engine's lock taken within `timeout` (number of
    // entries), or nullopt; and the expiry worker's heartbeat.
    [[nodiscard]] std::optional<std::size_t> probeDatabase(std::chrono::milliseconds timeout) const;
    [[nodiscard]] miniredis::storage::ExpiryWorker::Status expiryStatus() const;

    // Changes the memory limit while running (configuration reload).
    // Lowering it evicts least recently used keys at once.
    void setMaxMemory(std::optional<std::size_t> maxMemoryBytes);

    // The metrics of this database (docs/metrics.md): per-command calls and
    // errors, command latency, and the database and persistence figures.
    // The network servers add their own series to it.
    [[nodiscard]] miniredis::metrics::MetricsRegistry& metrics() noexcept { return metrics_; }
    [[nodiscard]] const miniredis::metrics::MetricsRegistry& metrics() const noexcept { return metrics_; }

    // Persistence state; nullopt when persistence is disabled.
    [[nodiscard]] std::optional<miniredis::persistence::PersistenceStatus> persistenceStatus() const;
    // Final snapshot, flush and close; write commands are refused afterwards.
    // Call after the network servers have stopped. Idempotent; also done by
    // the destructor.
    void closePersistence();

private:
    // Runs every installed gate in order.
    class GateChain final : public miniredis::processor::WriteGate {
    public:
        std::vector<miniredis::processor::WriteGate*> gates;
        [[nodiscard]] std::optional<std::string> beforeWrite() override;
        [[nodiscard]] std::optional<std::string> afterWrite() override;
    };

    [[nodiscard]] miniredis::processor::ReplyResult run(const miniredis::parser::Command& command);
    void registerMetrics();
    void recordCommand(miniredis::parser::CommandType type, bool failed,
                       std::chrono::steady_clock::duration elapsed) noexcept;

    // First: outlives every series that refers to the members below.
    miniredis::metrics::MetricsRegistry metrics_;
    std::vector<miniredis::metrics::Counter*> commandCalls_;  // by CommandType
    std::vector<miniredis::metrics::Counter*> commandErrors_; // by CommandType
    miniredis::metrics::Counter* parseErrors_ = nullptr;
    miniredis::metrics::Histogram* commandLatency_ = nullptr;
    std::chrono::steady_clock::time_point started_ = std::chrono::steady_clock::now();

    miniredis::storage::StorageEngine storage_;
    miniredis::parser::Parser parser_;
    miniredis::processor::CommandProcessor processor_;
    GateChain gates_;
    std::atomic<CommandRouter*> router_{nullptr};
    // Durable storage for storage_, if enabled. Before expiry_: recovery
    // completes before the worker starts.
    std::unique_ptr<miniredis::persistence::PersistenceManager> persistence_;
    // Background active expiry for storage_. Declared last but one, so it
    // is stopped before the members it uses are destroyed.
    miniredis::storage::ExpiryWorker expiry_;
    // Function series reading the members above; removed first.
    std::vector<miniredis::metrics::Registration> registrations_;
};

// Memory currently used by this process as reported by the operating system
// (working set on Windows, resident set size on Linux), or nullopt if it is
// not available on this platform.
[[nodiscard]] std::optional<std::size_t> processMemoryBytes();

} // namespace miniredis::server
