#pragma once

// Safe shutdown on operating-system signals.
//
// install() registers handlers for SIGINT (Ctrl+C) and SIGTERM (docker
// stop, kill, systemd), plus SIGBREAK (Ctrl+Break) and the console close,
// log-off and shut-down events on Windows. A handler does exactly one
// async-signal-safe thing: it stores the signal number in a lock-free
// atomic. All real work (stopping servers, joining threads, flushing data,
// logging) happens on an ordinary thread that waits for the flag with
// waitFor() and then calls stop functions. That thread is never the
// handler, so no lock, allocation or I/O ever runs in signal context.
//
// Windows console events are delivered on a thread the system creates; when
// the console window is closed, the process is terminated as soon as the
// handler returns. The handler therefore waits (at most about 4.5 s; Windows
// allows 5 s) until the program calls markShutdownComplete(), giving the
// main thread time to finish its shutdown sequence.
//
// The state is process-wide: there is one set of signal handlers per process.

#include <chrono>
#include <functional>
#include <string>

namespace miniredis::server {

class ShutdownSignal {
public:
    // Installs the handlers. Idempotent.
    static void install();

    // True once a signal arrived or request() was called.
    [[nodiscard]] static bool requested() noexcept;
    // The signal's name ("SIGINT", "SIGTERM", "CTRL_CLOSE_EVENT", ...),
    // "request" for request(), or "" if nothing was requested.
    [[nodiscard]] static std::string reason();

    // Asks for a shutdown from code (tests, a fatal error elsewhere).
    static void request() noexcept;

    // Waits until a shutdown is requested or `stop` returns true (checked
    // every pollInterval). Returns true if a shutdown was requested.
    static bool waitFor(const std::function<bool()>& stop,
                        std::chrono::milliseconds pollInterval = std::chrono::milliseconds(50));

    // Tells a waiting Windows console handler that the program has finished
    // shutting down and may be terminated. No effect elsewhere.
    static void markShutdownComplete() noexcept;

    // Clears the request (tests only; handlers stay installed).
    static void resetForTesting() noexcept;
};

} // namespace miniredis::server
