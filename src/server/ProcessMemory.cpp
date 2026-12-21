#include "server/MiniRedisService.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#elif defined(__linux__)
#include <fstream>
#include <sstream>
#include <string>
#endif

namespace miniredis::server {

std::optional<std::size_t> processMemoryBytes()
{
#if defined(_WIN32)
    // Working set: the physical memory currently mapped into this process.
    PROCESS_MEMORY_COUNTERS counters{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)) != 0) {
        return static_cast<std::size_t>(counters.WorkingSetSize);
    }
    return std::nullopt;
#elif defined(__linux__)
    // Resident set size, reported in kB by the kernel.
    std::ifstream status("/proc/self/status");
    std::string line;
    while (std::getline(status, line)) {
        if (line.rfind("VmRSS:", 0) == 0) {
            std::istringstream fields(line.substr(6));
            std::size_t kibibytes = 0;
            if (fields >> kibibytes) {
                return kibibytes * 1024;
            }
        }
    }
    return std::nullopt;
#else
    return std::nullopt;
#endif
}

} // namespace miniredis::server
