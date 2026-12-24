// Unit tests for the RESP codec (net/RespProtocol.hpp) and the typed replies
// it encodes: every reply type, binary-safe and empty values, nested arrays,
// fragmented and combined input, size limits and malformed input. No network.

#include "net/RespProtocol.hpp"
#include "net/TcpServerConfig.hpp"
#include "net/WireProtocol.hpp"
#include "processor/Reply.hpp"

#include "support/TestHarness.hpp"

#include <map>
#include <optional>
#include <random>
#include <string>
#include <vector>

using namespace miniredis::net;
using miniredis::processor::Reply;

namespace {

using Request = std::vector<std::string>;

std::vector<Request> drain(RespRequestDecoder& decoder)
{
    std::vector<Request> requests;
    while (auto request = decoder.next()) {
        requests.push_back(std::move(*request));
    }
    return requests;
}

std::vector<Reply> drainReplies(RespReplyDecoder& decoder)
{
    std::vector<Reply> replies;
    while (auto reply = decoder.next()) {
        replies.push_back(std::move(*reply));
    }
    return replies;
}

const std::string kBinary = std::string("a\r\nb\0c d\n\xff", 10);

// --- Encoding ----------------------------------------------------------------

void encodesEveryReplyType()
{
    CHECK(encodeRespReply(Reply::simple("OK")) == "+OK\r\n");
    CHECK(encodeRespReply(Reply::error("Wrong number of arguments")) == "-ERR Wrong number of arguments\r\n");
    CHECK(encodeRespReply(Reply::number(42)) == ":42\r\n");
    CHECK(encodeRespReply(Reply::number(-9223372036854775807LL - 1)) == ":-9223372036854775808\r\n");
    CHECK(encodeRespReply(Reply::bulk("Charan")) == "$6\r\nCharan\r\n");
    CHECK(encodeRespReply(Reply::bulk("")) == "$0\r\n\r\n");
    CHECK(encodeRespReply(Reply::null()) == "$-1\r\n");
    CHECK(encodeRespReply(Reply::array({})) == "*0\r\n");
    CHECK(encodeRespReply(Reply::array({Reply::bulk("1"), Reply::null()})) == "*2\r\n$1\r\n1\r\n$-1\r\n");
}

void encodesBinaryBulkStringsVerbatim()
{
    const std::string encoded = encodeRespReply(Reply::bulk(kBinary));
    CHECK(encoded == "$10\r\n" + kBinary + "\r\n");
}

void simpleStringsAndErrorsCannotBreakFraming()
{
    CHECK(encodeRespReply(Reply::simple("a\r\nb")) == "+a  b\r\n");
    CHECK(encodeRespReply(Reply::error("bad\nthing")) == "-ERR bad thing\r\n");
}

void encodesNestedArrays()
{
    const Reply nested = Reply::array({Reply::number(1), Reply::array({Reply::bulk("x"), Reply::array({})})});
    CHECK(encodeRespReply(nested) == "*2\r\n:1\r\n*2\r\n$1\r\nx\r\n*0\r\n");
}

void encodesCommands()
{
    CHECK(encodeRespCommand({"SET", "k", ""}) == "*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$0\r\n\r\n");
}

// --- Request decoding ----------------------------------------------------------

void decodesOneRequest()
{
    RespRequestDecoder decoder;
    CHECK(decoder.append("*3\r\n$3\r\nSET\r\n$4\r\nname\r\n$6\r\nCharan\r\n"));
    const auto requests = drain(decoder);
    CHECK(requests.size() == 1);
    CHECK(requests.at(0) == (Request{"SET", "name", "Charan"}));
    CHECK(!decoder.hasPartialRequest());
    CHECK(decoder.bufferedBytes() == 0);
}

void decodesBinaryAndEmptyArguments()
{
    RespRequestDecoder decoder;
    CHECK(decoder.append(encodeRespCommand({"SET", kBinary, ""})));
    const auto requests = drain(decoder);
    CHECK(requests.size() == 1);
    CHECK(requests.at(0).at(1) == kBinary);
    CHECK(requests.at(0).at(2).empty());
}

void decodesSeveralRequestsInOneRead()
{
    RespRequestDecoder decoder;
    std::string bytes;
    for (int i = 0; i < 50; ++i) {
        bytes += encodeRespCommand({"INCR", "k" + std::to_string(i)});
    }
    CHECK(decoder.append(bytes));
    const auto requests = drain(decoder);
    CHECK(requests.size() == 50);
    CHECK(requests.at(49) == (Request{"INCR", "k49"}));
}

void decodesByteByByteAndRandomFragments()
{
    std::string bytes;
    std::vector<Request> expected;
    for (int i = 0; i < 30; ++i) {
        Request request{"MSET", "key" + std::to_string(i), std::string(static_cast<std::size_t>(i * 37), 'v'),
                        kBinary, ""};
        bytes += encodeRespCommand(request);
        expected.push_back(std::move(request));
    }
    {
        RespRequestDecoder decoder;
        for (const char c : bytes) {
            CHECK(decoder.append(std::string_view(&c, 1)));
        }
        CHECK(drain(decoder) == expected);
    }
    std::mt19937 random(7);
    for (int round = 0; round < 20; ++round) {
        RespRequestDecoder decoder;
        std::vector<Request> got;
        std::size_t pos = 0;
        while (pos < bytes.size()) {
            const std::size_t size = std::min<std::size_t>(bytes.size() - pos, 1 + random() % 97);
            CHECK(decoder.append(std::string_view(bytes).substr(pos, size)));
            pos += size;
            for (auto& request : drain(decoder)) {
                got.push_back(std::move(request));
            }
        }
        CHECK(got == expected);
    }
}

void partialRequestIsReported()
{
    RespRequestDecoder decoder;
    CHECK(decoder.append("*2\r\n$3\r\nGET\r\n$5\r\nab"));
    CHECK(!decoder.hasCompleteRequest());
    CHECK(decoder.hasPartialRequest());
    CHECK(decoder.append("cde\r\n"));
    CHECK(decoder.hasCompleteRequest());
    CHECK(!decoder.hasPartialRequest());
}

void emptyArraysAreIgnored()
{
    RespRequestDecoder decoder;
    CHECK(decoder.append("*0\r\n*-1\r\n*1\r\n$4\r\nPING\r\n"));
    const auto requests = drain(decoder);
    CHECK(requests.size() == 1);
    CHECK(requests.at(0) == (Request{"PING"}));
}

void malformedRequestsFail()
{
    const std::map<std::string, std::string> cases = {
        {"PING\r\n", "inline commands are not supported"},
        {"*1\r\n:5\r\n", "expected '$'"},
        {"*x\r\n", "invalid array length"},
        {"*-2\r\n", "invalid array length"},
        {"*1\r\n$-1\r\n", "invalid bulk string length"},
        {"*1\r\n$abc\r\n", "invalid bulk string length"},
        {"*1\r\n$+3\r\nabc\r\n", "invalid bulk string length"},
        {"*1\n", "expected CRLF"},
        {"*1\r\n$3\r\nabcXY", "expected CRLF after a bulk string"},
        {"*1\r\n$" + std::string(40, '1'), "header line longer"},
    };
    for (const auto& [input, reason] : cases) {
        RespRequestDecoder decoder;
        CHECK(!decoder.append(input));
        CHECK(decoder.failed());
        CHECK(decoder.error().rfind("Protocol error: ", 0) == 0);
        if (decoder.error().find(reason) == std::string::npos) {
            ::miniredis::testing::reportFailure("'" + decoder.error() + "' mentions '" + reason + "'", __FILE__,
                                                __LINE__);
        }
        CHECK(!decoder.append("*1\r\n$4\r\nPING\r\n")); // stays failed
        CHECK(!decoder.next());
    }
}

void requestsBeforeAnErrorAreKept()
{
    RespRequestDecoder decoder;
    CHECK(!decoder.append("*1\r\n$4\r\nPING\r\n*1\r\n$4\r\nPING\r\nGARBAGE\r\n"));
    CHECK(decoder.failed());
    CHECK(drain(decoder).size() == 2);
}

void requestSizeLimitIsEnforced()
{
    {
        RespRequestDecoder decoder(64);
        CHECK(!decoder.append("*2\r\n$3\r\nGET\r\n$100\r\n"));
        CHECK(decoder.error().find("larger than 64 bytes") != std::string::npos);
    }
    {
        // Exactly at the limit is accepted.
        const std::string request = encodeRespCommand({"SET", "k", std::string(30, 'x')});
        RespRequestDecoder atLimit(request.size());
        CHECK(atLimit.append(request));
        CHECK(drain(atLimit).size() == 1);
        RespRequestDecoder belowLimit(request.size() - 1);
        CHECK(!belowLimit.append(request));
    }
    {
        RespRequestDecoder decoder(kDefaultMaxRequestBytes, 3);
        CHECK(!decoder.append("*4\r\n"));
        CHECK(decoder.error().find("too many arguments") != std::string::npos);
    }
}

void declaredLengthIsNotPreallocated()
{
    // A client announcing a large value but sending little must not make the
    // decoder hold (or count) memory it never received.
    RespRequestDecoder decoder;
    CHECK(decoder.append("*2\r\n$3\r\nSET\r\n$8000000\r\nabc"));
    // 6 payload bytes received, plus the fixed bookkeeping cost of the two
    // arguments; nothing for the 8 MB announced but not sent.
    CHECK(decoder.bufferedBytes() < 128);
}

void tinyRequestsCountTowardBackpressure()
{
    // Requests without payload (*1\r\n$0\r\n\r\n) still hold memory: each is
    // counted, so the server stops reading before they pile up unbounded.
    RespRequestDecoder decoder;
    std::string wire;
    for (int i = 0; i < 1000; ++i) {
        wire += "*1\r\n$0\r\n\r\n";
    }
    CHECK(decoder.append(wire));
    CHECK(decoder.bufferedBytes() >= 1000 * 64);
    std::size_t taken = 0;
    while (decoder.next()) {
        ++taken;
    }
    CHECK(taken == 1000);
    CHECK(decoder.bufferedBytes() == 0);
}

// --- Reply decoding ------------------------------------------------------------

void decodesEveryReplyType()
{
    RespReplyDecoder decoder;
    decoder.append("+OK\r\n-ERR nope\r\n:-5\r\n$3\r\nabc\r\n$0\r\n\r\n$-1\r\n*-1\r\n*0\r\n");
    const auto replies = drainReplies(decoder);
    CHECK(replies.size() == 8);
    CHECK(replies.at(0) == Reply::simple("OK"));
    CHECK(replies.at(1) == Reply::error("ERR nope"));
    CHECK(replies.at(2) == Reply::number(-5));
    CHECK(replies.at(3) == Reply::bulk("abc"));
    CHECK(replies.at(4) == Reply::bulk(""));
    CHECK(replies.at(5) == Reply::null());
    CHECK(replies.at(6) == Reply::null());
    CHECK(replies.at(7) == Reply::array({}));
    CHECK(decoder.idle());
}

void replyRoundTripWithNestingAndFragments()
{
    const Reply nested = Reply::array(
        {Reply::bulk(kBinary), Reply::null(),
         Reply::array({Reply::number(7), Reply::array({Reply::simple("deep"), Reply::bulk("")})}), Reply::number(0)});
    const std::string bytes = encodeRespReply(nested) + encodeRespReply(Reply::simple("PONG"));
    RespReplyDecoder decoder;
    std::vector<Reply> got;
    for (const char c : bytes) {
        decoder.append(std::string_view(&c, 1));
        for (auto& reply : drainReplies(decoder)) {
            got.push_back(std::move(reply));
        }
    }
    CHECK(got.size() == 2);
    CHECK(got.at(0) == nested);
    CHECK(got.at(1) == Reply::simple("PONG"));
}

void replyDecoderEnforcesLimits()
{
    RespReplyLimits limits;
    limits.maxBulkBytes = 10;
    limits.maxArrayElements = 3;
    limits.maxDepth = 2;
    {
        RespReplyDecoder decoder(limits);
        CHECK_THROWS_AS(decoder.append("$11\r\n"), ProtocolError);
    }
    {
        RespReplyDecoder decoder(limits);
        CHECK_THROWS_AS(decoder.append("*4\r\n"), ProtocolError);
    }
    {
        RespReplyDecoder decoder(limits);
        CHECK_THROWS_AS(decoder.append("*1\r\n*1\r\n*1\r\n"), ProtocolError);
    }
}

void replyDecoderRejectsMalformedInput()
{
    for (const std::string input : {"?x\r\n", ":12a\r\n", "$-2\r\n", "+OK\n", "$1\r\nab\r\n"}) {
        RespReplyDecoder decoder;
        CHECK_THROWS_AS(decoder.append(input), ProtocolError);
    }
}

// --- Rendering and protocol objects ------------------------------------------------

void renderingMatchesTheCli()
{
    using miniredis::processor::renderReply;
    CHECK(renderReply(Reply::simple("OK")) == "OK");
    CHECK(renderReply(Reply::number(-2)) == "-2");
    CHECK(renderReply(Reply::null()) == "(nil)");
    CHECK(renderReply(Reply::bulk("")) == "");
    CHECK(renderReply(Reply::array({Reply::bulk("1"), Reply::null(), Reply::bulk("")})) == "1) 1\n2) (nil)\n3) ");
    CHECK(renderReply(Reply::array({Reply::array({Reply::bulk("a")}), Reply::array({})})) ==
          "1) \n   1) a\n2) (empty array)");
}

void wireProtocolsEncodeErrorsAndClosings()
{
    const auto resp = makeRespProtocol(1024);
    CHECK(resp->name() == "resp");
    CHECK(resp->encodeError("Server busy") == "-ERR Server busy\r\n");
    CHECK(resp->encodeClosing("Server shutting down") == "-ERR Server shutting down\r\n");
    const auto line = makeLineProtocol(1024);
    CHECK(line->name() == "line");
    CHECK(line->encodeClosing("Server shutting down") == "BYE 20\r\nServer shutting down\r\n");
    auto decoder = line->makeDecoder();
    CHECK(decoder->append("GET a\r\n"));
    const auto request = decoder->next();
    CHECK(request && *request == (Request{"GET a"}));
}

void respConfigFromVariables()
{
    std::map<std::string, std::string> variables;
    const auto lookup = [&](const std::string& name) -> std::optional<std::string> {
        const auto it = variables.find(name);
        return it == variables.end() ? std::nullopt : std::optional<std::string>(it->second);
    };
    auto result = miniredis::net::respConfigFromEnvironment(lookup);
    CHECK(result.config && result.enabled);
    CHECK(result.config->port == 6381);
    CHECK(result.config->maxRequestBytes == 8 * 1024 * 1024);

    variables = {{"MINIREDIS_RESP_PORT", "7000"},
                 {"MINIREDIS_RESP_MAX_REQUEST", "1mb"},
                 {"MINIREDIS_TCP_WORKERS", "3"},
                 {"MINIREDIS_TCP_ENABLED", "0"},
                 {"MINIREDIS_TCP_MAX_RESPONSE", "2mb"}};
    result = miniredis::net::respConfigFromEnvironment(lookup);
    CHECK(result.config && result.enabled); // TCP_ENABLED is for the line protocol
    CHECK(result.config->port == 7000);
    CHECK(result.config->maxRequestBytes == 1024 * 1024);
    CHECK(result.config->workerCount == 3);
    CHECK(result.config->maxResponseBytes == 2 * 1024 * 1024);

    variables = {{"MINIREDIS_RESP_ENABLED", "off"}};
    result = miniredis::net::respConfigFromEnvironment(lookup);
    CHECK(result.config && !result.enabled);

    for (const auto& [name, value] : std::vector<std::pair<std::string, std::string>>{
             {"MINIREDIS_RESP_PORT", "70000"},
             {"MINIREDIS_RESP_MAX_REQUEST", "10"},
             {"MINIREDIS_RESP_MAX_REQUEST", "1gb"},
             {"MINIREDIS_RESP_ENABLED", "maybe"},
             {"MINIREDIS_RESP_HOST", "  "},
             {"MINIREDIS_TCP_MAX_RESPONSE", "100"}}) {
        variables = {{name, value}};
        result = miniredis::net::respConfigFromEnvironment(lookup);
        CHECK(!result.config);
        CHECK(!result.error.empty());
    }
}

} // namespace

