#include "net/TcpServer.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <iostream>
#include <iterator>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "concurrency/ThreadPool.hpp"
#include "net/ConnectionLimiter.hpp"
#include "net/Socket.hpp"
#include "server/MiniRedisService.hpp"

namespace miniredis::net {

namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr std::size_t kReadChunk = 64 * 1024;
// Reads per connection per poll round, so one busy client cannot starve the
// others.
constexpr int kMaxReadsPerRound = 4;
// Lines handed to a worker in one task (pipelined requests).
constexpr std::size_t kMaxLinesPerTask = 64;
// A connection whose unsent responses exceed this is neither read from nor
// given new work until the client reads: memory per client stays bounded.
constexpr std::size_t kOutputHighWater = 1024 * 1024;
// Received bytes kept beyond one maximal line before reading pauses.
constexpr std::size_t kInputSlack = 64 * 1024;
constexpr std::size_t kMaxAcceptsPerRound = 64;
// After accept() fails for a reason other than "nothing pending" (e.g. out
// of file descriptors), the listener is not polled for this long: it would
// stay readable and make the I/O thread spin.
constexpr auto kAcceptBackoff = std::chrono::milliseconds(100);
// Refused connections (over the limit) kept open briefly so that the client
// can read the "server busy" error; beyond this many, they are closed at once.
constexpr std::size_t kMaxRefusedLingering = 64;
// After a session ends, unread input is drained for at most this long so
// that closing does not reset the connection before the client has read the
// last response.
constexpr auto kLingerTime = 1s;
constexpr auto kShutdownFlushTime = 1s;
// Poll interval while some work cannot be signalled by a socket event.
constexpr int kRetryPollMs = 2;

struct Completion {
    std::uint64_t connectionId = 0;
    std::string bytes;
    std::size_t commands = 0;
    bool closeAfter = false; // the batch ended with BYE
};

struct Connection {
    Connection(std::uint64_t connectionId, Socket s, std::optional<ConnectionLimiter::Slot> connectionSlot,
               std::size_t maxLine)
        : id(connectionId), socket(std::move(s)), slot(std::move(connectionSlot)), framer(maxLine),
          lastActivity(Clock::now())
    {
    }

    [[nodiscard]] std::size_t unsent() const noexcept { return output.size() - outputOffset; }

    std::uint64_t id;
    Socket socket;
    // Frees the connection's place when destroyed. Empty for a refused
    // connection that only waits for its "server busy" error to be read.
    std::optional<ConnectionLimiter::Slot> slot;
    LineFramer framer;
    std::vector<std::string> pending; // lines taken from the framer, not yet run
    std::string output;               // encoded responses not yet sent
    std::size_t outputOffset = 0;
    Clock::time_point lastActivity; // last byte received or sent, or batch finished
    bool inFlight = false;   // a batch of this connection's lines is on a worker
    bool closing = false;    // send what is queued, then close
    bool lingering = false;  // FIN sent; draining input until the peer closes
    bool peerClosed = false; // the client sent FIN (no more requests)
    bool hungUp = false;     // poll reported a hang-up: do not poll it again
    bool failed = false;     // connection error: drop immediately
    Clock::time_point lingerDeadline;
};

} // namespace

// --- Service adapter -----------------------------------------------------------

LineHandler serviceLineHandler(miniredis::server::MiniRedisService& service)
{
    return [&service](const std::string& line) -> Response {
        auto result = service.execute(line);
        switch (result.status) {
        case miniredis::processor::CommandStatus::SUCCESS:
            return {ResponseStatus::Ok, std::move(result.message)};
        case miniredis::processor::CommandStatus::ERROR:
            return {ResponseStatus::Error, std::move(result.message)};
        case miniredis::processor::CommandStatus::EXIT:
            return {ResponseStatus::Bye, std::move(result.message)};
        }
        return {ResponseStatus::Error, "internal error: unknown command status"};
    };
}

// --- Implementation ------------------------------------------------------------

