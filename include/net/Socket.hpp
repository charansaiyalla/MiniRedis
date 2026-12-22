#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace miniredis::net {

// A thin, RAII, cross-platform layer over TCP sockets (Winsock 2 on Windows,
// BSD sockets elsewhere). Platform headers stay in Socket.cpp, so nothing
// else in the project sees <winsock2.h> or <sys/socket.h>.

#ifdef _WIN32
using NativeSocket = std::uintptr_t; // SOCKET
#else
using NativeSocket = int;
#endif

// A failed socket operation that the caller cannot recover from locally
// (resolve, bind, listen, connect, poll). The message includes the OS error.
class NetworkError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// An operation did not complete within its time limit.
class NetworkTimeout : public NetworkError {
public:
    using NetworkError::NetworkError;
};

// Keeps the platform socket library initialised for its lifetime: Winsock's
// WSAStartup/WSACleanup on Windows (which are reference-counted by Windows
// itself), nothing elsewhere. Create one before using sockets and keep it
// alive longer than every socket; objects that own sockets hold their own.
class NetworkSession {
public:
    NetworkSession();
    ~NetworkSession();
    NetworkSession(const NetworkSession&) = delete;
    NetworkSession& operator=(const NetworkSession&) = delete;
};

enum class IoStatus {
    Ok,         // bytes > 0 were transferred
    WouldBlock, // non-blocking socket: try again when poll says it is ready
    Closed,     // receive: the peer closed its side (orderly end of stream)
    Error,      // connection reset or another failure; the socket is unusable
};

struct IoResult {
    IoStatus status = IoStatus::Error;
    std::size_t bytes = 0;
};

// One owned socket handle. Move-only; the destructor closes it.
class Socket {
public:
    Socket() noexcept = default;
    explicit Socket(NativeSocket handle) noexcept : handle_(handle) {}
    ~Socket();

    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    Socket(Socket&& other) noexcept : handle_(std::exchange(other.handle_, invalidHandle())) {}
    Socket& operator=(Socket&& other) noexcept;

    [[nodiscard]] static NativeSocket invalidHandle() noexcept;
    [[nodiscard]] bool valid() const noexcept { return handle_ != invalidHandle(); }
    [[nodiscard]] NativeSocket native() const noexcept { return handle_; }
    void close() noexcept;

    // A listening TCP socket bound to host:port (port 0 = any free port).
    // host is a numeric IPv4/IPv6 address or a name such as "localhost".
    // Throws NetworkError, with the OS reason, if it cannot be bound.
    [[nodiscard]] static Socket listenOn(const std::string& host, std::uint16_t port, int backlog = 128);
    // A blocking connection to host:port. Throws NetworkError on failure.
    [[nodiscard]] static Socket connectTo(const std::string& host, std::uint16_t port);
    // A connection to host:port made within timeout (for all of host's
    // addresses together). The socket is returned NON-BLOCKING. Throws
    // NetworkTimeout if the time runs out, NetworkError on other failures.
    [[nodiscard]] static Socket connectTo(const std::string& host, std::uint16_t port,
                                          std::chrono::milliseconds timeout);

    // Accepts one pending connection, or returns std::nullopt. If status is
    // given it says why: WouldBlock (nothing pending on a non-blocking
    // listener), Closed (that client gave up before it was accepted; others
    // may be pending) or Error (e.g. out of file descriptors: retrying at
    // once would fail again).
    [[nodiscard]] std::optional<Socket> accept(IoStatus* status = nullptr);

    // The numeric address of the connected peer ("127.0.0.1", "::1"), or ""
    // if it cannot be found.
    [[nodiscard]] std::string peerAddress() const;

    void setNonBlocking(bool enabled);
    void setNoDelay(bool enabled); // TCP_NODELAY: send small replies at once
    // Receive timeout for a blocking socket (0 = none). Used by the client.
    void setReceiveTimeout(int milliseconds);

    // The local port this socket is bound to.
    [[nodiscard]] std::uint16_t localPort() const;

    // One send/recv call; may transfer fewer bytes than asked. Never raises
    // SIGPIPE. size 0 sends nothing and returns Ok with 0 bytes.
    IoResult send(const char* data, std::size_t size) noexcept;
    IoResult receive(char* buffer, std::size_t size) noexcept;

    // Blocking sockets only: sends all of data, looping over partial sends.
    // Returns false if the connection failed before everything was sent.
    bool sendAll(std::string_view data) noexcept;

    // Ends the connection in both directions (wakes a blocked receive).
    void shutdownBoth() noexcept;
    // Sends FIN after all queued data; the socket can still receive.
    void shutdownSend() noexcept;

private:
    NativeSocket handle_ = invalidHandle();
};

// One entry of a pollSockets() call.
struct PollEntry {
    NativeSocket socket;
    bool wantRead = false;
    bool wantWrite = false;
    // Results:
    bool readable = false;
    bool writable = false;
    bool hangup = false; // peer closed or error; reading reports the details
};

// Waits until at least one entry is ready or timeoutMs passes (-1 = no
// limit). Returns the number of ready entries (0 on timeout). poll() on
// POSIX, WSAPoll() on Windows. Throws NetworkError if polling itself fails.
int pollSockets(std::vector<PollEntry>& entries, int timeoutMs);

// Two connected sockets over the loopback interface. Writing a byte to the
// second wakes a thread waiting in pollSockets() on the first; this works
// the same way on every platform (Windows has no pipe that WSAPoll accepts).
[[nodiscard]] std::pair<Socket, Socket> makeLoopbackPair();

// The most recent socket error of the calling thread, as text.
[[nodiscard]] std::string lastSocketError();

} // namespace miniredis::net
