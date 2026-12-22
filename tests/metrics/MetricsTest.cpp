// Tests of the metrics registry (include/metrics/Metrics.hpp) and of the
// instrumentation in the service and the TCP servers.

#include "client/Client.hpp"
#include "metrics/Metrics.hpp"
#include "net/RespProtocol.hpp"
#include "net/TcpServer.hpp"
#include "net/WireProtocol.hpp"
#include "server/MiniRedisService.hpp"

#include "support/TestHarness.hpp"

#include <chrono>
#include <cmath>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace miniredis::metrics;
using namespace std::chrono_literals;

namespace {

// The value of one series, or nullopt if absent.
std::optional<double> valueOf(const MetricsRegistry& registry, const std::string& name, const Labels& labels = {})
{
    for (const Family& family : registry.collect()) {
        if (family.name != name) {
            continue;
        }
        for (const Sample& sample : family.samples) {
            if (sample.labels == labels) {
                return sample.histogram ? double(sample.histogram->count) : sample.value;
            }
        }
    }
    return std::nullopt;
}

bool contains(const std::string& text, const std::string& part)
{
    return text.find(part) != std::string::npos;
}

void countersAndGaugesUnderContention()
{
    MetricsRegistry registry;
    Counter& counter = registry.counter("test_total", "help");
    Gauge& gauge = registry.gauge("test_gauge", "help");
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < 100000; ++i) {
                counter.inc();
                gauge.add(1);
                gauge.add(-1);
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    CHECK(counter.value() == 800000);
    CHECK(gauge.value() == 0);
    gauge.set(-5);
    CHECK(gauge.value() == -5);
    counter.inc(10);
    CHECK(counter.value() == 800010);
}

void histogramStatistics()
{
    Histogram histogram;
    CHECK(histogram.snapshot().count == 0);
    CHECK(histogram.snapshot().quantileNanos(0.99) == 0);
    CHECK(histogram.snapshot().minNanos == 0);
    // 1 .. 1000 µs, one each.
    for (int i = 1; i <= 1000; ++i) {
        histogram.observe(std::chrono::microseconds(i));
    }
    const auto s = histogram.snapshot();
    CHECK(s.count == 1000);
    CHECK(s.minNanos == 1000 && s.maxNanos == 1'000'000);
    CHECK(std::fabs(s.averageNanos() - 500500.0) < 1.0);
    std::uint64_t total = 0;
    for (const auto c : s.counts) {
        total += c;
    }
    CHECK(total == 1000);
    // Estimates fall in the right bucket: P50 (true 500 µs) in (250, 500];
    // P95 (950 µs) and P99 (990 µs) in (500, 1000].
    const double p50 = s.quantileNanos(0.50);
    const double p95 = s.quantileNanos(0.95);
    const double p99 = s.quantileNanos(0.99);
    CHECK(p50 > 250'000 && p50 <= 500'000);
    CHECK(p95 > 500'000 && p95 <= 1'000'000);
    CHECK(p99 > p95 && p99 <= 1'000'000);
    CHECK(s.quantileNanos(1.0) == 1'000'000);
    // Boundaries: a value equal to a bound goes into that bucket ("le").
    Histogram exact;
    exact.observe(std::chrono::microseconds(1));
    CHECK(exact.snapshot().counts.at(0) == 1);
    // Above the last bound: the +Inf bucket; negative durations count as 0.
    exact.observe(60s);
    exact.observe(std::chrono::nanoseconds(-5));
    const auto e = exact.snapshot();
    CHECK(e.counts.back() == 1 && e.counts.front() == 2);
    CHECK(e.minNanos == 0 && e.maxNanos == 60'000'000'000ULL);
    CHECK(e.quantileNanos(1.0) == 60e9);
    // Merging.
    auto merged = s;
    merged.merge(e);
    CHECK(merged.count == 1003 && merged.minNanos == 0 && merged.maxNanos == 60'000'000'000ULL);
    CHECK_THROWS_AS(Histogram({5, 5}), std::invalid_argument);
    CHECK_THROWS_AS(Histogram({5, 3}), std::invalid_argument);
}

void histogramUnderContention()
{
    Histogram histogram;
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < 50000; ++i) {
                histogram.observe(std::chrono::nanoseconds(1000 * (t + 1)));
            }
        });
    }
    // A reader during the writes always sees a self-consistent snapshot.
    for (int i = 0; i < 200; ++i) {
        const auto s = histogram.snapshot();
        std::uint64_t total = 0;
        for (const auto c : s.counts) {
            total += c;
        }
        CHECK(total == s.count);
    }
    for (auto& thread : threads) {
        thread.join();
    }
    const auto s = histogram.snapshot();
    CHECK(s.count == 400000);
    CHECK(s.minNanos == 1000 && s.maxNanos == 8000);
    CHECK(s.sumNanos == 50000ULL * 1000 * (1 + 2 + 3 + 4 + 5 + 6 + 7 + 8));
}

