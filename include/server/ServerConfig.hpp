#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace miniredis::server {

// Settings of the HTTP server. Defaults are safe for local development:
// listen on the loopback interface only and accept browser requests only
// from the Vite development server.
struct ServerConfig {
    std::string host = "127.0.0.1";
    int port = 8080; // 0 = pick any free port
    // Exact origins (scheme://host[:port]) allowed to call the API from a
    // browser. "*" allows every origin.
    std::vector<std::string> allowedOrigins{"http://localhost:5173", "http://127.0.0.1:5173"};
    std::size_t maxRequestBodyBytes = 1024 * 1024;
    std::size_t keyListLimit = 1000;
    // Limit on the engine's estimated memory usage; nullopt = no limit.
    std::optional<std::size_t> maxMemoryBytes;
};

// Reads settings from environment variables, falling back to the defaults:
//   MINIREDIS_HOST            listen address, e.g. 0.0.0.0 in a container
//   PORT                      listen port (set by hosts such as Render)
//   MINIREDIS_ALLOWED_ORIGINS comma-separated list of allowed origins
//   MINIREDIS_MAX_MEMORY      memory limit, e.g. 64mb (0 or unset = none)
// lookup returns a variable's value or nullopt; it is injectable for tests.
// Returns an error message instead of a config if a value is invalid.
struct ConfigResult {
    std::optional<ServerConfig> config;
    std::string error;
};
[[nodiscard]] ConfigResult configFromEnvironment(
    const std::function<std::optional<std::string>(const std::string&)>& lookup);

} // namespace miniredis::server
