// MiniRedis benchmark harness (Phase 14).
//
// Implements docs/benchmark_plan.md. This executable is for measurement
// only: it is not part of CTest and contains no timing assertions. Every
// benchmark verifies its own outcome, and a failed verification is reported
// as FAILED in the output.
//
// Methodology summary (details in the plan):
//   * Warm-up repetition first, then N measured repetitions.
//   * All inputs are generated before timing starts. Stores are rebuilt
//     between repetitions outside the timed region.
//   * Latency is measured per batch of operations, because a single
//     operation is shorter than the 100 ns timer resolution.
//   * Results pass through doNotOptimize() and a verified checksum, so the
//     compiler cannot remove the measured work.
//   * Heap allocations are counted by replacing the global operator new in
//     this executable only; production code is unchanged.
//
// Output is Markdown.

#include "cli/CLI.hpp"
#include "parser/Parser.hpp"
#include "processor/CommandProcessor.hpp"
#include "storage/StorageEngine.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <new>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
// <windows.h> defines ERROR and DELETE as macros. The MiniRedis headers were
// included first, so their enums are already declared; undefine the macros so
// CommandStatus::ERROR and CommandType::DELETE can still be used below.
#undef ERROR
#undef DELETE
#endif

// --- Allocation counting (benchmark executable only) ------------------------

namespace {
std::uint64_t g_allocationCount = 0;
std::uint64_t g_allocatedBytes = 0;
} // namespace

// Replaceable global allocation functions ([new.delete.single]). The array
// forms forward to these by default. Single-threaded, so plain counters.
void* operator new(std::size_t size)
{
    ++g_allocationCount;
    g_allocatedBytes += size;
    if (void* memory = std::malloc(size == 0 ? 1 : size)) {
        return memory;
    }
    throw std::bad_alloc();
}

// GCC's -Wmismatched-new-delete fires here as a false positive: after
// inlining it sees free() applied to memory from operator new, not knowing
// that this program's operator new (above) obtains it with malloc(). The
// pairing is correct, so the warning is silenced for these two functions only.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#endif
void operator delete(void* memory) noexcept
{
    std::free(memory);
}

void operator delete(void* memory, std::size_t) noexcept
{
    std::free(memory);
}
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

