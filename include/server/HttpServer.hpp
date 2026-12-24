#pragma once

#include <memory>

#include "server/Health.hpp"
#include "server/MiniRedisService.hpp"
#include "server/ServerConfig.hpp"

namespace miniredis::security {
class Security;
}
namespace miniredis::cluster {
class ClusterNode;
}

namespace miniredis::server {

// JSON-over-HTTP API in front of a MiniRedisService:
//   GET  /api/health    liveness check (never needs a login)
//   POST /api/command   {"command": "SET key value"} -> result of the command
//   GET  /api/keys      stored entries, sorted, at most keyListLimit of them
//   GET  /api/stats     key count and memory figures
//   GET  /api/session, POST /api/login, POST /api/logout, /api/users[/name]
//                       login and user management (docs/security.md)
// See docs/api.md for the exact request and response formats.
//
// With `security` enabled, every other route needs a session cookie (and a
// CSRF token for writes) and a role that allows it. Without it, or with it
// disabled, the API is open, as before.
//
// Requests are handled on a pool of worker threads. All engine access goes
// through the (internally locked) service, which must outlive this object.
// The HTTP library is hidden behind this interface (pimpl).
class HttpServer {
public:
    HttpServer(MiniRedisService& service, ServerConfig config, miniredis::security::Security* security = nullptr);
    ~HttpServer();

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    // Binds to config.host:config.port. Returns the bound port (useful when
    // the configured port is 0), or -1 on failure.
    [[nodiscard]] int bind();

    // Serves requests until stop() is called. Requires a successful bind().
    // Returns false if the server could not run.
    bool listen();

    // Stops a running listen() from any thread.
    void stop();

    // Blocks until listen() is ready to accept connections.
    void waitUntilReady() const;

    // The probes behind GET /api/health: process, http, database and expiry
    // are registered; owners add more (e.g. the TCP servers). Probes must
    // outlive this object or be added only while it is used.
    [[nodiscard]] HealthMonitor& health();
    // Serves GET /api/cluster from this node (nullptr: cluster disabled).
    // The node must outlive the server's use of it.
    void setCluster(miniredis::cluster::ClusterNode* cluster) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace miniredis::server
