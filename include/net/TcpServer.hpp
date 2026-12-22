#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "net/LineProtocol.hpp"
#include "net/TcpServerConfig.hpp"

namespace miniredis::server {
class MiniRedisService;
}

namespace miniredis::net {

// Turns one request line into one response. Called on worker threads, by
// several at once, so it must be thread-safe. An exception it throws is
// reported to that client as an ERR response.
using LineHandler = std::function<Response(const std::string& line)>;

// The line handler of a MiniRedis server: runs each line through service
// (which must outlive the server). SUCCESS -> OK, ERROR -> ERR, and QUIT/EXIT
// -> BYE, which ends only that client's session.
[[nodiscard]] LineHandler serviceLineHandler(miniredis::server::MiniRedisService& service);

// A TCP server for the line protocol in LineProtocol.hpp.
//
// Threads: one I/O thread owns the listening socket and every connection
// (non-blocking sockets, readiness via poll/WSAPoll); a ThreadPool of
// workerCount threads runs the commands. An idle connection costs a socket
// and a few buffers, never a thread, so maxConnections is independent of
// the worker count.
//
// Per connection, request lines are executed in order, with at most one batch
// of a connection's lines on a worker at a time, so responses come back in
// request order. Commands from different connections run in parallel.
//
// Lifecycle: start() binds and starts the threads; stop() stops accepting,
// lets commands already on a worker finish and send their responses, says
// BYE to every client (best effort, at most about a second), closes every
// connection and joins all threads. stop() is idempotent, is called by the
// destructor, and must not be called from inside the line handler. A server
// is started at most once.
class TcpServer {
public:
    // Throws std::invalid_argument if config is invalid (see validate()).
    TcpServer(LineHandler handler, TcpServerConfig config);
    ~TcpServer();

    TcpServer(const TcpServer&) = delete;
    TcpServer& operator=(const TcpServer&) = delete;

    // Binds and starts serving; returns the bound port (useful with port 0).
    // Throws NetworkError if the address cannot be bound, std::logic_error if
    // called twice.
    std::uint16_t start();
    void stop();

    [[nodiscard]] bool running() const;
    // The bound port; 0 before start().
    [[nodiscard]] std::uint16_t port() const;
    [[nodiscard]] const TcpServerConfig& config() const;
    [[nodiscard]] std::size_t workerCount() const;

    // Counters, readable from any thread.
    [[nodiscard]] std::size_t activeConnections() const;
    [[nodiscard]] std::uint64_t acceptedConnections() const;
    [[nodiscard]] std::uint64_t rejectedConnections() const; // over the limit
    [[nodiscard]] std::uint64_t commandsProcessed() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace miniredis::net
