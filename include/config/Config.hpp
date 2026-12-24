#pragma once

// Central configuration for the MiniRedis executables (docs/configuration.md).
//
// Every setting is listed once, in settings(): its environment variable, its
// key in the configuration file, its command-line flag, which programs use
// it, and whether it can change while the server runs. A value is looked up
// in this order, the first one found winning:
//
//     command line  >  environment  >  configuration file  >  built-in default
//
// ConfigLoader collects the raw text values with where each came from;
// ConfigValidator turns them into typed settings, using the same parsers the
// modules always used (so a value means the same wherever it is written),
// checks the combinations (port conflicts, a writable data directory and
// log directory) and reports every problem at once, each naming where the
// bad value was set. Nothing falls back to a default silently.
//
// MiniRedisClient does not read server configuration: it takes its own
// command-line arguments only.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <chrono>
#include <functional>
#include <iosfwd>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "cluster/ClusterTypes.hpp"
#include "log/Logger.hpp"
#include "net/TcpServerConfig.hpp"
#include "persistence/PersistenceManager.hpp"
#include "security/Security.hpp"
#include "server/ServerConfig.hpp"

namespace miniredis::config {

// The programs that read server configuration.
enum class Program : unsigned {
    Cli = 1,        // MiniRedis (interactive)
    TcpServer = 2,  // MiniRedisTcpServer
    HttpServer = 4, // MiniRedisServer (HTTP + TCP + RESP)
};

[[nodiscard]] std::string_view programName(Program program) noexcept;

enum class Source { Default, File, Environment, CommandLine };

[[nodiscard]] std::string_view sourceName(Source source) noexcept;

struct SettingInfo {
    std::string_view variable;    // MINIREDIS_TCP_PORT (the canonical name)
    std::string_view fileKey;     // tcp.port
    std::string_view flag;        // --tcp-port
    std::string_view defaultText; // shown by --help and --print-config
    std::string_view description;
    unsigned programs;            // bitwise OR of Program values
    bool reloadable;              // applied on a reload without a restart
    bool secret = false;          // never printed or logged
};

// Every setting, grouped by subject.
[[nodiscard]] std::span<const SettingInfo> settings();
[[nodiscard]] const SettingInfo* findByVariable(std::string_view variable);
[[nodiscard]] const SettingInfo* findByFileKey(std::string_view key);
[[nodiscard]] const SettingInfo* findByFlag(std::string_view flag);
[[nodiscard]] bool usedBy(const SettingInfo& setting, Program program) noexcept;

// A value as given, with where it came from.
struct RawValue {
    std::string text;
    Source source = Source::Default;
    std::string origin; // "miniredis.conf:12", "environment", "command line (--tcp-port)"
};

// The raw values that were given (defaults are not stored: an absent
// variable means "use the module's default").
class RawConfig {
public:
    void set(std::string_view variable, RawValue value);
    void erase(std::string_view variable);
    [[nodiscard]] const RawValue* find(std::string_view variable) const;
    [[nodiscard]] std::optional<std::string> lookup(const std::string& variable) const;
    // A lookup function for the modules' parsers.
    [[nodiscard]] std::function<std::optional<std::string>(const std::string&)> lookupFunction() const;
    [[nodiscard]] const std::map<std::string, RawValue, std::less<>>& values() const noexcept { return values_; }

private:
    std::map<std::string, RawValue, std::less<>> values_;
};

using EnvironmentLookup = std::function<std::optional<std::string>(const std::string&)>;

// What the command line asked for besides settings.
struct CommandLine {
    std::optional<std::filesystem::path> configFile; // --config <path>
    bool help = false;                               // --help
    bool printConfig = false;                        // --print-config
    bool checkConfig = false;                        // --check-config
};

struct LoadResult {
    RawConfig raw;
    CommandLine commandLine;
    std::optional<std::filesystem::path> configFile; // the file actually read
    std::vector<std::string> errors;                 // empty on success
    std::vector<std::string> warnings;               // e.g. an unknown MINIREDIS_ variable
};

class ConfigLoader {
public:
    // `environment` looks a variable up (std::getenv in the programs);
    // `environmentNames` lists the MINIREDIS_* names present, to warn about
    // misspelt ones (may be empty). Arguments exclude the program name.
    ConfigLoader(Program program, EnvironmentLookup environment, std::vector<std::string> environmentNames = {});

    [[nodiscard]] LoadResult load(const std::vector<std::string>& arguments) const;

