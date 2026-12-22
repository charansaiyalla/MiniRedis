#include "net/TcpClient.hpp"

#include <stdexcept>

namespace miniredis::net {

TcpClient::TcpClient(const std::string& host, std::uint16_t port, int timeoutMs)
    : socket_(Socket::connectTo(host, port))
{
    socket_.setNoDelay(true);
    if (timeoutMs > 0) {
        socket_.setReceiveTimeout(timeoutMs);
    }
}

Response TcpClient::request(std::string_view line)
{
    if (line.find_first_of("\r\n") != std::string_view::npos) {
        throw std::invalid_argument("a request must be a single line");
    }
    std::string frame;
    frame.reserve(line.size() + 2);
    frame.append(line).append("\r\n");
    sendRaw(frame);
    return readResponse();
}

void TcpClient::sendRaw(std::string_view bytes)
{
    if (!socket_.sendAll(bytes)) {
        throw NetworkError("connection lost while sending: " + lastSocketError());
    }
}

Response TcpClient::readResponse()
{
    char buffer[16 * 1024];
    for (;;) {
        if (std::optional<Response> response = decoder_.next()) {
            return std::move(*response);
        }
        const IoResult result = socket_.receive(buffer, sizeof(buffer));
        if (result.status == IoStatus::Ok) {
            decoder_.append(std::string_view(buffer, result.bytes));
        } else if (result.status == IoStatus::Closed) {
            throw NetworkError("the server closed the connection");
        } else {
            throw NetworkError("no response from the server: " + lastSocketError());
        }
    }
}

bool TcpClient::waitForClose()
{
    char buffer[4096];
    bool extraData = !decoder_.empty();
    for (;;) {
        const IoResult result = socket_.receive(buffer, sizeof(buffer));
        if (result.status == IoStatus::Ok) {
            extraData = true;
            continue;
        }
        return result.status == IoStatus::Closed && !extraData;
    }
}

} // namespace miniredis::net
