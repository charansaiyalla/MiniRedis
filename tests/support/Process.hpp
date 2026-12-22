#pragma once

// A child process for tests that need a real server executable: graceful
// shutdown on a signal, and crash/restart (persistence) tests.
//
//   ChildProcess server(path, {}, {{"MINIREDIS_TCP_PORT", "0"}}, logFile);
//   server.interrupt();          // Ctrl+Break (Windows) / SIGTERM (POSIX)
//   server.kill();               // TerminateProcess / SIGKILL: a crash
//   auto code = server.wait(10s);
//
// Standard output and standard error go to `outputFile`, so a test can read
// what the server printed (for example the port it chose). The destructor
// kills a child that is still running and waits for it: no test leaves a
// process behind.

#include <chrono>
#include <fstream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace miniredis::testing {

class ChildProcess {
public:
    using Environment = std::vector<std::pair<std::string, std::string>>;

    // inputFile, if not empty, becomes the child's standard input.
    ChildProcess(const std::string& executable, const std::vector<std::string>& arguments,
                 const Environment& environment, const std::string& outputFile, const std::string& inputFile = {})
    {
#ifdef _WIN32
        std::string commandLine = quote(executable);
        for (const std::string& argument : arguments) {
            commandLine += ' ' + quote(argument);
        }
        // The child's environment: ours, with the overrides replacing or
        // adding variables.
        std::vector<std::string> variables;
        if (LPCH block = GetEnvironmentStringsA()) {
            for (const char* entry = block; *entry != '\0'; entry += std::char_traits<char>::length(entry) + 1) {
                std::string text(entry);
                bool overridden = false;
                for (const auto& [name, value] : environment) {
                    overridden = overridden || (text.size() > name.size() && text.compare(0, name.size(), name) == 0 &&
                                                text[name.size()] == '=');
                }
                if (!overridden) {
                    variables.push_back(std::move(text));
                }
            }
            FreeEnvironmentStringsA(block);
        }
        for (const auto& [name, value] : environment) {
            variables.push_back(name + '=' + value);
        }
        std::string environmentBlock;
        for (const std::string& variable : variables) {
            environmentBlock += variable;
            environmentBlock += '\0';
        }
        environmentBlock += '\0';

        SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        HANDLE output = CreateFileA(outputFile.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (output == INVALID_HANDLE_VALUE) {
            throw std::runtime_error("cannot create " + outputFile);
        }
        HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
        HANDLE ownedInput = nullptr;
        if (!inputFile.empty()) {
            ownedInput = CreateFileA(inputFile.c_str(), GENERIC_READ, FILE_SHARE_READ, &inherit, OPEN_EXISTING,
                                     FILE_ATTRIBUTE_NORMAL, nullptr);
            if (ownedInput == INVALID_HANDLE_VALUE) {
                CloseHandle(output);
                throw std::runtime_error("cannot open " + inputFile);
            }
            input = ownedInput;
        }
        STARTUPINFOA startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = input;
        startup.hStdOutput = output;
        startup.hStdError = output;
        PROCESS_INFORMATION info{};
        // A new process group, so Ctrl+Break can be sent to the child alone.
        const BOOL created = CreateProcessA(nullptr, commandLine.data(), nullptr, nullptr, TRUE,
                                            CREATE_NEW_PROCESS_GROUP, environmentBlock.data(), nullptr, &startup, &info);
        CloseHandle(output);
        if (ownedInput != nullptr) {
            CloseHandle(ownedInput);
        }
        if (!created) {
            throw std::runtime_error("cannot start " + executable + " (error " + std::to_string(GetLastError()) + ")");
        }
        CloseHandle(info.hThread);
        process_ = info.hProcess;
        pid_ = info.dwProcessId;
#else
        pid_ = fork();
        if (pid_ < 0) {
            throw std::runtime_error("fork failed");
        }
        if (pid_ == 0) {
            for (const auto& [name, value] : environment) {
                setenv(name.c_str(), value.c_str(), 1);
            }
            const int fd = open(outputFile.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0644);
            if (fd >= 0) {
                dup2(fd, 1);
                dup2(fd, 2);
                close(fd);
            }
            if (!inputFile.empty()) {
                const int in = open(inputFile.c_str(), O_RDONLY);
                if (in < 0) {
                    _exit(126);
                }
                dup2(in, 0);
                close(in);
            }
            std::vector<char*> argv;
            argv.push_back(const_cast<char*>(executable.c_str()));
            for (const std::string& argument : arguments) {
                argv.push_back(const_cast<char*>(argument.c_str()));
            }
            argv.push_back(nullptr);
            execv(executable.c_str(), argv.data());
            _exit(127);
        }
#endif
    }

    ChildProcess(const ChildProcess&) = delete;
    ChildProcess& operator=(const ChildProcess&) = delete;

    ~ChildProcess()
    {
        if (!exitCode_) {
            kill();
            (void)wait(std::chrono::seconds(10));
        }
#ifdef _WIN32
        if (process_ != nullptr) {
            CloseHandle(process_);
        }
#endif
    }

    // Asks the child to shut down gracefully. Returns false if the signal
    // could not be delivered (on Windows: no shared console).
    bool interrupt()
    {
#ifdef _WIN32
        return GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, pid_) != 0;
#else
        return ::kill(pid_, SIGTERM) == 0;
#endif
    }

