#include "net/TcpServer.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <exception>
#include <iostream>
#include <iterator>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "concurrency/ThreadPool.hpp"
#include "metrics/Metrics.hpp"
#include "log/Logger.hpp"
#include "net/ConnectionLimiter.hpp"
#include "net/Socket.hpp"
#include "security/Security.hpp"
#include "server/MiniRedisService.hpp"

namespace miniredis::net {

namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr std::size_t kReadChunk = 64 * 1024;
// Reads per connection per poll round, so one busy client cannot starve the
// others.
constexpr int kMaxReadsPerRound = 4;
// Requests handed to a worker in one task (pipelined requests).
constexpr std::size_t kMaxRequestsPerTask = 64;
// A connection whose unsent responses exceed this is neither read from nor
// given new work until the client reads: memory per client stays bounded.
constexpr std::size_t kOutputHighWater = 1024 * 1024;
// Received bytes kept beyond one maximal request before reading pauses.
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
               std::unique_ptr<RequestDecoder> requestDecoder)
        : id(connectionId), socket(std::move(s)), slot(std::move(connectionSlot)),
          decoder(std::move(requestDecoder)), lastActivity(Clock::now())
    {
    }

    [[nodiscard]] std::size_t unsent() const noexcept { return output.size() - outputOffset; }

    std::uint64_t id;
    Socket socket;
    // Shared with the worker running this connection's batch (at most one).
    std::shared_ptr<ConnectionContext> context = std::make_shared<ConnectionContext>();
    // Frees the connection's place when destroyed. Empty for a refused
    // connection that only waits for its "server busy" error to be read.
    std::optional<ConnectionLimiter::Slot> slot;
    std::unique_ptr<RequestDecoder> decoder;
    std::vector<Request> pending;     // requests taken from the decoder, not yet run
    std::string output;               // encoded responses not yet sent
    std::size_t outputOffset = 0;
    Clock::time_point lastActivity; // last byte received or sent, or batch finished
    bool inFlight = false;   // a batch of this connection's requests is on a worker
    bool closing = false;    // send what is queued, then close
    bool lingering = false;  // FIN sent; draining input until the peer closes
    bool peerClosed = false; // the client sent FIN (no more requests)
    bool hungUp = false;     // poll reported a hang-up: do not poll it again
    bool failed = false;     // connection error: drop immediately
    Clock::time_point lingerDeadline;
};

} // namespace

// --- Service adapter -----------------------------------------------------------

namespace {

thread_local ConnectionContext* t_connection = nullptr;

// Sets currentConnection() for the duration of a batch.
class ConnectionScope {
public:
    explicit ConnectionScope(ConnectionContext* context) noexcept { t_connection = context; }
    ~ConnectionScope() { t_connection = nullptr; }
    ConnectionScope(const ConnectionScope&) = delete;
    ConnectionScope& operator=(const ConnectionScope&) = delete;
};

// The login state of the current connection (created on first use).
miniredis::security::ClientSession& clientSession(ConnectionContext& context)
{
    if (auto* session = std::any_cast<miniredis::security::ClientSession>(&context.state)) {
        return *session;
    }
    context.state = miniredis::security::ClientSession{};
    return *std::any_cast<miniredis::security::ClientSession>(&context.state);
}

// Splits on exactly the characters the parser treats as whitespace
// (std::isspace: space, \t, \n, \v, \f, \r), so the access check sees the
// same command name the parser will run.
std::vector<std::string> splitWords(const std::string& line)
{
    const auto space = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
    std::vector<std::string> words;
    std::size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && space(line[i])) {
            ++i;
        }
        const std::size_t start = i;
        while (i < line.size() && !space(line[i])) {
            ++i;
        }
        if (i > start) {
            words.push_back(line.substr(start, i - start));
        }
    }
    return words;
}

} // namespace

ConnectionContext* currentConnection() noexcept
{
    return t_connection;
}

std::optional<miniredis::processor::Reply> guardCurrentConnection(miniredis::security::Security* security,
                                                                  const std::vector<std::string>& arguments)
{
    ConnectionContext* context = currentConnection();
    if (context == nullptr) {
        // Not inside a TcpServer (tests calling a handler directly): a
        // connection of its own for every call.
        miniredis::security::ClientSession session;
        return miniredis::security::guardRequest(security, session, arguments, "");
    }
    return miniredis::security::guardRequest(security, clientSession(*context), arguments, context->peer);
}

