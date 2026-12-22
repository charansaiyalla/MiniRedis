#include "server/ShutdownSignal.hpp"

#include <atomic>
#include <csignal>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace miniredis::server {

namespace {

// Pseudo signal numbers for the cases that are not signals.
constexpr int kRequested = -1;
constexpr int kConsoleClose = -2;
constexpr int kConsoleLogoff = -3;
constexpr int kConsoleShutdown = -4;

// Lock-free atomics are async-signal-safe (checked below).
std::atomic<int> g_signal{0};
std::atomic<bool> g_complete{false};
std::atomic<bool> g_installed{false};
static_assert(std::atomic<int>::is_always_lock_free);
static_assert(std::atomic<bool>::is_always_lock_free);

void record(int number) noexcept
{
    int expected = 0;
    // Keep the first reason; a second Ctrl+C does not overwrite it.
    g_signal.compare_exchange_strong(expected, number);
}

extern "C" void onSignal(int number)
{
    record(number);
    // Re-arm: some platforms reset the disposition to the default after one
    // delivery. std::signal is async-signal-safe for the current signal.
    std::signal(number, onSignal);
}

#ifdef _WIN32
BOOL WINAPI onConsoleEvent(DWORD event)
{
    switch (event) {
    case CTRL_C_EVENT: record(SIGINT); return TRUE;
    case CTRL_BREAK_EVENT: record(SIGBREAK); return TRUE;
    case CTRL_CLOSE_EVENT: record(kConsoleClose); break;
    case CTRL_LOGOFF_EVENT: record(kConsoleLogoff); break;
    case CTRL_SHUTDOWN_EVENT: record(kConsoleShutdown); break;
    default: return FALSE;
    }
    // The process ends when this returns: give main() time to shut down.
    for (int waited = 0; waited < 450 && !g_complete.load(); ++waited) {
        Sleep(10);
    }
    return TRUE;
}
#endif

} // namespace

void ShutdownSignal::install()
{
    if (g_installed.exchange(true)) {
        return;
    }
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
#ifdef _WIN32
    std::signal(SIGBREAK, onSignal);
    SetConsoleCtrlHandler(onConsoleEvent, TRUE);
#endif
}

bool ShutdownSignal::requested() noexcept
{
    return g_signal.load() != 0;
}

std::string ShutdownSignal::reason()
{
    switch (const int number = g_signal.load()) {
    case 0: return "";
    case kRequested: return "request";
    case kConsoleClose: return "CTRL_CLOSE_EVENT";
    case kConsoleLogoff: return "CTRL_LOGOFF_EVENT";
    case kConsoleShutdown: return "CTRL_SHUTDOWN_EVENT";
    case SIGINT: return "SIGINT";
    case SIGTERM: return "SIGTERM";
#ifdef _WIN32
    case SIGBREAK: return "SIGBREAK";
#endif
    default: return "signal " + std::to_string(number);
    }
}

void ShutdownSignal::request() noexcept
{
    record(kRequested);
}

bool ShutdownSignal::waitFor(const std::function<bool()>& stop, std::chrono::milliseconds pollInterval)
{
    while (!requested()) {
        if (stop && stop()) {
            return false;
        }
        std::this_thread::sleep_for(pollInterval);
    }
    return true;
}

void ShutdownSignal::markShutdownComplete() noexcept
{
    g_complete.store(true);
}

void ShutdownSignal::resetForTesting() noexcept
{
    g_signal.store(0);
    g_complete.store(false);
}

} // namespace miniredis::server