class TcpServer::Impl {
public:
    Impl(LineHandler lineHandler, TcpServerConfig serverConfig)
        : handler(std::move(lineHandler)), config(std::move(serverConfig)),
          limiter(config.maxConnections), readBuffer(kReadChunk)
    {
        if (!handler) {
            throw std::invalid_argument("the TCP server needs a line handler");
        }
    }

    std::uint16_t start();
    void stop();
    void wake() noexcept;

    // Declaration order matters for destruction: the network session must
    // outlive every socket, the limiter every connection's slot.
    NetworkSession network;
    LineHandler handler;
    TcpServerConfig config;
    ConnectionLimiter limiter;
    std::unique_ptr<miniredis::concurrency::ThreadPool> pool;

    Socket listener;
    Socket wakeReader;
    Socket wakeWriter;
    std::atomic<bool> wakePending{false};
    std::atomic<bool> stopRequested{false};

    std::mutex completionMutex;
    std::vector<Completion> completions;

    std::atomic<std::uint16_t> boundPort{0};
    std::atomic<bool> isRunning{false};
    std::atomic<std::uint64_t> accepted{0};
    std::atomic<std::uint64_t> rejected{0};
    std::atomic<std::uint64_t> commands{0};

    std::mutex lifecycleMutex;
    bool started = false;
    bool stopped = false;
    std::thread ioThread;

private:
    // Everything below runs on the I/O thread only.
    void run() noexcept;
    void loop();
    void acceptPending();
    void rejectConnection(Socket socket);
    void readFrom(Connection& c);
    void queueOutput(Connection& c, std::string_view bytes);
    void flush(Connection& c);
    void dispatch(Connection& c);
    void takeCompletions();
    void closeGracefully(Connection& c);
    void checkTimers(Connection& c, Clock::time_point now);
    [[nodiscard]] bool canRead(const Connection& c) const;
    [[nodiscard]] bool finished(const Connection& c) const;
    [[nodiscard]] bool idleTimerApplies(const Connection& c) const;
    void runBatch(std::uint64_t connectionId, std::vector<std::string> lines) noexcept;
    void drainWake() noexcept;
    void shutdownConnections() noexcept;

    std::unordered_map<std::uint64_t, std::unique_ptr<Connection>> connections;
    std::uint64_t nextConnectionId = 1;
    std::size_t refusedLingering = 0;
    Clock::time_point acceptPausedUntil{};
    std::vector<char> readBuffer;
};

std::uint16_t TcpServer::Impl::start()
{
    const std::lock_guard lock(lifecycleMutex);
    if (started) {
        throw std::logic_error("a TcpServer can be started only once");
    }
    started = true;

    listener = Socket::listenOn(config.host, config.port);
    listener.setNonBlocking(true);
    auto [reader, writer] = makeLoopbackPair();
    wakeReader = std::move(reader);
    wakeWriter = std::move(writer);
    wakeReader.setNonBlocking(true);
    wakeWriter.setNonBlocking(true);

    const std::size_t workers =
        config.workerCount == 0 ? miniredis::concurrency::ThreadPool::defaultWorkerCount() : config.workerCount;
    pool = std::make_unique<miniredis::concurrency::ThreadPool>(workers, config.taskQueueCapacity);
    boundPort = listener.localPort();
    isRunning = true;
    try {
        ioThread = std::thread([this] { run(); });
    } catch (...) {
        isRunning = false;
        pool->shutdown();
        throw;
    }
    return boundPort;
}

void TcpServer::Impl::stop()
{
    const std::lock_guard lock(lifecycleMutex);
    if (!started || stopped) {
        return;
    }
    stopped = true;
    stopRequested = true;
    wake();
    if (ioThread.joinable()) {
        ioThread.join();
    }
    isRunning = false;
}

void TcpServer::Impl::wake() noexcept
{
    // One wake-up byte at a time is enough: the I/O thread clears the flag
    // before it collects completions, so nothing pushed later is missed.
    if (!wakePending.exchange(true)) {
        const char byte = 1;
        (void)wakeWriter.send(&byte, 1); // WouldBlock: unread bytes wake it anyway
    }
}

void TcpServer::Impl::drainWake() noexcept
{
    char sink[256];
    for (;;) {
        const IoResult result = wakeReader.receive(sink, sizeof(sink));
        if (result.status != IoStatus::Ok || result.bytes < sizeof(sink)) {
            break;
        }
    }
}

