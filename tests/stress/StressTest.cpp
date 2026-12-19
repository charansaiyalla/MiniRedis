// Stress and large-input tests for MiniRedis.
//
// Every workload is deterministic (fixed key patterns and a fixed-seed
// generator) and is checked for correctness. Execution times are measured
// and printed for information only: there are no timing thresholds, because
// no performance requirement has been defined and timings vary by machine
// and build type. Sizes are chosen to stay well below 100 MB of memory.
//
// Uses the same minimal CHECK harness as the module tests.

#include "cli/CLI.hpp"
#include "parser/Parser.hpp"
#include "processor/CommandProcessor.hpp"
#include "storage/StorageEngine.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using miniredis::cli::CLI;
using miniredis::parser::Command;
using miniredis::parser::CommandType;
using miniredis::parser::Parser;
using miniredis::parser::ParseResult;
using miniredis::processor::CommandProcessor;
using miniredis::storage::StorageEngine;

namespace {

int g_failedChecks = 0;

void reportFailure(const char* expr, const char* file, int line)
{
    ++g_failedChecks;
    std::cerr << "    CHECK failed: " << expr << " (" << file << ':' << line << ")\n";
}

#define CHECK(expr)                                        \
    do {                                                   \
        if (!(expr)) {                                     \
            reportFailure(#expr, __FILE__, __LINE__);      \
        }                                                  \
    } while (false)

// --- Helpers ---------------------------------------------------------------

class Lcg {
public:
    explicit Lcg(std::uint32_t seed) : state_(seed) {}

    std::uint32_t next(std::uint32_t bound)
    {
        state_ = state_ * 1664525u + 1013904223u;
        return (state_ >> 8) % bound;
    }

private:
    std::uint32_t state_;
};

// Prints one result line: workload, operation count, elapsed time, size.
class Timer {
public:
    Timer() : start_(std::chrono::steady_clock::now()) {}

    void report(const char* workload, std::size_t operations, std::size_t finalSize) const
    {
        const auto elapsed = std::chrono::steady_clock::now() - start_;
        const double ms = std::chrono::duration<double, std::milli>(elapsed).count();
        std::cout << "    " << std::left << std::setw(44) << workload << std::right
                  << std::setw(9) << operations << " ops " << std::fixed << std::setprecision(2)
                  << std::setw(10) << ms << " ms   size=" << finalSize << '\n';
    }

private:
    std::chrono::steady_clock::time_point start_;
};

std::string keyFor(std::size_t i)
{
    return "key:" + std::to_string(i);
}

std::string valueFor(std::size_t i)
{
    return "value-" + std::to_string(i * 7919);
}

void fill(StorageEngine& store, std::size_t count)
{
    for (std::size_t i = 0; i < count; ++i) {
        store.set(keyFor(i), valueFor(i));
    }
}

// --- Workloads ---------------------------------------------------------------

void insertOneThousandKeys()
{
    StorageEngine store;
    const Timer timer;
    fill(store, 1000);
    timer.report("insert 1,000 keys", 1000, store.size());
    CHECK(store.size() == 1000);
}

void insertRetrieveAndCheckTenThousandKeys()
{
    StorageEngine store;
    {
        const Timer timer;
        fill(store, 10000);
        timer.report("insert 10,000 keys", 10000, store.size());
    }
    CHECK(store.size() == 10000);

    std::size_t mismatches = 0;
    {
        const Timer timer;
        for (std::size_t i = 0; i < 10000; ++i) {
            if (store.get(keyFor(i)) != valueFor(i)) {
                ++mismatches;
            }
        }
        timer.report("get all 10,000 keys", 10000, store.size());
    }
    CHECK(mismatches == 0);

    std::size_t missing = 0;
    {
        const Timer timer;
        for (std::size_t i = 0; i < 10000; ++i) {
            if (!store.exists(keyFor(i))) {
                ++missing;
            }
        }
        timer.report("exists for all 10,000 keys", 10000, store.size());
    }
    CHECK(missing == 0);
    CHECK(!store.exists(keyFor(10000)));
}

void deleteHalfOfTenThousandKeys()
{
    StorageEngine store;
    fill(store, 10000);

    std::size_t removed = 0;
    {
        const Timer timer;
        for (std::size_t i = 0; i < 10000; i += 2) {
            if (store.remove(keyFor(i))) {
                ++removed;
            }
        }
        timer.report("delete every other key (5,000)", 5000, store.size());
    }
    CHECK(removed == 5000);
    CHECK(store.size() == 5000);

    std::size_t wrong = 0;
    for (std::size_t i = 0; i < 10000; ++i) {
        const bool shouldExist = (i % 2) == 1;
        if (store.exists(keyFor(i)) != shouldExist) {
            ++wrong;
        }
    }
    CHECK(wrong == 0);
    CHECK(store.get(keyFor(9999)) == valueFor(9999));
}

void clearPopulatedDatabase()
{
    StorageEngine store;
    fill(store, 10000);
    const Timer timer;
    store.clear();
    timer.report("clear 10,000 keys", 1, store.size());
    CHECK(store.size() == 0);
    CHECK(!store.exists(keyFor(0)));
    // The store is fully usable after a large clear.
    fill(store, 100);
    CHECK(store.size() == 100);
}

void repeatedMixedOperations()
{
    StorageEngine store;
    std::map<std::string, std::string> model;
    Lcg rng(2024);
    constexpr std::size_t kOperations = 100000;
    std::size_t disagreements = 0;

    const Timer timer;
    for (std::size_t step = 0; step < kOperations; ++step) {
        const std::string key = keyFor(rng.next(2000));
        switch (rng.next(5)) {
        case 0:
        case 1:
            store.set(key, valueFor(step));
            model[key] = valueFor(step);
            break;
        case 2:
            if (store.remove(key) != (model.erase(key) > 0)) {
                ++disagreements;
            }
            break;
        case 3:
            if (store.exists(key) != model.contains(key)) {
                ++disagreements;
            }
            break;
        default: {
            const auto it = model.find(key);
            const std::optional<std::string> expected =
                it == model.end() ? std::nullopt : std::optional<std::string>(it->second);
            if (store.get(key) != expected) {
                ++disagreements;
            }
            break;
        }
        }
    }
    timer.report("mixed operations vs reference model", kOperations, store.size());

    CHECK(disagreements == 0);
    CHECK(store.size() == model.size());
}

void largeValues()
{
    StorageEngine store;
    constexpr std::size_t kCount = 16;
    constexpr std::size_t kSize = 1024 * 1024;

    const Timer timer;
    for (std::size_t i = 0; i < kCount; ++i) {
        store.set(keyFor(i), std::string(kSize, static_cast<char>('a' + static_cast<int>(i))));
    }
    std::size_t wrong = 0;
    for (std::size_t i = 0; i < kCount; ++i) {
        const auto value = store.get(keyFor(i));
        if (!value || value->size() != kSize ||
            *value != std::string(kSize, static_cast<char>('a' + static_cast<int>(i)))) {
            ++wrong;
        }
    }
    timer.report("store + read 16 x 1 MiB values", 2 * kCount, store.size());
    CHECK(wrong == 0);

    // Overwriting large values with small ones works and keeps the count.
    for (std::size_t i = 0; i < kCount; ++i) {
        store.set(keyFor(i), "small");
    }
    CHECK(store.size() == kCount);
    CHECK(store.get(keyFor(0)) == "small");
}

void longKeys()
{
    StorageEngine store;
    constexpr std::size_t kCount = 1000;
    const std::string prefix(1024, 'p');

    const Timer timer;
    for (std::size_t i = 0; i < kCount; ++i) {
        store.set(prefix + std::to_string(i), std::to_string(i));
    }
    std::size_t wrong = 0;
    for (std::size_t i = 0; i < kCount; ++i) {
        if (store.get(prefix + std::to_string(i)) != std::to_string(i)) {
            ++wrong;
        }
    }
    timer.report("1,000 keys of ~1 KiB (set + get)", 2 * kCount, store.size());
    CHECK(wrong == 0);
    CHECK(store.size() == kCount);

    const std::string hugeKey(1024 * 1024, 'K');
    store.set(hugeKey, "huge");
    CHECK(store.get(hugeKey) == "huge");
}

void parserThroughput()
{
    const Parser parser;
    const std::vector<std::string> lines = {
        "SET key:1 some value here", "GET key:1", "DELETE key:1", "EXISTS key:1",
        "SIZE", "CLEAR", "help", "UNKNOWN command", "GET", "  set   k   v  ",
    };
    constexpr std::size_t kOperations = 100000;
    std::size_t commands = 0;

    const Timer timer;
    for (std::size_t i = 0; i < kOperations; ++i) {
        const ParseResult result = parser.parse(lines[i % lines.size()]);
        if (std::holds_alternative<Command>(result)) {
            ++commands;
        }
    }
    timer.report("parse 100,000 lines", kOperations, 0);
    // 8 of the 10 lines are valid commands.
    CHECK(commands == kOperations / lines.size() * 8);
}

void longCliSession()
{
    StorageEngine storage;
    Parser parser;
    CommandProcessor processor(storage);
    constexpr std::size_t kKeys = 10000;

    std::string input;
    for (std::size_t i = 0; i < kKeys; ++i) {
        input += "SET " + keyFor(i) + " " + valueFor(i) + "\n";
    }
    for (std::size_t i = 0; i < kKeys; ++i) {
        input += "GET " + keyFor(i) + "\n";
    }
    input += "SIZE\n";

    std::istringstream in(input);
    std::ostringstream out;
    CLI cli(parser, processor, in, out);

    const Timer timer;
    cli.run();
    timer.report("CLI session with 20,001 commands", 2 * kKeys + 1, storage.size());

    CHECK(storage.size() == kKeys);
    const std::string output = out.str();
    std::size_t okCount = 0;
    for (std::size_t pos = output.find("> OK\n"); pos != std::string::npos;
         pos = output.find("> OK\n", pos + 1)) {
        ++okCount;
    }
    CHECK(okCount == kKeys);
    CHECK(output.find("> " + valueFor(0) + "\n") != std::string::npos);
    CHECK(output.find("> " + valueFor(kKeys - 1) + "\n") != std::string::npos);
    CHECK(output.ends_with("miniredis> " + std::to_string(kKeys) + "\nminiredis> \n"));
    CHECK(output.find("Error:") == std::string::npos);
}

} // namespace

int main()
{
    const std::vector<std::pair<const char*, std::function<void()>>> tests = {
        {"insert 1,000 keys", insertOneThousandKeys},
        {"insert, retrieve and check 10,000 keys", insertRetrieveAndCheckTenThousandKeys},
        {"delete half of 10,000 keys", deleteHalfOfTenThousandKeys},
        {"clear a populated database", clearPopulatedDatabase},
        {"repeated mixed operations", repeatedMixedOperations},
        {"large values", largeValues},
        {"long keys", longKeys},
        {"parser throughput", parserThroughput},
        {"long CLI session", longCliSession},
    };

    std::size_t failedTests = 0;
    for (const auto& [name, test] : tests) {
        const int failuresBefore = g_failedChecks;
        try {
            test();
        } catch (const std::exception& e) {
            reportFailure(e.what(), "unexpected exception", 0);
        } catch (...) {
            reportFailure("unknown exception", "unexpected exception", 0);
        }
        const bool passed = g_failedChecks == failuresBefore;
        if (!passed) {
            ++failedTests;
        }
        std::cout << (passed ? "[PASS] " : "[FAIL] ") << name << '\n';
    }

    std::cout << '\n'
              << (tests.size() - failedTests) << '/' << tests.size() << " tests passed\n";
    return failedTests == 0 ? 0 : 1;
}
