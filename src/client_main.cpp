// Entry point of MiniRedisClient: an interactive client for a MiniRedis
// server (MiniRedisServer or MiniRedisTcpServer).
//
//   MiniRedisClient [--line] [--user name] [host] [port]
//
// With --user it logs in first (AUTH): the password comes from the
// MINIREDIS_PASSWORD environment variable or, interactively, from a prompt
// that does not echo; it is never accepted as an argument, where other users
// of the machine could see it. AUTH, WHOAMI, LOGOUT and the user commands
// can also be typed at the prompt (docs/security.md).
//
// By default it speaks RESP to port 6381. With --line it speaks the older
// line protocol to port 6380 instead. Either way it reads one command per
// line from standard input, sends it and prints the reply exactly as the
// native CLI would. Errors are printed with an "Error: " prefix. QUIT or
// EXIT ends the session (and the program); so does end of input.
// Works with piped input too: printf 'SET a 1\nGET a\n' | MiniRedisClient
//
// Commands are typed as at the CLI prompt and checked by the same Parser
// before anything is sent (SET takes the rest of the line as its value).
// Over RESP they are then sent as separate arguments, so the server never
// re-splits them. Values that cannot be typed on one line (line breaks,
// arbitrary bytes) need the client library (client/Client.hpp).

#include <cctype>
#include <charconv>
#include <cstdio>
#include <exception>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "client/Client.hpp"
#include "net/LineProtocol.hpp"
#include "net/TcpClient.hpp"
#include "net/TcpServerConfig.hpp"
#include "parser/CommandTable.hpp"
#include "parser/Parser.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#define MINIREDIS_ISATTY(fd) _isatty(fd)
#define MINIREDIS_FILENO(file) _fileno(file)
#else
#include <termios.h>
#include <unistd.h>
#define MINIREDIS_ISATTY(fd) isatty(fd)
#define MINIREDIS_FILENO(file) fileno(file)
#endif

#include <cstdlib>

namespace {

using miniredis::client::Reply;

constexpr const char* kUsage =
    "Usage: MiniRedisClient [--line] [--user name] [host] [port]\n"
    "  --user name  log in first; the password is read from MINIREDIS_PASSWORD or a prompt\n";

// The security commands are not data commands, so the local Parser does
// not know them: they are split at spaces and sent as they are.
std::optional<std::vector<std::string>> securityCommand(const std::string& line)
{
    std::vector<std::string> words;
    std::size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
            ++i;
        }
        const std::size_t start = i;
        while (i < line.size() && line[i] != ' ' && line[i] != '\t') {
            ++i;
        }
        if (i > start) {
            words.push_back(line.substr(start, i - start));
        }
    }
    if (words.empty()) {
        return std::nullopt;
    }
    std::string name = words.front();
    for (char& c : name) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    for (const char* known : {"AUTH", "WHOAMI", "LOGOUT", "USERS", "USERADD", "USERDEL", "USERROLE", "PASSWD"}) {
        if (name == known) {
            words.front() = name;
            return words;
        }
    }
    return std::nullopt;
}

// Reads a password from the terminal without echoing it.
std::optional<std::string> promptPassword(const std::string& user)
{
    std::cerr << "Password for " << user << ": " << std::flush;
    std::string password;
#ifdef _WIN32
    const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    const bool console = GetConsoleMode(input, &mode) != 0;
    if (console) {
        SetConsoleMode(input, mode & ~static_cast<DWORD>(ENABLE_ECHO_INPUT));
    }
    const bool read = static_cast<bool>(std::getline(std::cin, password));
    if (console) {
        SetConsoleMode(input, mode);
    }
#else
    termios saved{};
    const bool terminal = tcgetattr(STDIN_FILENO, &saved) == 0;
    if (terminal) {
        termios quiet = saved;
        quiet.c_lflag &= ~static_cast<tcflag_t>(ECHO);
        tcsetattr(STDIN_FILENO, TCSANOW, &quiet);
    }
    const bool read = static_cast<bool>(std::getline(std::cin, password));
    if (terminal) {
        tcsetattr(STDIN_FILENO, TCSANOW, &saved);
    }
#endif
    std::cerr << '\n';
    if (!read) {
        return std::nullopt;
    }
    if (!password.empty() && password.back() == '\r') {
        password.pop_back();
    }
    return password;
}

// The password for --user, or nullopt (with a message) if there is none.
std::optional<std::string> passwordFor(const std::string& user, bool interactive)
{
    if (const char* fromEnvironment = std::getenv("MINIREDIS_PASSWORD")) {
        return std::string(fromEnvironment);
    }
    if (!interactive) {
        std::cerr << "MiniRedisClient: --user needs MINIREDIS_PASSWORD when input is not a terminal\n";
        return std::nullopt;
    }
    return promptPassword(user);
}

std::optional<std::uint16_t> parsePort(const std::string& text)
{
    unsigned value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || error != std::errc{} || end != text.data() + text.size() || value == 0 ||
        value > std::numeric_limits<std::uint16_t>::max()) {
        return std::nullopt;
    }
    return static_cast<std::uint16_t>(value);
}

bool readCommand(const std::string& prompt, bool interactive, std::string& line)
{
    if (interactive) {
        std::cout << prompt << std::flush;
    }
    if (!std::getline(std::cin, line)) {
        return false; // end of input
    }
    if (!line.empty() && line.back() == '\r') {
        line.pop_back();
    }
    return true;
}

