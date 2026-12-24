#include "server/MiniRedisService.hpp"

#include <algorithm>
#include <cctype>
#include <variant>

#include "parser/CommandTable.hpp"

namespace miniredis::server {

using miniredis::parser::Command;
using miniredis::parser::ParseError;
using miniredis::processor::CommandResult;
using miniredis::processor::CommandStatus;
using miniredis::processor::ReplyResult;

MiniRedisService::MiniRedisService() : MiniRedisService(std::nullopt) {}

MiniRedisService::MiniRedisService(std::optional<std::size_t> maxMemoryBytes)
    : MiniRedisService(maxMemoryBytes, miniredis::persistence::PersistenceConfig{})
{
}

namespace {

// Runs in the member initialiser list, so recovery completes before the
// expiry worker (the next member) starts.
std::unique_ptr<miniredis::persistence::PersistenceManager> openPersistence(
    miniredis::storage::StorageEngine& storage, std::optional<std::size_t> maxMemoryBytes,
    const miniredis::persistence::PersistenceConfig& config)
{
    if (!config.enabled) {
        storage.setMaxMemory(maxMemoryBytes);
        return nullptr;
    }
    auto manager = std::make_unique<miniredis::persistence::PersistenceManager>(config);
    (void)manager->recover(storage, maxMemoryBytes);
    manager->start(storage);
    return manager;
}

} // namespace

// processor_ refers to storage_; members are initialised in declaration
// order (storage_, processor_, persistence_, expiry_), so every reference
// is valid when used.
MiniRedisService::MiniRedisService(std::optional<std::size_t> maxMemoryBytes,
                                   const miniredis::persistence::PersistenceConfig& persistence)
    : processor_(storage_), persistence_(openPersistence(storage_, maxMemoryBytes, persistence)), expiry_(storage_)
{
    if (persistence_) {
        addWriteGate(persistence_.get());
    }
    registerMetrics();
}

std::optional<std::string> MiniRedisService::GateChain::beforeWrite()
{
    for (auto* gate : gates) {
        if (auto refused = gate->beforeWrite()) {
            return refused;
        }
    }
    return std::nullopt;
}

std::optional<std::string> MiniRedisService::GateChain::afterWrite()
{
    // Every gate runs (persistence must finish its own bookkeeping even if
    // replication then reports a problem); the first problem is reported.
    std::optional<std::string> problem;
    for (auto* gate : gates) {
        if (auto failed = gate->afterWrite(); failed && !problem) {
            problem = std::move(failed);
        }
    }
    return problem;
}

void MiniRedisService::addWriteGate(miniredis::processor::WriteGate* gate)
{
    if (gate == nullptr) {
        return;
    }
    gates_.gates.push_back(gate);
    processor_.setWriteGate(&gates_);
}

void MiniRedisService::removeWriteGate(miniredis::processor::WriteGate* gate)
{
    std::erase(gates_.gates, gate);
    processor_.setWriteGate(gates_.gates.empty() ? nullptr : &gates_);
}

void MiniRedisService::snapshotNow()
{
    if (persistence_) {
        persistence_->snapshotNow();
    }
}

std::optional<std::string> MiniRedisService::syncPersistence()
{
    return persistence_ ? persistence_->syncAll() : std::nullopt;
}

void MiniRedisService::registerMetrics()
{
    using miniredis::metrics::Type;
    // One counter pair per command, indexed by CommandType, so the hot path
    // is an array access and an atomic add.
    std::size_t slots = 0;
    for (const auto& info : miniredis::parser::commandTable()) {
        slots = std::max(slots, static_cast<std::size_t>(info.type) + 1);
    }
    commandCalls_.assign(slots, nullptr);
    commandErrors_.assign(slots, nullptr);
    for (const auto& info : miniredis::parser::commandTable()) {
        std::string name(info.name);
        for (char& c : name) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        const auto slot = static_cast<std::size_t>(info.type);
        commandCalls_[slot] = &metrics_.counter("miniredis_commands_total", "Commands executed", {{"command", name}});
        commandErrors_[slot] =
            &metrics_.counter("miniredis_command_errors_total", "Commands that returned an error", {{"command", name}});
    }
    parseErrors_ = &metrics_.counter("miniredis_command_parse_errors_total",
                                     "Requests rejected before execution (unknown command, wrong arguments)");
    commandLatency_ = &metrics_.histogram("miniredis_command_duration_seconds",
                                          "Time to parse and execute a command in the service (excludes network I/O)");

    const auto add = [this](Type type, const char* name, const char* help, std::function<double()> read) {
        registrations_.push_back(metrics_.function(type, name, help, {}, std::move(read)));
    };
    add(Type::Gauge, "miniredis_uptime_seconds", "Seconds since the database was opened", [this] {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - started_).count();
    });
    add(Type::Gauge, "miniredis_keys", "Keys stored", [this] { return double(storage_.size()); });
    add(Type::Gauge, "miniredis_memory_estimated_bytes", "Estimated memory used by the engine",
        [this] { return double(storage_.memoryUsage()); });
    add(Type::Gauge, "miniredis_memory_limit_bytes", "Memory limit (0 = none)",
        [this] { return double(storage_.maxMemory().value_or(0)); });
    add(Type::Gauge, "miniredis_expiring_keys", "Keys with a TTL", [this] { return double(stats().expiringKeys); });
    add(Type::Counter, "miniredis_expired_keys_total", "Keys removed because their TTL ran out",
        [this] { return double(stats().expiredKeys); });
    add(Type::Counter, "miniredis_evicted_keys_total", "Keys evicted to stay within the memory limit",
        [this] { return double(stats().evictedKeys); });
    add(Type::Gauge, "miniredis_process_memory_bytes", "Memory of the whole process as reported by the OS (0 = unknown)",
        [] { return double(processMemoryBytes().value_or(0)); });

