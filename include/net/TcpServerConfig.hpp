#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

#include "net/LineProtocol.hpp"

namespace miniredis::net {

// Settings of the TCP server. The defaults are safe for local use: loopback
// only, port 6380 (not Redis' 6379, because the protocol is not RESP).
struct TcpServerConfig {
    std::string host = "127.0.0.1";
    std::uint16_t port = 6380;        // 0 = pick any free port
    std::size_t workerCount = 0;      // 0 = ThreadPool::defaultWorkerCount()
    // Batches of commands waiting for a free worker. When the queue is full,
    // connections with requests wait (backpressure) instead of being dropped.
    std::size_t taskQueueCapacity = 1024;
    std::size_t maxConnections = 1024;
    std::size_t maxLineBytes = kDefaultMaxLineBytes;  // line protocol: longest line
    std::size_t maxRequestBytes = 8 * 1024 * 1024;    // RESP: largest request
    // A reply larger than this is replaced by an error reply, so one command
    // (e.g. MGET of many large values) cannot queue unbounded output.
    std::size_t maxResponseBytes = 64 * 1024 * 1024;
    // Close a connection with no traffic for this long; 0 = never.
    std::chrono::milliseconds idleTimeout{0};
};

// An empty string if config is usable, otherwise what is wrong with it.
[[nodiscard]] std::string validate(const TcpServerConfig& config);

// Reads settings from environment variables, falling back to the defaults:
//   MINIREDIS_TCP_HOST             listen address
//   MINIREDIS_TCP_PORT             listen port (0 = any free port)
//   MINIREDIS_TCP_WORKERS          worker threads (0 or unset = automatic)
//   MINIREDIS_TCP_MAX_CONNECTIONS  open connections allowed at once
//   MINIREDIS_TCP_MAX_LINE         longest request line, e.g. 64kb or 1mb
//   MINIREDIS_TCP_IDLE_TIMEOUT     seconds without traffic before a client
//                                  is disconnected (0 or unset = never)
//   MINIREDIS_TCP_MAX_RESPONSE     largest reply, e.g. 64mb (1 KiB to 1 GiB);
//                                  a larger one is replaced by an error
//   MINIREDIS_TCP_ENABLED          0/false/off: no TCP server (MiniRedisServer)
// lookup returns a variable's value or nullopt; it is injectable for tests.
struct TcpConfigResult {
    std::optional<TcpServerConfig> config; // nullopt on error
    bool enabled = true;
    std::string error;
};
[[nodiscard]] TcpConfigResult tcpConfigFromEnvironment(
    const std::function<std::optional<std::string>(const std::string&)>& lookup);

inline constexpr std::uint16_t kDefaultRespPort = 6381;

// Settings of the RESP server: the shared MINIREDIS_TCP_* settings above
// (host, workers, connections, idle timeout, response limit), then:
//   MINIREDIS_RESP_ENABLED      0/false/off: no RESP server (default: on)
//   MINIREDIS_RESP_HOST         listen address (default: as MINIREDIS_TCP_HOST)
//   MINIREDIS_RESP_PORT         listen port (default 6381; 0 = any free port)
//   MINIREDIS_RESP_MAX_REQUEST  largest request, e.g. 8mb (64 bytes to 512 MiB)
// MINIREDIS_TCP_PORT, MINIREDIS_TCP_MAX_LINE and MINIREDIS_TCP_ENABLED apply
// to the line protocol only.
[[nodiscard]] TcpConfigResult respConfigFromEnvironment(
    const std::function<std::optional<std::string>(const std::string&)>& lookup);

} // namespace miniredis::net
