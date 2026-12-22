#include "metrics/Metrics.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <sstream>
#include <stdexcept>

namespace miniredis::metrics {

namespace {

bool validName(std::string_view name)
{
    if (name.empty()) {
        return false;
    }
    for (std::size_t i = 0; i < name.size(); ++i) {
        const char c = name[i];
        const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == ':';
        const bool digit = c >= '0' && c <= '9';
        if (!letter && !(digit && i > 0)) {
            return false;
        }
    }
    return true;
}

// Shortest text that reads back as the same double; integers without ".0".
std::string formatNumber(double value)
{
    if (std::isinf(value)) {
        return value > 0 ? "+Inf" : "-Inf";
    }
    if (std::isnan(value)) {
        return "NaN";
    }
    if (value == std::floor(value) && std::fabs(value) < 1e15) {
        return std::to_string(static_cast<long long>(value));
    }
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%.9g", value);
    return buffer;
}

std::string renderLabels(const Labels& labels, const std::pair<std::string, std::string>* extra = nullptr)
{
    if (labels.empty() && extra == nullptr) {
        return "";
    }
    std::string out = "{";
    bool first = true;
    const auto add = [&](const std::pair<std::string, std::string>& label) {
        if (!first) {
            out += ',';
        }
        first = false;
        out += label.first;
        out += "=\"";
        out += escapeLabel(label.second);
        out += '"';
    };
    for (const auto& label : labels) {
        add(label);
    }
    if (extra != nullptr) {
        add(*extra);
    }
    out += '}';
    return out;
}

void atomicMin(std::atomic<std::uint64_t>& target, std::uint64_t value) noexcept
{
    std::uint64_t current = target.load(std::memory_order_relaxed);
    while (value < current && !target.compare_exchange_weak(current, value, std::memory_order_relaxed)) {
    }
}

void atomicMax(std::atomic<std::uint64_t>& target, std::uint64_t value) noexcept
{
    std::uint64_t current = target.load(std::memory_order_relaxed);
    while (value > current && !target.compare_exchange_weak(current, value, std::memory_order_relaxed)) {
    }
}

} // namespace

std::size_t shardIndex() noexcept
{
    static std::atomic<std::size_t> next{0};
    thread_local const std::size_t index = next.fetch_add(1, std::memory_order_relaxed) % kShards;
    return index;
}

std::string escapeLabel(std::string_view value)
{
    std::string out;
    out.reserve(value.size());
    for (const char c : value) {
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\n': out += "\\n"; break;
        default: out += c; break;
        }
    }
    return out;
}

std::string_view typeName(Type type) noexcept
{
    switch (type) {
    case Type::Counter: return "counter";
    case Type::Gauge: return "gauge";
    case Type::Histogram: return "histogram";
    }
    return "untyped";
}

// --- Histogram ---------------------------------------------------------------------

