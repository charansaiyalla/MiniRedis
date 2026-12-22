#pragma once

#include <cstddef>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace miniredis::net {

// The MiniRedis TCP line protocol (deliberately simple; NOT Redis RESP).
//
// Requests: one command per line, exactly as typed at the CLI prompt,
// terminated by LF or CRLF (one trailing CR is removed). A line may not be
// longer than the server's limit (default 1 MiB, terminator excluded).
//
// Responses: exactly one per request line, in order:
//
//     <STATUS> <length>\r\n<payload>\r\n
//
//   STATUS  OK  - the command succeeded; payload is its output
//           ERR - the command failed; payload is the error message
//           BYE - the session ends (QUIT, EXIT, or the server closing it);
//                 payload is the message, then the server closes the socket
//   length  the payload's size in bytes, in decimal
//   payload exactly `length` bytes. It may be empty, contain spaces, or
//           contain line breaks (INFO, MGET, HELP), so a client must read by
//           length, never by line.
//
// Example: "GET name\r\n" -> "OK 6\r\nCharan\r\n"; a missing key gives
// "OK 5\r\n(nil)\r\n", the same text the CLI prints.

inline constexpr std::size_t kDefaultMaxLineBytes = 1024 * 1024;

enum class ResponseStatus { Ok, Error, Bye };

[[nodiscard]] std::string_view statusWord(ResponseStatus status) noexcept;

// Encodes one response frame.
[[nodiscard]] std::string encodeResponse(ResponseStatus status, std::string_view payload);

// Splits a received byte stream into request lines, however the bytes were
// split across reads. When a line exceeds maxLineBytes the framer becomes
// "overflowed": the complete lines received before the oversized one are
// still returned, in order; the oversized line and everything after it are
// dropped, and no further bytes are accepted (the stream cannot be
// resynchronised safely, so the server answers with an error and closes).
class LineFramer {
public:
    explicit LineFramer(std::size_t maxLineBytes = kDefaultMaxLineBytes);

    // Appends received bytes. Returns false if the framer is (now) overflowed.
    bool append(std::string_view bytes);

    // The next complete line without its LF and without one trailing CR, or
    // std::nullopt if no complete line is buffered.
    [[nodiscard]] std::optional<std::string> nextLine();

    [[nodiscard]] bool overflowed() const noexcept { return overflowed_; }
    [[nodiscard]] bool hasCompleteLine() const noexcept { return start_ < tailStart_; }
    // Bytes of an unterminated line are buffered (an incomplete command).
    [[nodiscard]] bool hasPartialLine() const noexcept { return tailStart_ < buffer_.size(); }
    // Buffered bytes not yet returned as lines.
    [[nodiscard]] std::size_t bufferedBytes() const noexcept { return buffer_.size() - start_; }
    [[nodiscard]] std::size_t maxLineBytes() const noexcept { return maxLineBytes_; }

private:
    void compact();

    std::size_t maxLineBytes_;
    std::string buffer_;
    std::size_t start_ = 0;     // first byte not yet returned
    std::size_t tailStart_ = 0; // just after the last LF: [start_, tailStart_) holds complete lines
    bool overflowed_ = false;
};

// Malformed data from a server (bad header, missing terminator, payload
// larger than the client accepts).
class ProtocolError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct Response {
    ResponseStatus status = ResponseStatus::Ok;
    std::string payload;
};

// Incremental decoder for the client side: feed bytes as they arrive, take
// complete responses out.
class ResponseDecoder {
public:
    explicit ResponseDecoder(std::size_t maxPayloadBytes = 256 * 1024 * 1024);

    void append(std::string_view bytes);
    // The next complete response, or std::nullopt if more bytes are needed.
    // Throws ProtocolError for malformed input.
    [[nodiscard]] std::optional<Response> next();
    [[nodiscard]] bool empty() const noexcept { return start_ == buffer_.size(); }

private:
    std::size_t maxPayloadBytes_;
    std::string buffer_;
    std::size_t start_ = 0;
};

} // namespace miniredis::net