void TcpServer::Impl::run() noexcept
{
    try {
        loop();
    } catch (const std::exception& error) {
        std::cerr << "MiniRedis TCP server: I/O loop stopped: " << error.what() << std::endl;
    } catch (...) {
        std::cerr << "MiniRedis TCP server: I/O loop stopped by an unknown error" << std::endl;
    }
    shutdownConnections();
    isRunning = false;
}

// Whether to read more from c now (readiness aside). Reading pauses while
// the client has too much unanswered input or unread output.
bool TcpServer::Impl::canRead(const Connection& c) const
{
    if (c.failed || c.peerClosed) {
        return false;
    }
    if (c.lingering) {
        return true; // discard input until the client closes
    }
    return !c.closing && c.unsent() < kOutputHighWater &&
           c.framer.bufferedBytes() < config.maxLineBytes + kInputSlack;
}

bool TcpServer::Impl::finished(const Connection& c) const
{
    if (c.failed) {
        return true;
    }
    if (c.inFlight || c.unsent() > 0) {
        return false;
    }
    if (c.lingering) {
        return c.peerClosed || c.hungUp || Clock::now() >= c.lingerDeadline;
    }
    // The client closed and every complete request has been answered; an
    // incomplete last line (no line break) is discarded.
    return c.peerClosed && !c.closing && c.pending.empty() && !c.framer.hasCompleteLine() &&
           !c.framer.overflowed();
}