namespace {

using miniredis::cli::CLI;
using miniredis::parser::Command;
using miniredis::parser::CommandType;
using miniredis::parser::Parser;
using miniredis::parser::ParseResult;
using miniredis::processor::CommandProcessor;
using miniredis::processor::CommandResult;
using miniredis::processor::CommandStatus;
using miniredis::storage::StorageEngine;
using Clock = std::chrono::steady_clock;

// --- Configuration -------------------------------------------------------------

struct Config {
    std::size_t reps = 7;
    bool repsOverridden = false;
    bool quick = false;
    std::string only;
    std::string exe;
};

Config g_config;

bool sectionEnabled(std::string_view section)
{
    return g_config.only.empty() || g_config.only == section;
}

std::size_t repsFor(std::size_t entries)
{
    if (g_config.repsOverridden || g_config.quick) {
        return g_config.reps;
    }
    return entries >= 1'000'000 ? 3 : g_config.reps;
}

// --- Compiler barrier ------------------------------------------------------------

// Tells the compiler the value is used, so computations producing it cannot
// be removed or hoisted out of the timed loop.
template <class T>
void doNotOptimize(const T& value)
{
#if defined(__GNUC__) || defined(__clang__)
    __asm__ __volatile__("" : : "r"(&value) : "memory");
#else
    static const void* volatile sink = nullptr;
    sink = &value;
#endif
}

// --- Statistics ------------------------------------------------------------------

double nanoseconds(Clock::duration duration)
{
    return std::chrono::duration<double, std::nano>(duration).count();
}

// Nearest-rank percentile of an already sorted sample.
double percentile(const std::vector<double>& sorted, double p)
{
    if (sorted.empty()) {
        return 0.0;
    }
    const double rank = p / 100.0 * static_cast<double>(sorted.size());
    std::size_t index = static_cast<std::size_t>(rank);
    if (static_cast<double>(index) < rank) {
        ++index;
    }
    index = std::clamp<std::size_t>(index, 1, sorted.size()) - 1;
    return sorted[index];
}

double median(std::vector<double> values)
{
    std::sort(values.begin(), values.end());
    return percentile(values, 50.0);
}

struct Measurement {
    std::size_t operationsPerRep = 0;
    std::vector<double> repNsPerOp;    // one value per measured repetition
    std::vector<double> batchNsPerOp;  // pooled over measured repetitions
    std::uint64_t allocations = 0;     // over measured repetitions
    std::uint64_t allocatedBytes = 0;  // over measured repetitions
    bool ok = true;
};

constexpr std::size_t kBatchSize = 256;

// Runs one warm-up and `reps` measured repetitions.
//   setup()            - prepares state; never timed
//   body(begin, end)   - performs operations [begin, end); timed per batch
//   verify()           - checks the outcome of the repetition; never timed
template <class Setup, class Body, class Verify>
Measurement measure(std::size_t operations, std::size_t reps, std::size_t batchSize, Setup&& setup,
                    Body&& body, Verify&& verify)
{
    Measurement m;
    m.operationsPerRep = operations;
    const std::size_t batch = std::max<std::size_t>(1, std::min(operations, batchSize));
    const std::size_t batchesPerRep = (operations + batch - 1) / batch;
    m.repNsPerOp.reserve(reps);
    m.batchNsPerOp.reserve(batchesPerRep * reps);

    for (std::size_t rep = 0; rep <= reps; ++rep) {
        const bool measured = rep > 0; // repetition 0 is the warm-up
        setup();

        const std::uint64_t allocationsBefore = g_allocationCount;
        const std::uint64_t bytesBefore = g_allocatedBytes;
        const Clock::time_point passStart = Clock::now();
        for (std::size_t begin = 0; begin < operations; begin += batch) {
            const std::size_t end = std::min(operations, begin + batch);
            const Clock::time_point t0 = Clock::now();
            body(begin, end);
            const Clock::time_point t1 = Clock::now();
            if (measured) {
                m.batchNsPerOp.push_back(nanoseconds(t1 - t0) / static_cast<double>(end - begin));
            }
        }
        const Clock::time_point passEnd = Clock::now();
        const std::uint64_t allocations = g_allocationCount - allocationsBefore;
        const std::uint64_t bytes = g_allocatedBytes - bytesBefore;

        if (!verify()) {
            m.ok = false;
        }
        if (measured) {
            m.repNsPerOp.push_back(nanoseconds(passEnd - passStart) /
                                   static_cast<double>(operations));
            m.allocations += allocations;
            m.allocatedBytes += bytes;
        }
    }
    return m;
}

// --- Output ----------------------------------------------------------------------

std::string formatRate(double opsPerSecond)
{
    if (opsPerSecond >= 1e6) {
        return std::format("{:.2f} M", opsPerSecond / 1e6);
    }
    if (opsPerSecond >= 1e3) {
        return std::format("{:.1f} K", opsPerSecond / 1e3);
    }
    return std::format("{:.1f}", opsPerSecond);
}

std::string formatCount(std::size_t n)
{
    std::string digits = std::to_string(n);
    for (std::size_t i = digits.size(); i > 3; i -= 3) {
        digits.insert(i - 3, ",");
    }
    return digits;
}

std::string formatBytes(double bytes)
{
    const double magnitude = bytes < 0 ? -bytes : bytes;
    if (magnitude >= 1024.0 * 1024.0) {
        return std::format("{:.1f} MiB", bytes / (1024.0 * 1024.0));
    }
    if (magnitude >= 1024.0) {
        return std::format("{:.1f} KiB", bytes / 1024.0);
    }
    return std::format("{:.0f} B", bytes);
}

void printTableHeader()
{
    std::cout << "| Benchmark | Entries | Profile | Throughput (median, min–max) | ns/op (median) "
                 "| P50 | P95 | P99 | Max | Allocs/op | Bytes/op | Status |\n"
              << "|---|---:|---|---|---:|---:|---:|---:|---:|---:|---:|---|\n";
}

void printRow(std::string_view name, std::size_t entries, std::string_view profile, const Measurement& m)
{
    std::vector<double> rates;
    rates.reserve(m.repNsPerOp.size());
    for (const double ns : m.repNsPerOp) {
        rates.push_back(1e9 / ns);
    }
    std::sort(rates.begin(), rates.end());
    std::vector<double> batches = m.batchNsPerOp;
    std::sort(batches.begin(), batches.end());

    const double measuredOps =
        static_cast<double>(m.operationsPerRep) * static_cast<double>(m.repNsPerOp.size());
    const bool hasPercentiles = batches.size() >= 20;
    const auto pct = [&](double p) {
        return hasPercentiles ? std::format("{:.1f}", percentile(batches, p)) : std::string("n/a");
    };

    std::cout << "| " << name << " | " << formatCount(entries) << " | " << profile << " | "
              << formatRate(median(rates)) << "/s (" << formatRate(rates.front()) << "–"
              << formatRate(rates.back()) << ") | " << std::format("{:.1f}", median(m.repNsPerOp))
              << " | " << pct(50) << " | " << pct(95) << " | " << pct(99) << " | "
              << (hasPercentiles ? std::format("{:.1f}", batches.back()) : std::string("n/a"))
              << " | " << std::format("{:.2f}", static_cast<double>(m.allocations) / measuredOps)
              << " | " << std::format("{:.1f}", static_cast<double>(m.allocatedBytes) / measuredOps)
              << " | " << (m.ok ? "ok" : "**FAILED**") << " |\n";
}

// --- Deterministic data ----------------------------------------------------------

struct Profile {
    std::string_view name;
    std::size_t keyLength;
    std::size_t valueLength;
};

constexpr Profile kShort{"short", 8, 8};
constexpr Profile kMedium{"medium", 32, 128};
constexpr Profile kLongKey{"long_key", 256, 16};
constexpr Profile kLargeValue{"large_value", 16, 4096};

// prefix + zero-padded index, exactly `length` characters long.
std::string makeKey(char prefix, std::size_t index, std::size_t length)
{
    std::string key(length, '0');
    key[0] = prefix;
    for (std::size_t pos = length; index > 0 && pos > 1; index /= 10) {
        key[--pos] = static_cast<char>('0' + static_cast<int>(index % 10));
    }
    return key;
}

std::string makeValue(char base, std::size_t index, std::size_t length)
{
    return std::string(length, static_cast<char>(base + static_cast<int>(index % 26)));
}

// Fisher–Yates shuffle driven by mt19937 directly: std::shuffle and the
// standard distributions are implementation-defined, this is not.
std::vector<std::size_t> shuffledOrder(std::size_t n, std::uint32_t seed)
{
    std::vector<std::size_t> order(n);
    for (std::size_t i = 0; i < n; ++i) {
        order[i] = i;
    }
    std::mt19937 rng(seed);
    for (std::size_t i = n; i > 1; --i) {
        const std::size_t j = static_cast<std::size_t>(rng()) % i;
        std::swap(order[i - 1], order[j]);
    }
    return order;
}

constexpr std::uint32_t kOrderSeed = 20240601;
constexpr std::uint32_t kWorkloadSeed = 42;

struct Dataset {
    std::vector<std::string> keys;
    std::vector<std::string> missingKeys;
    std::vector<std::string> values;
    std::vector<std::string> newValues;
    std::vector<std::size_t> order;
};

Dataset makeDataset(std::size_t n, const Profile& profile)
{
    Dataset d;
    d.keys.reserve(n);
    d.missingKeys.reserve(n);
    d.values.reserve(n);
    d.newValues.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        d.keys.push_back(makeKey('k', i, profile.keyLength));
        d.missingKeys.push_back(makeKey('m', i, profile.keyLength));
        d.values.push_back(makeValue('a', i, profile.valueLength));
        d.newValues.push_back(makeValue('A', i, profile.valueLength));
    }
    d.order = shuffledOrder(n, kOrderSeed);
    return d;
}

