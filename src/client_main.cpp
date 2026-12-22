// Entry point of MiniRedisClient: an interactive client for a MiniRedis TCP
// server (MiniRedisTcpServer, or MiniRedisServer's TCP port).
//
//   MiniRedisClient [host] [port]        defaults: 127.0.0.1 6380
//
// Reads one command per line from standard input, sends it, prints the
// response. ERR responses are printed with an "Error: " prefix; a BYE
// response (QUIT, EXIT, idle timeout, server shutdown) ends the program.
// Works with piped input too: printf 'SET a 1\nGET a\n' | MiniRedisClient

#include <charconv>
#include <cstdio>
#include <exception>
#include <iostream>
#include <limits>
#include <string>

#include "net/LineProtocol.hpp"
#include "net/TcpClient.hpp"

#ifdef _WIN32
#include <io.h>
#define MINIREDIS_ISATTY(fd) _isatty(fd)
#define MINIREDIS_FILENO(file) _fileno(file)
#else
#include <unistd.h>
#define MINIREDIS_ISATTY(fd) isatty(fd)
#define MINIREDIS_FILENO(file) fileno(file)
#endif

using miniredis::net::ResponseStatus;

int main(int argc, char* argv[])
{
    if (argc > 3) {
        std::cerr << "Usage: MiniRedisClient [host] [port]\n";
        return 2;
    }
    const std::string host = argc >= 2 ? argv[1] : "127.0.0.1";
    std::uint16_t port = 6380;
    if (argc >= 3) {
        const std::string text = argv[2];
        unsigned value = 0;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (text.empty() || error != std::errc{} || end != text.data() + text.size() || value == 0 ||
            value > std::numeric_limits<std::uint16_t>::max()) {
            std::cerr << "MiniRedisClient: invalid port '" << text << "'\n";
            return 2;
        }
        port = static_cast<std::uint16_t>(value);
    }

    const bool interactive = MINIREDIS_ISATTY(MINIREDIS_FILENO(stdin)) != 0;
    try {
        miniredis::net::TcpClient client(host, port);
        if (interactive) {
            std::cout << "Connected to MiniRedis at " << host << ':' << port
                      << ". Type HELP for commands, QUIT to leave." << std::endl;
        }
        std::string line;
        for (;;) {
            if (interactive) {
                std::cout << host << ':' << port << "> " << std::flush;
            }
            if (!std::getline(std::cin, line)) {
                break; // end of input
            }
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (line.find('\r') != std::string::npos) {
                // TcpClient::request refuses it (it could be read as a line end).
                std::cout << "Error: a command cannot contain a carriage return" << std::endl;
                continue;
            }
            const miniredis::net::Response response = client.request(line);
            if (response.status == ResponseStatus::Error) {
                std::cout << "Error: ";
            }
            std::cout << response.payload << std::endl;
            if (response.status == ResponseStatus::Bye) {
                return 0;
            }
        }
    } catch (const std::exception& error) {
        std::cerr << "MiniRedisClient: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
