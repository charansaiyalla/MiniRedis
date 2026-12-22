#include "net/LineProtocol.hpp"

#include <charconv>
#include <system_error>

namespace miniredis::net {

std::string_view statusWord(ResponseStatus status) noexcept
{
    switch (status) {
    case ResponseStatus::Ok:
        return "OK";
    case ResponseStatus::Error:
        return "ERR";
    case ResponseStatus::Bye:
        return "BYE";
    }
    return "ERR";
}

std::string encodeResponse(ResponseStatus status, std::string_view payload)
{
    const std::string_view word = statusWord(status);
    const std::string length = std::to_string(payload.size());
    std::string frame;
    frame.reserve(word.size() + 1 + length.size() + 2 + payload.size() + 2);
    frame.append(word).append(" ").append(length).append("\r\n").append(payload).append("\r\n");
    return frame;
}

// --- LineFramer ------------------------------------------------------------------

LineFramer::LineFramer(std::size_t maxLineBytes) : maxLineBytes_(maxLineBytes) {}

void LineFramer::compact()
{
    // Drop consumed bytes once they are the larger part of the buffer, so a
    // long-lived connection does not keep growing its buffer.
    if (start_ > 0 && start_ * 2 >= buffer_.size()) {
        buffer_.erase(0, start_);
        tailStart_ -= start_;
        start_ = 0;
    }
}

bool LineFramer::append(std::string_view bytes)
{
    if (overflowed_) {
        return false;
    }
    // Only the new bytes are searched, so feeding a long line in many small
    // pieces stays linear.
    if (const std::size_t newline = bytes.rfind('\n'); newline != std::string_view::npos) {
        tailStart_ = buffer_.size() + newline + 1;
    }
    buffer_.append(bytes);
    // The unterminated tail may hold one extra byte: the CR of a CRLF whose
    // LF has not arrived yet.
    if (buffer_.size() - tailStart_ > maxLineBytes_ + 1) {
        buffer_.resize(tailStart_); // keep the complete lines before it
        overflowed_ = true;
        return false;
    }
    return true;
}

std::optional<std::string> LineFramer::nextLine()
{
    if (start_ >= tailStart_) {
        return std::nullopt;
    }
    const std::size_t newline = buffer_.find('\n', start_); // < tailStart_
    std::size_t end = newline;
    if (end > start_ && buffer_[end - 1] == '\r') {
        --end;
    }
    if (end - start_ > maxLineBytes_) {
        // A complete but oversized line: drop it and everything after it.
        buffer_.clear();
        start_ = 0;
        tailStart_ = 0;
        overflowed_ = true;
        return std::nullopt;
    }
    std::string line = buffer_.substr(start_, end - start_);
    start_ = newline + 1;
    compact();
    return line;
}

// --- ResponseDecoder -------------------------------------------------------------

ResponseDecoder::ResponseDecoder(std::size_t maxPayloadBytes) : maxPayloadBytes_(maxPayloadBytes) {}

void ResponseDecoder::append(std::string_view bytes)
{
    if (start_ > 0 && start_ * 2 >= buffer_.size()) {
        buffer_.erase(0, start_);
        start_ = 0;
    }
    buffer_.append(bytes);
}

std::optional<Response> ResponseDecoder::next()
{
    constexpr std::size_t kMaxHeader = 32; // "BYE " + 20 digits + CRLF fits
    const std::size_t headerEnd = buffer_.find("\r\n", start_);
    if (headerEnd == std::string::npos) {
        if (buffer_.size() - start_ > kMaxHeader) {
            throw ProtocolError("response header too long or not terminated");
        }
        return std::nullopt;
    }
    const std::string_view header(buffer_.data() + start_, headerEnd - start_);
    const std::size_t space = header.find(' ');
    if (space == std::string_view::npos) {
        throw ProtocolError("malformed response header");
    }
    const std::string_view word = header.substr(0, space);
    Response response;
    if (word == "OK") {
        response.status = ResponseStatus::Ok;
    } else if (word == "ERR") {
        response.status = ResponseStatus::Error;
    } else if (word == "BYE") {
        response.status = ResponseStatus::Bye;
    } else {
        throw ProtocolError("unknown response status");
    }
    const std::string_view digits = header.substr(space + 1);
    std::size_t length = 0;
    const auto [ptr, error] = std::from_chars(digits.data(), digits.data() + digits.size(), length);
    if (digits.empty() || error != std::errc{} || ptr != digits.data() + digits.size()) {
        throw ProtocolError("malformed response length");
    }
    if (length > maxPayloadBytes_) {
        throw ProtocolError("response payload too large");
    }
    const std::size_t payloadStart = headerEnd + 2;
    if (buffer_.size() - payloadStart < length + 2) {
        return std::nullopt; // payload or its terminator still in transit
    }
    if (buffer_.compare(payloadStart + length, 2, "\r\n") != 0) {
        throw ProtocolError("response payload not terminated by CRLF");
    }
    response.payload = buffer_.substr(payloadStart, length);
    start_ = payloadStart + length + 2;
    return response;
}

} // namespace miniredis::net