void fill(StorageEngine& store, const Dataset& d)
{
    for (std::size_t i = 0; i < d.keys.size(); ++i) {
        store.set(d.keys[i], d.values[i]);
    }
}

// --- Section A/C: basic storage operations ---------------------------------------

enum class Op { SetNew, SetOverwrite, GetHit, GetMiss, DeleteHit, DeleteMiss, ExistsHit, ExistsMiss };

std::string_view opName(Op op)
{
    switch (op) {
    case Op::SetNew:       return "set_new";
    case Op::SetOverwrite: return "set_overwrite";
    case Op::GetHit:       return "get_hit";
    case Op::GetMiss:      return "get_miss";
    case Op::DeleteHit:    return "delete_hit";
    case Op::DeleteMiss:   return "delete_miss";
    case Op::ExistsHit:    return "exists_hit";
    case Op::ExistsMiss:   return "exists_miss";
    }
    return "unknown";
}

Measurement runStorageOp(Op op, const Dataset& d, std::size_t reps)
{
    const std::size_t n = d.keys.size();
    StorageEngine store;
    std::size_t counter = 0;

    const bool mutates = op == Op::SetNew || op == Op::SetOverwrite || op == Op::DeleteHit;
    if (!mutates) {
        fill(store, d); // read-only and miss benchmarks share one populated store
    }

    auto setup = [&] {
        counter = 0;
        if (op == Op::SetNew) {
            store = StorageEngine{};
        } else if (op == Op::SetOverwrite || op == Op::DeleteHit) {
            store = StorageEngine{};
            fill(store, d);
        }
    };

    auto body = [&](std::size_t begin, std::size_t end) {
        for (std::size_t i = begin; i < end; ++i) {
            const std::size_t k = d.order[i];
            switch (op) {
            case Op::SetNew:
                store.set(d.keys[k], d.values[k]);
                break;
            case Op::SetOverwrite:
                store.set(d.keys[k], d.newValues[k]);
                break;
            case Op::GetHit: {
                const auto value = store.get(d.keys[k]);
                doNotOptimize(value);
                if (value.has_value()) {
                    ++counter;
                }
                break;
            }
            case Op::GetMiss: {
                const auto value = store.get(d.missingKeys[k]);
                doNotOptimize(value);
                if (value.has_value()) {
                    ++counter;
                }
                break;
            }
            case Op::DeleteHit:
                if (store.remove(d.keys[k])) {
                    ++counter;
                }
                break;
            case Op::DeleteMiss:
                if (store.remove(d.missingKeys[k])) {
                    ++counter;
                }
                break;
            case Op::ExistsHit:
                if (store.exists(d.keys[k])) {
                    ++counter;
                }
                break;
            case Op::ExistsMiss:
                if (store.exists(d.missingKeys[k])) {
                    ++counter;
                }
                break;
            }
        }
        doNotOptimize(counter);
    };

    auto verify = [&] {
        switch (op) {
        case Op::SetNew:
            return store.size() == n && store.get(d.keys[0]) == d.values[0];
        case Op::SetOverwrite:
            return store.size() == n && store.get(d.keys[0]) == d.newValues[0];
        case Op::GetHit:
        case Op::ExistsHit:
            return counter == n;
        case Op::GetMiss:
        case Op::DeleteMiss:
        case Op::ExistsMiss:
            return counter == 0 && store.size() == n;
        case Op::DeleteHit:
            return counter == n && store.size() == 0;
        }
        return false;
    };

    return measure(n, reps, kBatchSize, setup, body, verify);
}

