#include "log/Logger.hpp"

#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iostream>
#include <system_error>
#include <utility>

namespace miniredis::log {

namespace {

std::tm utcTime(std::time_t seconds)
{
    std::tm result{};
#ifdef _WIN32
    gmtime_s(&result, &seconds);
#else
    gmtime_r(&seconds, &result);
#endif
    return result;
}

char lowerAscii(char c)
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

// A small, stable number per thread, in the order threads first log.
unsigned threadNumber()
{
    static std::atomic<unsigned> next{1};
    thread_local const unsigned number = next.fetch_add(1, std::memory_order_relaxed);
    return number;
}

} // namespace

// The log file: appends, rotates by size, and survives failures (records
// then go to standard error only; reopening is retried every 30 s).
// Used under the Logger's mutex only.
class RotatingFile {
public:
    RotatingFile(std::filesystem::path path, std::uint64_t maxBytes, unsigned maxFiles)
        : path_(std::move(path)), maxBytes_(maxBytes), maxFiles_(maxFiles)
    {
    }

    // "" or why the file cannot be opened.
    std::string open()
    {
        stream_.close();
        stream_.clear();
        std::error_code error;
        if (path_.has_parent_path()) {
            std::filesystem::create_directories(path_.parent_path(), error);
        }
        stream_.open(path_, std::ios::binary | std::ios::app);
        if (!stream_) {
            failedAt_ = std::chrono::steady_clock::now();
            return "cannot open log file " + path_.string();
        }
        const auto size = std::filesystem::file_size(path_, error);
        size_ = error ? 0 : size;
        failedAt_.reset();
        return "";
    }