    if (!persistence_) {
        return;
    }
    const auto status = [this] { return persistence_->status(); };
    add(Type::Gauge, "miniredis_persistence_healthy", "1 if the append-only file accepts writes",
        [status] { return status().healthy ? 1.0 : 0.0; });
    add(Type::Gauge, "miniredis_aof_bytes_since_snapshot", "Append-only file growth since the last snapshot",
        [status] { return double(status().aofBytes); });
    add(Type::Gauge, "miniredis_aof_unsynced_records", "Records written but not yet synced to disk",
        [status] {
            const auto s = status();
            return s.lastSequence > s.syncedSequence ? double(s.lastSequence - s.syncedSequence) : 0.0;
        });
    add(Type::Counter, "miniredis_snapshots_total", "Snapshots written", [status] { return double(status().snapshots); });
    add(Type::Counter, "miniredis_snapshot_failures_total", "Snapshots that failed",
        [status] { return double(status().snapshotFailures); });
    add(Type::Gauge, "miniredis_last_snapshot_duration_seconds", "Duration of the last snapshot",
        [status] { return std::chrono::duration<double>(status().lastSnapshotDuration).count(); });
    add(Type::Gauge, "miniredis_last_snapshot_bytes", "Size of the last snapshot",
        [status] { return double(status().lastSnapshotBytes); });
    add(Type::Gauge, "miniredis_last_snapshot_timestamp_seconds", "Unix time of the last snapshot (0 = none)",
        [status] { return double(status().lastSnapshotUnixMs.value_or(0)) / 1000.0; });
    add(Type::Gauge, "miniredis_recovered_keys", "Keys recovered at start-up",
        [status] { return double(status().recovery.keys); });
}

void MiniRedisService::recordCommand(miniredis::parser::CommandType type, bool failed,
                                     std::chrono::steady_clock::duration elapsed) noexcept
{
    const auto slot = static_cast<std::size_t>(type);
    if (slot < commandCalls_.size() && commandCalls_[slot] != nullptr) {
        commandCalls_[slot]->inc();
        if (failed) {
            commandErrors_[slot]->inc();
        }
    }
    commandLatency_->observe(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed));
}

MiniRedisService::~MiniRedisService()
{
    try {
        closePersistence();
    } catch (...) {
        // PersistenceManager logs its own failures.
    }
}

void MiniRedisService::setMaxMemory(std::optional<std::size_t> maxMemoryBytes)
{
    storage_.setMaxMemory(maxMemoryBytes);
}

std::optional<miniredis::persistence::PersistenceStatus> MiniRedisService::persistenceStatus() const
{
    if (!persistence_) {
        return std::nullopt;
    }
    return persistence_->status();
}

void MiniRedisService::closePersistence()
{
    if (persistence_) {
        persistence_->stop();
    }
}

CommandResult MiniRedisService::execute(const std::string& commandLine)
{
    // Same two steps as CLI::handleLine: parse, then execute. No lock here:
    // the parser is stateless and the command is one atomic engine call.
    const bool timed = metrics_.enabled();
    const auto start = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const auto parsed = parser_.parse(commandLine);
    if (const auto* error = std::get_if<ParseError>(&parsed)) {
        if (timed) {
            parseErrors_->inc();
        }
        return {CommandStatus::ERROR, error->message};
    }
    const Command& command = std::get<Command>(parsed);
    ReplyResult reply = run(command);
    if (timed) {
        recordCommand(command.type, reply.status == CommandStatus::ERROR, std::chrono::steady_clock::now() - start);
    }
    return {reply.status, miniredis::processor::renderReply(std::move(reply.reply))};
}

ReplyResult MiniRedisService::run(const Command& command)
{
    std::shared_ptr<void> hold;
    if (CommandRouter* router = router_.load()) {
        if (auto routed = router->route(command, hold)) {
            return std::move(*routed);
        }
    }
    return processor_.executeReply(command); // `hold` is released after this
}

ReplyResult MiniRedisService::executeLocal(const Command& command)
{
    return processor_.executeReply(command);
}

ReplyResult MiniRedisService::executeArguments(std::vector<std::string> arguments)
{
    const bool timed = metrics_.enabled();
    const auto start = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const auto parsed = parser_.parseArguments(std::move(arguments));
    if (const auto* error = std::get_if<ParseError>(&parsed)) {
        if (timed) {
            parseErrors_->inc();
        }
        return {CommandStatus::ERROR, miniredis::processor::Reply::error(error->message)};
    }
    const Command& command = std::get<Command>(parsed);
    ReplyResult result = run(command);
    if (timed) {
        recordCommand(command.type, result.status == CommandStatus::ERROR, std::chrono::steady_clock::now() - start);
    }
    return result;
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

std::optional<std::size_t> MiniRedisService::probeDatabase(std::chrono::milliseconds timeout) const
{
    return storage_.tryProbe(timeout);
}

miniredis::storage::ExpiryWorker::Status MiniRedisService::expiryStatus() const
{
    return expiry_.status();
}

} // namespace miniredis::server
