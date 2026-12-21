// Entry point of MiniRedisServer: the MiniRedis engine behind a JSON/HTTP API
// for the web GUI. The native CLI (src/main.cpp, executable MiniRedis) is a
// separate program with its own, independent in-memory database.

#include <cstdlib>
#include <iostream>
#include <optional>
#include <string>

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

    // The service owns the engine; the server refers to it, so the service
    // is declared first and outlives the server.
    miniredis::server::MiniRedisService service;
    miniredis::server::HttpServer server(service, config);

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
    std::cout << "\nData is kept in memory only and is lost when the server stops." << std::endl;

    return server.listen() ? 0 : 1;
}