    // Writes one line. Returns "" or a problem to report (once per failure).
    std::string write(const std::string& line)
    {
        if (!stream_.is_open()) {
            if (!failedAt_ || std::chrono::steady_clock::now() - *failedAt_ < std::chrono::seconds(30)) {
                return "";
            }
            if (std::string problem = open(); !problem.empty()) {
                return "";
            }
        }
        const std::uint64_t bytes = line.size() + 1;
        if (size_ > 0 && size_ + bytes > maxBytes_) {
            if (std::string problem = rotate(); !problem.empty()) {
                return problem;
            }
        }
        stream_ << line << '\n';
        stream_.flush();
        if (!stream_) {
            stream_.close();
            failedAt_ = std::chrono::steady_clock::now();
            return "cannot write log file " + path_.string() + " (disk full?); logging to standard error only";
        }
        size_ += bytes;
        return "";
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path numbered(unsigned n) const
    {
        return std::filesystem::path(path_.string() + "." + std::to_string(n));
    }

    std::string rotate()
    {
        stream_.close();
        std::error_code error;
        std::filesystem::remove(numbered(maxFiles_), error);
        for (unsigned n = maxFiles_; n > 1; --n) {
            if (std::filesystem::exists(numbered(n - 1), error)) {
                std::filesystem::rename(numbered(n - 1), numbered(n), error);
            }
        }
        std::filesystem::rename(path_, numbered(1), error);
        std::string problem;
        if (error) {
            // Keep writing to the same file rather than losing records.
            problem = "cannot rotate log file " + path_.string() + ": " + error.message();
        }
        if (std::string opened = open(); !opened.empty()) {
            return opened + "; logging to standard error only";
        }
        if (!problem.empty()) {
            size_ = 0; // do not retry the rotation on every record
        }
        return problem;
    }

    std::filesystem::path path_;
    std::uint64_t maxBytes_;
    unsigned maxFiles_;
    std::ofstream stream_;
    std::uint64_t size_ = 0;
    std::optional<std::chrono::steady_clock::time_point> failedAt_;
};

std::string_view levelName(Level level) noexcept
{
    switch (level) {
    case Level::Debug: return "DEBUG";
    case Level::Info: return "INFO";
    case Level::Warning: return "WARNING";
    case Level::Error: return "ERROR";
    case Level::Fatal: return "FATAL";
    }
    return "UNKNOWN";
}

std::optional<Level> parseLevel(std::string_view text)
{
    std::string lower;
    for (const char c : text) {
        lower += lowerAscii(c);
    }
    if (lower == "debug") {
        return Level::Debug;
    }
    if (lower == "info") {
        return Level::Info;
    }
    if (lower == "warning" || lower == "warn") {
        return Level::Warning;
    }
    if (lower == "error") {
        return Level::Error;
    }
    if (lower == "fatal") {
        return Level::Fatal;
    }
    return std::nullopt;
}

std::string redactSecrets(std::string_view message)
{
    static constexpr std::string_view kKeywords[] = {"password", "passwd", "secret", "token", "api_key",
                                                     "apikey", "authorization", "cookie", "session"};
    std::string lowered(message);
    for (char& c : lowered) {
        c = lowerAscii(c);
    }
    std::string out;
    out.reserve(message.size());
    std::size_t i = 0;
    while (i < message.size()) {
        bool masked = false;
        for (const std::string_view keyword : kKeywords) {
            if (lowered.compare(i, keyword.size(), keyword) != 0) {
                continue;
            }
            // The keyword, perhaps as part of a longer name ("password_hash",
            // "tokenId"), optional spaces, then '=' or ':'.
            std::size_t j = i + keyword.size();
            while (j < message.size() && j - i < keyword.size() + 16 &&
                   (message[j] == '_' || std::isalnum(static_cast<unsigned char>(message[j])) != 0)) {
                ++j;
            }
            while (j < message.size() && message[j] == ' ') {
                ++j;
            }
            if (j >= message.size() || (message[j] != '=' && message[j] != ':')) {
                break;
            }
            ++j;
            while (j < message.size() && message[j] == ' ') {
                ++j;
            }
            // "Authorization: Bearer xyz": skip the scheme word.
            if (lowered.compare(j, 7, "bearer ") == 0 || lowered.compare(j, 6, "basic ") == 0) {
                j = message.find(' ', j) + 1;
            }
            std::size_t end = j;
            const bool quoted = end < message.size() && (message[end] == '"' || message[end] == '\'');
            if (quoted) {
                const char quote = message[end];
                end = message.find(quote, end + 1);
                end = end == std::string_view::npos ? message.size() : end + 1;
            } else {
                while (end < message.size() && message[end] != ' ' && message[end] != ',' && message[end] != ';' &&
                       message[end] != '&') {
                    ++end;
                }
            }
            if (end == j) {
                break;
            }
            out.append(message.substr(i, j - i));
            out += "***";
            i = end;
            masked = true;
            break;
        }
        if (!masked) {
            out += message[i];
            ++i;
        }
    }
    return out;
}

std::string formatRecord(Level level, std::string_view component, std::string_view message)
{
    const auto now = std::chrono::system_clock::now();
    const auto sinceEpoch = now.time_since_epoch();
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(sinceEpoch);
    const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(sinceEpoch - seconds).count();
    const std::tm utc = utcTime(std::chrono::system_clock::to_time_t(std::chrono::system_clock::time_point(seconds)));
    // Sized for any int values (GCC checks the worst case), not just real dates.
    std::array<char, 96> stamp{};
    std::snprintf(stamp.data(), stamp.size(), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", utc.tm_year + 1900,
                  utc.tm_mon + 1, utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec, static_cast<int>(millis));
    std::string line;
    line.reserve(48 + component.size() + message.size());
    line += stamp.data();
    line += ' ';
    line += levelName(level);
    line += " [";
    line += component;
    line += "] (thread ";
    line += std::to_string(threadNumber());
    line += ") ";
    // A message is one line: embedded line breaks would let a record forge
    // another. Secrets are masked.
    for (const char c : redactSecrets(message)) {
        line += (c == '\n' || c == '\r') ? ' ' : c;
    }
    return line;
}

std::string printable(std::string_view text, std::size_t maxBytes)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    const std::size_t kept = text.size() < maxBytes ? text.size() : maxBytes;
    for (std::size_t i = 0; i < kept; ++i) {
        const auto byte = static_cast<unsigned char>(text[i]);
        if (byte >= 0x20 && byte < 0x7f && byte != '\\') {
            out += static_cast<char>(byte);
        } else {
            out += "\\x";
            out += kHex[byte >> 4];
            out += kHex[byte & 0x0f];
        }
    }
    if (kept < text.size()) {
        out += "...";
    }
    return out;
}

Logger::Logger() : level_(static_cast<int>(Level::Info)), counts_{} {}

Logger::~Logger() = default;

void Logger::setSink(Sink sink)
{
    const std::lock_guard lock(mutex_);
    sink_ = std::move(sink);
}

void Logger::setConsole(bool enabled)
{
    const std::lock_guard lock(mutex_);
    console_ = enabled;
}

std::string Logger::openFile(const std::filesystem::path& path, std::uint64_t maxBytes, unsigned maxFiles)
{
    auto file = std::make_unique<RotatingFile>(path, maxBytes, maxFiles == 0 ? 1 : maxFiles);
    std::string problem = file->open();
    const std::lock_guard lock(mutex_);
    file_ = std::move(file); // kept even if it failed: retried later
    return problem;
}

void Logger::closeFile()
{
    const std::lock_guard lock(mutex_);
    file_.reset();
}

std::optional<std::filesystem::path> Logger::filePath() const
{
    const std::lock_guard lock(mutex_);
    if (!file_) {
        return std::nullopt;
    }
    return file_->path();
}

void Logger::writeOutputs(const std::string& line)
{
    // Called with mutex_ held.
    if (sink_) {
        sink_(line);
        return;
    }
    std::string problem;
    if (file_) {
        problem = file_->write(line);
    }
    // Standard error also takes the records the file could not. Each
    // record goes out in one write, so it stays whole even next to output
    // that does not go through this class.
    if (console_ || (file_ && !problem.empty()) || !file_) {
        std::string text = line + '\n';
        if (!problem.empty()) {
            text += formatRecord(Level::Error, "log", problem) + '\n';
            counts_[static_cast<int>(Level::Error)].fetch_add(1, std::memory_order_relaxed);
        }
        std::cerr.write(text.data(), static_cast<std::streamsize>(text.size()));
        std::cerr.flush();
    }
}

void Logger::print(std::string_view text)
{
    const std::lock_guard lock(mutex_);
    std::cout.write(text.data(), static_cast<std::streamsize>(text.size()));
    std::cout.flush();
}

void Logger::write(Level level, std::string_view component, std::string_view message)
{
    if (!enabled(level)) {
        return;
    }
    counts_[static_cast<int>(level)].fetch_add(1, std::memory_order_relaxed);
    const std::lock_guard lock(mutex_);
    try {
        writeOutputs(formatRecord(level, component, message));
    } catch (...) {
        // Logging must never take the server down.
    }
}

std::size_t Logger::count(Level level) const noexcept
{
    return counts_[static_cast<int>(level)].load(std::memory_order_relaxed);
}

std::string configureFromEnvironment(const std::function<std::optional<std::string>(const std::string&)>& lookup)
{
    const std::optional<std::string> value = lookup("MINIREDIS_LOG_LEVEL");
    if (!value) {
        return "";
    }
    const std::optional<Level> level = parseLevel(*value);
    if (!level) {
        return "MINIREDIS_LOG_LEVEL: expected debug, info, warning, error or fatal, got \x27" + printable(*value) +
               "\x27";
    }
    logger().setLevel(*level);
    return "";
}

Logger& logger()
{
    static Logger instance;
    return instance;
}

} // namespace miniredis::log