    // Parses configuration-file text into `raw` (exposed for tests).
    // `name` is used in messages ("miniredis.conf:3: ...").
    static void parseFile(std::string_view text, const std::string& name, Program program, RawConfig& raw,
                          std::vector<std::string>& errors, std::vector<std::string>& warnings);

private:
    Program program_;
    EnvironmentLookup environment_;
    std::vector<std::string> environmentNames_;
};

struct LogConfig {
    miniredis::log::Level level = miniredis::log::Level::Info;
    bool console = true;
    std::optional<std::filesystem::path> file;
    std::uint64_t maxFileBytes = 10ULL * 1024 * 1024;
    unsigned maxFiles = 5; // rotated files kept besides the current one
};

// The validated configuration of one program.
struct Config {
    Program program = Program::TcpServer;
    LogConfig log;
    std::optional<std::size_t> maxMemoryBytes;
    miniredis::persistence::PersistenceConfig persistence;
    // TCP and RESP servers (TcpServer, HttpServer).
    bool tcpEnabled = true;
    miniredis::net::TcpServerConfig tcp;
    bool respEnabled = true;
    miniredis::net::TcpServerConfig resp;
    // HTTP server (HttpServer).
    miniredis::server::ServerConfig http;
    // Authentication (TcpServer, HttpServer).
    miniredis::security::SecurityConfig security;
    // Metrics collection (TcpServer, HttpServer); see also http.metrics*.
    bool metricsEnabled = true;
    miniredis::cluster::ClusterConfig cluster; // servers only
    // The raw values, for --print-config and reload comparisons.
    RawConfig raw;
    std::optional<std::filesystem::path> configFile;
};

struct ValidationResult {
    std::optional<Config> config; // nullopt if there are errors
    std::vector<std::string> errors;
    // Valid but risky combinations (e.g. no authentication on a public
    // address).
    std::vector<std::string> warnings;
};

class ConfigValidator {
public:
    // checkFilesystem: create/verify the data and log directories (off for
    // --print-config and in unit tests that use fictitious paths).
    [[nodiscard]] static ValidationResult validate(Program program, const RawConfig& raw,
                                                   bool checkFilesystem = true);
};

// One setting of the effective configuration, for display (the HTTP
// server's /api/info). Secrets are "***".
struct SettingView {
    std::string key;      // file key, e.g. "tcp.port"
    std::string variable; // MINIREDIS_TCP_PORT
    std::string value;
    std::string source;   // "default", "set in the environment", ...
    std::string description;
    bool reloadable = false;
};
[[nodiscard]] std::vector<SettingView> settingViews(const Config& config);

// The effective configuration as text, one "variable = value  (source)"
// line per setting the program uses; secrets are shown as "***".
[[nodiscard]] std::string describe(const Config& config);

// --help text for a program.
[[nodiscard]] std::string usage(Program program);

// Loads and validates in one step, for the programs' main(). On success
// returns the configuration; otherwise prints errors to `errors` and
// returns nullopt with the exit status in `exitCode` (0 for --help,
// --print-config and a successful --check-config, 1 for invalid input).
struct Startup {
    std::optional<Config> config;
    int exitCode = 0;
    std::vector<std::string> warnings;
};
[[nodiscard]] Startup loadForStartup(Program program, const std::vector<std::string>& arguments,
                                     const EnvironmentLookup& environment,
                                     const std::vector<std::string>& environmentNames, std::ostream& out,
                                     std::ostream& errors);

// Applies a LogConfig to the process-wide logger: level, console output and
// a rotated log file. Returns "" or why the log file could not be opened
// (logging then continues on the console).
[[nodiscard]] std::string applyLogging(const LogConfig& log);

// Re-reads the configuration while a server runs, on SIGHUP (POSIX) or when
// the configuration file's modification time changes (all platforms; the
// way to trigger a reload on Windows, which has no SIGHUP).
//
// Only settings marked reloadable (logging, the memory limit) take effect;
// a changed restart-only setting is logged as a warning and ignored until
// the next start. An invalid new configuration is rejected as a whole: the
// error is logged and the running settings stay.
class ConfigReloader {
public:
    using Apply = std::function<void(const Config& updated)>;

    ConfigReloader(Program program, std::vector<std::string> arguments, EnvironmentLookup environment,
                   Config current, Apply apply);

    // Call regularly from one thread (the programs' main loops do, about
    // every 50 ms). Cheap when nothing changed: the file's time is checked
    // at most once per second. Returns true if a reload was attempted.
    bool poll();
    // Reloads now, whatever triggered it. Returns true if the new
    // configuration was valid (and applied).
    bool reload(const std::string& reason);

    [[nodiscard]] const Config& current() const noexcept { return current_; }

    // SIGHUP handler on POSIX (sets a flag only); nothing on Windows.
    static void installSignalHandler();
    // Asks the next poll() to reload (also what SIGHUP does).
    static void request() noexcept;

private:
    [[nodiscard]] std::optional<std::filesystem::file_time_type> fileTime() const;

    Program program_;
    std::vector<std::string> arguments_;
    EnvironmentLookup environment_;
    Config current_;
    Apply apply_;
    std::optional<std::filesystem::file_time_type> fileTime_;
    std::chrono::steady_clock::time_point lastCheck_;
};

// The MINIREDIS_* variables (and PORT) present in this process's
// environment, and a lookup over it.
[[nodiscard]] std::vector<std::string> processEnvironmentNames();
[[nodiscard]] std::optional<std::string> processEnvironment(const std::string& name);

} // namespace miniredis::config
