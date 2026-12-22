#pragma once

// The minimal test harness used by MiniRedis' test executables: CHECK
// macros that record a failure and keep going, and runTests(), which runs
// named test functions, prints [PASS]/[FAIL] per test and returns the
// process exit code. Older test files carry their own copy of the same
// code; newer ones include this header.

#include <cstddef>
#include <exception>
#include <functional>
#include <iostream>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace miniredis::testing {

inline int& failedChecks()
{
    static int count = 0;
    return count;
}

inline std::mutex& reportMutex()
{
    static std::mutex mutex;
    return mutex;
}

inline void reportFailure(const std::string& expr, const char* file, int line)
{
    const std::lock_guard lock(reportMutex());
    ++failedChecks();
    std::cerr << "    CHECK failed: " << expr << " (" << file << ':' << line << ")\n";
}

using TestList = std::vector<std::pair<const char*, std::function<void()>>>;

inline int runTests(const TestList& tests)
{
    std::size_t failedTests = 0;
    for (const auto& [name, test] : tests) {
        const int failuresBefore = failedChecks();
        try {
            test();
        } catch (const std::exception& e) {
            reportFailure(std::string("unexpected exception: ") + e.what(), name, 0);
        } catch (...) {
            reportFailure("unknown exception", name, 0);
        }
        const bool passed = failedChecks() == failuresBefore;
        if (!passed) {
            ++failedTests;
        }
        std::cout << (passed ? "[PASS] " : "[FAIL] ") << name << std::endl;
    }
    std::cout << '\n' << (tests.size() - failedTests) << '/' << tests.size() << " tests passed\n";
    return failedTests == 0 ? 0 : 1;
}

} // namespace miniredis::testing

#define CHECK(expr)                                                         \
    do {                                                                    \
        if (!(expr)) {                                                      \
            ::miniredis::testing::reportFailure(#expr, __FILE__, __LINE__); \
        }                                                                   \
    } while (false)

#define CHECK_THROWS_AS(expr, exception)                                                     \
    do {                                                                                     \
        bool macroCaught = false;                                                            \
        try {                                                                                \
            [&] { return expr; }();                                                          \
        } catch (const exception&) {                                                         \
            macroCaught = true;                                                              \
        } catch (...) {                                                                      \
        }                                                                                    \
        if (!macroCaught) {                                                                  \
            ::miniredis::testing::reportFailure(#expr " throws " #exception, __FILE__, __LINE__); \
        }                                                                                    \
    } while (false)
