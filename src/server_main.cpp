// Entry point of MiniRedisServer: the MiniRedis engine behind a JSON/HTTP API
// for the web GUI and, on a second port, the TCP line protocol. Both front
// ends share one database. The native CLI (src/main.cpp, executable
// MiniRedis) is a separate program with its own, independent database.

#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <string>

#include "net/TcpServer.hpp"
#include "net/TcpServerConfig.hpp"
#include "server/HttpServer.hpp"
#include "server/MiniRedisService.hpp"
#include "server/ServerConfig.hpp"

int main()
{
    const auto lookup = [](const std::string& name) -> std::optional<std::string> {
        if (const char* value = std::getenv(name.c_str())) {
            return std::string(value);
        }
        return std::nullopt;
    };
    const miniredis::server::ConfigResult configured = miniredis::server::configFromEnvironment(lookup);
    if (!configured.config) {
        std::cerr << "MiniRedisServer: invalid configuration: " << configured.error << '\n';
        return 1;
    }
    const miniredis::server::ServerConfig& config = *configured.config;
    const miniredis::net::TcpConfigResult tcp = miniredis::net::tcpConfigFromEnvironment(lookup);
    if (!tcp.config) {
        std::cerr << "MiniRedisServer: invalid configuration: " << tcp.error << '\n';
        return 1;
    }

    // The service owns the engine; both servers refer to it, so the service
    // is declared first and outlives them.
    miniredis::server::MiniRedisService service(config.maxMemoryBytes);
    miniredis::server::HttpServer server(service, config);
    std::unique_ptr<miniredis::net::TcpServer> tcpServer;
    if (tcp.enabled) {
        try {
            tcpServer = std::make_unique<miniredis::net::TcpServer>(miniredis::net::serviceLineHandler(service),
                                                                    *tcp.config);
            const std::uint16_t tcpPort = tcpServer->start();
            std::cout << "TCP line protocol on " << tcp.config->host << ':' << tcpPort << " ("
                      << tcpServer->workerCount() << " worker threads, at most " << tcp.config->maxConnections
                      << " connections)" << std::endl;
        } catch (const std::exception& error) {
            std::cerr << "MiniRedisServer: could not start the TCP server: " << error.what() << '\n';
            return 1;
        }
    } else {
        std::cout << "TCP server disabled (MINIREDIS_TCP_ENABLED)" << std::endl;
    }

    const int port = server.bind();
    if (port < 0) {
        std::cerr << "MiniRedisServer: could not listen on " << config.host << ':' << config.port << '\n';
        return 1;
    }

    std::cout << "MiniRedisServer listening on http://" << config.host << ':' << port << '\n'
              << "Allowed browser origins:";
    for (const std::string& origin : config.allowedOrigins) {
        std::cout << ' ' << origin;
    }
    std::cout << "\nMemory limit: "
              << (config.maxMemoryBytes ? std::to_string(*config.maxMemoryBytes) + " bytes (estimated usage, LRU eviction)"
                                        : std::string("none"))
              << "\nData is kept in memory only and is lost when the server stops." << std::endl;

    const bool ok = server.listen();
    // The TCP server stops (and joins its threads) before the service goes.
    tcpServer.reset();
    return ok ? 0 : 1;
}
