#pragma once

// Component health for the servers' health checks.
//
// A HealthMonitor holds named probes. check() runs each probe and combines
// the results: the overall state is the worst component state. A probe must
// be fast and must never block indefinitely: the database probe, for
// example, only tries to take the engine's lock for a bounded time.
//
// States:
//   Ok        the component works normally;
//   Degraded  it works, but is close to a limit or slow (e.g. the task
//             queue is nearly full, the expiry worker is late);
//   Down      it does not work (a server stopped, the engine's lock could
//             not be taken in time, the expiry thread ended).
//
// "The process is alive" is never taken to mean "the database is healthy":
// the database probe actually acquires the engine's lock and reads it.

#include <chrono>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace miniredis::server {

class MiniRedisService;

enum class HealthState { Ok = 0, Degraded = 1, Down = 2 };

[[nodiscard]] std::string_view healthStateName(HealthState state) noexcept; // "ok", "degraded", "down"

struct ComponentHealth {
    std::string name;
    HealthState state = HealthState::Ok;
    std::string detail; // short, human-readable; never contains data
};

struct HealthReport {
    HealthState overall = HealthState::Ok;
    std::chrono::seconds uptime{0};
    std::vector<ComponentHealth> components;
};

class HealthMonitor {
public:
    using Probe = std::function<ComponentHealth()>;

    HealthMonitor();

    // Adds a probe. Thread-safe; probes are run in the order added.
    void add(Probe probe);

    // Runs every probe. A probe that throws reports its component as Down.
    [[nodiscard]] HealthReport check() const;

private:
    std::chrono::steady_clock::time_point started_;
    mutable std::mutex mutex_;
    std::vector<Probe> probes_;
};

// Probes for the parts every server has: the process itself, the database
// (engine lock taken within `timeout`) and the expiry worker.
[[nodiscard]] HealthMonitor::Probe processProbe();
[[nodiscard]] HealthMonitor::Probe databaseProbe(const MiniRedisService& service,
                                                 std::chrono::milliseconds timeout = std::chrono::milliseconds(500));
[[nodiscard]] HealthMonitor::Probe expiryProbe(const MiniRedisService& service);
// Down if persistence failed (write commands are refused), Degraded if the
// last snapshot failed (the AOF still holds every change). Add it only when
// persistence is enabled.
[[nodiscard]] HealthMonitor::Probe persistenceProbe(const MiniRedisService& service);

} // namespace miniredis::server
