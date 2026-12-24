#include "net/RespProtocol.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <string>
#include <system_error>
#include <utility>

namespace miniredis::net {

namespace {

using miniredis::processor::Reply;

// Longest simple-string or error line a client accepts.
constexpr std::size_t kMaxReplyLineBytes = 64 * 1024;
// Consumed bytes are erased from the front of a buffer once they are at
// least this many and at least half of it (amortised O(1) per byte).
constexpr std::size_t kCompactThreshold = 64 * 1024;

// A strict decimal integer: optional '-', then digits, nothing else.
std::optional<std::int64_t> parseInteger(std::string_view text)
{
    if (text.empty() || text.front() == '+') {
        return std::nullopt;
    }
    std::int64_t value = 0;
    const char* end = text.data() + text.size();
    const auto [ptr, error] = std::from_chars(text.data(), end, value);
    if (error != std::errc{} || ptr != end) {
        return std::nullopt;
    }
    return value;
}

// A byte as it appears in an error message: 'x' or \xHH.
std::string describeByte(char c)
{
    const auto byte = static_cast<unsigned char>(c);
    if (byte >= 0x21 && byte < 0x7f) {
        return std::string("'") + c + "'";
    }
    static constexpr char kHex[] = "0123456789abcdef";
    return std::string("\\x") + kHex[byte >> 4] + kHex[byte & 0x0f];
}

void appendLine(std::string& out, char type, std::string_view text)
{
    out += type;
    // RESP simple strings and errors end at the first CR or LF.
    for (const char c : text) {
        out += (c == '\r' || c == '\n') ? ' ' : c;
    }
    out += "\r\n";
}

void appendBulk(std::string& out, std::string_view bytes)
{
    out += '$';
    out += std::to_string(bytes.size());
    out += "\r\n";
    out.append(bytes);
    out += "\r\n";
}

void compactBuffer(std::string& buffer, std::size_t& pos)
{
    if (pos == buffer.size()) {
        buffer.clear();
        pos = 0;
    } else if (pos >= kCompactThreshold && pos * 2 >= buffer.size()) {
        buffer.erase(0, pos);
        pos = 0;
    }
}

} // namespace

// --- Encoding ------------------------------------------------------------------

bool hasErrorCode(std::string_view message) noexcept
{
    static constexpr std::string_view kCodes[] = {"NOAUTH ",      "WRONGPASS ",  "NOPERM ",   "CROSSSLOT ",
                                                  "TRYAGAIN ",    "CLUSTERDOWN ", "READONLY ", "NOREPLICAS ",
                                                  "STALEMAP ",    "REPLICALAG ",  "MOVED "};
    for (const std::string_view code : kCodes) {
        if (message.substr(0, code.size()) == code) {
            return true;
        }
    }
    return false;
}

void appendRespReply(std::string& out, const Reply& reply)
{
    switch (reply.type) {
    case Reply::Type::SimpleString:
        appendLine(out, '+', reply.text);
        return;
    case Reply::Type::Error: {
        // MiniRedis errors are reported with the generic code ERR, except
        // the authentication and cluster errors, which carry their own
        // codes (Redis's, where Redis has one) so that clients can tell
        // them apart.
        const bool coded = hasErrorCode(reply.text);
        std::string text = coded ? std::string() : std::string("ERR ");
        text += reply.text;
        appendLine(out, '-', text);
        return;
    }
    case Reply::Type::Integer:
        out += ':';
        out += std::to_string(reply.integer);
        out += "\r\n";
        return;
    case Reply::Type::BulkString:
        appendBulk(out, reply.text);
        return;
    case Reply::Type::Null:
        out += "$-1\r\n";
        return;
    case Reply::Type::Array:
        out += '*';
        out += std::to_string(reply.elements.size());
        out += "\r\n";
        for (const Reply& element : reply.elements) {
            appendRespReply(out, element);
        }
        return;
    }
}

std::string encodeRespReply(const Reply& reply)
{
    std::string out;
    appendRespReply(out, reply);
    return out;
}

void appendRespCommand(std::string& out, const std::vector<std::string>& arguments)
{
    out += '*';
    out += std::to_string(arguments.size());
    out += "\r\n";
    for (const std::string& argument : arguments) {
        appendBulk(out, argument);
    }
}

std::string encodeRespCommand(const std::vector<std::string>& arguments)
{
    std::string out;
    appendRespCommand(out, arguments);
    return out;
}

// --- RespRequestDecoder --------------------------------------------------------

RespRequestDecoder::RespRequestDecoder(std::size_t maxRequestBytes, std::size_t maxArguments)
    : maxRequestBytes_(maxRequestBytes), maxArguments_(maxArguments)
{
}

bool RespRequestDecoder::append(std::string_view bytes)
{
    if (failed()) {
        return false;
    }
    buffer_.append(bytes);
    decode();
    compactBuffer(buffer_, pos_);
    return !failed();
}

std::optional<std::vector<std::string>> RespRequestDecoder::next()
{
    if (complete_.empty()) {
        return std::nullopt;
    }
    std::vector<std::string> request = std::move(complete_.front());
    complete_.pop_front();
    std::size_t cost = kRequestOverhead;
    for (const std::string& argument : request) {
        cost += argument.size() + kArgumentOverhead;
    }
    completeBytes_ -= std::min(completeBytes_, cost);
    return request;
}

bool RespRequestDecoder::hasPartialRequest() const noexcept
{
    return state_ != State::ArrayHeader || pos_ < buffer_.size();
}

std::size_t RespRequestDecoder::bufferedBytes() const noexcept
{
    // O(1): the TCP server asks on every pass of its I/O loop.
    return (buffer_.size() - pos_) + completeBytes_ + partialBytes_;
}

void RespRequestDecoder::fail(std::string reason)
{
    error_ = "Protocol error: " + std::move(reason);
    arguments_.clear();
    partialBytes_ = 0;
    buffer_.clear();
    pos_ = 0;
}

std::optional<std::string_view> RespRequestDecoder::headerLine()
{
    const std::string_view available(buffer_.data() + pos_, buffer_.size() - pos_);
    const std::size_t limit = std::min(available.size(), kMaxRespHeaderBytes + 2);
    const std::size_t lf = available.substr(0, limit).find('\n');
    if (lf == std::string_view::npos) {
        if (available.size() >= kMaxRespHeaderBytes + 2) {
            fail("header line longer than " + std::to_string(kMaxRespHeaderBytes) + " bytes");
        }
        return std::nullopt;
    }
    if (lf == 0 || available[lf - 1] != '\r') {
        fail("expected CRLF at the end of a header line");
        return std::nullopt;
    }
    requestBytes_ += lf + 1;
    if (requestBytes_ > maxRequestBytes_) {
        fail("request larger than " + std::to_string(maxRequestBytes_) + " bytes");
        return std::nullopt;
    }
    pos_ += lf + 1;
    return available.substr(0, lf - 1);
}

void RespRequestDecoder::finishRequest()
{
    completeBytes_ += partialBytes_ + kRequestOverhead;
    partialBytes_ = 0;
    complete_.push_back(std::move(arguments_));
    arguments_ = {};
    requestBytes_ = 0;
    state_ = State::ArrayHeader;
}

void RespRequestDecoder::decode()
{
    while (!failed()) {
        const std::size_t available = buffer_.size() - pos_;
        switch (state_) {
        case State::ArrayHeader: {
            if (available == 0) {
                return;
            }
            if (buffer_[pos_] != '*') {
                fail("expected '*' (an array of bulk strings), got " + describeByte(buffer_[pos_]) +
                     "; inline commands are not supported");
                return;
            }
            requestBytes_ = 0;
            const auto line = headerLine();
            if (!line) {
                return;
            }
            const auto count = parseInteger(line->substr(1));
            if (!count || *count < -1) {
                fail("invalid array length");
                return;
            }
            if (*count <= 0) {
                requestBytes_ = 0; // "*0" / "*-1": no command, no reply
                break;
            }
            if (static_cast<std::uint64_t>(*count) > maxArguments_) {
                fail("too many arguments (" + std::to_string(*count) + ", limit " + std::to_string(maxArguments_) +
                     ')');
                return;
            }
            expectedArguments_ = static_cast<std::size_t>(*count);
            arguments_.clear();
            partialBytes_ = 0;
            arguments_.reserve(std::min<std::size_t>(expectedArguments_, 1024));
            state_ = State::BulkHeader;
            break;
        }
        case State::BulkHeader: {
            if (available == 0) {
                return;
            }
            if (buffer_[pos_] != '$') {
                fail("expected '$' (a bulk string), got " + describeByte(buffer_[pos_]));
                return;
            }
            const auto line = headerLine();
            if (!line) {
                return;
            }
            const auto length = parseInteger(line->substr(1));
            if (!length || *length < 0) {
                fail("invalid bulk string length");
                return;
            }
            const auto bytes = static_cast<std::uint64_t>(*length);
            if (bytes > maxRequestBytes_ || requestBytes_ + bytes + 2 > maxRequestBytes_) {
                fail("request larger than " + std::to_string(maxRequestBytes_) + " bytes");
                return;
            }
            requestBytes_ += static_cast<std::size_t>(bytes) + 2;
            bulkRemaining_ = static_cast<std::size_t>(bytes);
            arguments_.emplace_back();
            partialBytes_ += kArgumentOverhead;
            // Reserve only what has arrived: a client cannot make the server
            // allocate a large declared length it never sends.
            arguments_.back().reserve(std::min(bulkRemaining_, buffer_.size() - pos_));
            state_ = State::BulkData;
            break;
        }
        case State::BulkData: {
            const std::size_t take = std::min(available, bulkRemaining_);
            arguments_.back().append(buffer_, pos_, take);
            partialBytes_ += take;
            pos_ += take;
            bulkRemaining_ -= take;
            if (bulkRemaining_ > 0) {
                return;
            }
            state_ = State::BulkEnd;
            break;
        }
        case State::BulkEnd: {
            if (available < 2) {
                return;
            }
            if (buffer_[pos_] != '\r' || buffer_[pos_ + 1] != '\n') {
                fail("expected CRLF after a bulk string");
                return;
            }
            pos_ += 2;
            if (arguments_.size() == expectedArguments_) {
                finishRequest();
            } else {
                state_ = State::BulkHeader;
            }
            break;
        }
        }
    }
}

// --- RespReplyDecoder ----------------------------------------------------------

RespReplyDecoder::RespReplyDecoder(RespReplyLimits limits) : limits_(limits) {}

void RespReplyDecoder::append(std::string_view bytes)
{
    buffer_.append(bytes);
    decode();
    compactBuffer(buffer_, pos_);
}

std::optional<Reply> RespReplyDecoder::next()
{
    if (complete_.empty()) {
        return std::nullopt;
    }
    Reply reply = std::move(complete_.front());
    complete_.pop_front();
    return reply;
}

bool RespReplyDecoder::idle() const noexcept
{
    return pos_ == buffer_.size() && stack_.empty() && !inBulk_ && !expectingBulkEnd_;
}

std::optional<std::string_view> RespReplyDecoder::headerLine()
{
    const std::string_view available(buffer_.data() + pos_, buffer_.size() - pos_);
    const std::size_t lf = available.find('\n');
    if (lf == std::string_view::npos) {
        if (available.size() > kMaxReplyLineBytes) {
            throw ProtocolError("RESP reply line longer than " + std::to_string(kMaxReplyLineBytes) + " bytes");
        }
        return std::nullopt;
    }
    if (lf == 0 || available[lf - 1] != '\r') {
        throw ProtocolError("RESP reply line does not end with CRLF");
    }
    pos_ += lf + 1;
    return available.substr(0, lf - 1);
}

void RespReplyDecoder::complete(Reply value)
{
    while (!stack_.empty()) {
        Frame& top = stack_.back();
        top.array.elements.push_back(std::move(value));
        if (--top.remaining > 0) {
            return;
        }
        value = std::move(top.array);
        stack_.pop_back();
    }
    complete_.push_back(std::move(value));
}

void RespReplyDecoder::decode()
{
    for (;;) {
        if (inBulk_) {
            const std::size_t take = std::min(buffer_.size() - pos_, bulkRemaining_);
            bulk_.append(buffer_, pos_, take);
            pos_ += take;
            bulkRemaining_ -= take;
            if (bulkRemaining_ > 0) {
                return;
            }
            inBulk_ = false;
            expectingBulkEnd_ = true;
        }
        if (expectingBulkEnd_) {
            if (buffer_.size() - pos_ < 2) {
                return;
            }
            if (buffer_[pos_] != '\r' || buffer_[pos_ + 1] != '\n') {
                throw ProtocolError("RESP bulk string not followed by CRLF");
            }
            pos_ += 2;
            expectingBulkEnd_ = false;
            complete(Reply::bulk(std::exchange(bulk_, {})));
            continue;
        }
        if (pos_ == buffer_.size()) {
            return;
        }
        const auto line = headerLine();
        if (!line) {
            return;
        }
        const char type = (*line)[0];
        const std::string_view rest = line->substr(1);
        switch (type) {
        case '+':
            complete(Reply::simple(std::string(rest)));
            break;
        case '-':
            complete(Reply::error(std::string(rest)));
            break;
        case ':': {
            const auto value = parseInteger(rest);
            if (!value) {
                throw ProtocolError("invalid RESP integer");
            }
            complete(Reply::number(*value));
            break;
        }
        case '$': {
            const auto length = parseInteger(rest);
            if (!length || *length < -1) {
                throw ProtocolError("invalid RESP bulk string length");
            }
            if (*length == -1) {
                complete(Reply::null());
                break;
            }
            if (static_cast<std::uint64_t>(*length) > limits_.maxBulkBytes) {
                throw ProtocolError("RESP bulk string larger than " + std::to_string(limits_.maxBulkBytes) +
                                    " bytes");
            }
            bulkRemaining_ = static_cast<std::size_t>(*length);
            bulk_.clear();
            bulk_.reserve(std::min(bulkRemaining_, buffer_.size() - pos_));
            inBulk_ = true;
            break;
        }
        case '*': {
            const auto count = parseInteger(rest);
            if (!count || *count < -1) {
                throw ProtocolError("invalid RESP array length");
            }
            if (*count == -1) {
                complete(Reply::null());
                break;
            }
            if (*count == 0) {
                complete(Reply::array({}));
                break;
            }
            if (static_cast<std::uint64_t>(*count) > limits_.maxArrayElements) {
                throw ProtocolError("RESP array with more than " + std::to_string(limits_.maxArrayElements) +
                                    " elements");
            }
            if (stack_.size() >= limits_.maxDepth) {
                throw ProtocolError("RESP arrays nested deeper than " + std::to_string(limits_.maxDepth));
            }
            Frame frame{Reply::array({}), static_cast<std::size_t>(*count)};
            frame.array.elements.reserve(std::min<std::size_t>(frame.remaining, 1024));
            stack_.push_back(std::move(frame));
            break;
        }
        default:
            throw ProtocolError("unexpected RESP type byte " + describeByte(type));
        }
    }
}

} // namespace miniredis::net
