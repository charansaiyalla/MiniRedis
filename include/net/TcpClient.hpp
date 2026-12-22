#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "net/LineProtocol.hpp"
#include "net/Socket.hpp"

namespace miniredis::net {

// A blocking client for the MiniRedis line protocol: one request line out,
// one response in. Used by MiniRedisClient, the tests and the benchmarks.
// Not thread-safe: use one client per thread.
class TcpClient {
public:
    // Connects at once; throws NetworkError on failure. timeoutMs bounds
    // every wait for a response (0 = wait as long as it takes).
    TcpClient(const std::string& host, std::uint16_t port, int timeoutMs = 0);

    // Sends one command line (a line break is appended) and returns its
    // response. Throws std::invalid_argument if line contains a line break,
    // NetworkError if the connection fails or times out, ProtocolError if
    // the server's reply is malformed.
    Response request(std::string_view line);

    // Sends bytes exactly as given (for pipelining and protocol tests).
    void sendRaw(std::string_view bytes);
    // Reads the next response.
    Response readResponse();
    // Reads until the server closes the connection. Returns true on an
    // orderly close with nothing left unread, false if a complete response
    // or partial data arrived first, or the connection failed.
    bool waitForClose();

    // Closes the sending side (the server then sees end of input).
    void shutdownSend() noexcept { socket_.shutdownSend(); }
    void close() noexcept { socket_.close(); }
    [[nodiscard]] Socket& socket() noexcept { return socket_; }

private:
    NetworkSession session_;
    Socket socket_;
    ResponseDecoder decoder_;
};

} // namespace miniredis::net
