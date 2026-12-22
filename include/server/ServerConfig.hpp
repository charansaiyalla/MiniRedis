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
    // Requests per second per client address (token bucket with a burst of
    // twice this); 0 = no limit. Answered 429 above it.
    unsigned rateLimitPerSecond = 50;
    // Marks the session cookie Secure (sent over HTTPS only). Turn on when
    // the API is served through HTTPS (e.g. behind a TLS proxy).
    bool secureCookies = false;
    // GET /metrics and GET /api/metrics (docs/metrics.md).
    bool metricsEnabled = true;
    // If set, GET /metrics needs "Authorization: Bearer <token>" (for
    // Prometheus, which cannot log in). Otherwise it needs a session when
    // authentication is on, and nothing when it is off.
    std::string metricsToken;
    // Shown to administrators by GET /api/info (name, value, source);
    // secrets already masked. Filled in by the program.
    struct InfoSetting {
        std::string key;
        std::string value;
        std::string source;
        std::string description;
        bool reloadable = false;
    };
    std::vector<InfoSetting> infoSettings;
    // Other servers of the process, for GET /api/info ("line 127.0.0.1:6380").
    std::vector<std::string> infoListeners;
    // Limit on the engine's estimated memory usage; nullopt = no limit.
    std::optional<std::size_t> maxMemoryBytes;
};

// Reads settings from environment variables, falling back to the defaults:
//   MINIREDIS_HOST            listen address, e.g. 0.0.0.0 in a container
//   PORT                      listen port (set by hosts such as Render)
//   MINIREDIS_ALLOWED_ORIGINS comma-separated list of allowed origins
//   MINIREDIS_MAX_MEMORY      memory limit, e.g. 64mb (0 or unset = none)
//   MINIREDIS_HTTP_RATE_LIMIT requests per second per client (0 = none)
//   MINIREDIS_SECURE_COOKIES  on/off: session cookie only over HTTPS
// lookup returns a variable's value or nullopt; it is injectable for tests.
// Returns an error message instead of a config if a value is invalid.
struct ConfigResult {
    std::optional<ServerConfig> config;
    std::string error;
};
[[nodiscard]] ConfigResult configFromEnvironment(
    const std::function<std::optional<std::string>(const std::string&)>& lookup);

} // namespace miniredis::server
