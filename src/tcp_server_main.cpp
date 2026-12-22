// Entry point of MiniRedisTcpServer: one MiniRedis database served over TCP
// with the line protocol (see include/net/LineProtocol.hpp and
// docs/commands.md). Needs no third-party code. Configured through the
// MINIREDIS_TCP_* variables (include/net/TcpServerConfig.hpp) and
// MINIREDIS_MAX_MEMORY. Stops cleanly on Ctrl+C / SIGINT / SIGTERM.
//
// MiniRedisServer (the HTTP build) runs the same TCP server next to its HTTP
// API on one shared database; this executable is the TCP-only variant.

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <optional>
#include <string>
#include <thread>

#include "net/TcpServer.hpp"
#include "net/TcpServerConfig.hpp"
#include "server/MiniRedisService.hpp"
#include "storage/MemoryLimit.hpp"

namespace {

volatile std::sig_atomic_t g_stopSignal = 0;

extern "C" void onStopSignal(int signal)
{
    g_stopSignal = 1;
    // Some platforms (Windows) reset the handler after one signal; a second
    // Ctrl+C during shutdown must not kill the process before cleanup.
    std::signal(signal, onStopSignal);
}

std::optional<std::string> environment(const std::string& name)
{
    if (const char* value = std::getenv(name.c_str())) {
        return std::string(value);
    }
    return std::nullopt;
}

} // namespace

int main()
{
    const auto configured = miniredis::net::tcpConfigFromEnvironment(environment);
    if (!configured.config) {
        std::cerr << "MiniRedisTcpServer: invalid configuration: " << configured.error << '\n';
        return 1;
    }
    std::optional<std::size_t> maxMemory;
    if (const auto limit = environment("MINIREDIS_MAX_MEMORY")) {
        const auto setting = miniredis::storage::parseMemoryLimit(*limit);
        if (!setting.valid) {
            std::cerr << "MiniRedisTcpServer: invalid configuration: MINIREDIS_MAX_MEMORY: " << setting.error << '\n';
            return 1;
        }
        maxMemory = setting.bytes;
    }

    try {
        // The service owns the database and outlives the server.
        miniredis::server::MiniRedisService service(maxMemory);
        miniredis::net::TcpServer server(miniredis::net::serviceLineHandler(service), *configured.config);
        const std::uint16_t port = server.start();

        std::signal(SIGINT, onStopSignal);
        std::signal(SIGTERM, onStopSignal);
        const auto& config = server.config();
        std::cout << "MiniRedisTcpServer listening on " << config.host << ':' << port << " (" << server.workerCount()
                  << " worker threads, at most " << config.maxConnections << " connections)\n"
                  << "Connect with: MiniRedisClient " << config.host << ' ' << port << '\n'
                  << "Memory limit: " << (maxMemory ? std::to_string(*maxMemory) + " bytes" : std::string("none"))
                  << "\nData is kept in memory only and is lost when the server stops. Press Ctrl+C to stop."
                  << std::endl;

        while (g_stopSignal == 0 && server.running()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        const bool failed = g_stopSignal == 0; // the I/O loop ended on its own
        std::cout << "Stopping..." << std::endl;
        server.stop();
        if (failed) {
            std::cerr << "MiniRedisTcpServer: the server stopped unexpectedly\n";
            return 1;
        }
    } catch (const std::exception& error) {
        std::cerr << "MiniRedisTcpServer: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