void TcpServer::Impl::loop()
{
    std::vector<PollEntry> entries;
    std::vector<Connection*> polled;
    while (!stopRequested.load()) {
        entries.clear();
        polled.clear();
        entries.push_back(PollEntry{wakeReader.native(), true});
        auto nextDeadline = Clock::time_point::max();
        const bool pollListener = Clock::now() >= acceptPausedUntil;
        if (pollListener) {
            entries.push_back(PollEntry{listener.native(), true});
        } else {
            nextDeadline = acceptPausedUntil;
        }
        const std::size_t firstConnection = entries.size();
        bool needRetry = false;
        for (auto& [id, connection] : connections) {
            Connection& c = *connection;
            if (!c.pending.empty() && !c.inFlight && !c.closing && c.unsent() < kOutputHighWater) {
                needRetry = true; // the worker queue was full; try again soon
            }
            if (c.hungUp && (c.unsent() > 0 || canRead(c))) {
                // poll() reports a hang-up at once, every time, so such a
                // connection is served by short retries instead of readiness.
                needRetry = true;
            }
            if (c.lingering) {
                nextDeadline = std::min(nextDeadline, c.lingerDeadline);
            } else if (idleTimerApplies(c)) {
                // checkTimers() acts whenever this deadline has passed, so
                // it can never leave poll() spinning on a past deadline.
                nextDeadline = std::min(nextDeadline, c.lastActivity + config.idleTimeout);
            }
            PollEntry entry{c.socket.native()};
            entry.wantRead = !c.hungUp && canRead(c);
            entry.wantWrite = !c.hungUp && c.unsent() > 0;
            if (entry.wantRead || entry.wantWrite) {
                entries.push_back(entry);
                polled.push_back(&c);
            }
        }

        int timeoutMs = -1;
        if (needRetry) {
            timeoutMs = kRetryPollMs;
        } else if (nextDeadline != Clock::time_point::max()) {
            const auto wait = std::chrono::ceil<std::chrono::milliseconds>(nextDeadline - Clock::now());
            timeoutMs = static_cast<int>(std::clamp<std::chrono::milliseconds::rep>(wait.count(), 0, 60'000));
        }
        pollSockets(entries, timeoutMs);

        if (entries[0].readable || entries[0].hangup) {
            drainWake();
        }
        wakePending = false;
        takeCompletions();
        if (stopRequested.load()) {
            break;
        }
        if (pollListener && entries[1].readable) {
            acceptPending();
        }
        for (std::size_t i = 0; i < polled.size(); ++i) {
            Connection& c = *polled[i];
            const PollEntry& entry = entries[firstConnection + i];
            if (entry.hangup) {
                c.hungUp = true;
            }
            if (entry.readable || entry.hangup) {
                readFrom(c);
            }
            if (entry.writable) {
                flush(c);
            }
        }

        const auto now = Clock::now();
        for (auto it = connections.begin(); it != connections.end();) {
            Connection& c = *it->second;
            if (c.hungUp) {
                if (canRead(c)) {
                    readFrom(c); // data sent before the hang-up
                }
                if (c.unsent() > 0) {
                    flush(c);
                }
            }
            dispatch(c);
            checkTimers(c, now);
            if (finished(c)) {
                if (!c.slot) {
                    --refusedLingering;
                }
                it = connections.erase(it); // closes the socket, frees the slot
            } else {
                ++it;
            }
        }
    }
}

void TcpServer::Impl::acceptPending()
{
    for (std::size_t i = 0; i < kMaxAcceptsPerRound; ++i) {
        IoStatus status = IoStatus::Ok;
        std::optional<Socket> socket = listener.accept(&status);
        if (!socket) {
            if (status == IoStatus::Closed) {
                continue; // that client left; others may be waiting
            }
            if (status == IoStatus::Error) {
                acceptPausedUntil = Clock::now() + kAcceptBackoff;
            }
            return;
        }
        std::optional<ConnectionLimiter::Slot> slot = limiter.tryAcquire();
        if (!slot) {
            rejectConnection(std::move(*socket));
            continue;
        }
        try {
            socket->setNonBlocking(true);
            socket->setNoDelay(true);
        } catch (const NetworkError&) {
            continue; // the client is already gone
        }
        const std::uint64_t id = nextConnectionId++;
        connections.emplace(id, std::make_unique<Connection>(id, std::move(*socket), std::move(*slot),
                                                             config.maxLineBytes));
        ++accepted;
    }
}

void TcpServer::Impl::rejectConnection(Socket socket)
{
    ++rejected;
    try {
        socket.setNonBlocking(true);
    } catch (const NetworkError&) {
        return;
    }
    const std::string frame = encodeResponse(
        ResponseStatus::Error,
        "Server busy: connection limit reached (" + std::to_string(config.maxConnections) + " connections)");
    if (refusedLingering >= kMaxRefusedLingering) {
        // A flood of refused clients: best effort only. A short frame fits
        // in an empty send buffer; closing may reset it if the client sent data.
        (void)socket.send(frame.data(), frame.size());
        socket.shutdownSend();
        return;
    }
    // Kept like a closing session, without a slot: the error is sent, then
    // the connection lingers so that unread input cannot reset it first.
    const std::uint64_t id = nextConnectionId++;
    auto connection = std::make_unique<Connection>(id, std::move(socket), std::nullopt, config.maxLineBytes);
    connection->closing = true;
    Connection& c = *connection;
    connections.emplace(id, std::move(connection));
    ++refusedLingering;
    queueOutput(c, frame);
}

void TcpServer::Impl::readFrom(Connection& c)
{
    for (int round = 0; round < kMaxReadsPerRound; ++round) {
        const IoResult result = c.socket.receive(readBuffer.data(), readBuffer.size());
        if (result.status == IoStatus::WouldBlock) {
            return;
        }
        if (result.status == IoStatus::Closed) {
            c.peerClosed = true;
            return;
        }
        if (result.status == IoStatus::Error) {
            c.failed = true;
            return;
        }
        c.lastActivity = Clock::now();
        if (c.lingering) {
            continue; // the session is over: discard
        }
        if (!c.framer.append(std::string_view(readBuffer.data(), result.bytes))) {
            return; // overflowed: dispatch() answers once earlier lines are done
        }
        if (result.bytes < readBuffer.size()) {
            return;
        }
    }
}

void TcpServer::Impl::queueOutput(Connection& c, std::string_view bytes)
{
    if (c.failed || bytes.empty()) {
        return;
    }
    if (c.outputOffset > 0 && c.outputOffset * 2 >= c.output.size()) {
        c.output.erase(0, c.outputOffset);
        c.outputOffset = 0;
    }
    c.output.append(bytes);
    flush(c); // most responses go out at once, without waiting for poll
}

void TcpServer::Impl::flush(Connection& c)
{
    while (c.unsent() > 0) {
        const IoResult result = c.socket.send(c.output.data() + c.outputOffset, c.unsent());
        if (result.status == IoStatus::Ok) {
            c.outputOffset += result.bytes;
            c.lastActivity = Clock::now(); // a client that reads is not idle
        } else if (result.status == IoStatus::WouldBlock) {
            return;
        } else {
            c.failed = true;
            return;
        }
    }
    c.output.clear();
    c.outputOffset = 0;
}

void TcpServer::Impl::dispatch(Connection& c)
{
    if (c.inFlight || c.closing || c.lingering || c.failed || c.unsent() >= kOutputHighWater) {
        return;
    }
    while (c.pending.size() < kMaxLinesPerTask) {
        std::optional<std::string> line = c.framer.nextLine();
        if (!line) {
            break;
        }
        c.pending.push_back(std::move(*line));
    }
    if (c.pending.empty()) {
        if (c.framer.overflowed()) {
            // Every line before the oversized one has been answered.
            queueOutput(c, encodeResponse(ResponseStatus::Error,
                                          "Request line too long (limit " + std::to_string(config.maxLineBytes) +
                                              " bytes); closing the connection"));
            c.closing = true;
        }
        return;
    }
    // Only this thread submits, so a queue that has room now still has room
    // when submit() runs: it never blocks the I/O thread. When it is full the
    // lines stay pending and are retried shortly (backpressure, no drops).
    if (pool->queuedTasks() >= pool->queueCapacity()) {
        return;
    }
    std::vector<std::string> batch = std::move(c.pending);
    c.pending.clear();
    (void)pool->submit([this, id = c.id, lines = std::move(batch)]() mutable { runBatch(id, std::move(lines)); });
    c.inFlight = true;
}

void TcpServer::Impl::runBatch(std::uint64_t connectionId, std::vector<std::string> lines) noexcept
{
    Completion done;
    done.connectionId = connectionId;
    try {
        for (const std::string& line : lines) {
            Response response;
            try {
                response = handler(line);
            } catch (const std::exception& error) {
                response = {ResponseStatus::Error, std::string("Internal error: ") + error.what()};
            } catch (...) {
                response = {ResponseStatus::Error, "Internal error"};
            }
            done.bytes += encodeResponse(response.status, response.payload);
            ++done.commands;
            if (response.status == ResponseStatus::Bye) {
                done.closeAfter = true; // later lines of this batch are not run
                break;
            }
        }
    } catch (...) {
        done.closeAfter = true; // e.g. out of memory: end this session
    }
    try {
        const std::lock_guard lock(completionMutex);
        completions.push_back(std::move(done));
    } catch (...) {
        // Cannot report back; the connection's task never completes, and
        // its client is disconnected when the server stops.
    }
    wake();
}

void TcpServer::Impl::takeCompletions()
{
    std::vector<Completion> done;
    {
        const std::lock_guard lock(completionMutex);
        done.swap(completions);
    }
    const auto now = Clock::now();
    for (Completion& completion : done) {
        commands += completion.commands;
        const auto it = connections.find(completion.connectionId);
        if (it == connections.end()) {
            continue; // the connection failed meanwhile
        }
        Connection& c = *it->second;
        c.inFlight = false;
        c.lastActivity = now;
        queueOutput(c, completion.bytes);
        if (completion.closeAfter) {
            c.closing = true;
            c.pending.clear();
        }
    }
}

void TcpServer::Impl::closeGracefully(Connection& c)
{
    // FIN after the last response; keep reading (and discarding) for a while
    // so that unread input does not make the OS reset the connection before
    // the client has read that response.
    c.socket.shutdownSend();
    c.lingering = true;
    c.lingerDeadline = Clock::now() + kLingerTime;
}

// Whether the idle timeout can end c now: the server is not working for it
// (no command running, no requests waiting for a worker) and it is either
// quiet or stuck because its client does not read.
bool TcpServer::Impl::idleTimerApplies(const Connection& c) const
{
    if (config.idleTimeout.count() <= 0 || c.failed || c.lingering || c.inFlight) {
        return false;
    }
    return c.closing || c.unsent() > 0 || (c.pending.empty() && !c.framer.hasCompleteLine());
}

void TcpServer::Impl::checkTimers(Connection& c, Clock::time_point now)
{
    if (c.failed || c.lingering) {
        return;
    }
    if (c.closing && !c.inFlight && c.unsent() == 0) {
        closeGracefully(c);
        return;
    }
    if (!idleTimerApplies(c) || now - c.lastActivity < config.idleTimeout) {
        return;
    }
    if (c.closing) {
        // Its last response has not been read for a whole timeout: drop it,
        // so a client that never reads cannot hold its slot forever.
        c.failed = true;
        return;
    }
    c.pending.clear();
    queueOutput(c, encodeResponse(ResponseStatus::Bye, "Idle timeout; closing the connection"));
    c.closing = true;
    c.lastActivity = now; // one more timeout for the client to read the BYE
}

void TcpServer::Impl::shutdownConnections() noexcept
{
    try {
        listener.close(); // no new connections
        // Finish every task already on a worker; their responses arrive as
        // completions.
        if (pool) {
            pool->shutdown();
        }
        takeCompletions();
        for (auto& [id, connection] : connections) {
            Connection& c = *connection;
            c.pending.clear();
            if (!c.failed && !c.closing && !c.lingering) {
                queueOutput(c, encodeResponse(ResponseStatus::Bye, "Server shutting down"));
            }
        }
        // Best effort: give clients a moment to receive what is queued.
        const auto deadline = Clock::now() + kShutdownFlushTime;
        for (;;) {
            std::vector<PollEntry> entries;
            std::vector<Connection*> waiting;
            for (auto& [id, connection] : connections) {
                if (!connection->failed && connection->unsent() > 0) {
                    PollEntry entry{connection->socket.native()};
                    entry.wantWrite = true;
                    entries.push_back(entry);
                    waiting.push_back(connection.get());
                }
            }
            if (entries.empty() || Clock::now() >= deadline) {
                break;
            }
            pollSockets(entries, 10);
            for (std::size_t i = 0; i < entries.size(); ++i) {
                // Writable first: Windows reports a client's half-close
                // (FIN) as a hang-up, yet it can still receive.
                if (entries[i].writable) {
                    flush(*waiting[i]);
                } else if (entries[i].hangup) {
                    waiting[i]->failed = true;
                }
            }
        }
        for (auto& [id, connection] : connections) {
            connection->socket.shutdownSend();
        }
    } catch (...) {
        // Shutting down regardless.
    }
    connections.clear();
    wakeReader.close();
    listener.close();
}

// --- Public interface ----------------------------------------------------------

TcpServer::TcpServer(LineHandler handler, TcpServerConfig config)
{
    if (std::string error = validate(config); !error.empty()) {
        throw std::invalid_argument(error);
    }
    impl_ = std::make_unique<Impl>(std::move(handler), std::move(config));
}

TcpServer::~TcpServer()
{
    stop();
}

std::uint16_t TcpServer::start()
{
    return impl_->start();
}

void TcpServer::stop()
{
    impl_->stop();
}

bool TcpServer::running() const
{
    return impl_->isRunning.load();
}

std::uint16_t TcpServer::port() const
{
    return impl_->boundPort.load();
}

const TcpServerConfig& TcpServer::config() const
{
    return impl_->config;
}

std::size_t TcpServer::workerCount() const
{
    const std::lock_guard lock(impl_->lifecycleMutex);
    return impl_->pool ? impl_->pool->workerCount() : 0;
}

std::size_t TcpServer::activeConnections() const
{
    return impl_->limiter.active();
}

std::uint64_t TcpServer::acceptedConnections() const
{
    return impl_->accepted.load();
}

std::uint64_t TcpServer::rejectedConnections() const
{
    return impl_->rejected.load();
}

std::uint64_t TcpServer::commandsProcessed() const
{
    return impl_->commands.load();
}

} // namespace miniredis::net
