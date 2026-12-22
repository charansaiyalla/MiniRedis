#include "net/Socket.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <climits>
#include <memory>
#include <type_traits>

namespace miniredis::net {

namespace {

#ifdef _WIN32
using SockLen = int;
// send/recv take an int length on Windows.
int ioLength(std::size_t size) noexcept
{
    return static_cast<int>(std::min<std::size_t>(size, INT_MAX));
}
static_assert(std::is_same_v<SOCKET, NativeSocket>, "NativeSocket must be Winsock's SOCKET type");
constexpr NativeSocket kInvalid = ~NativeSocket{0}; // INVALID_SOCKET

int lastErrorCode() noexcept
{
    return WSAGetLastError();
}
bool wouldBlock(int code) noexcept
{
    return code == WSAEWOULDBLOCK;
}
bool interrupted(int code) noexcept
{
    return code == WSAEINTR;
}
SOCKET toNative(NativeSocket s) noexcept
{
    return s;
}
#else
using SockLen = socklen_t;
std::size_t ioLength(std::size_t size) noexcept
{
    return std::min<std::size_t>(size, INT_MAX);
}
constexpr NativeSocket kInvalid = -1;

int lastErrorCode() noexcept
{
    return errno;
}
bool wouldBlock(int code) noexcept
{
    return code == EAGAIN || code == EWOULDBLOCK;
}
bool interrupted(int code) noexcept
{
    return code == EINTR;
}
int toNative(NativeSocket s) noexcept
{
    return s;
}
#endif

#if defined(MSG_NOSIGNAL)
constexpr int kSendFlags = MSG_NOSIGNAL; // Linux: no SIGPIPE on a closed peer
#else
constexpr int kSendFlags = 0;
#endif

std::string describe(int code)
{
#ifdef _WIN32
    char* text = nullptr;
    const DWORD length = FormatMessageA(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
        static_cast<DWORD>(code), 0, reinterpret_cast<LPSTR>(&text), 0, nullptr);
    std::string message = length > 0 && text != nullptr ? std::string(text, length) : std::string();
    if (text != nullptr) {
        LocalFree(text);
    }
    while (!message.empty() && (message.back() == '\n' || message.back() == '\r' || message.back() == '.')) {
        message.pop_back();
    }
    return message.empty() ? "socket error " + std::to_string(code) : message + " (" + std::to_string(code) + ")";
#else
    return std::string(std::strerror(code)) + " (" + std::to_string(code) + ")";
#endif
}

void closeNative(NativeSocket s) noexcept
{
#ifdef _WIN32
    closesocket(toNative(s));
#else
    ::close(s);
#endif
}

NativeSocket openSocket(const addrinfo& info) noexcept
{
#ifdef _WIN32
    return ::socket(info.ai_family, info.ai_socktype, info.ai_protocol);
#else
    return ::socket(info.ai_family, info.ai_socktype | SOCK_CLOEXEC, info.ai_protocol);
#endif
}

struct AddrInfoDeleter {
    void operator()(addrinfo* info) const noexcept { freeaddrinfo(info); }
};
using AddrInfoList = std::unique_ptr<addrinfo, AddrInfoDeleter>;

AddrInfoList resolve(const std::string& host, std::uint16_t port, bool passive)
{
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_flags = passive ? AI_PASSIVE : 0;
    addrinfo* result = nullptr;
    const std::string service = std::to_string(port);
    const int status = getaddrinfo(host.empty() ? nullptr : host.c_str(), service.c_str(), &hints, &result);
    if (status != 0 || result == nullptr) {
#ifdef _WIN32
        const std::string reason = describe(status);
#else
        const std::string reason = gai_strerror(status);
#endif
        throw NetworkError("cannot resolve '" + host + "': " + reason);
    }
    return AddrInfoList(result);
}

template <typename T> void setOption(NativeSocket s, int level, int name, T value)
{
#ifdef _WIN32
    setsockopt(toNative(s), level, name, reinterpret_cast<const char*>(&value), static_cast<int>(sizeof(value)));
#else
    setsockopt(s, level, name, &value, sizeof(value));
#endif
}

} // namespace

// --- NetworkSession ------------------------------------------------------------

NetworkSession::NetworkSession()
{
#ifdef _WIN32
    WSADATA data{};
    if (const int status = WSAStartup(MAKEWORD(2, 2), &data); status != 0) {
        throw NetworkError("WSAStartup failed: " + describe(status));
    }
#endif
}

NetworkSession::~NetworkSession()
{
#ifdef _WIN32
    WSACleanup();
#endif
}

// --- Socket --------------------------------------------------------------------

NativeSocket Socket::invalidHandle() noexcept
{
    return kInvalid;
}

Socket::~Socket()
{
    close();
}

Socket& Socket::operator=(Socket&& other) noexcept
{
    if (this != &other) {
        close();
        handle_ = std::exchange(other.handle_, kInvalid);
    }
    return *this;
}

void Socket::close() noexcept
{
    if (valid()) {
        closeNative(handle_);
        handle_ = kInvalid;
    }
}

Socket Socket::listenOn(const std::string& host, std::uint16_t port, int backlog)
{
    const AddrInfoList addresses = resolve(host, port, true);
    std::string lastError = "no usable address";
    for (const addrinfo* info = addresses.get(); info != nullptr; info = info->ai_next) {
        Socket socket(openSocket(*info));
        if (!socket.valid()) {
            lastError = describe(lastErrorCode());
            continue;
        }
#ifdef _WIN32
        // Refuse to share the port with another process (Windows'
        // SO_REUSEADDR would allow stealing it).
        setOption(socket.handle_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1);
#else
        // Allow an immediate restart while old connections are in TIME_WAIT.
        setOption(socket.handle_, SOL_SOCKET, SO_REUSEADDR, 1);
#endif
        if (::bind(toNative(socket.handle_), info->ai_addr, static_cast<SockLen>(info->ai_addrlen)) != 0 ||
            ::listen(toNative(socket.handle_), backlog) != 0) {
            lastError = describe(lastErrorCode());
            continue;
        }
        return socket;
    }
    throw NetworkError("cannot listen on " + host + ':' + std::to_string(port) + ": " + lastError);
}

Socket Socket::connectTo(const std::string& host, std::uint16_t port)
{
    const AddrInfoList addresses = resolve(host, port, false);
    std::string lastError = "no usable address";
    for (const addrinfo* info = addresses.get(); info != nullptr; info = info->ai_next) {
        Socket socket(openSocket(*info));
        if (!socket.valid()) {
            lastError = describe(lastErrorCode());
            continue;
        }
        if (::connect(toNative(socket.handle_), info->ai_addr, static_cast<SockLen>(info->ai_addrlen)) != 0) {
            lastError = describe(lastErrorCode());
            continue;
        }
#ifdef SO_NOSIGPIPE
        setOption(socket.handle_, SOL_SOCKET, SO_NOSIGPIPE, 1); // macOS / BSD
#endif
        return socket;
    }
    throw NetworkError("cannot connect to " + host + ':' + std::to_string(port) + ": " + lastError);
}

Socket Socket::connectTo(const std::string& host, std::uint16_t port, std::chrono::milliseconds timeout)
{
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + timeout;
    const AddrInfoList addresses = resolve(host, port, false);
    std::string lastError = "no usable address";
    for (const addrinfo* info = addresses.get(); info != nullptr; info = info->ai_next) {
        Socket socket(openSocket(*info));
        if (!socket.valid()) {
            lastError = describe(lastErrorCode());
            continue;
        }
        socket.setNonBlocking(true);
        if (::connect(toNative(socket.handle_), info->ai_addr, static_cast<SockLen>(info->ai_addrlen)) != 0) {
            const int code = lastErrorCode();
#ifdef _WIN32
            const bool inProgress = code == WSAEWOULDBLOCK;
#else
            const bool inProgress = code == EINPROGRESS || code == EINTR;
#endif
            if (!inProgress) {
                lastError = describe(code);
                continue;
            }
            // Wait until the connection is established or fails.
            std::vector<PollEntry> entries{PollEntry{socket.native()}};
            entries[0].wantWrite = true;
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
            const int waitMs = static_cast<int>(std::clamp<std::chrono::milliseconds::rep>(left.count(), 0, INT_MAX));
            if (pollSockets(entries, waitMs) == 0) {
                throw NetworkTimeout("cannot connect to " + host + ':' + std::to_string(port) + ": timed out after " +
                                     std::to_string(timeout.count()) + " ms");
            }
            int error = 0;
            auto length = static_cast<SockLen>(sizeof(error));
            if (getsockopt(toNative(socket.handle_), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &length) !=
                0) {
                error = lastErrorCode();
            }
            if (error != 0) {
                lastError = describe(error);
                continue;
            }
        }
#ifdef SO_NOSIGPIPE
        setOption(socket.handle_, SOL_SOCKET, SO_NOSIGPIPE, 1); // macOS / BSD
#endif
        return socket;
    }
    throw NetworkError("cannot connect to " + host + ':' + std::to_string(port) + ": " + lastError);
}

std::optional<Socket> Socket::accept(IoStatus* status)
{
    const NativeSocket handle = ::accept(toNative(handle_), nullptr, nullptr);
    if (handle == kInvalid) {
        if (status != nullptr) {
            const int code = lastErrorCode();
#ifdef _WIN32
            const bool clientGone = code == WSAECONNRESET || code == WSAEINTR;
#else
            const bool clientGone = code == ECONNABORTED || code == EINTR || code == EPROTO;
#endif
            *status = wouldBlock(code) ? IoStatus::WouldBlock : clientGone ? IoStatus::Closed : IoStatus::Error;
        }
        return std::nullopt;
    }
    if (status != nullptr) {
        *status = IoStatus::Ok;
    }
    Socket accepted(handle);
#ifdef SO_NOSIGPIPE
    setOption(accepted.handle_, SOL_SOCKET, SO_NOSIGPIPE, 1);
#endif
    return accepted;
}

void Socket::setNonBlocking(bool enabled)
{
#ifdef _WIN32
    u_long mode = enabled ? 1 : 0;
    if (ioctlsocket(toNative(handle_), static_cast<long>(FIONBIO), &mode) != 0) {
        throw NetworkError("cannot change blocking mode: " + describe(lastErrorCode()));
    }
#else
    const int flags = fcntl(handle_, F_GETFL, 0);
    if (flags < 0 || fcntl(handle_, F_SETFL, enabled ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK)) != 0) {
        throw NetworkError("cannot change blocking mode: " + describe(lastErrorCode()));
    }
#endif
}