std::vector<std::uint64_t> Histogram::defaultLatencyBuckets()
{
    std::vector<std::uint64_t> bounds;
    for (std::uint64_t decade = 1000; decade <= 1'000'000'000ULL; decade *= 10) { // 1 µs .. 1 s
        bounds.push_back(decade);
        bounds.push_back(decade * 5 / 2);
        bounds.push_back(decade * 5);
    }
    bounds.push_back(10'000'000'000ULL); // 10 s
    return bounds;
}

Histogram::Histogram(std::vector<std::uint64_t> upperBoundsNanos)
    : bounds_(std::move(upperBoundsNanos)), shards_(new Shard[kShards])
{
    if (!std::is_sorted(bounds_.begin(), bounds_.end()) ||
        std::adjacent_find(bounds_.begin(), bounds_.end()) != bounds_.end()) {
        throw std::invalid_argument("histogram bucket bounds must be strictly ascending");
    }
    for (std::size_t s = 0; s < kShards; ++s) {
        shards_[s].counts.reset(new std::atomic<std::uint64_t>[bounds_.size() + 1]);
        for (std::size_t i = 0; i <= bounds_.size(); ++i) {
            shards_[s].counts[i].store(0, std::memory_order_relaxed);
        }
    }
}

void Histogram::observe(std::chrono::nanoseconds duration) noexcept
{
    const std::uint64_t nanos = duration.count() < 0 ? 0 : static_cast<std::uint64_t>(duration.count());
    // First bucket whose upper bound is >= the value (Prometheus "le").
    const auto bucket =
        static_cast<std::size_t>(std::lower_bound(bounds_.begin(), bounds_.end(), nanos) - bounds_.begin());
    Shard& shard = shards_[shardIndex()];
    shard.counts[bucket].fetch_add(1, std::memory_order_relaxed);
    shard.sum.fetch_add(nanos, std::memory_order_relaxed);
    atomicMin(shard.min, nanos);
    atomicMax(shard.max, nanos);
    shard.count.fetch_add(1, std::memory_order_relaxed);
}

Histogram::Snapshot Histogram::snapshot() const
{
    Snapshot out;
    out.upperBoundsNanos = bounds_;
    out.counts.assign(bounds_.size() + 1, 0);
    std::uint64_t min = UINT64_MAX;
    for (std::size_t s = 0; s < kShards; ++s) {
        const Shard& shard = shards_[s];
        for (std::size_t i = 0; i <= bounds_.size(); ++i) {
            out.counts[i] += shard.counts[i].load(std::memory_order_relaxed);
        }
        out.sumNanos += shard.sum.load(std::memory_order_relaxed);
        min = std::min(min, shard.min.load(std::memory_order_relaxed));
        out.maxNanos = std::max(out.maxNanos, shard.max.load(std::memory_order_relaxed));
    }
    // The count is the sum of the buckets, so a snapshot taken during
    // updates is still self-consistent (Prometheus requires the +Inf bucket
    // to equal the count). Sum, min and max may be one update apart.
    for (const std::uint64_t c : out.counts) {
        out.count += c;
    }
    out.minNanos = out.count == 0 || min == UINT64_MAX ? 0 : min;
    if (out.count == 0) {
        out.maxNanos = 0;
        out.sumNanos = 0;
    }
    return out;
}

double Histogram::Snapshot::quantileNanos(double q) const
{
    if (count == 0) {
        return 0;
    }
    q = std::clamp(q, 0.0, 1.0);
    const double rank = q * static_cast<double>(count);
    double seen = 0;
    for (std::size_t i = 0; i < counts.size(); ++i) {
        if (counts[i] == 0) {
            continue;
        }
        const double next = seen + static_cast<double>(counts[i]);
        if (next >= rank) {
            const double lower = i == 0 ? 0.0 : static_cast<double>(upperBoundsNanos[i - 1]);
            const double upper =
                i < upperBoundsNanos.size() ? static_cast<double>(upperBoundsNanos[i]) : static_cast<double>(maxNanos);
            const double fraction = (rank - seen) / static_cast<double>(counts[i]);
            const double estimate = lower + (upper - lower) * fraction;
            return std::clamp(estimate, static_cast<double>(minNanos), static_cast<double>(maxNanos));
        }
        seen = next;
    }
    return static_cast<double>(maxNanos);
}

void Histogram::Snapshot::merge(const Snapshot& other)
{
    if (other.count == 0) {
        return;
    }
    if (count == 0) {
        *this = other;
        return;
    }
    if (other.upperBoundsNanos != upperBoundsNanos) {
        throw std::invalid_argument("cannot merge histograms with different buckets");
    }
    for (std::size_t i = 0; i < counts.size(); ++i) {
        counts[i] += other.counts[i];
    }
    count += other.count;
    sumNanos += other.sumNanos;
    minNanos = std::min(minNanos, other.minNanos);
    maxNanos = std::max(maxNanos, other.maxNanos);
}

// --- Registry --------------------------------------------------------------------------

struct MetricsRegistry::Series {
    Labels labels;
    std::uint64_t id = 0; // function series only
    std::unique_ptr<Counter> counter;
    std::unique_ptr<Gauge> gauge;
    std::unique_ptr<Histogram> histogram;
    std::function<double()> read;
};

struct MetricsRegistry::FamilyData {
    std::string name;
    std::string help;
    Type type = Type::Counter;
    std::vector<std::unique_ptr<Series>> series;
};

MetricsRegistry::MetricsRegistry() = default;
MetricsRegistry::~MetricsRegistry() = default;

MetricsRegistry::FamilyData& MetricsRegistry::familyLocked(const std::string& name, const std::string& help,
                                                          Type type)
{
    if (!validName(name)) {
        throw std::invalid_argument("invalid metric name '" + name + "'");
    }
    for (const auto& family : families_) {
        if (family->name == name) {
            if (family->type != type) {
                throw std::invalid_argument("metric '" + name + "' is already a " + std::string(typeName(family->type)));
            }
            return *family;
        }
    }
    auto family = std::make_unique<FamilyData>();
    family->name = name;
    family->help = help;
    family->type = type;
    families_.push_back(std::move(family));
    return *families_.back();
}

Counter& MetricsRegistry::counter(const std::string& name, const std::string& help, const Labels& labels)
{
    const std::lock_guard lock(mutex_);
    FamilyData& family = familyLocked(name, help, Type::Counter);
    for (const auto& series : family.series) {
        if (series->labels == labels && series->counter) {
            return *series->counter;
        }
    }
    auto series = std::make_unique<Series>();
    series->labels = labels;
    series->counter = std::make_unique<Counter>();
    family.series.push_back(std::move(series));
    return *family.series.back()->counter;
}

Gauge& MetricsRegistry::gauge(const std::string& name, const std::string& help, const Labels& labels)
{
    const std::lock_guard lock(mutex_);
    FamilyData& family = familyLocked(name, help, Type::Gauge);
    for (const auto& series : family.series) {
        if (series->labels == labels && series->gauge) {
            return *series->gauge;
        }
    }
    auto series = std::make_unique<Series>();
    series->labels = labels;
    series->gauge = std::make_unique<Gauge>();
    family.series.push_back(std::move(series));
    return *family.series.back()->gauge;
}

Histogram& MetricsRegistry::histogram(const std::string& name, const std::string& help, const Labels& labels)
{
    const std::lock_guard lock(mutex_);
    FamilyData& family = familyLocked(name, help, Type::Histogram);
    for (const auto& series : family.series) {
        if (series->labels == labels && series->histogram) {
            return *series->histogram;
        }
    }
    auto series = std::make_unique<Series>();
    series->labels = labels;
    series->histogram = std::make_unique<Histogram>();
    family.series.push_back(std::move(series));
    return *family.series.back()->histogram;
}

Registration MetricsRegistry::function(Type type, const std::string& name, const std::string& help,
                                       const Labels& labels, std::function<double()> read)
{
    if (type == Type::Histogram || !read) {
        throw std::invalid_argument("function series must be a counter or gauge with a reader");
    }
    const std::lock_guard lock(mutex_);
    FamilyData& family = familyLocked(name, help, type);
    auto series = std::make_unique<Series>();
    series->labels = labels;
    series->id = nextId_++;
    series->read = std::move(read);
    const std::uint64_t id = series->id;
    family.series.push_back(std::move(series));
    return Registration(this, id);
}

void MetricsRegistry::unregister(std::uint64_t id)
{
    const std::lock_guard lock(mutex_);
    for (const auto& family : families_) {
        auto& series = family->series;
        series.erase(std::remove_if(series.begin(), series.end(), [id](const auto& s) { return s->id == id; }),
                     series.end());
    }
}

std::vector<Family> MetricsRegistry::collect() const
{
    const std::lock_guard lock(mutex_);
    std::vector<Family> out;
    out.reserve(families_.size());
    for (const auto& data : families_) {
        if (data->series.empty()) {
            continue; // every function series was removed
        }
        Family family{data->name, data->help, data->type, {}};
        for (const auto& series : data->series) {
            Sample sample;
            sample.labels = series->labels;
            if (series->counter) {
                sample.value = static_cast<double>(series->counter->value());
            } else if (series->gauge) {
                sample.value = static_cast<double>(series->gauge->value());
            } else if (series->histogram) {
                sample.histogram = series->histogram->snapshot();
            } else if (series->read) {
                try {
                    sample.value = series->read();
                } catch (...) {
                    continue; // a failing reader drops its sample, not the scrape
                }
            }
            family.samples.push_back(std::move(sample));
        }
        out.push_back(std::move(family));
    }
    std::sort(out.begin(), out.end(), [](const Family& a, const Family& b) { return a.name < b.name; });
    return out;
}

std::string MetricsRegistry::renderPrometheus() const
{
    std::ostringstream out;
    for (const Family& family : collect()) {
        out << "# HELP " << family.name << ' ' << family.help << '\n';
        out << "# TYPE " << family.name << ' ' << typeName(family.type) << '\n';
        for (const Sample& sample : family.samples) {
            if (!sample.histogram) {
                out << family.name << renderLabels(sample.labels) << ' ' << formatNumber(sample.value) << '\n';
                continue;
            }
            const Histogram::Snapshot& h = *sample.histogram;
            std::uint64_t cumulative = 0;
            for (std::size_t i = 0; i < h.counts.size(); ++i) {
                cumulative += h.counts[i];
                const std::string le =
                    i < h.upperBoundsNanos.size() ? formatNumber(double(h.upperBoundsNanos[i]) / 1e9) : "+Inf";
                const std::pair<std::string, std::string> bound{"le", le};
                out << family.name << "_bucket" << renderLabels(sample.labels, &bound) << ' ' << cumulative << '\n';
            }
            out << family.name << "_sum" << renderLabels(sample.labels) << ' ' << formatNumber(double(h.sumNanos) / 1e9)
                << '\n';
            out << family.name << "_count" << renderLabels(sample.labels) << ' ' << h.count << '\n';
        }
    }
    return out.str();
}

// --- Registration -----------------------------------------------------------------------

Registration::~Registration()
{
    if (registry_ != nullptr) {
        registry_->unregister(id_);
    }
}

Registration::Registration(Registration&& other) noexcept : registry_(other.registry_), id_(other.id_)
{
    other.registry_ = nullptr;
}

Registration& Registration::operator=(Registration&& other) noexcept
{
    if (this != &other) {
        if (registry_ != nullptr) {
            registry_->unregister(id_);
        }
        registry_ = other.registry_;
        id_ = other.id_;
        other.registry_ = nullptr;
    }
    return *this;
}

} // namespace miniredis::metrics
