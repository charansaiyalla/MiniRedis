#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "net/LineProtocol.hpp"
#include "net/TcpServerConfig.hpp"
#include "net/WireProtocol.hpp"
#include "server/Health.hpp"

namespace miniredis::server {
class MiniRedisService;
}
namespace miniredis::security {
class Security;
}
namespace miniredis::metrics {
class MetricsRegistry;
class Registration;
}

namespace miniredis::net {

// Turns one request line into one response. Called on worker threads, by
// several at once, so it must be thread-safe. An exception it throws is
// reported to that client as an ERR response.
using LineHandler = std::function<Response(const std::string& line)>;

// The line handler of a MiniRedis server: runs each line through service
// (which must outlive the server). SUCCESS -> OK, ERROR -> ERR, and QUIT/EXIT
// -> BYE, which ends only that client's session. With `security`, requests
// are checked as in respServiceHandler (the line is split at spaces to find
// the command and the arguments of AUTH and the user commands).
[[nodiscard]] LineHandler serviceLineHandler(miniredis::server::MiniRedisService& service,
                                             miniredis::security::Security* security = nullptr);

// A TCP server for one wire protocol (WireProtocol.hpp): the line protocol
// of LineProtocol.hpp or RESP (RespProtocol.hpp).
//
// Threads: one I/O thread owns the listening socket and every connection
// (non-blocking sockets, readiness via poll/WSAPoll); a ThreadPool of
// workerCount threads runs the commands. An idle connection costs a socket
// and a few buffers, never a thread, so maxConnections is independent of
// the worker count.
//
// Per connection, requests are executed in order, with at most one batch of
// a connection's requests on a worker at a time, so replies come back in
// request order. Batches of different connections run on different workers
// at the same time.
//
// Lifecycle: start() binds and starts the threads; stop() stops accepting,
// lets commands already on a worker finish and send their responses, says
// goodbye to every client (BYE in the line protocol, an error reply in RESP;
// best effort, at most about a second), closes every
// connection and joins all threads. stop() is idempotent, is called by the
// destructor, and must not be called from inside the line handler. A server
// is started at most once.
class TcpServer {
public:
    // A line-protocol server (lines of at most config.maxLineBytes).
    // Throws std::invalid_argument if config is invalid (see validate()).
    TcpServer(LineHandler handler, TcpServerConfig config);
    // A server for any protocol. Throws std::invalid_argument if config is
    // invalid or protocol or handler is empty.
    TcpServer(std::shared_ptr<const WireProtocol> protocol, RequestHandler handler, TcpServerConfig config);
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
    [[nodiscard]] std::string_view protocolName() const;

    // Counters, readable from any thread.
    [[nodiscard]] std::size_t activeConnections() const;
    [[nodiscard]] std::uint64_t acceptedConnections() const;
    [[nodiscard]] std::uint64_t rejectedConnections() const; // over the limit
    [[nodiscard]] std::uint64_t commandsProcessed() const;
    // Bytes read from and written to client sockets since start().
    [[nodiscard]] std::uint64_t bytesReceived() const;
    [[nodiscard]] std::uint64_t bytesSent() const;
    // Batches waiting for a worker, and the queue's capacity (for health
    // checks). 0 before start() and after stop().
    [[nodiscard]] std::size_t queuedBatches() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

// Health probe for a server (component `name`): Down when it is not running
// (never started, stopped, or its I/O loop failed); Degraded when its task
// queue or its connection slots are at least 90% used.
[[nodiscard]] miniredis::server::HealthMonitor::Probe tcpServerProbe(const TcpServer& server, std::string name);

// Adds the server's series to `registry`, labelled server="<name>":
// open, accepted and refused connections, commands, bytes received and
// sent, worker threads and queued batches. The series read the server when
// collected and are removed when the returned registrations are destroyed,
// which must happen before the server is.
[[nodiscard]] std::vector<miniredis::metrics::Registration> registerServerMetrics(
    miniredis::metrics::MetricsRegistry& registry, const TcpServer& server, const std::string& name);

} // namespace miniredis::net