void Socket::setNoDelay(bool enabled)
{
    setOption(handle_, IPPROTO_TCP, TCP_NODELAY, enabled ? 1 : 0);
}

void Socket::setReceiveTimeout(int milliseconds)
{
#ifdef _WIN32
    const DWORD timeout = static_cast<DWORD>(std::max(milliseconds, 0));
    setOption(handle_, SOL_SOCKET, SO_RCVTIMEO, timeout);
#else
    timeval timeout{};
    timeout.tv_sec = milliseconds / 1000;
    timeout.tv_usec = static_cast<decltype(timeout.tv_usec)>((milliseconds % 1000) * 1000);
    setOption(handle_, SOL_SOCKET, SO_RCVTIMEO, timeout);
#endif
}

std::uint16_t Socket::localPort() const
{
    sockaddr_storage address{};
    auto length = static_cast<SockLen>(sizeof(address));
    if (getsockname(toNative(handle_), reinterpret_cast<sockaddr*>(&address), &length) != 0) {
        throw NetworkError("getsockname failed: " + describe(lastErrorCode()));
    }
    if (address.ss_family == AF_INET6) {
        return ntohs(reinterpret_cast<const sockaddr_in6*>(&address)->sin6_port);
    }
    return ntohs(reinterpret_cast<const sockaddr_in*>(&address)->sin_port);
}

