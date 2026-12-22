#include "client/Client.hpp"

#include <algorithm>
#include <climits>
#include <string_view>

namespace miniredis::client {

namespace {

using Clock = std::chrono::steady_clock;
using miniredis::net::IoStatus;
using miniredis::net::PollEntry;

constexpr std::size_t kReadChunk = 64 * 1024;

std::string withoutErrorCode(const std::string& text)
{
    if (text.rfind("ERR ", 0) == 0) {
        return text.substr(4);
    }
    return text;
}

std::string describeUnexpected(const Reply& reply)
{
    switch (reply.type) {
    case Reply::Type::SimpleString:
        return "simple string '" + reply.text + "'";
    case Reply::Type::Error:
        return "error '" + reply.text + "'";
    case Reply::Type::Integer:
        return "integer " + std::to_string(reply.integer);
    case Reply::Type::BulkString:
        return "bulk string";
    case Reply::Type::Null:
        return "null";
    case Reply::Type::Array:
        return "array";
    }
    return "reply";
}

} // namespace

Client::Client(ClientOptions options) : options_(options), decoder_(options.replyLimits) {}

Client::Client(std::string host, std::uint16_t port, ClientOptions options) : Client(options)
{
    connect(std::move(host), port);
}

Client::~Client()
{
    disconnect();
}

Client::Client(Client&& other) noexcept
    : options_(other.options_), host_(std::move(other.host_)), port_(other.port_),
      everConnected_(other.everConnected_), socket_(std::move(other.socket_)), decoder_(std::move(other.decoder_))
{
    other.decoder_ = miniredis::net::RespReplyDecoder(other.options_.replyLimits);
}

Client& Client::operator=(Client&& other) noexcept
{
    if (this != &other) {
        disconnect();
        options_ = other.options_;
        host_ = std::move(other.host_);
        port_ = other.port_;
        everConnected_ = other.everConnected_;
        socket_ = std::move(other.socket_);
        decoder_ = std::move(other.decoder_);
        other.decoder_ = miniredis::net::RespReplyDecoder(other.options_.replyLimits);
    }
    return *this;
}

void Client::connect(std::string host, std::uint16_t port)
{
    disconnect();
    host_ = std::move(host);
    port_ = port;
    everConnected_ = true;
    try {
        socket_ = miniredis::net::Socket::connectTo(host_, port_, options_.connectTimeout);
        socket_.setNoDelay(true);
    } catch (const miniredis::net::NetworkTimeout& error) {
        socket_.close();
        throw TimeoutError(error.what());
    } catch (const miniredis::net::NetworkError& error) {
        socket_.close();
        throw ConnectionError(error.what());
    }
}

void Client::disconnect() noexcept
{
    socket_.close();
    decoder_ = miniredis::net::RespReplyDecoder(options_.replyLimits);
}

void Client::failConnection(const std::string& message, bool timeout)
{
    disconnect();
    if (timeout) {
        throw TimeoutError(message);
    }
    throw ConnectionError(message);
}

void Client::ensureConnected()
{
    if (socket_.valid()) {
        return;
    }
    if (options_.reconnect && everConnected_) {
        connect(host_, port_); // nothing is in flight: safe for any command
        return;
    }
    throw ConnectionError("not connected");
}

std::vector<Reply> Client::roundTrip(const std::string& requests, std::size_t count)
{
    ensureConnected();
    const auto deadline = Clock::now() + options_.operationTimeout;
    std::vector<Reply> replies;
    replies.reserve(count);
    std::size_t sent = 0;
    std::string buffer(kReadChunk, '\0');

    while (replies.size() < count) {
        // Send and receive together: a long pipeline must not fill both
        // directions' buffers while the client only writes.
        std::vector<PollEntry> entries{PollEntry{socket_.native()}};
        entries[0].wantRead = true;
        entries[0].wantWrite = sent < requests.size();
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
        if (left.count() <= 0) {
            failConnection("timed out after " + std::to_string(options_.operationTimeout.count()) +
                               " ms waiting for the server",
                           true);
        }
        int ready = 0;
        try {
            ready = miniredis::net::pollSockets(
                entries, static_cast<int>(std::min<std::chrono::milliseconds::rep>(left.count(), INT_MAX)));
        } catch (const miniredis::net::NetworkError& error) {
            failConnection(error.what());
        }
        if (ready == 0) {
            continue; // the deadline check above ends the wait
        }
        if (entries[0].writable && sent < requests.size()) {
            const auto result = socket_.send(requests.data() + sent, requests.size() - sent);
            if (result.status == IoStatus::Ok) {
                sent += result.bytes;
            } else if (result.status != IoStatus::WouldBlock) {
                failConnection("connection lost while sending to the server");
            }
        }
        if (entries[0].readable || entries[0].hangup) {
            const auto result = socket_.receive(buffer.data(), buffer.size());
            if (result.status == IoStatus::Ok) {
                try {
                    decoder_.append(std::string_view(buffer.data(), result.bytes));
                    while (auto reply = decoder_.next()) {
                        replies.push_back(std::move(*reply));
                    }
                } catch (const miniredis::net::ProtocolError& error) {
                    failConnection(std::string("invalid reply from the server: ") + error.what());
                }
            } else if (result.status == IoStatus::Closed) {
                failConnection("the server closed the connection");
            } else if (result.status == IoStatus::Error) {
                failConnection("connection lost: " + miniredis::net::lastSocketError());
            }
        }
    }
    if (replies.size() > count) {
        failConnection("the server sent more replies than requests");
    }
    return replies;
}

Reply Client::execute(const std::vector<std::string>& command)
{
    if (command.empty()) {
        throw std::invalid_argument("a command needs at least a name");
    }
    return std::move(roundTrip(miniredis::net::encodeRespCommand(command), 1).front());
}

std::vector<Reply> Client::executeBatch(const std::vector<std::vector<std::string>>& commands)
{
    if (commands.empty()) {
        return {};
    }
    std::string requests;
    for (const auto& command : commands) {
        if (command.empty()) {
            throw std::invalid_argument("a command needs at least a name");
        }
        miniredis::net::appendRespCommand(requests, command);
    }
    return roundTrip(requests, commands.size());
}

Reply Client::checked(Reply reply)
{
    if (reply.type == Reply::Type::Error) {
        throw CommandError(withoutErrorCode(reply.text));
    }
    return reply;
}

namespace {

std::int64_t asInteger(const Reply& reply)
{
    if (reply.type != Reply::Type::Integer) {
        throw ClientError("expected an integer reply, got " + describeUnexpected(reply));
    }
    return reply.integer;
}

void expectSimple(const Reply& reply, std::string_view text)
{
    if (reply.type != Reply::Type::SimpleString || reply.text != text) {
        throw ClientError("expected +" + std::string(text) + ", got " + describeUnexpected(reply));
    }
}

std::optional<std::string> asOptionalString(Reply reply)
{
    if (reply.type == Reply::Type::Null) {
        return std::nullopt;
    }
    if (reply.type != Reply::Type::BulkString) {
        throw ClientError("expected a bulk string or null, got " + describeUnexpected(reply));
    }
    return std::move(reply.text);
}

} // namespace

void Client::ping()
{
    expectSimple(checked(execute({"PING"})), "PONG");
}

void Client::set(const std::string& key, const std::string& value)
{
    expectSimple(checked(execute({"SET", key, value})), "OK");
}

void Client::set(const std::string& key, const std::string& value, std::chrono::seconds ttl)
{
    expectSimple(checked(execute({"SET", key, value, "EX", std::to_string(ttl.count())})), "OK");
}

std::optional<std::string> Client::get(const std::string& key)
{
    return asOptionalString(checked(execute({"GET", key})));
}

bool Client::deleteKey(const std::string& key)
{
    return asInteger(checked(execute({"DELETE", key}))) == 1;
}

bool Client::exists(const std::string& key)
{
    return asInteger(checked(execute({"EXISTS", key}))) == 1;
}

std::int64_t Client::increment(const std::string& key)
{
    return asInteger(checked(execute({"INCR", key})));
}

std::int64_t Client::decrement(const std::string& key)
{
    return asInteger(checked(execute({"DECR", key})));
}

std::vector<std::optional<std::string>> Client::getMany(const std::vector<std::string>& keys)
{
    std::vector<std::string> command{"MGET"};
    command.insert(command.end(), keys.begin(), keys.end());
    Reply reply = checked(execute(command));
    if (reply.type != Reply::Type::Array) {
        throw ClientError("expected an array reply, got " + describeUnexpected(reply));
    }
    std::vector<std::optional<std::string>> values;
    values.reserve(reply.elements.size());
    for (Reply& element : reply.elements) {
        values.push_back(asOptionalString(std::move(element)));
    }
    return values;
}

void Client::setMany(const std::vector<std::pair<std::string, std::string>>& pairs)
{
    std::vector<std::string> command{"MSET"};
    for (const auto& [key, value] : pairs) {
        command.push_back(key);
        command.push_back(value);
    }
    expectSimple(checked(execute(command)), "OK");
}

bool Client::expire(const std::string& key, std::chrono::seconds ttl)
{
    return asInteger(checked(execute({"EXPIRE", key, std::to_string(ttl.count())}))) == 1;
}

std::int64_t Client::ttl(const std::string& key)
{
    return asInteger(checked(execute({"TTL", key})));
}

bool Client::persist(const std::string& key)
{
    return asInteger(checked(execute({"PERSIST", key}))) == 1;
}

std::int64_t Client::size()
{
    return asInteger(checked(execute({"DBSIZE"})));
}

void Client::flush()
{
    expectSimple(checked(execute({"FLUSHDB"})), "OK");
}

std::string Client::info()
{
    Reply reply = checked(execute({"INFO"}));
    if (reply.type != Reply::Type::BulkString) {
        throw ClientError("expected a bulk string reply, got " + describeUnexpected(reply));
    }
    return std::move(reply.text);
}

void Client::quit()
{
    const Reply reply = execute({"QUIT"});
    disconnect();
    expectSimple(checked(reply), "OK");
}

} // namespace miniredis::client