int main()
{
    return miniredis::testing::runTests({
        {"encodes every reply type", encodesEveryReplyType},
        {"encodes binary bulk strings verbatim", encodesBinaryBulkStringsVerbatim},
        {"simple strings and errors cannot break framing", simpleStringsAndErrorsCannotBreakFraming},
        {"encodes nested arrays", encodesNestedArrays},
        {"encodes commands", encodesCommands},
        {"decodes one request", decodesOneRequest},
        {"decodes binary and empty arguments", decodesBinaryAndEmptyArguments},
        {"decodes several requests in one read", decodesSeveralRequestsInOneRead},
        {"decodes byte by byte and random fragments", decodesByteByByteAndRandomFragments},
        {"partial request is reported", partialRequestIsReported},
        {"empty arrays are ignored", emptyArraysAreIgnored},
        {"malformed requests fail", malformedRequestsFail},
        {"requests before an error are kept", requestsBeforeAnErrorAreKept},
        {"request size limit is enforced", requestSizeLimitIsEnforced},
        {"declared length is not preallocated", declaredLengthIsNotPreallocated},
        {"tiny requests count toward backpressure", tinyRequestsCountTowardBackpressure},
        {"decodes every reply type", decodesEveryReplyType},
        {"reply round trip with nesting and fragments", replyRoundTripWithNestingAndFragments},
        {"reply decoder enforces limits", replyDecoderEnforcesLimits},
        {"reply decoder rejects malformed input", replyDecoderRejectsMalformedInput},
        {"rendering matches the CLI", renderingMatchesTheCli},
        {"wire protocols encode errors and closings", wireProtocolsEncodeErrorsAndClosings},
        {"RESP config from environment", respConfigFromVariables},
    });
}
