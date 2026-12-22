#pragma once

#include <any>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace miniredis::server {
class MiniRedisService;
}
namespace miniredis::security {
class Security;
}
namespace miniredis::processor {
struct Reply;
}

namespace miniredis::net {

// What the TcpServer needs to know about a wire protocol. The server itself
// only moves bytes, keeps per-connection order and applies limits; framing
// and encoding belong to the protocol. Two exist: the line protocol
// (LineProtocol.hpp, port 6380) and RESP (RespProtocol.hpp, port 6381). A
// server speaks exactly one, chosen when it is created: nothing is detected
// from the bytes a client sends.

// One decoded request. Line protocol: a single element, the line. RESP: the
// command's arguments, name first.
using Request = std::vector<std::string>;

// The encoded reply to one request, and whether it ends the session (QUIT).
struct EncodedReply {
    std::string bytes;
    bool closeSession = false;
};

// Turns one request into its encoded reply. Called on worker threads, by
// several at once, so it must be thread-safe. An exception it throws is sent
// to that client as an "Internal error" reply; the session continues.
using RequestHandler = std::function<EncodedReply(Request& request)>;

// What a request handler knows about the connection it serves. One per
// connection; a connection's requests run one at a time, so a handler may
// use it without locking.
struct ConnectionContext {
    std::uint64_t id = 0;
    std::string peer; // the client's IP address, e.g. "127.0.0.1" ("" if unknown)
    std::any state;   // the handler's own per-connection data (e.g. who logged in)
};

// The connection of the request the calling thread is running: set by the
// TcpServer around every request handler call; nullptr anywhere else.
[[nodiscard]] ConnectionContext* currentConnection() noexcept;

// Runs security::guardRequest for the current connection's login state (a
// fresh state when called outside a TcpServer). Used by the service
// handlers below; nullopt means "run the request".
[[nodiscard]] std::optional<miniredis::processor::Reply> guardCurrentConnection(
    miniredis::security::Security* security, const std::vector<std::string>& arguments);

// Splits one connection's byte stream into requests. Owned by that
// connection and used only by the server's I/O thread.
class RequestDecoder {
public:
    virtual ~RequestDecoder() = default;

    // Appends received bytes. Returns false if the stream is (now) invalid.
    virtual bool append(std::string_view bytes) = 0;
    // The next complete request, or nullopt.
    [[nodiscard]] virtual std::optional<Request> next() = 0;
    // The stream is invalid (malformed or over a limit). Requests completed
    // before the problem are still returned by next(); then the server sends
    // failureMessage() as an error and closes the connection.
    [[nodiscard]] virtual bool failed() const = 0;
    [[nodiscard]] virtual std::string failureMessage() const = 0;
    [[nodiscard]] virtual bool hasCompleteRequest() const = 0;
    // Bytes of an unfinished request are buffered (dropped at disconnect).
    [[nodiscard]] virtual bool hasPartialRequest() const = 0;
    // Memory held for requests not yet taken by next().
    [[nodiscard]] virtual std::size_t bufferedBytes() const = 0;
};

class WireProtocol {
public:
    virtual ~WireProtocol() = default;

    [[nodiscard]] virtual std::string_view name() const = 0;
    [[nodiscard]] virtual std::unique_ptr<RequestDecoder> makeDecoder() const = 0;
    // The largest request a decoder accepts; reading from a connection pauses
    // once a little more than this is buffered.
    [[nodiscard]] virtual std::size_t maxRequestBytes() const = 0;
    // An error reply (internal error, server busy, response too large, a
    // decoder failure).
    [[nodiscard]] virtual std::string encodeError(std::string_view message) const = 0;
    // What the server sends when it ends a session on its own (idle timeout,
    // shutdown) right before closing it.
    [[nodiscard]] virtual std::string encodeClosing(std::string_view message) const = 0;
};

// The line protocol of LineProtocol.hpp, with lines of at most maxLineBytes.
[[nodiscard]] std::shared_ptr<const WireProtocol> makeLineProtocol(std::size_t maxLineBytes);
// RESP (RespProtocol.hpp), with requests of at most maxRequestBytes.
[[nodiscard]] std::shared_ptr<const WireProtocol> makeRespProtocol(std::size_t maxRequestBytes);

// The RESP request handler of a MiniRedis server: runs each request through
// service.executeArguments (the service must outlive the server). QUIT and
// EXIT reply +OK and end only that client's session.
//
// With `security` (authentication on), every request first goes through
// security::guardRequest: AUTH and the other security commands are
// answered there, and commands the connection may not run are refused.
[[nodiscard]] RequestHandler respServiceHandler(miniredis::server::MiniRedisService& service,
                                                miniredis::security::Security* security = nullptr);

} // namespace miniredis::net