void sectionBasic()
{
    std::cout << "\n## A. Basic storage operations (profile `short`, random order)\n\n";
    printTableHeader();
    const std::vector<std::size_t> sizes = g_config.quick
                                               ? std::vector<std::size_t>{100, 1'000, 10'000}
                                               : std::vector<std::size_t>{100, 1'000, 10'000, 100'000, 1'000'000};
    const Op ops[] = {Op::SetNew,     Op::SetOverwrite, Op::GetHit,    Op::GetMiss,
                      Op::DeleteHit,  Op::DeleteMiss,   Op::ExistsHit, Op::ExistsMiss};
    for (const Op op : ops) {
        for (const std::size_t n : sizes) {
            const Dataset d = makeDataset(n, kShort);
            printRow(opName(op), n, kShort.name, runStorageOp(op, d, repsFor(n)));
        }
    }
}

void sectionProfiles()
{
    std::cout << "\n## C. Key and value sizes (random order)\n\n";
    printTableHeader();
    const Op ops[] = {Op::SetNew, Op::SetOverwrite, Op::GetHit, Op::GetMiss, Op::DeleteHit, Op::ExistsHit};
    struct Case {
        Profile profile;
        std::vector<std::size_t> sizes;
    };
    const std::vector<Case> cases =
        g_config.quick ? std::vector<Case>{{kMedium, {1'000}}, {kLongKey, {1'000}}, {kLargeValue, {1'000}}}
                       : std::vector<Case>{{kMedium, {1'000, 10'000, 100'000}},
                                           {kLongKey, {1'000, 10'000, 100'000}},
                                           {kLargeValue, {1'000, 10'000}}};
    for (const Case& c : cases) {
        for (const std::size_t n : c.sizes) {
            const Dataset d = makeDataset(n, c.profile);
            for (const Op op : ops) {
                printRow(opName(op), n, c.profile.name, runStorageOp(op, d, repsFor(n)));
            }
        }
    }
}

// --- Section B: SIZE and CLEAR ---------------------------------------------------

void sectionSizeClear()
{
    std::cout << "\n## B. SIZE and CLEAR (profile `short`)\n\n"
              << "`size`: 1,000,000 calls per repetition on a store of the given size.\n\n";
    printTableHeader();
    const std::size_t calls = g_config.quick ? 100'000 : 1'000'000;
    const std::vector<std::size_t> sizeSizes = g_config.quick
                                                   ? std::vector<std::size_t>{0, 100, 10'000}
                                                   : std::vector<std::size_t>{0, 100, 10'000, 1'000'000};
    for (const std::size_t n : sizeSizes) {
        const Dataset d = makeDataset(n, kShort);
        StorageEngine store;
        fill(store, d);
        std::size_t sum = 0;
        const Measurement m = measure(
            calls, g_config.reps, kBatchSize, [&] { sum = 0; },
            [&](std::size_t begin, std::size_t end) {
                for (std::size_t i = begin; i < end; ++i) {
                    const std::size_t s = store.size();
                    doNotOptimize(s);
                    sum += s;
                }
            },
            [&] { return sum == n * calls; });
        printRow("size", n, kShort.name, m);
    }

    std::cout << "\n`clear`: one timed `clear()` per repetition. The store is refilled outside the "
                 "timer before each one, so an empty store is never measured. ns/op is per `clear()` "
                 "call; ns per entry is shown separately.\n\n"
              << "| Benchmark | Entries | Repetitions | ns per clear (median) | min | max | ns per entry "
                 "(median) | Allocs per clear | Status |\n"
              << "|---|---:|---:|---:|---:|---:|---:|---:|---|\n";
    const std::vector<std::size_t> clearSizes = g_config.quick
                                                    ? std::vector<std::size_t>{100, 1'000, 10'000}
                                                    : std::vector<std::size_t>{100, 1'000, 10'000, 100'000, 1'000'000};
    for (const std::size_t n : clearSizes) {
        const std::size_t reps = g_config.quick ? 3 : (n <= 10'000 ? 31 : (n <= 100'000 ? 7 : 3));
        const Dataset d = makeDataset(n, kShort);
        StorageEngine store;
        const Measurement m = measure(
            1, reps, 1,
            [&] {
                store = StorageEngine{};
                fill(store, d);
            },
            [&](std::size_t, std::size_t) { store.clear(); }, [&] { return store.size() == 0; });
        std::vector<double> sorted = m.repNsPerOp;
        std::sort(sorted.begin(), sorted.end());
        const double med = median(sorted);
        std::cout << "| clear | " << formatCount(n) << " | " << reps << " | " << std::format("{:.0f}", med)
                  << " | " << std::format("{:.0f}", sorted.front()) << " | "
                  << std::format("{:.0f}", sorted.back()) << " | "
                  << std::format("{:.2f}", med / static_cast<double>(n)) << " | "
                  << std::format("{:.1f}", static_cast<double>(m.allocations) /
                                               static_cast<double>(reps))
                  << " | " << (m.ok ? "ok" : "**FAILED**") << " |\n";
    }
}

// --- Section D: workload patterns ------------------------------------------------

enum class Kind : std::uint8_t { Get, Set, Delete };

struct WorkOp {
    Kind kind;
    std::uint32_t key;
};

// Builds `count` operations with the given percentages of GET and SET (the
// rest DELETE) over `keySpace` candidate keys.
std::vector<WorkOp> makeWorkload(std::size_t count, unsigned getPct, unsigned setPct, std::size_t keySpace)
{
    std::mt19937 rng(kWorkloadSeed);
    std::vector<WorkOp> ops;
    ops.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto roll = rng() % 100;
        const Kind kind = roll < getPct ? Kind::Get : (roll < getPct + setPct ? Kind::Set : Kind::Delete);
        ops.push_back({kind, static_cast<std::uint32_t>(rng() % keySpace)});
    }
    return ops;
}

void sectionPatterns()
{
    const std::size_t preload = g_config.quick ? 10'000 : 100'000;
    const std::size_t operations = 2 * preload;
    std::cout << "\n## D. Workload patterns (profile `short`)\n\n"
              << "Store preloaded with " << formatCount(preload) << " entries; " << formatCount(operations)
              << " pre-generated operations over " << formatCount(2 * preload)
              << " candidate keys (about half of lookups miss). Entries = preloaded size.\n\n";
    printTableHeader();

    // Keys 0..preload-1 are preloaded; keys preload..2*preload-1 start absent.
    std::vector<std::string> keys;
    std::vector<std::string> values;
    keys.reserve(2 * preload);
    values.reserve(2 * preload);
    for (std::size_t i = 0; i < 2 * preload; ++i) {
        keys.push_back(makeKey('k', i, kShort.keyLength));
        values.push_back(makeValue('a', i, kShort.valueLength));
    }

    struct Pattern {
        std::string_view name;
        unsigned getPct;
        unsigned setPct;
    };
    const Pattern patterns[] = {
        {"read_heavy", 90, 10}, {"write_heavy", 10, 90}, {"mixed", 50, 30}, {"delete_heavy", 20, 20}};

    for (const Pattern& p : patterns) {
        const std::vector<WorkOp> ops = makeWorkload(operations, p.getPct, p.setPct, 2 * preload);

        // Expected outcome from a reference model, computed once, untimed.
        std::map<std::uint32_t, bool> model;
        for (std::uint32_t i = 0; i < preload; ++i) {
            model[i] = true;
        }
        std::size_t expectedHits = 0;
        for (const WorkOp& op : ops) {
            if (op.kind == Kind::Get) {
                if (model.contains(op.key)) {
                    ++expectedHits;
                }
            } else if (op.kind == Kind::Set) {
                model[op.key] = true;
            } else {
                expectedHits += model.erase(op.key);
            }
        }

        StorageEngine store;
        std::size_t hits = 0;
        const Measurement m = measure(
            operations, g_config.reps, kBatchSize,
            [&] {
                hits = 0;
                store = StorageEngine{};
                for (std::size_t i = 0; i < preload; ++i) {
                    store.set(keys[i], values[i]);
                }
            },
            [&](std::size_t begin, std::size_t end) {
                for (std::size_t i = begin; i < end; ++i) {
                    const WorkOp& op = ops[i];
                    switch (op.kind) {
                    case Kind::Get: {
                        const auto value = store.get(keys[op.key]);
                        doNotOptimize(value);
                        if (value.has_value()) {
                            ++hits;
                        }
                        break;
                    }
                    case Kind::Set:
                        store.set(keys[op.key], values[op.key]);
                        break;
                    case Kind::Delete:
                        if (store.remove(keys[op.key])) {
                            ++hits;
                        }
                        break;
                    }
                }
            },
            [&] { return hits == expectedHits && store.size() == model.size(); });
        printRow(p.name, preload, kShort.name, m);
    }

    // Repeated overwrites of a small hot set.
    {
        const std::size_t hot = 1'000;
        StorageEngine store;
        const Measurement m = measure(
            operations, g_config.reps, kBatchSize,
            [&] {
                store = StorageEngine{};
                for (std::size_t i = 0; i < hot; ++i) {
                    store.set(keys[i], values[i]);
                }
            },
            [&](std::size_t begin, std::size_t end) {
                for (std::size_t i = begin; i < end; ++i) {
                    store.set(keys[i % hot], values[(i / hot) % values.size()]);
                }
            },
            [&] { return store.size() == hot; });
        printRow("overwrite_hot (1,000 keys)", hot, kShort.name, m);
    }

    // Sequential versus random access order for GET hits.
    {
        const Dataset d = makeDataset(preload, kShort);
        StorageEngine store;
        fill(store, d);
        for (const bool sequential : {true, false}) {
            std::size_t found = 0;
            const Measurement m = measure(
                preload, g_config.reps, kBatchSize, [&] { found = 0; },
                [&](std::size_t begin, std::size_t end) {
                    for (std::size_t i = begin; i < end; ++i) {
                        const auto value = store.get(d.keys[sequential ? i : d.order[i]]);
                        doNotOptimize(value);
                        if (value.has_value()) {
                            ++found;
                        }
                    }
                },
                [&] { return found == preload; });
            printRow(sequential ? "get_sequential" : "get_random", preload, kShort.name, m);
        }
    }
}

// --- Section E: layer benchmarks -------------------------------------------------

void sectionLayers()
{
    const std::size_t n = g_config.quick ? 10'000 : 100'000;
    const std::size_t nLarge = g_config.quick ? 1'000 : 10'000;
    std::cout << "\n## E. Layer benchmarks (no terminal I/O)\n\n"
              << "Entries = number of commands per repetition.\n\n";
    printTableHeader();

    const Dataset d = makeDataset(n, kShort);
    const Dataset large = makeDataset(nLarge, kLargeValue);

    std::vector<std::string> setLines;
    std::vector<std::string> getLines;
    std::vector<std::string> largeSetLines;
    setLines.reserve(n);
    getLines.reserve(n);
    largeSetLines.reserve(nLarge);
    for (std::size_t i = 0; i < n; ++i) {
        setLines.push_back("SET " + d.keys[i] + " " + d.values[i]);
        getLines.push_back("GET " + d.keys[i]);
    }
    for (std::size_t i = 0; i < nLarge; ++i) {
        largeSetLines.push_back("SET " + large.keys[i] + " " + large.values[i]);
    }

    const Parser parser;
    const auto parserBench = [&](std::string_view name, const std::vector<std::string>& lines,
                                 std::string_view profile) {
        std::size_t commands = 0;
        const Measurement m = measure(
            lines.size(), g_config.reps, kBatchSize, [&] { commands = 0; },
            [&](std::size_t begin, std::size_t end) {
                for (std::size_t i = begin; i < end; ++i) {
                    const ParseResult result = parser.parse(lines[i]);
                    doNotOptimize(result);
                    if (std::holds_alternative<Command>(result)) {
                        ++commands;
                    }
                }
            },
            [&] { return commands == lines.size(); });
        printRow(name, lines.size(), profile, m);
    };
    parserBench("parser_set", setLines, kShort.name);
    parserBench("parser_get", getLines, kShort.name);
    parserBench("parser_set", largeSetLines, kLargeValue.name);

    // CommandProcessor on pre-parsed commands.
    const auto toCommands = [](const std::vector<std::string>& lines) {
        const Parser p;
        std::vector<Command> commands;
        commands.reserve(lines.size());
        for (const std::string& line : lines) {
            commands.push_back(std::get<Command>(p.parse(line)));
        }
        return commands;
    };
    const std::vector<Command> setCommands = toCommands(setLines);
    const std::vector<Command> getCommands = toCommands(getLines);
    const std::vector<Command> largeSetCommands = toCommands(largeSetLines);
    std::vector<Command> largeGetCommands;
    largeGetCommands.reserve(nLarge);
    for (std::size_t i = 0; i < nLarge; ++i) {
        largeGetCommands.push_back(Command{CommandType::GET, {large.keys[i]}});
    }

    const auto processorBench = [&](std::string_view name, const std::vector<Command>& preload,
                                    const std::vector<Command>& timed, bool resetEachRep,
                                    std::string_view profile, const std::string& expectFirst) {
        StorageEngine storage;
        CommandProcessor processor(storage);
        std::size_t successes = 0;
        bool firstOk = true;
        const auto load = [&] {
            storage = StorageEngine{};
            for (const Command& c : preload) {
                (void)processor.execute(c);
            }
        };
        if (!resetEachRep) {
            load();
        }
        const Measurement m = measure(
            timed.size(), g_config.reps, kBatchSize,
            [&] {
                successes = 0;
                if (resetEachRep) {
                    load();
                }
            },
            [&](std::size_t begin, std::size_t end) {
                for (std::size_t i = begin; i < end; ++i) {
                    const CommandResult result = processor.execute(timed[i]);
                    doNotOptimize(result);
                    if (result.status == CommandStatus::SUCCESS) {
                        ++successes;
                    }
                    if (i == 0 && result.message != expectFirst) {
                        firstOk = false;
                    }
                }
            },
            [&] { return successes == timed.size() && firstOk; });
        printRow(name, timed.size(), profile, m);
    };
    processorBench("processor_set", {}, setCommands, true, kShort.name, "OK");
    processorBench("processor_get", setCommands, getCommands, false, kShort.name, d.values[0]);
    processorBench("processor_get", largeSetCommands, largeGetCommands, false, kLargeValue.name,
                   large.values[0]);

    // Parser + processor together, no streams.
    {
        StorageEngine storage;
        CommandProcessor processor(storage);
        std::vector<std::string> lines;
        lines.reserve(2 * n);
        for (std::size_t i = 0; i < n; ++i) {
            lines.push_back(setLines[i]);
            lines.push_back(getLines[i]);
        }
        std::size_t successes = 0;
        const Measurement m = measure(
            lines.size(), g_config.reps, kBatchSize,
            [&] {
                successes = 0;
                storage = StorageEngine{};
            },
            [&](std::size_t begin, std::size_t end) {
                for (std::size_t i = begin; i < end; ++i) {
                    const ParseResult parsed = parser.parse(lines[i]);
                    const CommandResult result = processor.execute(std::get<Command>(parsed));
                    doNotOptimize(result);
                    if (result.status == CommandStatus::SUCCESS) {
                        ++successes;
                    }
                }
            },
            [&] { return successes == lines.size() && storage.size() == n; });
        printRow("stack_set_get (parse+execute)", lines.size(), kShort.name, m);
    }

    // Full CLI over in-memory streams: one timed run() per repetition.
    {
        std::string input;
        for (std::size_t i = 0; i < n; ++i) {
            input += setLines[i];
            input += '\n';
        }
        for (std::size_t i = 0; i < n; ++i) {
            input += getLines[i];
            input += '\n';
        }
        StorageEngine storage;
        CommandProcessor processor(storage);
        Parser cliParser;
        std::optional<std::istringstream> in;
        std::optional<std::ostringstream> out;
        const Measurement m = measure(
            2 * n, g_config.reps, 2 * n,
            [&] {
                storage = StorageEngine{};
                in.emplace(input);
                out.emplace();
            },
            [&](std::size_t, std::size_t) {
                CLI cli(cliParser, processor, *in, *out);
                cli.run();
            },
            [&] {
                const std::string text = out->str();
                return storage.size() == n && text.ends_with("miniredis> \n") &&
                       text.find("Error:") == std::string::npos;
            });
        printRow("cli_in_memory (streams)", 2 * n, kShort.name, m);
    }
}

// --- Section F: memory and hash-table behaviour ----------------------------------

std::optional<double> privateBytes()
{
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS_EX counters{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                             sizeof(counters))) {
        return static_cast<double>(counters.PrivateUsage);
    }
#endif
    return std::nullopt;
}

std::string privateBytesText(std::optional<double> bytes)
{
    return bytes ? formatBytes(*bytes) : std::string("unavailable");
}

std::string deltaText(std::optional<double> now, std::optional<double> base)
{
    return (now && base) ? formatBytes(*now - *base) : std::string("unavailable");
}

void sectionMemory()
{
    std::cout << "\n## F. Memory and hash-table behaviour\n\n"
              << "Private bytes = Windows `PrivateUsage` of this process (includes the "
                 "benchmark's own datasets and allocator caching). Requested bytes = bytes "
                 "passed to `operator new` (excludes allocator headers and alignment).\n\n"
              << "| Profile | Entries | Stage | Private bytes | Δ vs empty store | Requested bytes per entry "
                 "(insert) | Allocs per entry (insert) |\n"
              << "|---|---:|---|---:|---:|---:|---:|\n";

    struct Case {
        Profile profile;
        std::size_t n;
    };
    const std::vector<Case> cases = g_config.quick
                                        ? std::vector<Case>{{kShort, 10'000}, {kMedium, 10'000}}
                                        : std::vector<Case>{{kShort, 100'000}, {kShort, 1'000'000},
                                                            {kMedium, 100'000}, {kMedium, 1'000'000}};
    for (const Case& c : cases) {
        const Dataset d = makeDataset(c.n, c.profile);
        std::optional<StorageEngine> store;
        store.emplace();
        const auto base = privateBytes();
        const auto row = [&](std::string_view stage, std::string extra1 = "", std::string extra2 = "") {
            const auto now = privateBytes();
            std::cout << "| " << c.profile.name << " | " << formatCount(c.n) << " | " << stage << " | "
                      << privateBytesText(now) << " | " << deltaText(now, base) << " | " << extra1
                      << " | " << extra2 << " |\n";
        };
        row("empty store");

        const std::uint64_t allocationsBefore = g_allocationCount;
        const std::uint64_t bytesBefore = g_allocatedBytes;
        fill(*store, d);
        const double perEntryBytes =
            static_cast<double>(g_allocatedBytes - bytesBefore) / static_cast<double>(c.n);
        const double perEntryAllocs =
            static_cast<double>(g_allocationCount - allocationsBefore) / static_cast<double>(c.n);
        row("after inserting all", std::format("{:.1f} B", perEntryBytes), std::format("{:.2f}", perEntryAllocs));

        for (std::size_t i = 0; i < c.n; i += 2) {
            store->remove(d.keys[i]);
        }
        row("after deleting half");
        for (std::size_t i = 1; i < c.n; i += 2) {
            store->remove(d.keys[i]);
        }
        row("after deleting all");
        fill(*store, d);
        row("after re-inserting all");
        store->clear();
        row("after clear()");
        store.reset();
        row("after destroying store");
    }

    // Hash-table growth on a simplified mirror map (StorageEngine::Entry is
    // private). Bucket growth depends only on the number of keys, not on the
    // entry layout, so the mirror keeps just value + version; the real Entry also
    // holds TTL and LRU iterators (Steps 3-4), so its nodes are larger.
    struct MirrorEntry {
        std::string value;
        std::uint64_t version = 0;
    };
    const std::size_t target = g_config.quick ? 100'000 : 1'000'000;
    std::cout << "\n### Hash-table growth (mirror `std::unordered_map<std::string, Entry>`, Entry = value + 64-bit version, "
              << formatCount(target) << " `short` entries)\n\n"
              << "| Rehash # | Size when it happened | Buckets before | Buckets after |\n|---:|---:|---:|---:|\n";
    const Dataset d = makeDataset(target, kShort);
    {
        std::unordered_map<std::string, MirrorEntry> mirror;
        std::size_t rehashes = 0;
        std::size_t buckets = mirror.bucket_count();
        for (std::size_t i = 0; i < target; ++i) {
            mirror.insert_or_assign(d.keys[i], MirrorEntry{d.values[i], i + 1});
            if (mirror.bucket_count() != buckets) {
                ++rehashes;
                std::cout << "| " << rehashes << " | " << formatCount(mirror.size()) << " | "
                          << formatCount(buckets) << " | " << formatCount(mirror.bucket_count()) << " |\n";
                buckets = mirror.bucket_count();
            }
        }
        std::cout << "\nFinal: " << formatCount(mirror.size()) << " entries, "
                  << formatCount(mirror.bucket_count()) << " buckets, load factor "
                  << std::format("{:.3f}", mirror.load_factor()) << ", max_load_factor "
                  << std::format("{:.1f}", mirror.max_load_factor()) << ", " << rehashes
                  << " rehashes. Bucket array ≈ "
                  << formatBytes(static_cast<double>(mirror.bucket_count() * sizeof(void*)))
                  << ".\n";
        mirror.clear();
        std::cout << "After `clear()`: " << formatCount(mirror.bucket_count())
                  << " buckets (libstdc++ keeps the bucket array).\n";
    }

    std::cout << "\n### Rehash cost: inserting " << formatCount(target)
              << " entries into the mirror map with and without `reserve()`\n\n";
    printTableHeader();
    for (const bool reserved : {false, true}) {
        std::unordered_map<std::string, MirrorEntry> mirror;
        const Measurement m = measure(
            target, repsFor(target), kBatchSize,
            [&] {
                mirror = std::unordered_map<std::string, MirrorEntry>{};
                if (reserved) {
                    mirror.reserve(target);
                }
            },
            [&](std::size_t begin, std::size_t end) {
                for (std::size_t i = begin; i < end; ++i) {
                    const std::size_t k = d.order[i];
                    mirror.insert_or_assign(d.keys[k], MirrorEntry{d.values[k], i + 1});
                }
            },
            [&] { return mirror.size() == target; });
        printRow(reserved ? "mirror_insert (reserve(N) first)" : "mirror_insert (no reserve)", target,
                 kShort.name, m);
    }
}

// --- Section G: real executable --------------------------------------------------

std::string shellQuote(const std::string& path)
{
    return "\"" + path + "\"";
}

void sectionExecutable()
{
    if (g_config.exe.empty()) {
        std::cout << "\n## G. Real executable\n\nSkipped: pass `--exe <path to MiniRedis>` to run it.\n";
        return;
    }
    const std::size_t n = g_config.quick ? 10'000 : 100'000;
    const std::size_t reps = g_config.quick ? 2 : 5;
    const Dataset d = makeDataset(n, kShort);

    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "miniredis_bench";
    std::filesystem::create_directories(dir);
    const std::filesystem::path inputPath = dir / "input.txt";
    const std::filesystem::path outputPath = dir / "output.txt";
    {
        std::ofstream input(inputPath, std::ios::binary);
        for (std::size_t i = 0; i < n; ++i) {
            input << "SET " << d.keys[i] << ' ' << d.values[i] << '\n';
        }
        for (std::size_t i = 0; i < n; ++i) {
            input << "GET " << d.keys[i] << '\n';
        }
        input << "EXIT\n";
    }

    std::string command = shellQuote(g_config.exe) + " < " + shellQuote(inputPath.string()) + " > " +
                          shellQuote(outputPath.string());
#if defined(_WIN32)
    command = "\"" + command + "\""; // cmd.exe strips one outer pair of quotes
#endif

    std::vector<double> seconds;
    bool ok = true;
    for (std::size_t rep = 0; rep <= reps; ++rep) {
        const Clock::time_point start = Clock::now();
        const int exitCode = std::system(command.c_str());
        const Clock::time_point end = Clock::now();

        std::ifstream output(outputPath, std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(output)), std::istreambuf_iterator<char>());
        std::size_t okCount = 0;
        for (std::size_t pos = text.find("> OK"); pos != std::string::npos; pos = text.find("> OK", pos + 1)) {
            ++okCount;
        }
        if (exitCode != 0 || okCount != n || text.find("Exiting MiniRedis.") == std::string::npos) {
            ok = false;
        }
        if (rep > 0) {
            seconds.push_back(std::chrono::duration<double>(end - start).count());
        }
    }
    std::sort(seconds.begin(), seconds.end());
    const double commands = static_cast<double>(2 * n + 1);
    std::cout << "\n## G. Real executable (process start + stdin/stdout through files)\n\n"
              << "`" << formatCount(2 * n + 1) << "` commands (" << formatCount(n) << " SET, " << formatCount(n)
              << " GET, EXIT); " << reps << " repetitions after 1 warm-up; wall time including process start.\n\n"
              << "| Benchmark | Commands | Wall time (median) | min | max | Commands/s (median) | µs per command | Status |\n"
              << "|---|---:|---:|---:|---:|---:|---:|---|\n"
              << "| executable_piped | " << formatCount(2 * n + 1) << " | "
              << std::format("{:.3f} s", median(seconds)) << " | " << std::format("{:.3f} s", seconds.front())
              << " | " << std::format("{:.3f} s", seconds.back()) << " | "
              << formatRate(commands / median(seconds)) << "/s | "
              << std::format("{:.2f}", median(seconds) * 1e6 / commands) << " | "
              << (ok ? "ok" : "**FAILED**") << " |\n";
}

// --- Environment -----------------------------------------------------------------

void printEnvironment()
{
    std::cout << "# MiniRedis benchmark results\n\n## Environment and configuration\n\n";
    std::cout << "| Item | Value |\n|---|---|\n";
#if defined(__clang__)
    std::cout << "| Compiler | Clang " << __clang_version__ << " |\n";
#elif defined(__GNUC__)
    std::cout << "| Compiler | GCC " << __VERSION__ << " |\n";
#elif defined(_MSC_VER)
    std::cout << "| Compiler | MSVC " << _MSC_FULL_VER << " |\n";
#endif
#if defined(MINIREDIS_BENCH_BUILD_TYPE)
    std::cout << "| Build type | " << MINIREDIS_BENCH_BUILD_TYPE << " |\n";
#endif
#if defined(NDEBUG)
    std::cout << "| NDEBUG | defined |\n";
#else
    std::cout << "| NDEBUG | **not defined (not an optimized Release build)** |\n";
#endif
#if defined(_WIN32)
    std::cout << "| Platform | Windows |\n";
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    if (GlobalMemoryStatusEx(&memory)) {
        std::cout << "| Physical RAM | " << formatBytes(static_cast<double>(memory.ullTotalPhys)) << " |\n";
    }
#elif defined(__linux__)
    std::cout << "| Platform | Linux |\n";
#else
    std::cout << "| Platform | other |\n";
#endif
    std::cout << "| Logical processors | " << std::thread::hardware_concurrency() << " |\n";

    // Timer characteristics, measured.
    double smallest = 1e18;
    const Clock::time_point loopStart = Clock::now();
    constexpr int kSamples = 200'000;
    for (int i = 0; i < kSamples; ++i) {
        const Clock::time_point a = Clock::now();
        const Clock::time_point b = Clock::now();
        const double delta = nanoseconds(b - a);
        if (delta > 0 && delta < smallest) {
            smallest = delta;
        }
    }
    const double perCall = nanoseconds(Clock::now() - loopStart) / (2.0 * kSamples);
    std::cout << "| Timer | `std::chrono::steady_clock`, smallest observed tick " << std::format("{:.0f}", smallest)
              << " ns, `now()` cost ≈ " << std::format("{:.1f}", perCall) << " ns |\n";
    std::cout << "| Run started (UTC) | "
              << std::format("{:%Y-%m-%d %H:%M:%S}",
                             std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()))
              << " |\n";
    std::cout << "| Repetitions | 1 warm-up + " << g_config.reps
              << " measured (3 at 1,000,000 entries unless overridden) |\n"
              << "| Batch size | " << kBatchSize << " operations |\n"
              << "| Seeds | access order " << kOrderSeed << ", workloads " << kWorkloadSeed << " |\n"
              << "| Mode | " << (g_config.quick ? "quick (smoke test)" : "full") << " |\n";
    std::cout << "\nThroughput: operations ÷ pass time, median (min–max) over repetitions. "
                 "Latency columns: per-batch ns/op pooled over repetitions (P50/P95/P99/Max), "
                 "shown only with at least 20 batches. Allocs/op and Bytes/op: global `operator new` "
                 "calls and requested bytes per operation.\n";
}

bool parseArguments(int argc, char** argv)
{
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        const bool hasValue = i + 1 < argc;
        if (arg == "--quick") {
            g_config.quick = true;
            if (!g_config.repsOverridden) {
                g_config.reps = 2;
            }
        } else if (arg == "--reps" && hasValue) {
            g_config.reps = std::stoull(argv[++i]);
            g_config.repsOverridden = true;
        } else if (arg == "--only" && hasValue) {
            g_config.only = argv[++i];
        } else if (arg == "--exe" && hasValue) {
            g_config.exe = argv[++i];
        } else {
            std::cerr << "Usage: miniredis_bench [--quick] [--reps N] [--only SECTION] [--exe PATH]\n"
                         "Sections: basic, size_clear, profiles, patterns, layers, memory, executable\n";
            return false;
        }
    }
    if (g_config.reps == 0) {
        std::cerr << "--reps must be at least 1\n";
        return false;
    }
    return true;
}

} // namespace

int main(int argc, char** argv)
{
    if (!parseArguments(argc, argv)) {
        return 2;
    }
    printEnvironment();
    if (sectionEnabled("basic")) {
        sectionBasic();
    }
    if (sectionEnabled("size_clear")) {
        sectionSizeClear();
    }
    if (sectionEnabled("profiles")) {
        sectionProfiles();
    }
    if (sectionEnabled("patterns")) {
        sectionPatterns();
    }
    if (sectionEnabled("layers")) {
        sectionLayers();
    }
    if (sectionEnabled("memory")) {
        sectionMemory();
    }
    if (sectionEnabled("executable")) {
        sectionExecutable();
    }
    return 0;
}
