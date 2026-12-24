#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "net/LineProtocol.hpp" // ProtocolError
#include "processor/Reply.hpp"

namespace miniredis::net {

// MiniRedis' structured protocol: a subset of RESP2 (the REdis Serialization
// Protocol, version 2). The full specification, with examples, is in
// docs/protocol.md. In short:
//
// Requests: an array of bulk strings, the command name first:
//     *<count>\r\n  then <count> times  $<length>\r\n<bytes>\r\n
// e.g. "*3\r\n$3\r\nSET\r\n$4\r\nname\r\n$6\r\nCharan\r\n". Bulk strings are
// binary-safe: they may be empty or contain spaces, CR, LF or NUL bytes.
// Inline commands (plain text lines) are NOT accepted. "*0\r\n" and
// "*-1\r\n" are ignored, as Redis does: they carry no command, so they get
// no reply.
//
// Replies (one per request, in order):
//     +<text>\r\n       simple string  (OK, PONG)
//     -ERR <text>\r\n   error
//     :<number>\r\n     integer        (EXISTS, DELETE, INCR, TTL, ...)
//     $<len>\r\n<bytes>\r\n  bulk string (GET, INFO, HELP, COMMANDS)
//     $-1\r\n           null           (GET of a missing key)
//     *<count>\r\n...   array          (MGET)
//
// Malformed input (wrong type byte, bad length, missing CRLF, a request over
// the size limit) is a protocol error: the server answers the requests that
// came before it, sends "-ERR Protocol error: <reason>" and closes the
// connection, because the stream cannot be resynchronised safely.

inline constexpr std::size_t kDefaultMaxRequestBytes = 8 * 1024 * 1024;
inline constexpr std::size_t kDefaultMaxRequestArguments = 1024 * 1024;
// Longest header line ("*<count>" / "$<length>") accepted, CRLF excluded.
inline constexpr std::size_t kMaxRespHeaderBytes = 32;

// --- Encoding ------------------------------------------------------------------

// Appends the RESP encoding of reply to out. Line breaks in simple strings
// and errors (which RESP cannot carry) are replaced by spaces; error text is
// prefixed with the generic error code "ERR ".
// True if an error message starts with one of the codes sent as is (NOAUTH,
// WRONGPASS, NOPERM and the cluster codes CROSSSLOT, TRYAGAIN, CLUSTERDOWN,
// READONLY, NOREPLICAS, STALEMAP, REPLICALAG, MOVED); every other error is
// sent with the code ERR.
[[nodiscard]] bool hasErrorCode(std::string_view message) noexcept;
void appendRespReply(std::string& out, const miniredis::processor::Reply& reply);
[[nodiscard]] std::string encodeRespReply(const miniredis::processor::Reply& reply);

// Appends a request (an array of bulk strings) to out.
void appendRespCommand(std::string& out, const std::vector<std::string>& arguments);
[[nodiscard]] std::string encodeRespCommand(const std::vector<std::string>& arguments);

// --- Server side: requests -----------------------------------------------------

// Incremental decoder for requests, fed bytes as they arrive however they
// were split across reads. Large bulk strings are copied into their argument
// as they arrive, so a request is never held twice in memory.
//
// After a protocol error the decoder is "failed": the requests completed
// before the error are still returned, in order; nothing after it is, and no
// further bytes are accepted.
class RespRequestDecoder {
public:
    explicit RespRequestDecoder(std::size_t maxRequestBytes = kDefaultMaxRequestBytes,
                                std::size_t maxArguments = kDefaultMaxRequestArguments);

    // Appends received bytes and decodes as far as possible. Returns false
    // if the decoder is (now) failed.
    bool append(std::string_view bytes);

    // The next complete request (name first), or nullopt.
    [[nodiscard]] std::optional<std::vector<std::string>> next();

    [[nodiscard]] bool failed() const noexcept { return !error_.empty(); }
    // Why decoding failed ("Protocol error: ..."); empty if it did not.
    [[nodiscard]] const std::string& error() const noexcept { return error_; }
    [[nodiscard]] bool hasCompleteRequest() const noexcept { return !complete_.empty(); }
    // Bytes of an unfinished request have been received.
    [[nodiscard]] bool hasPartialRequest() const noexcept;
    // Memory held for requests not yet taken: complete ones and the partial one.
    [[nodiscard]] std::size_t bufferedBytes() const noexcept;
    [[nodiscard]] std::size_t maxRequestBytes() const noexcept { return maxRequestBytes_; }

private:
    enum class State { ArrayHeader, BulkHeader, BulkData, BulkEnd };

    void decode();
    void fail(std::string reason);
    // The next header line without its CRLF, or nullopt if it is incomplete
    // (or malformed: then the decoder has failed).
    std::optional<std::string_view> headerLine();
    void finishRequest();

    std::size_t maxRequestBytes_;
    std::size_t maxArguments_;
    std::string buffer_;
    std::size_t pos_ = 0;
    State state_ = State::ArrayHeader;
    std::vector<std::string> arguments_; // of the request being decoded
    std::size_t expectedArguments_ = 0;
    std::size_t bulkRemaining_ = 0;
    std::size_t requestBytes_ = 0;        // wire bytes of the request so far
    std::deque<std::vector<std::string>> complete_;
    // Memory held by decoded requests, for backpressure: payload bytes plus
    // a fixed cost per request and per argument (the containers themselves),
    // so a stream of tiny requests (*1\r\n$0\r\n\r\n) cannot queue without
    // bound. completeBytes_ covers complete_, partialBytes_ arguments_.
    static constexpr std::size_t kRequestOverhead = 64;
    static constexpr std::size_t kArgumentOverhead = 32;
    std::size_t completeBytes_ = 0;
    std::size_t partialBytes_ = 0;
    std::string error_;
};

// --- Client side: replies ------------------------------------------------------

struct RespReplyLimits {
    std::size_t maxBulkBytes = 512 * 1024 * 1024;
    std::size_t maxArrayElements = 16 * 1024 * 1024;
    std::size_t maxDepth = 64; // nesting of arrays
};

// Incremental decoder for replies (any RESP2 type, nested arrays included),
// for clients. "$-1" and "*-1" both decode as Null. Throws ProtocolError
// for malformed input; after that the decoder must not be used again.
class RespReplyDecoder {
public:
    explicit RespReplyDecoder(RespReplyLimits limits = {});

    void append(std::string_view bytes);
    // The next complete reply, or nullopt if more bytes are needed.
    [[nodiscard]] std::optional<miniredis::processor::Reply> next();
    // No buffered bytes and no partly decoded reply.
    [[nodiscard]] bool idle() const noexcept;

private:
    struct Frame {
        miniredis::processor::Reply array;
        std::size_t remaining = 0;
    };

    void decode();
    void complete(miniredis::processor::Reply value);
    std::optional<std::string_view> headerLine();

    RespReplyLimits limits_;
    std::string buffer_;
    std::size_t pos_ = 0;
    std::vector<Frame> stack_;
    bool inBulk_ = false;
    std::string bulk_;
    std::size_t bulkRemaining_ = 0;
    bool expectingBulkEnd_ = false;
    std::deque<miniredis::processor::Reply> complete_;
};

} // namespace miniredis::net
