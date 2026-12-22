#include "server/Health.hpp"

#include "server/MiniRedisService.hpp"

#include <algorithm>
#include <exception>
#include <optional>
#include <utility>

namespace miniredis::server {

std::string_view healthStateName(HealthState state) noexcept
{
    switch (state) {
    case HealthState::Ok: return "ok";
    case HealthState::Degraded: return "degraded";
    case HealthState::Down: return "down";
    }
    return "down";
}

HealthMonitor::HealthMonitor() : started_(std::chrono::steady_clock::now()) {}

void HealthMonitor::add(Probe probe)
{
    const std::lock_guard lock(mutex_);
    probes_.push_back(std::move(probe));
}

HealthReport HealthMonitor::check() const
{
    std::vector<Probe> probes;
    {
        const std::lock_guard lock(mutex_);
        probes = probes_;
    }
    HealthReport report;
    report.uptime = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started_);
    for (std::size_t i = 0; i < probes.size(); ++i) {
        ComponentHealth component;
        try {
            component = probes[i]();
        } catch (const std::exception& error) {
            component = {"probe " + std::to_string(i + 1), HealthState::Down,
                         std::string("health probe failed: ") + error.what()};
        } catch (...) {
            component = {"probe " + std::to_string(i + 1), HealthState::Down, "health probe failed"};
        }
        report.overall = std::max(report.overall, component.state);
        report.components.push_back(std::move(component));
    }
    return report;
}

HealthMonitor::Probe processProbe()
{
    return [] {
        ComponentHealth health{"process", HealthState::Ok, "running"};
        if (const std::optional<std::size_t> memory = processMemoryBytes()) {
            health.detail += "; " + std::to_string(*memory / (1024 * 1024)) + " MiB resident";
        }
        return health;
    };
}

HealthMonitor::Probe databaseProbe(const MiniRedisService& service, std::chrono::milliseconds timeout)
{
    return [&service, timeout] {
        const auto start = std::chrono::steady_clock::now();
        const std::optional<std::size_t> keys = service.probeDatabase(timeout);
        const auto waited =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
        if (!keys) {
            return ComponentHealth{"database", HealthState::Down,
                                   "engine lock not acquired within " + std::to_string(timeout.count()) + " ms"};
        }
        // Answering, but slowly: some command holds the lock for long.
        const HealthState state = waited * 4 > timeout ? HealthState::Degraded : HealthState::Ok;
        return ComponentHealth{"database", state,
                               std::to_string(*keys) + " entries; lock acquired in " + std::to_string(waited.count()) +
                                   " ms"};
    };
}

HealthMonitor::Probe expiryProbe(const MiniRedisService& service)
{
    return [&service] {
        const auto status = service.expiryStatus();
        if (!status.running) {
            return ComponentHealth{"expiry", HealthState::Down, "expiry thread is not running"};
        }
        const auto late = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                                 status.lastSweep);
        // Ten intervals (at least 2 s) without a completed sweep: the thread
        // is stuck or every sweep fails.
        const auto allowed = std::max(status.interval * 10, std::chrono::milliseconds(2000));
        std::string detail = std::to_string(status.sweeps) + " sweeps, " + std::to_string(status.failures) +
                             " failed; last " + std::to_string(late.count()) + " ms ago";
        return ComponentHealth{"expiry", late > allowed ? HealthState::Degraded : HealthState::Ok, std::move(detail)};
    };
}

HealthMonitor::Probe persistenceProbe(const MiniRedisService& service)
{
    return [&service] {
        const auto status = service.persistenceStatus();
        if (!status) {
            return ComponentHealth{"persistence", HealthState::Ok, "disabled"};
        }
        if (!status->healthy) {
            return ComponentHealth{"persistence", HealthState::Down,
                                   "write commands refused: " + status->failure};
        }
        std::string detail = "aof segment " + std::to_string(status->segment) + ", fsync " +
                             std::string(miniredis::persistence::fsyncPolicyName(status->fsync)) + ", " +
                             std::to_string(status->aofBytes) + " bytes since last snapshot";
        if (!status->lastSnapshotError.empty()) {
            return ComponentHealth{"persistence", HealthState::Degraded,
                                   "last snapshot failed: " + status->lastSnapshotError + "; " + detail};
        }
        return ComponentHealth{"persistence", HealthState::Ok, std::move(detail)};
    };
}

} // namespace miniredis::server