void registryRules()
{
    MetricsRegistry registry;
    Counter& a = registry.counter("requests_total", "Requests", {{"code", "2xx"}});
    Counter& b = registry.counter("requests_total", "Requests", {{"code", "2xx"}});
    Counter& c = registry.counter("requests_total", "Requests", {{"code", "5xx"}});
    CHECK(&a == &b);
    CHECK(&a != &c);
    CHECK_THROWS_AS((void)&registry.gauge("requests_total", "x"), std::invalid_argument); // one type per name
    CHECK_THROWS_AS((void)&registry.counter("bad-name", "x"), std::invalid_argument);
    CHECK_THROWS_AS((void)&registry.counter("9lives", "x"), std::invalid_argument);
    CHECK_THROWS_AS((void)&registry.counter("", "x"), std::invalid_argument);
    CHECK_THROWS_AS((void)registry.function(Type::Histogram, "h", "x", {}, [] { return 1.0; }),
                    std::invalid_argument);
    // Function series live as long as their registration.
    double source = 7;
    {
        const Registration registration =
            registry.function(Type::Gauge, "live_value", "Read at collection", {}, [&] { return source; });
        CHECK(valueOf(registry, "live_value") == 7.0);
        source = 9;
        CHECK(valueOf(registry, "live_value") == 9.0);
    }
    CHECK(!valueOf(registry, "live_value"));
    // A failing reader drops its own sample only.
    const Registration failing =
        registry.function(Type::Gauge, "flaky", "x", {}, []() -> double { throw std::runtime_error("boom"); });
    const Registration fine = registry.function(Type::Gauge, "flaky", "x", {{"k", "v"}}, [] { return 1.0; });
    CHECK(!valueOf(registry, "flaky"));
    CHECK(valueOf(registry, "flaky", {{"k", "v"}}) == 1.0);
    // Moving a registration keeps the series; the moved-from one does nothing.
    Registration moved = registry.function(Type::Counter, "moved_total", "x", {}, [] { return 3.0; });
    Registration target = std::move(moved);
    CHECK(valueOf(registry, "moved_total") == 3.0);
}

void prometheusFormat()
{
    MetricsRegistry registry;
    registry.counter("app_requests_total", "Requests served", {{"path", "/a \"quoted\"\\\n"}}).inc(3);
    registry.gauge("app_temperature", "Current value").set(-2);
    Histogram& h = registry.histogram("app_latency_seconds", "Latency");
    h.observe(2us);
    h.observe(30ms);
    h.observe(20s);
    const std::string text = registry.renderPrometheus();
    CHECK(contains(text, "# HELP app_requests_total Requests served\n# TYPE app_requests_total counter\n"));
    CHECK(contains(text, "app_requests_total{path=\"/a \\\"quoted\\\"\\\\\\n\"} 3\n"));
    CHECK(contains(text, "# TYPE app_temperature gauge\napp_temperature -2\n"));
    CHECK(contains(text, "# TYPE app_latency_seconds histogram\n"));
    CHECK(contains(text, "app_latency_seconds_bucket{le=\"1e-06\"} 0\n"));
    CHECK(contains(text, "app_latency_seconds_bucket{le=\"2.5e-06\"} 1\n"));
    CHECK(contains(text, "app_latency_seconds_bucket{le=\"0.05\"} 2\n"));
    CHECK(contains(text, "app_latency_seconds_bucket{le=\"10\"} 2\n"));
    CHECK(contains(text, "app_latency_seconds_bucket{le=\"+Inf\"} 3\n"));
    CHECK(contains(text, "app_latency_seconds_sum 20.030002\n"));
    CHECK(contains(text, "app_latency_seconds_count 3\n"));
    // Families are sorted by name.
    CHECK(text.find("app_latency_seconds") < text.find("app_requests_total"));
    CHECK(text.find("app_requests_total") < text.find("app_temperature"));
}

