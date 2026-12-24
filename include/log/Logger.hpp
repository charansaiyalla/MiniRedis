#pragma once

// Structured, thread-safe logging for MiniRedis (docs/configuration.md#6-logging).
//
// One record per line:
//
//   2026-12-22T10:15:30.123Z WARNING [tcp] (thread 3) Connection limit reached (1024 connections); refusing clients
//
// i.e. UTC timestamp with milliseconds, severity, component, the thread that
// wrote it (a small number, 1 for the first thread that logged), message.
// Records below the threshold are dropped before any formatting, so a
// disabled DEBUG call costs one relaxed atomic load: call sites on hot paths
// check enabled() before building a message.
//
// Outputs: standard error (on by default) and an optional file, rotated by
// size (file, file.1, file.2, ...). If the file cannot be written, records
// still reach standard error and the file is retried every 30 seconds;
// logging never throws and never stops the program.
//
// What is never logged: command arguments, keys and values (they may be
// binary or sensitive), and secrets: every message passes through
// redactSecrets(), which masks "password=...", "token: ..." and the like.
// Messages that must include client-supplied text pass it through
// printable(), which truncates it and escapes control and non-ASCII bytes.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace miniredis::log {

enum class Level { Debug = 0, Info = 1, Warning = 2, Error = 3, Fatal = 4 };

[[nodiscard]] std::string_view levelName(Level level) noexcept;
// Accepts debug, info, warning (or warn), error, fatal, in any case.
[[nodiscard]] std::optional<Level> parseLevel(std::string_view text);

// Receives one complete, formatted record (without the trailing newline).
using Sink = std::function<void(std::string_view line)>;

class RotatingFile; // defined in Logger.cpp

class Logger {
public:
    Logger();
    ~Logger();

    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    void setLevel(Level level) noexcept { level_.store(static_cast<int>(level), std::memory_order_relaxed); }
    [[nodiscard]] Level level() const noexcept { return static_cast<Level>(level_.load(std::memory_order_relaxed)); }
    [[nodiscard]] bool enabled(Level level) const noexcept
    {
        return static_cast<int>(level) >= level_.load(std::memory_order_relaxed);
    }

    // Replaces both outputs with `sink` (tests); an empty function restores
    // the configured outputs. Records are written under a mutex, so outputs
    // never run concurrently and lines never interleave.
    void setSink(Sink sink);

    // Standard error on or off.
    void setConsole(bool enabled);
    // Writes records to `path` as well, appending, and renames it to
    // path.1 (path.1 to path.2, ...) before it would grow past maxBytes,
    // keeping maxFiles old files. Returns "" or why the file cannot be
    // opened (records then go to standard error only, and the file is
    // retried every 30 seconds). Replaces any file opened before.
    [[nodiscard]] std::string openFile(const std::filesystem::path& path, std::uint64_t maxBytes, unsigned maxFiles);
    void closeFile();
    // The log file in use, if any.
    [[nodiscard]] std::optional<std::filesystem::path> filePath() const;

    void write(Level level, std::string_view component, std::string_view message);

    // Writes `text` to standard output in one piece and flushes it, under
    // the same mutex as the records, so a record written by another thread
    // never lands in the middle of it (start-up and shutdown messages).
    void print(std::string_view text);

    // Records written since start-up, per level (for health and tests).
    [[nodiscard]] std::size_t count(Level level) const noexcept;

private:
    void writeOutputs(const std::string& line);

    std::atomic<int> level_;
    mutable std::mutex mutex_; // serialises the outputs
    Sink sink_;
    bool console_ = true;
    std::unique_ptr<RotatingFile> file_;
    std::atomic<std::size_t> counts_[5];
};

// The process-wide logger.
[[nodiscard]] Logger& logger();

// Applies MINIREDIS_LOG_LEVEL (debug, info, warning, error, fatal; default
// info) to the process-wide logger. Returns "" or an error naming the
// variable. (The programs configure logging through config::applyLogging;
// this remains for code that only needs the level.)
[[nodiscard]] std::string configureFromEnvironment(
    const std::function<std::optional<std::string>(const std::string&)>& lookup);

// Formats one record (the message is redacted and kept on one line).
// Exposed for tests.
[[nodiscard]] std::string formatRecord(Level level, std::string_view component, std::string_view message);

// Masks the values of secrets in a message: after a keyword such as
// password, passwd, secret, token, api_key, apikey, authorization, cookie
// or session, followed by '=' or ':', the value (up to a space, ',', ';',
// '&' or quote) becomes "***". Case-insensitive.
[[nodiscard]] std::string redactSecrets(std::string_view message);

// Client-supplied text made safe for a log line: at most maxBytes bytes are
// kept (then "..."), and bytes outside printable ASCII are shown as \xNN.
[[nodiscard]] std::string printable(std::string_view text, std::size_t maxBytes = 64);

inline void debug(std::string_view component, std::string_view message)
{
    if (logger().enabled(Level::Debug)) {
        logger().write(Level::Debug, component, message);
    }
}
inline void info(std::string_view component, std::string_view message)
{
    if (logger().enabled(Level::Info)) {
        logger().write(Level::Info, component, message);
    }
}
inline void warning(std::string_view component, std::string_view message)
{
    if (logger().enabled(Level::Warning)) {
        logger().write(Level::Warning, component, message);
    }
}
inline void error(std::string_view component, std::string_view message)
{
    if (logger().enabled(Level::Error)) {
        logger().write(Level::Error, component, message);
    }
}
// An error with its cause: "message: <what()>".
inline void error(std::string_view component, std::string_view message, const std::exception& cause)
{
    if (logger().enabled(Level::Error)) {
        logger().write(Level::Error, component, std::string(message) + ": " + cause.what());
    }
}
// An error that ends the program (always written unless the level is above
// FATAL, which cannot be configured).
inline void fatal(std::string_view component, std::string_view message)
{
    logger().write(Level::Fatal, component, message);
}

// Standard output, never interleaved with log records (Logger::print).
inline void print(std::string_view text)
{
    logger().print(text);
}

} // namespace miniredis::log