// True for a line a web browser would send: an HTTP request line ("POST /
// HTTP/1.1") or a Host header. A page in a browser can make the browser
// send an HTTP request to this port; its body could hold commands. Like
// Redis, the server closes such a connection at its first line, before any
// later line runs.
bool looksLikeHttp(const std::string& line)
{
    const auto startsWithNoCase = [&line](std::string_view prefix) {
        if (line.size() < prefix.size()) {
            return false;
        }
        for (std::size_t i = 0; i < prefix.size(); ++i) {
            if (std::tolower(static_cast<unsigned char>(line[i])) != prefix[i]) {
                return false;
            }
        }
        return true;
    };
    if (startsWithNoCase("host:")) {
        return true;
    }
    for (const std::string_view method : {"get ", "post ", "put ", "head ", "delete ", "options ", "patch ",
                                          "connect ", "trace "}) {
        if (startsWithNoCase(method)) {
            return line.find(" HTTP/") != std::string::npos;
        }
    }
    return false;
}

LineHandler serviceLineHandler(miniredis::server::MiniRedisService& service, miniredis::security::Security* security)
{
    return [&service, security](const std::string& line) -> Response {
        if (looksLikeHttp(line)) {
            miniredis::log::warning("tcp/line", "Closing a connection that sent an HTTP request to the line protocol "
                                           "(possible cross-protocol request from a web page)");
            return {ResponseStatus::Bye, "This port speaks the MiniRedis line protocol, not HTTP; closing"};
        }
        if (auto guarded = guardCurrentConnection(security, splitWords(line))) {
            if (guarded->type == miniredis::processor::Reply::Type::Error) {
                return {ResponseStatus::Error, std::move(guarded->text)};
            }
            return {ResponseStatus::Ok, miniredis::processor::renderReply(std::move(*guarded))};
        }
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

// The line protocol's adapter from a LineHandler to a RequestHandler.
RequestHandler lineRequestHandler(LineHandler handler)
{
    if (!handler) {
        throw std::invalid_argument("the TCP server needs a line handler");
    }
    return [handler = std::move(handler)](Request& request) -> EncodedReply {
        const Response response = handler(request.front());
        return {encodeResponse(response.status, response.payload), response.status == ResponseStatus::Bye};
    };
}

class TcpServer::Impl {
public:
    Impl(std::shared_ptr<const WireProtocol> wireProtocol, RequestHandler requestHandler, TcpServerConfig serverConfig)
        : protocol(std::move(wireProtocol)), handler(std::move(requestHandler)), config(std::move(serverConfig)),
          limiter(config.maxConnections), readBuffer(kReadChunk)
    {
        if (!protocol) {
            throw std::invalid_argument("the TCP server needs a wire protocol");
        }
        if (!handler) {
            throw std::invalid_argument("the TCP server needs a request handler");
        }
    }

    std::uint16_t start();
    void stop();
    void wake() noexcept;

    // Declaration order matters for destruction: the network session must
    // outlive every socket, the limiter every connection's slot.
    NetworkSession network;
    std::shared_ptr<const WireProtocol> protocol;
    RequestHandler handler;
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
    std::atomic<std::uint64_t> bytesIn{0};  // written by the I/O thread only
    std::atomic<std::uint64_t> bytesOut{0};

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
    void runBatch(std::uint64_t connectionId, const std::shared_ptr<ConnectionContext>& context,
                  std::vector<Request> requests) noexcept;
    void drainWake() noexcept;
    void shutdownConnections() noexcept;

    std::unordered_map<std::uint64_t, std::unique_ptr<Connection>> connections;
    std::uint64_t nextConnectionId = 1;

    // Log component ("tcp/line", "tcp/resp") and throttles, so a flood of
    // refused clients or failing accepts produces one record per 10 s, not
    // one per event. Used by the I/O thread only.
    std::string component;
    struct Throttle {
        Clock::time_point next{};
        std::uint64_t suppressed = 0;
        // True if a record may be written now; counts the suppressed ones.
        bool allow(Clock::time_point now)
        {
            if (now < next) {
                ++suppressed;
                return false;
            }
            next = now + std::chrono::seconds(10);
            return true;
        }
        std::string suffix()
        {
            std::string text = suppressed == 0 ? "" : " (" + std::to_string(suppressed) + " more since the last report)";
            suppressed = 0;
            return text;
        }
    };
    Throttle rejectThrottle;
    Throttle acceptThrottle;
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
    component = "tcp/" + std::string(protocol->name());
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
    log::info(component, "Stopping: " + std::to_string(limiter.active()) + " connections open");
    wake();
    if (ioThread.joinable()) {
        ioThread.join();
    }
    isRunning = false;
    log::info(component, "Stopped after " + std::to_string(accepted.load()) + " connections and " +
                             std::to_string(commands.load()) + " commands");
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
        log::error(component, std::string("I/O loop stopped: ") + error.what());
    } catch (...) {
        log::error(component, "I/O loop stopped by an unknown error");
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
    // Input waits while decoded requests pile up; but with none complete
    // and none pending, reading goes on, or a partial request whose own
    // bookkeeping exceeds the bound (many tiny arguments) could never
    // finish. A partial request is bounded by the request size limit.
    const bool nothingToRun = c.pending.empty() && !c.decoder->hasCompleteRequest();
    return !c.closing && c.unsent() < kOutputHighWater &&
           (nothingToRun || c.decoder->bufferedBytes() < protocol->maxRequestBytes() + kInputSlack);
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
    // incomplete last request is discarded.
    return c.peerClosed && !c.closing && c.pending.empty() && !c.decoder->hasCompleteRequest() &&
           !c.decoder->failed();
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
                const Clock::time_point now = Clock::now();
                acceptPausedUntil = now + kAcceptBackoff;
                if (acceptThrottle.allow(now)) {
                    log::warning(component, "accept() failed (out of descriptors?); pausing accepts for 100 ms" +
                                                acceptThrottle.suffix());
                }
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
        std::string peer = socket->peerAddress();
        auto connection =
            std::make_unique<Connection>(id, std::move(*socket), std::move(*slot), protocol->makeDecoder());
        connection->context->id = id;
        connection->context->peer = std::move(peer);
        connections.emplace(id, std::move(connection));
        ++accepted;
    }
}

void TcpServer::Impl::rejectConnection(Socket socket)
{
    ++rejected;
    if (rejectThrottle.allow(Clock::now())) {
        log::warning(component, "Connection limit reached (" + std::to_string(config.maxConnections) +
                                    " connections); refusing clients" + rejectThrottle.suffix());
    }
    try {
        socket.setNonBlocking(true);
    } catch (const NetworkError&) {
        return;
    }
    const std::string frame = protocol->encodeError(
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
    auto connection = std::make_unique<Connection>(id, std::move(socket), std::nullopt, protocol->makeDecoder());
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
        bytesIn.fetch_add(result.bytes, std::memory_order_relaxed);
        if (c.lingering) {
            continue; // the session is over: discard
        }
        if (!c.decoder->append(std::string_view(readBuffer.data(), result.bytes))) {
            return; // invalid stream: dispatch() answers once earlier requests are done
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
            bytesOut.fetch_add(result.bytes, std::memory_order_relaxed);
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
    while (c.pending.size() < kMaxRequestsPerTask) {
        std::optional<Request> request = c.decoder->next();
        if (!request) {
            break;
        }
        c.pending.push_back(std::move(*request));
    }
    if (c.pending.empty()) {
        if (c.decoder->failed()) {
            // Every request before the invalid one has been answered.
            log::debug(component, "Connection " + std::to_string(c.id) + ": " + c.decoder->failureMessage());
            queueOutput(c, protocol->encodeError(c.decoder->failureMessage()));
            c.closing = true;
        }
        return;
    }
    // Only this thread submits, so a queue that has room now still has room
    // when submit() runs: it never blocks the I/O thread. When it is full the
    // requests stay pending and are retried shortly (backpressure, no drops).
    if (pool->queuedTasks() >= pool->queueCapacity()) {
        return;
    }
    std::vector<Request> batch = std::move(c.pending);
    c.pending.clear();
    (void)pool->submit(
        [this, id = c.id, context = c.context, requests = std::move(batch)]() mutable {
            runBatch(id, context, std::move(requests));
        });
    c.inFlight = true;
}

void TcpServer::Impl::runBatch(std::uint64_t connectionId, const std::shared_ptr<ConnectionContext>& context,
                               std::vector<Request> requests) noexcept
{
    const ConnectionScope scope(context.get());
    Completion done;
    done.connectionId = connectionId;
    try {
        for (Request& request : requests) {
            EncodedReply reply;
            try {
                reply = handler(request);
            } catch (const std::exception& error) {
                log::error(component, std::string("Command handler failed: ") + error.what());
                reply = {protocol->encodeError(std::string("Internal error: ") + error.what()), false};
            } catch (...) {
                log::error(component, "Command handler failed: unknown exception");
                reply = {protocol->encodeError("Internal error"), false};
            }
            if (reply.bytes.size() > config.maxResponseBytes) {
                reply.bytes = protocol->encodeError("Response too large (" + std::to_string(reply.bytes.size()) +
                                                    " bytes; limit " + std::to_string(config.maxResponseBytes) +
                                                    " bytes)");
            }
            done.bytes += reply.bytes;
            ++done.commands;
            if (reply.closeSession) {
                done.closeAfter = true; // later requests of this batch are not run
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
    return c.closing || c.unsent() > 0 || (c.pending.empty() && !c.decoder->hasCompleteRequest());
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
    log::debug(component, "Connection " + std::to_string(c.id) + ": idle timeout");
    queueOutput(c, protocol->encodeClosing("Idle timeout; closing the connection"));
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
                queueOutput(c, protocol->encodeClosing("Server shutting down"));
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
    auto protocol = makeLineProtocol(config.maxLineBytes);
    impl_ = std::make_unique<Impl>(std::move(protocol), lineRequestHandler(std::move(handler)), std::move(config));
}

TcpServer::TcpServer(std::shared_ptr<const WireProtocol> protocol, RequestHandler handler, TcpServerConfig config)
{
    if (std::string error = validate(config); !error.empty()) {
        throw std::invalid_argument(error);
    }
    impl_ = std::make_unique<Impl>(std::move(protocol), std::move(handler), std::move(config));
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

std::string_view TcpServer::protocolName() const
{
    return impl_->protocol->name();
}

std::size_t TcpServer::queuedBatches() const
{
    const std::lock_guard lock(impl_->lifecycleMutex);
    return impl_->pool ? impl_->pool->queuedTasks() : 0;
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

std::uint64_t TcpServer::bytesReceived() const
{
    return impl_->bytesIn.load(std::memory_order_relaxed);
}

std::uint64_t TcpServer::bytesSent() const
{
    return impl_->bytesOut.load(std::memory_order_relaxed);
}

std::vector<miniredis::metrics::Registration> registerServerMetrics(miniredis::metrics::MetricsRegistry& registry,
                                                                    const TcpServer& server, const std::string& name)
{
    using miniredis::metrics::Type;
    const miniredis::metrics::Labels labels{{"server", name}};
    std::vector<miniredis::metrics::Registration> out;
    const auto add = [&](Type type, const char* metric, const char* help, std::function<double()> read) {
        out.push_back(registry.function(type, metric, help, labels, std::move(read)));
    };
    const TcpServer* s = &server;
    add(Type::Gauge, "miniredis_connections_open", "Client connections open", [s] {
        return double(s->activeConnections());
    });
    add(Type::Counter, "miniredis_connections_accepted_total", "Client connections accepted",
        [s] { return double(s->acceptedConnections()); });
    add(Type::Counter, "miniredis_connections_rejected_total", "Client connections refused at the connection limit",
        [s] { return double(s->rejectedConnections()); });
    add(Type::Counter, "miniredis_server_commands_total", "Requests answered by the server",
        [s] { return double(s->commandsProcessed()); });
    add(Type::Counter, "miniredis_network_received_bytes_total", "Bytes read from client sockets",
        [s] { return double(s->bytesReceived()); });
    add(Type::Counter, "miniredis_network_sent_bytes_total", "Bytes written to client sockets",
        [s] { return double(s->bytesSent()); });
    add(Type::Gauge, "miniredis_thread_pool_workers", "Worker threads of the server's thread pool",
        [s] { return double(s->workerCount()); });
    add(Type::Gauge, "miniredis_thread_pool_queued_tasks", "Batches waiting for a worker",
        [s] { return double(s->queuedBatches()); });
    return out;
}

miniredis::server::HealthMonitor::Probe tcpServerProbe(const TcpServer& server, std::string name)
{
    using miniredis::server::ComponentHealth;
    using miniredis::server::HealthState;
    return [&server, name = std::move(name)] {
        if (!server.running()) {
            return ComponentHealth{name, HealthState::Down, "not running"};
        }
        const TcpServerConfig& config = server.config();
        const std::size_t connections = server.activeConnections();
        const std::size_t queued = server.queuedBatches();
        std::string detail = "port " + std::to_string(server.port()) + "; " + std::to_string(connections) + "/" +
                             std::to_string(config.maxConnections) + " connections; " + std::to_string(queued) + "/" +
                             std::to_string(config.taskQueueCapacity) + " queued batches; " +
                             std::to_string(server.workerCount()) + " workers";
        const bool busy = connections * 10 >= config.maxConnections * 9 || queued * 10 >= config.taskQueueCapacity * 9;
        return ComponentHealth{name, busy ? HealthState::Degraded : HealthState::Ok, std::move(detail)};
    };
}

} // namespace miniredis::net