void serviceCountsCommands()
{
    miniredis::server::MiniRedisService service;
    const auto& metrics = service.metrics();
    (void)service.execute("SET a 1");
    (void)service.execute("GET a");
    (void)service.execute("INCR a");
    (void)service.execute("SET b notanumber");
    (void)service.execute("INCR b"); // runs, returns an error
    (void)service.execute("NOSUCHCOMMAND");
    (void)service.execute("GET"); // wrong arguments: rejected by the parser
    (void)service.executeArguments({"SET", "c", "binary\r\nvalue"});
    CHECK(valueOf(metrics, "miniredis_commands_total", {{"command", "set"}}) == 3.0);
    CHECK(valueOf(metrics, "miniredis_commands_total", {{"command", "get"}}) == 1.0);
    CHECK(valueOf(metrics, "miniredis_commands_total", {{"command", "incr"}}) == 2.0);
    CHECK(valueOf(metrics, "miniredis_command_errors_total", {{"command", "incr"}}) == 1.0);
    CHECK(valueOf(metrics, "miniredis_command_errors_total", {{"command", "set"}}) == 0.0);
    CHECK(valueOf(metrics, "miniredis_command_parse_errors_total") == 2.0);
    CHECK(valueOf(metrics, "miniredis_command_duration_seconds") == 6.0); // histogram count
    CHECK(valueOf(metrics, "miniredis_keys") == 3.0);
    CHECK(valueOf(metrics, "miniredis_memory_estimated_bytes") > 0.0);
    CHECK(valueOf(metrics, "miniredis_memory_limit_bytes") == 0.0);
    CHECK(valueOf(metrics, "miniredis_uptime_seconds") >= 0.0);
    CHECK(!valueOf(metrics, "miniredis_persistence_healthy")); // persistence off
    // Every command of the table has a series, even before it is used.
    CHECK(valueOf(metrics, "miniredis_commands_total", {{"command", "flushdb"}}) == 0.0);

    // Switched off: nothing is counted or timed.
    service.metrics().setEnabled(false);
    (void)service.execute("GET a");
    (void)service.execute("NOSUCHCOMMAND");
    CHECK(valueOf(metrics, "miniredis_commands_total", {{"command", "get"}}) == 1.0);
    CHECK(valueOf(metrics, "miniredis_command_parse_errors_total") == 2.0);
    CHECK(valueOf(metrics, "miniredis_command_duration_seconds") == 6.0);
}

void tcpServerSeries()
{
    miniredis::server::MiniRedisService service;
    miniredis::net::TcpServerConfig config;
    config.port = 0;
    config.workerCount = 2;
    miniredis::net::TcpServer server(miniredis::net::makeRespProtocol(1 << 20),
                                     miniredis::net::respServiceHandler(service), config);
    const std::uint16_t port = server.start();
    const Labels labels{{"server", "resp"}};
    {
        const auto registrations = miniredis::net::registerServerMetrics(service.metrics(), server, "resp");
        miniredis::client::Client client("127.0.0.1", port);
        (void)client.execute({"SET", "k", "v"});
        (void)client.execute({"GET", "k"});
        const auto& m = service.metrics();
        CHECK(valueOf(m, "miniredis_connections_accepted_total", labels) == 1.0);
        CHECK(valueOf(m, "miniredis_connections_open", labels) == 1.0);
        CHECK(valueOf(m, "miniredis_server_commands_total", labels) == 2.0);
        // "*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$1\r\nv\r\n" is 27 bytes; GET k is 20.
        CHECK(valueOf(m, "miniredis_network_received_bytes_total", labels) == 27.0 + 20.0);
        CHECK(valueOf(m, "miniredis_network_sent_bytes_total", labels) == 5.0 + 7.0); // +OK, $1 v
        CHECK(valueOf(m, "miniredis_thread_pool_workers", labels) == 2.0);
        CHECK(valueOf(m, "miniredis_thread_pool_queued_tasks", labels) == 0.0);
        CHECK(valueOf(m, "miniredis_commands_total", {{"command", "get"}}) == 1.0);
    }
    // Removed with the registrations, before the server goes.
    CHECK(!valueOf(service.metrics(), "miniredis_connections_open", labels));
    server.stop();
}

} // namespace

int main()
{
    return miniredis::testing::runTests({
        {"counters and gauges under contention", countersAndGaugesUnderContention},
        {"histogram statistics", histogramStatistics},
        {"histogram under contention", histogramUnderContention},
        {"registry rules", registryRules},
        {"Prometheus text format", prometheusFormat},
        {"the service counts commands", serviceCountsCommands},
        {"TCP server series", tcpServerSeries},
    });
}