// The line protocol, as before.
int runLine(const std::string& host, std::uint16_t port, bool interactive, const std::optional<std::string>& user,
            const std::optional<std::string>& password)
{
    miniredis::net::TcpClient client(host, port);
    if (user) {
        if (password->find_first_of(" \t\r\n") != std::string::npos) {
            std::cerr << "MiniRedisClient: the line protocol cannot send a password with spaces; use RESP\n";
            return 1;
        }
        const miniredis::net::Response response = client.request("AUTH " + *user + " " + *password);
        if (response.status != miniredis::net::ResponseStatus::Ok) {
            std::cerr << "MiniRedisClient: login failed: " << response.payload << '\n';
            return 1;
        }
    }
    if (interactive) {
        std::cout << "Connected to MiniRedis at " << host << ':' << port
                  << " (line protocol). Type HELP for commands, QUIT to leave." << std::endl;
    }
    const std::string prompt = host + ':' + std::to_string(port) + "> ";
    std::string line;
    while (readCommand(prompt, interactive, line)) {
        if (line.find('\r') != std::string::npos) {
            // TcpClient::request refuses it (it could be read as a line end).
            std::cout << "Error: a command cannot contain a carriage return" << std::endl;
            continue;
        }
        const miniredis::net::Response response = client.request(line);
        if (response.status == miniredis::net::ResponseStatus::Error) {
            std::cout << "Error: ";
        }
        std::cout << response.payload << std::endl;
        if (response.status == miniredis::net::ResponseStatus::Bye) {
            return 0;
        }
    }
    return 0;
}

void printReply(Reply reply)
{
    if (reply.type == Reply::Type::Error) {
        const std::string& text = reply.text;
        std::cout << "Error: " << (text.rfind("ERR ", 0) == 0 ? text.substr(4) : text) << std::endl;
    } else {
        std::cout << miniredis::processor::renderReply(std::move(reply)) << std::endl;
    }
}

int runResp(const std::string& host, std::uint16_t port, bool interactive, const std::optional<std::string>& user,
            const std::optional<std::string>& password)
{
    using miniredis::parser::Command;
    using miniredis::parser::CommandType;
    using miniredis::parser::ParseError;

    miniredis::client::Client client(host, port);
    if (user) {
        const Reply reply = client.execute({"AUTH", *user, *password});
        if (reply.type == Reply::Type::Error) {
            std::cerr << "MiniRedisClient: login failed: " << reply.text << '\n';
            return 1;
        }
    }
    if (interactive) {
        std::cout << "Connected to MiniRedis at " << host << ':' << port
                  << " (RESP). Type HELP for commands, QUIT to leave." << std::endl;
    }
    const miniredis::parser::Parser parser;
    const std::string prompt = host + ':' + std::to_string(port) + "> ";
    std::string line;
    while (readCommand(prompt, interactive, line)) {
        if (auto words = securityCommand(line)) {
            printReply(client.execute(*words));
            continue;
        }
        const auto parsed = parser.parse(line);
        if (const auto* error = std::get_if<ParseError>(&parsed)) {
            std::cout << "Error: " << error->message << std::endl;
            continue;
        }
        const Command& command = std::get<Command>(parsed);
        if (command.type == CommandType::QUIT || command.type == CommandType::EXIT) {
            client.quit();
            std::cout << (command.type == CommandType::QUIT ? "Session closed." : "Exiting MiniRedis.") << std::endl;
            return 0;
        }
        std::vector<std::string> arguments;
        arguments.reserve(command.arguments.size() + 1);
        arguments.emplace_back(miniredis::parser::findCommand(command.type)->name);
        arguments.insert(arguments.end(), command.arguments.begin(), command.arguments.end());

        printReply(client.execute(arguments));
    }
    return 0;
}

} // namespace

int main(int argc, char* argv[])
{
    std::vector<std::string> args(argv + 1, argv + argc);
    bool line = false;
    std::optional<std::string> user;
    while (!args.empty() && (args.front() == "--line" || args.front() == "--user")) {
        if (args.front() == "--line") {
            line = true;
            args.erase(args.begin());
            continue;
        }
        if (args.size() < 2 || args[1].empty()) {
            std::cerr << kUsage;
            return 2;
        }
        user = args[1];
        args.erase(args.begin(), args.begin() + 2);
    }
    if (args.size() > 2 || (!args.empty() && args.front().rfind("--", 0) == 0)) {
        std::cerr << kUsage;
        return 2;
    }
    const std::string host = !args.empty() ? args[0] : "127.0.0.1";
    std::uint16_t port = line ? std::uint16_t{6380} : miniredis::net::kDefaultRespPort;
    if (args.size() == 2) {
        const auto parsed = parsePort(args[1]);
        if (!parsed) {
            std::cerr << "MiniRedisClient: invalid port '" << args[1] << "'\n";
            return 2;
        }
        port = *parsed;
    }

    const bool interactive = MINIREDIS_ISATTY(MINIREDIS_FILENO(stdin)) != 0;
    std::optional<std::string> password;
    if (user) {
        password = passwordFor(*user, interactive);
        if (!password) {
            return 2;
        }
    }
    try {
        return line ? runLine(host, port, interactive, user, password)
                    : runResp(host, port, interactive, user, password);
    } catch (const std::exception& error) {
        std::cerr << "MiniRedisClient: " << error.what() << '\n';
        return 1;
    }
}