    // Ends the child at once, like a crash or a power cut for its memory.
    void kill()
    {
#ifdef _WIN32
        TerminateProcess(process_, 137);
#else
        ::kill(pid_, SIGKILL);
#endif
    }

    // Waits for the child to end; returns its exit code (POSIX: 128 + signal
    // if it was killed by one), or nullopt on timeout.
    std::optional<int> wait(std::chrono::milliseconds timeout)
    {
        if (exitCode_) {
            return exitCode_;
        }
#ifdef _WIN32
        if (WaitForSingleObject(process_, static_cast<DWORD>(timeout.count())) != WAIT_OBJECT_0) {
            return std::nullopt;
        }
        DWORD code = 0;
        GetExitCodeProcess(process_, &code);
        exitCode_ = static_cast<int>(code);
#else
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        for (;;) {
            int status = 0;
            const pid_t done = waitpid(pid_, &status, WNOHANG);
            if (done == pid_) {
                exitCode_ = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
                break;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                return std::nullopt;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
#endif
        return exitCode_;
    }

    [[nodiscard]] bool running() { return !wait(std::chrono::milliseconds(0)); }

private:
#ifdef _WIN32
    static std::string quote(const std::string& text)
    {
        return '"' + text + '"';
    }
    HANDLE process_ = nullptr;
    DWORD pid_ = 0;
#else
    pid_t pid_ = -1;
#endif
    std::optional<int> exitCode_;
};

// The whole content of a text file ("" if it cannot be read).
inline std::string readFile(const std::string& path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

// Waits until `path` contains `marker`; returns the content, or "" on timeout.
inline std::string waitForOutput(const std::string& path, const std::string& marker,
                                 std::chrono::milliseconds timeout = std::chrono::seconds(10))
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        std::string content = readFile(path);
        if (content.find(marker) != std::string::npos) {
            return content;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return "";
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

// The number after `prefix` + "host:" in `text`, e.g. the port in
// "listening on 127.0.0.1:50123"; 0 if absent.
inline unsigned portAfter(const std::string& text, const std::string& prefix)
{
    const std::size_t at = text.find(prefix);
    if (at == std::string::npos) {
        return 0;
    }
    const std::size_t colon = text.find(':', at + prefix.size());
    if (colon == std::string::npos) {
        return 0;
    }
    unsigned port = 0;
    for (std::size_t i = colon + 1; i < text.size() && text[i] >= '0' && text[i] <= '9'; ++i) {
        port = port * 10 + static_cast<unsigned>(text[i] - '0');
    }
    return port;
}

} // namespace miniredis::testing
