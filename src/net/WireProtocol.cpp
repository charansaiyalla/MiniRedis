#include "net/WireProtocol.hpp"

#include <string>
#include <utility>

#include "net/LineProtocol.hpp"
#include "net/RespProtocol.hpp"
#include "processor/Reply.hpp"
#include "server/MiniRedisService.hpp"

namespace miniredis::net {

namespace {

class LineRequestDecoder final : public RequestDecoder {
public:
    explicit LineRequestDecoder(std::size_t maxLineBytes) : framer_(maxLineBytes) {}

    bool append(std::string_view bytes) override { return framer_.append(bytes); }

    std::optional<Request> next() override
    {
        std::optional<std::string> line = framer_.nextLine();
        if (!line) {
            return std::nullopt;
        }
        Request request;
        request.push_back(std::move(*line));
        return request;
    }

    bool failed() const override { return framer_.overflowed(); }

    std::string failureMessage() const override
    {
        return "Request line too long (limit " + std::to_string(framer_.maxLineBytes()) +
               " bytes); closing the connection";
    }

    bool hasCompleteRequest() const override { return framer_.hasCompleteLine(); }
    bool hasPartialRequest() const override { return framer_.hasPartialLine(); }
    std::size_t bufferedBytes() const override { return framer_.bufferedBytes(); }

private:
    LineFramer framer_;
};

class LineWireProtocol final : public WireProtocol {
public:
    explicit LineWireProtocol(std::size_t maxLineBytes) : maxLineBytes_(maxLineBytes) {}

    std::string_view name() const override { return "line"; }
    std::unique_ptr<RequestDecoder> makeDecoder() const override
    {
        return std::make_unique<LineRequestDecoder>(maxLineBytes_);
    }
    std::size_t maxRequestBytes() const override { return maxLineBytes_; }
    std::string encodeError(std::string_view message) const override
    {
        return encodeResponse(ResponseStatus::Error, message);
    }
    std::string encodeClosing(std::string_view message) const override
    {
        return encodeResponse(ResponseStatus::Bye, message);
    }

private:
    std::size_t maxLineBytes_;
};

class RespRequestDecoderAdapter final : public RequestDecoder {
public:
    explicit RespRequestDecoderAdapter(std::size_t maxRequestBytes) : decoder_(maxRequestBytes) {}

    bool append(std::string_view bytes) override { return decoder_.append(bytes); }
    std::optional<Request> next() override { return decoder_.next(); }
    bool failed() const override { return decoder_.failed(); }
    std::string failureMessage() const override { return decoder_.error(); }
    bool hasCompleteRequest() const override { return decoder_.hasCompleteRequest(); }
    bool hasPartialRequest() const override { return decoder_.hasPartialRequest(); }
    std::size_t bufferedBytes() const override { return decoder_.bufferedBytes(); }

private:
    RespRequestDecoder decoder_;
};

class RespWireProtocol final : public WireProtocol {
public:
    explicit RespWireProtocol(std::size_t maxRequestBytes) : maxRequestBytes_(maxRequestBytes) {}

    std::string_view name() const override { return "resp"; }
    std::unique_ptr<RequestDecoder> makeDecoder() const override
    {
        return std::make_unique<RespRequestDecoderAdapter>(maxRequestBytes_);
    }
    std::size_t maxRequestBytes() const override { return maxRequestBytes_; }
    std::string encodeError(std::string_view message) const override
    {
        return encodeRespReply(miniredis::processor::Reply::error(std::string(message)));
    }
    // RESP has no "goodbye" reply: the server sends an error and closes, as
    // Redis does. A client waiting for a reply reads it as that reply.
    std::string encodeClosing(std::string_view message) const override { return encodeError(message); }

private:
    std::size_t maxRequestBytes_;
};

} // namespace

std::shared_ptr<const WireProtocol> makeLineProtocol(std::size_t maxLineBytes)
{
    return std::make_shared<LineWireProtocol>(maxLineBytes);
}

std::shared_ptr<const WireProtocol> makeRespProtocol(std::size_t maxRequestBytes)
{
    return std::make_shared<RespWireProtocol>(maxRequestBytes);
}


RequestHandler respServiceHandler(miniredis::server::MiniRedisService& service,
                                  miniredis::security::Security* security)
{
    return [&service, security](Request& request) -> EncodedReply {
        if (auto guarded = guardCurrentConnection(security, request)) {
            EncodedReply reply;
            appendRespReply(reply.bytes, *guarded);
            return reply;
        }
        miniredis::processor::ReplyResult result = service.executeArguments(std::move(request));
        if (result.status == miniredis::processor::CommandStatus::EXIT) {
            // Redis answers QUIT with +OK and then closes.
            return {"+OK\r\n", true};
        }
        EncodedReply reply;
        appendRespReply(reply.bytes, result.reply);
        return reply;
    };
}

} // namespace miniredis::net