std::string Socket::peerAddress() const
{
    sockaddr_storage address{};
    auto length = static_cast<SockLen>(sizeof(address));
    if (getpeername(toNative(handle_), reinterpret_cast<sockaddr*>(&address), &length) != 0) {
        return "";
    }
    char host[NI_MAXHOST] = {};
    if (getnameinfo(reinterpret_cast<const sockaddr*>(&address), length, host, sizeof host, nullptr, 0,
                    NI_NUMERICHOST) != 0) {
        return "";
    }
    return host;
}

IoResult Socket::send(const char* data, std::size_t size) noexcept
{
    if (size == 0) {
        return {IoStatus::Ok, 0};
    }
    const auto chunk = ioLength(size);
    for (;;) {
        const auto sent = ::send(toNative(handle_), data, chunk, kSendFlags);
        if (sent >= 0) {
            return {IoStatus::Ok, static_cast<std::size_t>(sent)};
        }
        const int code = lastErrorCode();
        if (interrupted(code)) {
            continue;
        }
        return {wouldBlock(code) ? IoStatus::WouldBlock : IoStatus::Error, 0};
    }
}

IoResult Socket::receive(char* buffer, std::size_t size) noexcept
{
    const auto chunk = ioLength(size);
    for (;;) {
        const auto received = ::recv(toNative(handle_), buffer, chunk, 0);
        if (received > 0) {
            return {IoStatus::Ok, static_cast<std::size_t>(received)};
        }
        if (received == 0) {
            return {IoStatus::Closed, 0};
        }
        const int code = lastErrorCode();
        if (interrupted(code)) {
            continue;
        }
        return {wouldBlock(code) ? IoStatus::WouldBlock : IoStatus::Error, 0};
    }
}

