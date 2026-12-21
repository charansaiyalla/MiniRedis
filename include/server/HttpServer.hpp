#pragma once

#include <memory>

#include "server/MiniRedisService.hpp"
#include "server/ServerConfig.hpp"

namespace miniredis::server {

// JSON-over-HTTP API in front of a MiniRedisService:
//   GET  /api/health    liveness check
//   POST /api/command   {"command": "SET key value"} -> result of the command
//   GET  /api/keys      stored entries, sorted, at most keyListLimit of them
//   GET  /api/stats     key count and memory figures
// See docs/api.md for the exact request and response formats.
//
// Requests are handled on a pool of worker threads. All engine access goes
// through the (internally locked) service, which must outlive this object.
// The HTTP library is hidden behind this interface (pimpl).
class HttpServer {
public:
    HttpServer(MiniRedisService& service, ServerConfig config);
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

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace miniredis::server
