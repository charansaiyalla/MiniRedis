#pragma once

// Metrics for the MiniRedis servers (docs/metrics.md).
//
// Three kinds, all thread-safe and lock-free to update:
//   Counter    a total that only goes up (commands run, bytes sent)
//   Gauge      a value that goes up and down (open connections)
//   Histogram  a distribution of durations in fixed buckets, with count,
//              sum, min and max; percentiles are estimated from the buckets
//
// Values that already live elsewhere (the number of keys, a TCP server's
// counters, persistence state) are not copied into the registry: a
// *function* series reads them when the metrics are collected, so the hot
// path pays nothing for them.
//
// A MetricsRegistry holds named families of series, each series with its own
// labels, and renders them in the Prometheus text format (version 0.0.4) or
// as data for the JSON endpoint. Function series are owned by a
// Registration: destroying it removes the series, so a server that goes away
// cannot leave a dangling callback behind.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace miniredis::metrics {

using Labels = std::vector<std::pair<std::string, std::string>>;

// Updates are spread over this many cache lines, one chosen per thread, so
// threads that update the same metric do not fight over one cache line
// (measured in docs/benchmark_results/metrics.md). Reads add them up.
inline constexpr std::size_t kShards = 8;
// The shard of the calling thread (threads are numbered round-robin).
[[nodiscard]] std::size_t shardIndex() noexcept;

class Counter {
public:
    void inc(std::uint64_t amount = 1) noexcept
    {
        cells_[shardIndex()].value.fetch_add(amount, std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t value() const noexcept
    {
        std::uint64_t total = 0;
        for (const Cell& cell : cells_) {
            total += cell.value.load(std::memory_order_relaxed);
        }
        return total;
    }

private:
    struct alignas(64) Cell {
        std::atomic<std::uint64_t> value{0};
    };
    Cell cells_[kShards];
};

class Gauge {
public:
    void set(std::int64_t value) noexcept { value_.store(value, std::memory_order_relaxed); }
    void add(std::int64_t amount) noexcept { value_.fetch_add(amount, std::memory_order_relaxed); }
    [[nodiscard]] std::int64_t value() const noexcept { return value_.load(std::memory_order_relaxed); }

private:
    std::atomic<std::int64_t> value_{0};
};

// Durations, in nanoseconds internally, reported in seconds.
class Histogram {
public:
    // Upper bounds of the buckets in nanoseconds, ascending; a last bucket
    // (+Inf) is added. Default: 1 µs to 10 s in 1-2.5-5 steps (22 buckets).
    explicit Histogram(std::vector<std::uint64_t> upperBoundsNanos = defaultLatencyBuckets());

    void observe(std::chrono::nanoseconds duration) noexcept;

    struct Snapshot {
        std::vector<std::uint64_t> upperBoundsNanos;
        std::vector<std::uint64_t> counts; // per bucket, not cumulative; last = +Inf
        std::uint64_t count = 0;
        std::uint64_t sumNanos = 0;
        std::uint64_t minNanos = 0; // 0 when count == 0
        std::uint64_t maxNanos = 0;

        // Estimated quantile (0 < q <= 1) in nanoseconds: the bucket that
        // holds it, interpolated linearly, clamped to [min, max]. Exact to
        // within that bucket's width. 0 when empty.
        [[nodiscard]] double quantileNanos(double q) const;
        [[nodiscard]] double averageNanos() const { return count == 0 ? 0.0 : double(sumNanos) / double(count); }
        // Adds another snapshot with the same buckets.
        void merge(const Snapshot& other);
    };
    [[nodiscard]] Snapshot snapshot() const;

    [[nodiscard]] static std::vector<std::uint64_t> defaultLatencyBuckets();

private:
    // One per shard, each on its own cache lines.
    struct alignas(64) Shard {
        std::atomic<std::uint64_t> count{0};
        std::atomic<std::uint64_t> sum{0};
        std::atomic<std::uint64_t> min{UINT64_MAX};
        std::atomic<std::uint64_t> max{0};
        std::unique_ptr<std::atomic<std::uint64_t>[]> counts;
    };

    std::vector<std::uint64_t> bounds_;
    std::unique_ptr<Shard[]> shards_;
};

enum class Type { Counter, Gauge, Histogram };
[[nodiscard]] std::string_view typeName(Type type) noexcept; // "counter", "gauge", "histogram"

// One collected series.
struct Sample {
    Labels labels;
    double value = 0;                        // Counter, Gauge
    std::optional<Histogram::Snapshot> histogram; // Histogram
};

struct Family {
    std::string name;
    std::string help;
    Type type = Type::Counter;
    std::vector<Sample> samples;
};

class MetricsRegistry;

// Removes a function series when destroyed. Movable, not copyable.
class Registration {
public:
    Registration() = default;
    Registration(MetricsRegistry* registry, std::uint64_t id) : registry_(registry), id_(id) {}
    ~Registration();
    Registration(Registration&& other) noexcept;
    Registration& operator=(Registration&& other) noexcept;
    Registration(const Registration&) = delete;
    Registration& operator=(const Registration&) = delete;

private:
    MetricsRegistry* registry_ = nullptr;
    std::uint64_t id_ = 0;
};

class MetricsRegistry {
public:
    MetricsRegistry();
    ~MetricsRegistry();
    MetricsRegistry(const MetricsRegistry&) = delete;
    MetricsRegistry& operator=(const MetricsRegistry&) = delete;

    // The series with these labels, created on first use. The reference
    // stays valid as long as the registry. Names must match
    // [a-zA-Z_:][a-zA-Z0-9_:]* and keep one type; throws
    // std::invalid_argument otherwise.
    Counter& counter(const std::string& name, const std::string& help, const Labels& labels = {});
    Gauge& gauge(const std::string& name, const std::string& help, const Labels& labels = {});
    Histogram& histogram(const std::string& name, const std::string& help, const Labels& labels = {});

    // A series whose value `read` returns at collection time (it must be
    // thread-safe and cheap). Removed when the Registration is destroyed.
    [[nodiscard]] Registration function(Type type, const std::string& name, const std::string& help,
                                        const Labels& labels, std::function<double()> read);

    // Collection: every family, sorted by name; series in creation order.
    [[nodiscard]] std::vector<Family> collect() const;
    [[nodiscard]] std::string renderPrometheus() const;

    // Instrumented code checks this before timing anything, so that
    // metrics can be switched off (MINIREDIS_METRICS=off) and the overhead
    // measured.
    void setEnabled(bool enabled) noexcept { enabled_.store(enabled, std::memory_order_relaxed); }
    [[nodiscard]] bool enabled() const noexcept { return enabled_.load(std::memory_order_relaxed); }

private:
    friend class Registration;
    struct Series;
    struct FamilyData;
    FamilyData& familyLocked(const std::string& name, const std::string& help, Type type);
    void unregister(std::uint64_t id);

    mutable std::mutex mutex_;
    std::vector<std::unique_ptr<FamilyData>> families_;
    std::uint64_t nextId_ = 1;
    std::atomic<bool> enabled_{true};
};

// Escapes a label value for the Prometheus text format.
[[nodiscard]] std::string escapeLabel(std::string_view value);

} // namespace miniredis::metrics