bool Socket::sendAll(std::string_view data) noexcept
{
    while (!data.empty()) {
        const IoResult result = send(data.data(), data.size());
        if (result.status != IoStatus::Ok) {
            return false;
        }
        data.remove_prefix(result.bytes);
    }
    return true;
}

void Socket::shutdownBoth() noexcept
{
    if (valid()) {
#ifdef _WIN32
        ::shutdown(toNative(handle_), SD_BOTH);
#else
        ::shutdown(handle_, SHUT_RDWR);
#endif
    }
}

void Socket::shutdownSend() noexcept
{
    if (valid()) {
#ifdef _WIN32
        ::shutdown(toNative(handle_), SD_SEND);
#else
        ::shutdown(handle_, SHUT_WR);
#endif
    }
}

// --- Polling -------------------------------------------------------------------

int pollSockets(std::vector<PollEntry>& entries, int timeoutMs)
{
#ifdef _WIN32
    std::vector<WSAPOLLFD> fds(entries.size());
#else
    std::vector<pollfd> fds(entries.size());
#endif
    for (std::size_t i = 0; i < entries.size(); ++i) {
        fds[i].fd = toNative(entries[i].socket);
        short events = 0;
        if (entries[i].wantRead) {
            events = static_cast<short>(events | POLLIN);
        }
        if (entries[i].wantWrite) {
            events = static_cast<short>(events | POLLOUT);
        }
        fds[i].events = events;
        fds[i].revents = 0;
    }
#ifdef _WIN32
    const int ready = WSAPoll(fds.data(), static_cast<ULONG>(fds.size()), timeoutMs);
#else
    int ready = 0;
    do {
        ready = ::poll(fds.data(), static_cast<nfds_t>(fds.size()), timeoutMs);
    } while (ready < 0 && errno == EINTR);
#endif
    if (ready < 0) {
        throw NetworkError("poll failed: " + describe(lastErrorCode()));
    }
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const short revents = fds[i].revents;
        entries[i].readable = (revents & POLLIN) != 0;
        entries[i].writable = (revents & POLLOUT) != 0;
        entries[i].hangup = (revents & (POLLHUP | POLLERR | POLLNVAL)) != 0;
    }
    return ready;
}

std::pair<Socket, Socket> makeLoopbackPair()
{
    Socket listener = Socket::listenOn("127.0.0.1", 0, 4);
    Socket writer = Socket::connectTo("127.0.0.1", listener.localPort());
    const std::uint16_t writerPort = writer.localPort();
    for (int attempt = 0; attempt < 16; ++attempt) {
        std::optional<Socket> reader = listener.accept();
        if (!reader) {
            continue; // transient failure; our connection is still queued
        }
        // Another local process could have connected to the short-lived
        // listener first: accept only our own connection.
        sockaddr_storage peer{};
        auto length = static_cast<SockLen>(sizeof(peer));
        if (getpeername(toNative(reader->native()), reinterpret_cast<sockaddr*>(&peer), &length) == 0 &&
            peer.ss_family == AF_INET && ntohs(reinterpret_cast<const sockaddr_in*>(&peer)->sin_port) == writerPort) {
            return {std::move(*reader), std::move(writer)};
        }
    }
    throw NetworkError("cannot create the internal wake-up connection");
}

std::string lastSocketError()
{
    return describe(lastErrorCode());
}

} // namespace miniredis::net
