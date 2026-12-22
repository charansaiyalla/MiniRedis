#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "net/RespProtocol.hpp"
#include "net/Socket.hpp"
#include "processor/Reply.hpp"

namespace miniredis::client {

using Reply = miniredis::processor::Reply;

// Every error the client reports derives from ClientError.
class ClientError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// No usable connection: cannot connect, not connected, the connection was
// lost or closed by the server, or the server sent bytes that are not valid
// RESP. The connection is closed when this is thrown: whether the last
// command ran on the server is unknown.
class ConnectionError : public ClientError {
public:
    using ClientError::ClientError;
};

// A connect or a command did not finish within its time limit. Also a
// ConnectionError: the connection is closed, and the command may or may not
// have run.
class TimeoutError : public ConnectionError {
public:
    using ConnectionError::ConnectionError;
};

// The server answered a typed helper (set, get, increment, ...) with an
// error reply, e.g. INCR of a non-integer. The connection stays usable.
// message() is the server's text without the "ERR " code.
class CommandError : public ClientError {
public:
    using ClientError::ClientError;
};

struct ClientOptions {
    // Time to establish the TCP connection (all of the host's addresses).
    std::chrono::milliseconds connectTimeout{5000};
    // Time for one execute() or executeBatch(): sending every request and
    // receiving every reply.
    std::chrono::milliseconds operationTimeout{10000};
    // If the connection was lost, connect again before the NEXT command.
    // A command whose outcome is unknown is never sent again; see execute().
    bool reconnect = false;
    miniredis::net::RespReplyLimits replyLimits{};
};

// A client for MiniRedis' RESP port (default 6381). Not thread-safe: use one
// Client per thread (each has its own connection).
//
// Error semantics:
//   - execute()/executeBatch() return the server's replies, error replies
//     included (Reply::Type::Error); they throw only for connection
//     problems (ConnectionError, TimeoutError).
//   - The typed helpers (ping, set, get, ...) throw CommandError for an
//     error reply and return plain C++ values otherwise.
//
// No automatic retries. When a connection fails after a request was sent,
// the client cannot know whether the server executed it. Re-sending would be
// harmless for reads and for SET, but INCR or DECR would be applied twice,
// silently corrupting a counter. So the client reports the failure and lets
// the caller decide. With ClientOptions::reconnect, only the connection is
// re-established, before the next command, when nothing is in flight.
//
// RAII: the socket is closed by disconnect(), the destructor, moving from
// the client, and every ConnectionError.
class Client {
public:
    explicit Client(ClientOptions options = {});
    // Connects at once; throws ConnectionError / TimeoutError.
    Client(std::string host, std::uint16_t port, ClientOptions options = {});
    ~Client();

    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;
    Client(Client&& other) noexcept;
    Client& operator=(Client&& other) noexcept;

    // Connects (closing any previous connection). Remembers host and port
    // for ClientOptions::reconnect.
    void connect(std::string host, std::uint16_t port);
    // Closes the connection without sending anything. Safe to call twice.
    void disconnect() noexcept;
    [[nodiscard]] bool isConnected() const noexcept { return socket_.valid(); }

    // Sends one command (name first; every argument binary-safe) and returns
    // its reply.
    Reply execute(const std::vector<std::string>& command);
    // Sends several commands at once (pipelining) and returns their replies
    // in order: one network round trip instead of one per command.
    std::vector<Reply> executeBatch(const std::vector<std::vector<std::string>>& commands);

    void ping();
    void set(const std::string& key, const std::string& value);
    void set(const std::string& key, const std::string& value, std::chrono::seconds ttl);
    [[nodiscard]] std::optional<std::string> get(const std::string& key);
    bool deleteKey(const std::string& key);   // true if the key existed
    [[nodiscard]] bool exists(const std::string& key);
    std::int64_t increment(const std::string& key);
    std::int64_t decrement(const std::string& key);
    [[nodiscard]] std::vector<std::optional<std::string>> getMany(const std::vector<std::string>& keys);
    void setMany(const std::vector<std::pair<std::string, std::string>>& pairs);
    bool expire(const std::string& key, std::chrono::seconds ttl); // false if the key is missing
    // Seconds left (rounded up), -1 if the key never expires, -2 if missing.
    [[nodiscard]] std::int64_t ttl(const std::string& key);
    bool persist(const std::string& key);
    [[nodiscard]] std::int64_t size();
    void flush();                       // FLUSHDB
    [[nodiscard]] std::string info();
    // Sends QUIT, waits for +OK and closes the connection.
    void quit();

private:
    void ensureConnected();
    // Sends requests and reads `count` replies before the deadline.
    std::vector<Reply> roundTrip(const std::string& requests, std::size_t count);
    [[noreturn]] void failConnection(const std::string& message, bool timeout = false);
    Reply checked(Reply reply);

    ClientOptions options_;
    std::string host_;
    std::uint16_t port_ = 0;
    bool everConnected_ = false;
    miniredis::net::NetworkSession network_;
    miniredis::net::Socket socket_;
    miniredis::net::RespReplyDecoder decoder_;
};

} // namespace miniredis::client
