// Tests for the structured logger (log/Logger.hpp): record format, levels,
// thresholds, sinks, concurrency, sanitising and configuration.

#include "log/Logger.hpp"

#include "support/TestHarness.hpp"

#include <filesystem>
#include <fstream>
#include <map>
#include <stdexcept>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace miniredis::log;

namespace {

// Captures records from the process-wide logger for one test, and restores
// the defaults afterwards.
struct Capture {
    Capture()
    {
        logger().setSink([this](std::string_view line) { lines.emplace_back(line); });
    }
    ~Capture()
    {
        logger().setSink({});
        logger().setLevel(Level::Info);
    }
    std::vector<std::string> lines;
};

bool isDigit(char c)
{
    return c >= '0' && c <= '9';
}

void recordFormat()
{
    const std::string line = formatRecord(Level::Warning, "tcp/resp", "Connection limit reached");
    // 2026-12-22T10:15:30.123Z WARNING [tcp/resp] Connection limit reached
    CHECK(line.size() > 25);
    const std::string stamp = line.substr(0, 24);
    CHECK(isDigit(stamp[0]) && isDigit(stamp[3]) && stamp[4] == '-' && stamp[7] == '-' && stamp[10] == 'T' &&
          stamp[13] == ':' && stamp[16] == ':' && stamp[19] == '.' && stamp[23] == 'Z');
    const std::string rest = line.substr(24);
    CHECK(rest.rfind(" WARNING [tcp/resp] (thread ", 0) == 0);
    CHECK(rest.size() > 30 && rest.substr(rest.size() - 26) == ") Connection limit reached");
    // The same thread always gets the same number; another thread another.
    const auto threadOf = [](const std::string& record) {
        const std::size_t open = record.find("(thread ");
        return record.substr(open, record.find(')', open) - open);
    };
    const std::string mine = threadOf(line);
    CHECK(threadOf(formatRecord(Level::Info, "x", "y")) == mine);
    std::string other;
    std::thread([&] { other = threadOf(formatRecord(Level::Info, "x", "y")); }).join();
    CHECK(other != mine);
}

void messagesStayOnOneLine()
{
    const std::string line = formatRecord(Level::Info, "x", "first\nINFO [forged] second\r");
    CHECK(line.find('\n') == std::string::npos);
    CHECK(line.find('\r') == std::string::npos);
}

void levelsAndThreshold()
{
    Capture capture;
    logger().setLevel(Level::Warning);
    CHECK(!logger().enabled(Level::Debug));
    CHECK(!logger().enabled(Level::Info));
    CHECK(logger().enabled(Level::Warning));
    debug("c", "dropped");
    info("c", "dropped");
    warning("c", "kept warning");
    error("c", "kept error");
    CHECK(capture.lines.size() == 2);
    CHECK(capture.lines.at(0).find("WARNING [c] (thread ") != std::string::npos);
    CHECK(capture.lines.at(0).find(") kept warning") != std::string::npos);
    CHECK(capture.lines.at(1).find("ERROR [c] (thread ") != std::string::npos);
    logger().setLevel(Level::Debug);
    debug("c", "now kept");
    CHECK(capture.lines.size() == 3);
    CHECK(levelName(Level::Debug) == "DEBUG" && levelName(Level::Info) == "INFO");
}

void countsPerLevel()
{
    Capture capture;
    const std::size_t before = logger().count(Level::Error);
    error("c", "one");
    error("c", "two");
    CHECK(logger().count(Level::Error) == before + 2);
}

void concurrentRecordsNeverInterleave()
{
    Capture capture;
    constexpr int kThreads = 8;
    constexpr int kRecords = 1000;
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([t] {
            for (int i = 0; i < kRecords; ++i) {
                info("thread" + std::to_string(t), "record " + std::to_string(i) + " end");
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    CHECK(capture.lines.size() == static_cast<std::size_t>(kThreads * kRecords));
    bool intact = true;
    std::map<std::string, int> perThread;
    for (const std::string& line : capture.lines) {
        intact = intact && line.size() > 4 && line.compare(line.size() - 4, 4, " end") == 0 &&
                 line.find("INFO [thread") != std::string::npos;
        const std::size_t open = line.find('[');
        const std::size_t close = line.find(']');
        ++perThread[line.substr(open + 1, close - open - 1)];
    }
    CHECK(intact);
    CHECK(perThread.size() == static_cast<std::size_t>(kThreads));
    for (const auto& [name, count] : perThread) {
        CHECK(count == kRecords);
    }
}

void throwingSinkIsContained()
{
    Capture capture;
    logger().setSink([](std::string_view) { throw std::runtime_error("disk full"); });
    error("c", "must not throw"); // the exception stays inside the logger
    logger().setSink({});
}

void printableEscapesAndTruncates()
{
    CHECK(printable("plain text") == "plain text");
    CHECK(printable(std::string("a\0b\r\n\xff\\", 7)) == "a\\x00b\\x0d\\x0a\\xff\\x5c");
    CHECK(printable(std::string(100, 'k'), 10) == std::string(10, 'k') + "...");
    CHECK(printable("") == "");
}

void parseAndConfigureLevel()
{
    CHECK(parseLevel("debug") == Level::Debug);
    CHECK(parseLevel("INFO") == Level::Info);
    CHECK(parseLevel("Warn") == Level::Warning);
    CHECK(parseLevel("warning") == Level::Warning);
    CHECK(parseLevel("ERROR") == Level::Error);
    CHECK(parseLevel("Fatal") == Level::Fatal);
    CHECK(!parseLevel("verbose"));
    CHECK(!parseLevel(""));

    Capture capture;
    std::map<std::string, std::string> variables;
    const auto lookup = [&](const std::string& name) -> std::optional<std::string> {
        const auto it = variables.find(name);
        return it == variables.end() ? std::nullopt : std::optional<std::string>(it->second);
    };
    CHECK(configureFromEnvironment(lookup).empty());
    CHECK(logger().level() == Level::Info);
    variables["MINIREDIS_LOG_LEVEL"] = "error";
    CHECK(configureFromEnvironment(lookup).empty());
    CHECK(logger().level() == Level::Error);
    variables["MINIREDIS_LOG_LEVEL"] = "loud\n";
    const std::string message = configureFromEnvironment(lookup);
    CHECK(message.find("MINIREDIS_LOG_LEVEL") != std::string::npos);
    CHECK(message.find('\n') == std::string::npos);
    CHECK(logger().level() == Level::Error); // unchanged by an invalid value
}

void secretsAreRedacted()
{
    CHECK(redactSecrets("login password=hunter2 ok") == "login password=*** ok");
    CHECK(redactSecrets("PASSWORD: hunter2") == "PASSWORD: ***");
    CHECK(redactSecrets("token = abc.def, next") == "token = ***, next");
    CHECK(redactSecrets("Authorization: Bearer eyJhbGc") == "Authorization: Bearer ***");
    CHECK(redactSecrets("api_key=1&user=me") == "api_key=***&user=me");
    CHECK(redactSecrets("password_hash=\"$argon2id$v=19\" done") == "password_hash=*** done");
    CHECK(redactSecrets("Cookie: session=abc; theme=dark") == "Cookie: ***; theme=dark");
    // No separator: nothing to mask.
    CHECK(redactSecrets("password reset requested") == "password reset requested");
    CHECK(redactSecrets("Session closed.") == "Session closed.");
    // Every record is redacted.
    CHECK(formatRecord(Level::Info, "auth", "secret=s3cr3t").find("s3cr3t") == std::string::npos);
}

void fatalAndErrorWithCause()
{
    Capture capture;
    logger().setLevel(Level::Error);
    fatal("main", "cannot start");
    error("persistence", "write failed", std::runtime_error("No space left on device"));
    CHECK(capture.lines.size() == 2);
    CHECK(capture.lines.at(0).find("FATAL [main]") != std::string::npos);
    CHECK(capture.lines.at(1).find(") write failed: No space left on device") != std::string::npos);
    CHECK(levelName(Level::Fatal) == "FATAL");
}

std::filesystem::path freshLogDirectory(const std::string& name)
{
    const auto directory = std::filesystem::temp_directory_path() / ("miniredis_log_" + name);
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
    return directory;
}

std::size_t lineCount(const std::filesystem::path& path)
{
    std::ifstream in(path);
    std::size_t lines = 0;
    for (std::string line; std::getline(in, line);) {
        ++lines;
    }
    return lines;
}

void fileOutputRotatesBySize()
{
    const auto directory = freshLogDirectory("rotation");
    const auto path = directory / "nested" / "miniredis.log";
    logger().setConsole(false);
    CHECK(logger().openFile(path, 4096, 2).empty());
    CHECK(logger().filePath() == std::optional<std::filesystem::path>(path));
    for (int i = 0; i < 200; ++i) {
        info("rotation", "record " + std::to_string(i) + " " + std::string(40, 'x'));
    }
    logger().closeFile();
    logger().setConsole(true);
    namespace fs = std::filesystem;
    CHECK(fs::exists(path));
    CHECK(fs::exists(fs::path(path.string() + ".1")));
    CHECK(fs::exists(fs::path(path.string() + ".2")));
    CHECK(!fs::exists(fs::path(path.string() + ".3"))); // only max_files kept
    for (const auto& file : {path, fs::path(path.string() + ".1"), fs::path(path.string() + ".2")}) {
        CHECK(fs::file_size(file) <= 4096);
    }
    // The newest records are in the current file, whole lines only.
    std::ifstream in(path);
    std::string last;
    for (std::string line; std::getline(in, line);) {
        CHECK(line.find("INFO [rotation]") != std::string::npos);
        last = line;
    }
    CHECK(last.find("record 199 ") != std::string::npos);
    CHECK(lineCount(path) + lineCount(fs::path(path.string() + ".1")) + lineCount(fs::path(path.string() + ".2")) <
          200);
}

void unwritableFileFallsBackToConsole()
{
    const auto directory = freshLogDirectory("unwritable");
    std::filesystem::create_directories(directory);
    // A directory where the file should be: it cannot be opened.
    const auto path = directory / "is-a-directory";
    std::filesystem::create_directories(path);
    const std::string problem = logger().openFile(path, 1 << 20, 3);
    CHECK(problem.find("cannot open log file") != std::string::npos);
    info("fallback", "still logged"); // goes to standard error; must not throw
    logger().closeFile();
    CHECK(!logger().filePath().has_value());
}

} // namespace

int main()
{
    return miniredis::testing::runTests({
        {"secrets are redacted", secretsAreRedacted},
        {"fatal, and errors with their cause", fatalAndErrorWithCause},
        {"file output rotates by size", fileOutputRotatesBySize},
        {"an unwritable file falls back to the console", unwritableFileFallsBackToConsole},
        {"record format", recordFormat},
        {"messages stay on one line", messagesStayOnOneLine},
        {"levels and threshold", levelsAndThreshold},
        {"counts per level", countsPerLevel},
        {"concurrent records never interleave", concurrentRecordsNeverInterleave},
        {"a throwing sink is contained", throwingSinkIsContained},
        {"printable escapes and truncates", printableEscapesAndTruncates},
        {"parse and configure the level", parseAndConfigureLevel},
    });
}
