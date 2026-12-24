#include "config/Config.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <csignal>
#include <charconv>
#include <fstream>
#include <ostream>
#include <set>
#include <sstream>
#include <system_error>
#include <utility>

#include "storage/MemoryLimit.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
extern char** environ;
#endif

namespace miniredis::config {

namespace {

namespace fs = std::filesystem;

constexpr unsigned kCli = static_cast<unsigned>(Program::Cli);
constexpr unsigned kTcp = static_cast<unsigned>(Program::TcpServer);
constexpr unsigned kHttp = static_cast<unsigned>(Program::HttpServer);
constexpr unsigned kServers = kTcp | kHttp;
constexpr unsigned kAll = kCli | kTcp | kHttp;

// The single list of settings. The defaults shown here are documentation:
// the values themselves come from the modules' own defaults, which the
// configuration tests compare against this table.
constexpr SettingInfo kSettings[] = {
    // Logging
    {"MINIREDIS_LOG_LEVEL", "log.level", "--log-level", "info",
     "Lowest severity written: debug, info, warning, error or fatal", kAll, true},
    {"MINIREDIS_LOG_CONSOLE", "log.console", "--log-console", "on",
     "Write log records to standard error (on/off)", kAll, true},
    {"MINIREDIS_LOG_FILE", "log.file", "--log-file", "(none)",
     "Also write log records to this file (rotated by size); empty for none", kAll, true},
    {"MINIREDIS_LOG_MAX_SIZE", "log.max_size", "--log-max-size", "10mb",
     "Rotate the log file when it would exceed this size (64kb to 1gb)", kAll, true},
    {"MINIREDIS_LOG_MAX_FILES", "log.max_files", "--log-max-files", "5",
     "Rotated log files to keep, besides the current one (1 to 100)", kAll, true},
    // Memory
    {"MINIREDIS_MAX_MEMORY", "memory.max_memory", "--max-memory", "(no limit)",
     "Limit on the engine's estimated memory (bytes, kb, mb, gb; 0 = none); LRU eviction above it", kAll, true},
    // Persistence
    {"MINIREDIS_PERSISTENCE", "persistence.enabled", "--persistence", "off",
     "Keep the data on disk across restarts (on/off)", kAll, false},
    {"MINIREDIS_DATA_DIR", "persistence.data_dir", "--data-dir", "data",
     "Directory for the append-only file and snapshots; must be writable", kAll, false},
    {"MINIREDIS_AOF_FSYNC", "persistence.fsync", "--aof-fsync", "everysec",
     "When writes reach the disk: always, everysec or no", kAll, false},
    {"MINIREDIS_SNAPSHOT_INTERVAL", "persistence.snapshot_interval", "--snapshot-interval", "300",
     "Seconds between snapshots when data changed (0 = only by size and at shutdown)", kAll, false},
    {"MINIREDIS_AOF_REWRITE_SIZE", "persistence.aof_rewrite_size", "--aof-rewrite-size", "64mb",
     "Append-only file growth that triggers a snapshot (0 = never)", kAll, false},
    {"MINIREDIS_AOF_TRUNCATE_CORRUPT", "persistence.truncate_corrupt", "--aof-truncate-corrupt", "no",
     "Let recovery discard a corrupt record and everything after it (yes/no)", kAll, false},
    // TCP line protocol (shared settings also apply to RESP)
    {"MINIREDIS_TCP_ENABLED", "tcp.enabled", "--tcp-enabled", "on", "Serve the line protocol (on/off)", kHttp,
     false},
    {"MINIREDIS_TCP_HOST", "tcp.host", "--tcp-host", "127.0.0.1",
     "Address of the TCP servers (line protocol and RESP)", kServers, false},
    {"MINIREDIS_TCP_PORT", "tcp.port", "--tcp-port", "6380", "Port of the line protocol (0 = any free port)",
     kServers, false},
    {"MINIREDIS_TCP_WORKERS", "tcp.workers", "--tcp-workers", "0",
     "Worker threads per TCP server (0 = one per hardware thread)", kServers, false},
    {"MINIREDIS_TCP_MAX_CONNECTIONS", "tcp.max_connections", "--tcp-max-connections", "1024",
     "Open connections per TCP server (1 to 1000000)", kServers, false},
    {"MINIREDIS_TCP_MAX_LINE", "tcp.max_line", "--tcp-max-line", "64kb", "Longest request line (line protocol)",
     kServers, false},
    {"MINIREDIS_TCP_MAX_RESPONSE", "tcp.max_response", "--tcp-max-response", "64mb",
     "Largest buffered response per connection", kServers, false},
    {"MINIREDIS_TCP_IDLE_TIMEOUT", "tcp.idle_timeout", "--tcp-idle-timeout", "0",
     "Close connections idle this many seconds (0 = never)", kServers, false},
    // RESP
    {"MINIREDIS_RESP_ENABLED", "resp.enabled", "--resp-enabled", "on", "Serve RESP (on/off)", kServers, false},
    {"MINIREDIS_RESP_HOST", "resp.host", "--resp-host", "(tcp.host)", "Address of the RESP server", kServers,
     false},
    {"MINIREDIS_RESP_PORT", "resp.port", "--resp-port", "6381", "Port of RESP (0 = any free port)", kServers,
     false},
    {"MINIREDIS_RESP_MAX_REQUEST", "resp.max_request", "--resp-max-request", "8mb", "Largest RESP request",
     kServers, false},
    // HTTP
    {"MINIREDIS_HOST", "http.host", "--http-host", "127.0.0.1", "Address of the HTTP API", kHttp, false},
    {"PORT", "http.port", "--http-port", "8080", "Port of the HTTP API (0 = any free port)", kHttp, false},
    {"MINIREDIS_ALLOWED_ORIGINS", "http.allowed_origins", "--allowed-origins",
     "http://localhost:5173,http://127.0.0.1:5173", "Comma-separated browser origins allowed by CORS", kHttp,
     false},
    {"MINIREDIS_HTTP_RATE_LIMIT", "http.rate_limit", "--http-rate-limit", "50",
     "HTTP requests per second per client address, bursts of twice that (0 = no limit)", kHttp, false},
    {"MINIREDIS_SECURE_COOKIES", "http.secure_cookies", "--secure-cookies", "off",
     "Send the session cookie over HTTPS only (on when served through a TLS proxy)", kHttp, false},
    // Metrics
    {"MINIREDIS_METRICS", "metrics.enabled", "--metrics", "on",
     "Collect metrics; served at GET /metrics and GET /api/metrics by the HTTP server (on/off)", kServers, false},
    {"MINIREDIS_METRICS_TOKEN", "metrics.token", "", "(none)",
     "Bearer token that GET /metrics requires (for Prometheus); at least 16 characters", kHttp, false, true},
    // Security
    {"MINIREDIS_AUTH", "security.auth", "--auth", "off",
     "Require a login: AUTH on TCP and RESP, POST /api/login on HTTP (on/off)", kServers, false},
    {"MINIREDIS_USERS_FILE", "security.users_file", "--users-file", "(data_dir)/users.db",
     "File of users, roles and Argon2id password hashes", kServers, false},
    {"MINIREDIS_ADMIN_USER", "security.admin_user", "--admin-user", "admin",
     "Name of the first administrator, created when the users file is empty", kServers, false},
    {"MINIREDIS_ADMIN_PASSWORD", "security.admin_password", "", "(none)",
     "Password of the first administrator (first start only; not accepted on the command line)", kServers,
     false, true},
    {"MINIREDIS_LOGIN_MAX_FAILURES", "security.max_failures", "--login-max-failures", "5",
     "Failed logins per user name or client address before a lockout (1 to 1000)", kServers, false},
    {"MINIREDIS_LOGIN_LOCKOUT", "security.lockout", "--login-lockout", "60",
     "Seconds a user name or address is locked out after too many failures (1 to 86400)", kServers, false},
    {"MINIREDIS_SESSION_TIMEOUT", "security.session_timeout", "--session-timeout", "1800",
     "Seconds of inactivity after which a browser session ends (60 to 86400)", kHttp, false},
    // Cluster (docs/cluster.md)
    {"MINIREDIS_CLUSTER", "cluster.enabled", "--cluster", "off",
     "Join a cluster: membership, replication and sharding over the cluster bus (on/off)", kServers, false},
    {"MINIREDIS_CLUSTER_NAME", "cluster.name", "--cluster-name", "miniredis",
     "Name every node of the cluster shares; nodes of other clusters are refused", kServers, false},
    {"MINIREDIS_NODE_ID", "cluster.node_id", "--node-id", "(generated once)",
     "Fixed 40-hex-digit node id; by default generated at the first start and kept in the cluster directory",
     kServers, false},
    {"MINIREDIS_CLUSTER_HOST", "cluster.host", "--cluster-host", "127.0.0.1",
     "Address of the cluster bus (internal traffic only; keep it on a private network)", kServers, false},
    {"MINIREDIS_CLUSTER_PORT", "cluster.port", "--cluster-port", "16381", "Port of the cluster bus", kServers,
     false},
    {"MINIREDIS_CLUSTER_ADVERTISE", "cluster.advertise", "--cluster-advertise", "(cluster host:port)",
     "host:port other nodes use to reach this node's cluster bus (e.g. behind NAT or in containers)", kServers,
     false},
    {"MINIREDIS_CLUSTER_PEERS", "cluster.peers", "--cluster-peers", "(none)",
     "Comma-separated cluster bus addresses of nodes to contact at start-up", kServers, false},
    {"MINIREDIS_CLUSTER_SECRET", "cluster.secret", "", "(none)",
     "Shared secret every node proves it knows (HMAC-SHA-256 handshake); 16+ characters, required", kServers,
     false, true},
    {"MINIREDIS_CLUSTER_DIR", "cluster.dir", "--cluster-dir", "(data_dir)/cluster",
     "Directory for the node id, epoch, shard map and migration state", kServers, false},
    {"MINIREDIS_CLUSTER_CONNECT_TIMEOUT", "cluster.connect_timeout", "--cluster-connect-timeout", "2000",
     "Milliseconds to wait for a cluster bus connection (50 to 60000)", kServers, false},
    {"MINIREDIS_CLUSTER_REQUEST_TIMEOUT", "cluster.request_timeout", "--cluster-request-timeout", "5000",
     "Milliseconds to wait for a cluster bus reply (100 to 300000)", kServers, false},
    {"MINIREDIS_CLUSTER_HEARTBEAT", "cluster.heartbeat", "--cluster-heartbeat", "1000",
     "Milliseconds between heartbeats to each node (50 to 60000)", kServers, false},
    {"MINIREDIS_CLUSTER_FAILURE_TIMEOUT", "cluster.failure_timeout", "--cluster-failure-timeout", "5000",
     "Milliseconds without a heartbeat before a node is suspected unreachable (at least 2 heartbeats)", kServers,
     false},
    {"MINIREDIS_CLUSTER_ROLE", "replication.role", "--cluster-role", "primary",
     "Role at the first start: primary or replica (later changed only by CLUSTER PROMOTE)", kServers, false},
    {"MINIREDIS_REPLICA_OF", "replication.replica_of", "--replica-of", "(none)",
     "A replica's primary: its cluster bus address host:port", kServers, false},
    {"MINIREDIS_REPL_BACKLOG", "replication.backlog", "--repl-backlog", "16mb",
     "Replication history kept in memory for replicas that reconnect (64kb to 4gb)", kServers, false},
    {"MINIREDIS_MIN_REPLICAS", "replication.min_replicas", "--min-replicas", "0",
     "Replicas that must acknowledge a write before it is reported successful (0 = none)", kServers, false},
    {"MINIREDIS_REPLICA_ACK_TIMEOUT", "replication.ack_timeout", "--replica-ack-timeout", "1000",
     "Milliseconds a write waits for min_replicas acknowledgements (10 to 60000)", kServers, false},
    {"MINIREDIS_REPLICA_READS", "replication.replica_reads", "--replica-reads", "synced",
     "Reads on a replica: deny, synced (only while in sync) or any (possibly stale)", kServers, false},
    {"MINIREDIS_REPLICA_MAX_LAG", "replication.max_lag", "--replica-max-lag", "5000",
     "Milliseconds a replica may be behind and still count as in sync (100 to 3600000)", kServers, false},
    {"MINIREDIS_CLUSTER_VOTERS", "replication.voters", "--cluster-voters", "(none)",
     "Comma-separated node ids whose majority decides promotions and grants write leases; the same list on "
     "every node (none: CLUSTER PROMOTE needs UNCOORDINATED)",
     kServers, false},
    {"MINIREDIS_CLUSTER_LEASE", "replication.lease", "--cluster-lease", "3000",
     "Milliseconds a primary's write lease lasts once a majority of voters renewed it (100 to 600000)", kServers,
     false},
};

std::string trim(std::string_view text)
{
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin])) != 0) {
        ++begin;
    }
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
        --end;
    }
    return std::string(text.substr(begin, end - begin));
}

std::string lower(std::string text)
{
    for (char& c : text) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return text;
}

std::optional<bool> parseFlag(const std::string& text)
{
    const std::string value = lower(trim(text));
    if (value == "1" || value == "true" || value == "on" || value == "yes") {
        return true;
    }
    if (value == "0" || value == "false" || value == "off" || value == "no") {
        return false;
    }
    return std::nullopt;
}

std::optional<std::uint64_t> parseNumber(const std::string& text)
{
    const std::string value = trim(text);
    std::uint64_t parsed = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
    if (value.empty() || error != std::errc() || end != value.data() + value.size()) {
        return std::nullopt;
    }
    return parsed;
}

std::optional<std::uint64_t> parseSize(const std::string& text)
{
    std::string value = lower(trim(text));
    std::uint64_t multiplier = 1;
    const auto strip = [&](std::string_view suffix, std::uint64_t factor) {
        if (value.size() > suffix.size() && value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0) {
            value.resize(value.size() - suffix.size());
            multiplier = factor;
            return true;
        }
        return false;
    };
    (void)(strip("gb", 1ULL << 30) || strip("mb", 1ULL << 20) || strip("kb", 1ULL << 10) || strip("b", 1));
    const auto number = parseNumber(value);
    if (!number || *number > (1ULL << 50) / multiplier) {
        return std::nullopt;
    }
    return *number * multiplier;
}

// The sections a configuration file may contain ("log" from "log.level").
std::set<std::string, std::less<>> fileSections()
{
    std::set<std::string, std::less<>> sections;
    for (const SettingInfo& setting : kSettings) {
        sections.emplace(setting.fileKey.substr(0, setting.fileKey.find('.')));
    }
    return sections;
}

// A value in a file may be quoted to keep leading/trailing spaces or '#'.
std::optional<std::string> unquote(const std::string& value)
{
    if (value.size() < 2 || value.front() != '"') {
        return value;
    }
    if (value.back() != '"') {
        return std::nullopt;
    }
    std::string result;
    for (std::size_t i = 1; i + 1 < value.size(); ++i) {
        if (value[i] == '\\' && i + 2 < value.size()) {
            ++i;
        }
        result += value[i];
    }
    return result;
}

std::string describeOrigin(const RawValue& value)
{
    switch (value.source) {
    case Source::File: return "set in " + value.origin;
    case Source::CommandLine: return "set on the " + value.origin;
    case Source::Environment: return "set in the environment";
    case Source::Default: return "default";
    }
    return value.origin;
}

// Adds where a value came from to a parser's message, which names the
// environment variable ("MINIREDIS_TCP_PORT must be ...").
std::string annotate(const std::string& message, const RawConfig& raw)
{
    // Longest names first: MINIREDIS_TCP_PORT before PORT.
    std::vector<const SettingInfo*> byLength;
    for (const SettingInfo& setting : kSettings) {
        byLength.push_back(&setting);
    }
    std::sort(byLength.begin(), byLength.end(),
              [](const SettingInfo* a, const SettingInfo* b) { return a->variable.size() > b->variable.size(); });
    for (const SettingInfo* setting : byLength) {
        const std::size_t at = message.find(setting->variable);
        if (at == std::string::npos) {
            continue;
        }
        // "PORT" inside "MINIREDIS_TCP_PORT" is not a match.
        if (at > 0 && (std::isalnum(static_cast<unsigned char>(message[at - 1])) != 0 || message[at - 1] == '_')) {
            continue;
        }
        if (const RawValue* value = raw.find(setting->variable); value != nullptr && value->source != Source::Environment) {
            return message + " (" + std::string(setting->fileKey) + ", " + describeOrigin(*value) + ")";
        }
        return message;
    }
    return message;
}

bool hostsOverlap(const std::string& a, const std::string& b)
{
    const auto wildcard = [](const std::string& host) { return host == "0.0.0.0" || host == "::" || host == "*"; };
    return a == b || wildcard(a) || wildcard(b) ||
           ((a == "localhost" || b == "localhost") && (a == "127.0.0.1" || b == "127.0.0.1"));
}

// Creates `directory` if needed and checks that a file can be written in it.
std::string checkWritableDirectory(const fs::path& directory, const std::string& what)
{
    std::error_code error;
    fs::create_directories(directory, error);
    if (error) {
        return what + " " + directory.string() + " cannot be created: " + error.message();
    }
    if (!fs::is_directory(directory, error)) {
        return what + " " + directory.string() + " is not a directory";
    }
    const fs::path probe = directory / ".miniredis-write-test";
    {
        std::ofstream file(probe, std::ios::binary | std::ios::trunc);
        file << "ok";
        if (!file) {
            return what + " " + directory.string() + " is not writable";
        }
    }
    fs::remove(probe, error);
    return "";
}

} // namespace

std::string_view programName(Program program) noexcept
{
    switch (program) {
    case Program::Cli: return "MiniRedis";
    case Program::TcpServer: return "MiniRedisTcpServer";
    case Program::HttpServer: return "MiniRedisServer";
    }
    return "MiniRedis";
}

std::string_view sourceName(Source source) noexcept
{
    switch (source) {
    case Source::Default: return "default";
    case Source::File: return "file";
    case Source::Environment: return "environment";
    case Source::CommandLine: return "command line";
    }
    return "default";
}

std::span<const SettingInfo> settings()
{
    return kSettings;
}

const SettingInfo* findByVariable(std::string_view variable)
{
    for (const SettingInfo& setting : kSettings) {
        if (setting.variable == variable) {
            return &setting;
        }
    }
    return nullptr;
}

const SettingInfo* findByFileKey(std::string_view key)
{
    for (const SettingInfo& setting : kSettings) {
        if (setting.fileKey == key) {
            return &setting;
        }
    }
    return nullptr;
}

const SettingInfo* findByFlag(std::string_view flag)
{
    if (flag.empty()) {
        return nullptr; // settings without an option (secrets) are never matched
    }
    for (const SettingInfo& setting : kSettings) {
        if (setting.flag == flag) {
            return &setting;
        }
    }
    return nullptr;
}

bool usedBy(const SettingInfo& setting, Program program) noexcept
{
    return (setting.programs & static_cast<unsigned>(program)) != 0;
}

void RawConfig::set(std::string_view variable, RawValue value)
{
    values_.insert_or_assign(std::string(variable), std::move(value));
}

void RawConfig::erase(std::string_view variable)
{
    if (const auto it = values_.find(variable); it != values_.end()) {
        values_.erase(it);
    }
}

const RawValue* RawConfig::find(std::string_view variable) const
{
    const auto it = values_.find(variable);
    return it == values_.end() ? nullptr : &it->second;
}

std::optional<std::string> RawConfig::lookup(const std::string& variable) const
{
    if (const RawValue* value = find(variable)) {
        return value->text;
    }
    return std::nullopt;
}

std::function<std::optional<std::string>(const std::string&)> RawConfig::lookupFunction() const
{
    return [this](const std::string& variable) { return lookup(variable); };
}

ConfigLoader::ConfigLoader(Program program, EnvironmentLookup environment, std::vector<std::string> environmentNames)
    : program_(program), environment_(std::move(environment)), environmentNames_(std::move(environmentNames))
{
}

void ConfigLoader::parseFile(std::string_view text, const std::string& name, Program program, RawConfig& raw,
                             std::vector<std::string>& errors, std::vector<std::string>& warnings)
{
    const auto sections = fileSections();
    std::string section;
    std::set<std::string, std::less<>> seen;
    std::vector<std::string> unused;
    std::size_t lineNumber = 0;
    std::size_t start = 0;
    while (start <= text.size()) {
        std::size_t end = text.find('\n', start);
        if (end == std::string_view::npos) {
            end = text.size();
        }
        ++lineNumber;
        const std::string line = trim(text.substr(start, end - start));
        start = end + 1;
        const std::string where = name + ":" + std::to_string(lineNumber);
        if (line.empty() || line.front() == '#' || line.front() == ';') {
            if (end == text.size()) {
                break;
            }
            continue;
        }
        if (line.front() == '[') {
            if (line.back() != ']') {
                errors.push_back(where + ": a section header must end with ']'");
            } else {
                section = lower(trim(std::string_view(line).substr(1, line.size() - 2)));
                if (!sections.contains(section)) {
                    errors.push_back(where + ": unknown section [" + section + "]");
                }
            }
        } else if (const std::size_t equals = line.find('='); equals == std::string::npos) {
            errors.push_back(where + ": expected 'key = value', got '" + miniredis::log::printable(line) + "'");
        } else {
            const std::string key = lower(trim(std::string_view(line).substr(0, equals)));
            const std::string fullKey = key.find('.') == std::string::npos && !section.empty() ? section + "." + key : key;
            const auto value = unquote(trim(std::string_view(line).substr(equals + 1)));
            const SettingInfo* setting = findByFileKey(fullKey);
            if (setting == nullptr) {
                errors.push_back(where + ": unknown setting '" + fullKey + "'");
            } else if (!value) {
                errors.push_back(where + ": unterminated quoted value for '" + fullKey + "'");
            } else if (!seen.insert(fullKey).second) {
                errors.push_back(where + ": '" + fullKey + "' is set twice in this file");
            } else if (!usedBy(*setting, program)) {
                unused.push_back(fullKey);
            } else {
                raw.set(setting->variable, RawValue{*value, Source::File, where});
            }
        }
        if (end == text.size()) {
            break;
        }
    }
    if (!unused.empty()) {
        // Valid keys for the other programs (one file can serve all of
        // them): reported once, not per line.
        std::string list;
        for (const std::string& key : unused) {
            list += (list.empty() ? "" : ", ") + key;
        }
        warnings.push_back(name + ": not used by " + std::string(programName(program)) + ", ignored: " + list);
    }
}

LoadResult ConfigLoader::load(const std::vector<std::string>& arguments) const
{
    LoadResult result;
    std::vector<std::pair<const SettingInfo*, std::string>> fromCommandLine;

    // Command line first, to find --config; its settings are applied last.
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        std::string argument = arguments[i];
        std::optional<std::string> inlineValue;
        if (const std::size_t equals = argument.find('='); argument.rfind("--", 0) == 0 && equals != std::string::npos) {
            inlineValue = argument.substr(equals + 1);
            argument.resize(equals);
        }
        const auto takeValue = [&]() -> std::optional<std::string> {
            if (inlineValue) {
                return inlineValue;
            }
            if (i + 1 < arguments.size()) {
                return arguments[++i];
            }
            result.errors.push_back("command line: " + argument + " needs a value");
            return std::nullopt;
        };
        if (argument == "--help" || argument == "-h") {
            result.commandLine.help = true;
        } else if (argument == "--print-config") {
            result.commandLine.printConfig = true;
        } else if (argument == "--check-config") {
            result.commandLine.checkConfig = true;
        } else if (argument == "--config") {
            if (const auto value = takeValue()) {
                result.commandLine.configFile = fs::path(*value);
            }
        } else if (const SettingInfo* setting = findByFlag(argument)) {
            const auto value = takeValue();
            if (!value) {
                continue;
            }
            if (!usedBy(*setting, program_)) {
                result.errors.push_back("command line: " + argument + " is not used by " +
                                        std::string(programName(program_)));
                continue;
            }
            fromCommandLine.emplace_back(setting, *value);
        } else {
            result.errors.push_back("command line: unknown option '" + miniredis::log::printable(argument) +
                                    "' (see --help)");
        }
    }

    // The configuration file: --config, else MINIREDIS_CONFIG. There is no
    // implicit search, so which file is used is always visible.
    std::optional<fs::path> file = result.commandLine.configFile;
    if (!file) {
        if (const auto value = environment_("MINIREDIS_CONFIG"); value && !trim(*value).empty()) {
            file = fs::path(trim(*value));
        }
    }
    if (file) {
        std::ifstream in(*file, std::ios::binary);
        if (!in) {
            result.errors.push_back("configuration file " + file->string() + " cannot be read");
        } else {
            std::ostringstream text;
            text << in.rdbuf();
            parseFile(text.str(), file->string(), program_, result.raw, result.errors, result.warnings);
            result.configFile = file;
        }
    }

    // The environment overrides the file.
    for (const SettingInfo& setting : kSettings) {
        if (!usedBy(setting, program_)) {
            continue;
        }
        if (auto value = environment_(std::string(setting.variable))) {
            result.raw.set(setting.variable, RawValue{std::move(*value), Source::Environment, "environment"});
        }
    }
    for (const std::string& name : environmentNames_) {
        if (name != "MINIREDIS_CONFIG" && name.rfind("MINIREDIS_", 0) == 0 && findByVariable(name) == nullptr) {
            result.warnings.push_back("environment: unknown variable " + name + " (ignored; misspelt?)");
        }
    }

    // The command line overrides everything.
    for (const auto& [setting, value] : fromCommandLine) {
        result.raw.set(setting->variable,
                       RawValue{value, Source::CommandLine, "command line (" + std::string(setting->flag) + ")"});
    }
    return result;
}

ValidationResult ConfigValidator::validate(Program program, const RawConfig& raw, bool checkFilesystem)
{
    Config config;
    config.program = program;
    config.raw = raw;
    std::vector<std::string> errors;
    const auto lookup = raw.lookupFunction();
    const auto fail = [&](const std::string& message) { errors.push_back(annotate(message, raw)); };

    // Logging.
    if (const auto value = raw.lookup("MINIREDIS_LOG_LEVEL")) {
        if (const auto level = miniredis::log::parseLevel(trim(*value))) {
            config.log.level = *level;
        } else {
            fail("MINIREDIS_LOG_LEVEL must be debug, info, warning, error or fatal, got '" +
                 miniredis::log::printable(*value) + "'");
        }
    }
    if (const auto value = raw.lookup("MINIREDIS_LOG_CONSOLE")) {
        if (const auto flag = parseFlag(*value)) {
            config.log.console = *flag;
        } else {
            fail("MINIREDIS_LOG_CONSOLE must be on or off, got '" + miniredis::log::printable(*value) + "'");
        }
    }
    if (const auto value = raw.lookup("MINIREDIS_LOG_FILE"); value && !trim(*value).empty()) {
        config.log.file = fs::path(trim(*value));
    }
    if (const auto value = raw.lookup("MINIREDIS_LOG_MAX_SIZE")) {
        const auto bytes = parseSize(*value);
        if (!bytes || *bytes < 64 * 1024 || *bytes > (1ULL << 30)) {
            fail("MINIREDIS_LOG_MAX_SIZE must be a size between 64kb and 1gb, got '" +
                 miniredis::log::printable(*value) + "'");
        } else {
            config.log.maxFileBytes = *bytes;
        }
    }
    if (const auto value = raw.lookup("MINIREDIS_LOG_MAX_FILES")) {
        const auto count = parseNumber(*value);
        if (!count || *count < 1 || *count > 100) {
            fail("MINIREDIS_LOG_MAX_FILES must be a number between 1 and 100, got '" +
                 miniredis::log::printable(*value) + "'");
        } else {
            config.log.maxFiles = static_cast<unsigned>(*count);
        }
    }
    if (!config.log.console && !config.log.file) {
        fail("MINIREDIS_LOG_CONSOLE is off and MINIREDIS_LOG_FILE is not set: log records would go nowhere");
    }

    // Memory.
    if (const auto value = raw.lookup("MINIREDIS_MAX_MEMORY")) {
        const auto setting = miniredis::storage::parseMemoryLimit(*value);
        if (setting.valid) {
            config.maxMemoryBytes = setting.bytes;
        } else {
            fail("MINIREDIS_MAX_MEMORY: " + setting.error);
        }
    }

    // Persistence.
    const auto persistence = miniredis::persistence::persistenceConfigFromEnvironment(lookup);
    if (persistence.config) {
        config.persistence = *persistence.config;
    } else {
        fail(persistence.error);
    }

    // TCP and RESP.
    if (program != Program::Cli) {
        const auto tcp = miniredis::net::tcpConfigFromEnvironment(lookup);
        if (tcp.config) {
            config.tcp = *tcp.config;
            config.tcpEnabled = tcp.enabled;
        } else {
            fail(tcp.error);
        }
        if (program == Program::TcpServer) {
            config.tcpEnabled = true; // the TCP-only server always serves the line protocol
        }
        const auto resp = miniredis::net::respConfigFromEnvironment(lookup);
        if (resp.config) {
            config.resp = *resp.config;
            config.respEnabled = resp.enabled;
        } else if (tcp.config) {
            fail(resp.error); // a TCP error is already reported once
        }
    }

    // HTTP.
    if (program == Program::HttpServer) {
        const auto http = miniredis::server::configFromEnvironment(lookup);
        if (http.config) {
            config.http = *http.config;
        } else if (http.error.rfind("MINIREDIS_MAX_MEMORY", 0) != 0) {
            fail(http.error);
        }
    }

    // Metrics.
    if (program != Program::Cli) {
        if (const auto value = raw.lookup("MINIREDIS_METRICS")) {
            if (const auto flag = parseFlag(*value)) {
                config.metricsEnabled = *flag;
            } else {
                fail("MINIREDIS_METRICS must be on or off, got '" + miniredis::log::printable(*value) + "'");
            }
        }
        config.http.metricsEnabled = config.metricsEnabled;
        if (const auto value = raw.lookup("MINIREDIS_METRICS_TOKEN"); value && !value->empty()) {
            if (value->size() < 16 || value->find_first_of(" \t\r\n") != std::string::npos) {
                fail("MINIREDIS_METRICS_TOKEN must have at least 16 characters and no spaces"); // never the value
            } else {
                config.http.metricsToken = *value;
            }
        }
    }

    // Security.
    if (program != Program::Cli) {
        auto& security = config.security;
        if (const auto value = raw.lookup("MINIREDIS_AUTH")) {
            if (const auto flag = parseFlag(*value)) {
                security.enabled = *flag;
            } else {
                fail("MINIREDIS_AUTH must be on or off, got '" + miniredis::log::printable(*value) + "'");
            }
        }
        security.usersFile = config.persistence.dataDirectory / "users.db";
        if (const auto value = raw.lookup("MINIREDIS_USERS_FILE"); value && !trim(*value).empty()) {
            security.usersFile = fs::path(trim(*value));
        }
        if (const auto value = raw.lookup("MINIREDIS_ADMIN_USER")) {
            if (std::string problem = miniredis::security::checkUserName(trim(*value)); !problem.empty()) {
                fail("MINIREDIS_ADMIN_USER: " + problem);
            } else {
                security.adminUser = trim(*value);
            }
        }
        if (const auto value = raw.lookup("MINIREDIS_ADMIN_PASSWORD"); value && !value->empty()) {
            if (std::string problem = miniredis::security::checkPassword(*value); !problem.empty()) {
                fail("MINIREDIS_ADMIN_PASSWORD: " + problem); // never the value
            } else {
                security.initialAdminPassword = *value;
            }
        }
        const auto bounded = [&](const char* variable, unsigned long long low, unsigned long long high, const char* what,
                                 auto apply) {
            if (const auto value = raw.lookup(variable)) {
                const auto number = parseNumber(*value);
                if (!number || *number < low || *number > high) {
                    fail(std::string(variable) + " must be " + what + " between " + std::to_string(low) + " and " +
                         std::to_string(high) + ", got '" + miniredis::log::printable(*value) + "'");
                } else {
                    apply(*number);
                }
            }
        };
        bounded("MINIREDIS_LOGIN_MAX_FAILURES", 1, 1000, "a number",
                [&](unsigned long long n) { security.maxFailures = static_cast<unsigned>(n); });
        bounded("MINIREDIS_LOGIN_LOCKOUT", 1, 86400, "a number of seconds",
                [&](unsigned long long n) { security.lockout = std::chrono::seconds(n); });
        if (program == Program::HttpServer) {
            bounded("MINIREDIS_SESSION_TIMEOUT", 60, 86400, "a number of seconds",
                    [&](unsigned long long n) { security.sessionIdle = std::chrono::seconds(n); });
        }
        if (security.enabled && program == Program::HttpServer &&
            std::find(config.http.allowedOrigins.begin(), config.http.allowedOrigins.end(), "*") !=
                config.http.allowedOrigins.end()) {
            fail("MINIREDIS_ALLOWED_ORIGINS cannot be '*' when MINIREDIS_AUTH is on: browsers send the session "
                 "cookie only to origins listed by name");
        }
    }

    // Cluster.
    if (program != Program::Cli) {
        auto cluster = miniredis::cluster::clusterConfigFromLookup(raw.lookupFunction(),
                                                                   config.persistence.dataDirectory);
        for (auto& problem : cluster.errors) {
            fail(std::move(problem));
        }
        config.cluster = std::move(cluster.config);
    }

    // Combinations: two servers of this program on one port.
    if (program != Program::Cli && errors.empty()) {
        struct Listener {
            const char* name;
            const char* variable;
            std::string host;
            int port;
        };
        std::vector<Listener> listeners;
        if (config.tcpEnabled) {
            listeners.push_back({"line protocol", "MINIREDIS_TCP_PORT", config.tcp.host, config.tcp.port});
        }
        if (config.respEnabled) {
            listeners.push_back({"RESP", "MINIREDIS_RESP_PORT", config.resp.host, config.resp.port});
        }
        if (program == Program::HttpServer) {
            listeners.push_back({"HTTP", "PORT", config.http.host, config.http.port});
        }
        if (config.cluster.enabled) {
            listeners.push_back(
                {"cluster bus", "MINIREDIS_CLUSTER_PORT", config.cluster.bindHost, config.cluster.port});
        }
        for (std::size_t i = 0; i < listeners.size(); ++i) {
            for (std::size_t j = i + 1; j < listeners.size(); ++j) {
                const Listener& a = listeners[i];
                const Listener& b = listeners[j];
                if (a.port != 0 && a.port == b.port && hostsOverlap(a.host, b.host)) {
                    fail(std::string("port conflict: the ") + a.name + " server (" + a.variable + ") and the " +
                         b.name + " server (" + b.variable + ") would both listen on port " +
                         std::to_string(a.port));
                }
            }
        }
    }

    // The file system: only directories that will be used.
    if (checkFilesystem && errors.empty()) {
        if (config.persistence.enabled) {
            if (std::string problem = checkWritableDirectory(config.persistence.dataDirectory, "data directory");
                !problem.empty()) {
                fail("MINIREDIS_DATA_DIR: " + problem);
            }
        }
        if (config.log.file) {
            const fs::path parent =
                config.log.file->has_parent_path() ? config.log.file->parent_path() : fs::path(".");
            if (std::string problem = checkWritableDirectory(parent, "log directory"); !problem.empty()) {
                fail("MINIREDIS_LOG_FILE: " + problem);
            }
        }
        if (config.cluster.enabled) {
            if (std::string problem = checkWritableDirectory(config.cluster.dataDirectory, "cluster directory");
                !problem.empty()) {
                fail("MINIREDIS_CLUSTER_DIR: " + problem);
            }
        }
        if (config.security.enabled) {
            const fs::path& users = config.security.usersFile;
            const fs::path parent = users.has_parent_path() ? users.parent_path() : fs::path(".");
            if (std::string problem = checkWritableDirectory(parent, "users file directory"); !problem.empty()) {
                fail("MINIREDIS_USERS_FILE: " + problem);
            }
        }
    }

    if (!errors.empty()) {
        return {std::nullopt, std::move(errors), {}};
    }
    std::vector<std::string> warnings;
    if (program != Program::Cli && !config.security.enabled) {
        const auto loopback = [](const std::string& host) {
            return host == "127.0.0.1" || host == "localhost" || host == "::1";
        };
        std::vector<std::string> exposed;
        if (config.tcpEnabled && !loopback(config.tcp.host)) {
            exposed.push_back("line protocol on " + config.tcp.host);
        }
        if (config.respEnabled && !loopback(config.resp.host)) {
            exposed.push_back("RESP on " + config.resp.host);
        }
        if (program == Program::HttpServer && !loopback(config.http.host)) {
            exposed.push_back("HTTP on " + config.http.host);
        }
        if (!exposed.empty()) {
            std::string list;
            for (const std::string& item : exposed) {
                list += (list.empty() ? "" : ", ") + item;
            }
            warnings.push_back("authentication is off (MINIREDIS_AUTH) and the servers listen beyond this "
                               "machine (" +
                               list + "): anyone who can reach them has full access");
        }
    }
    if (config.cluster.enabled && config.cluster.bindHost != "127.0.0.1" && config.cluster.bindHost != "localhost" &&
        config.cluster.bindHost != "::1") {
        warnings.push_back("the cluster bus listens on " + config.cluster.bindHost +
                           ": its traffic (replicated data included) is authenticated but not encrypted; keep it "
                           "on a private network");
    }
    return {std::move(config), {}, std::move(warnings)};
}

namespace {

// A setting's value for display (GET /api/info, --print-config): control
// and non-ASCII bytes are escaped as in log text, but backslashes are kept,
// so Windows paths read as they were written. Exact: in printable()'s
// output a backslash only starts an escape, so each "\x5c" is one escaped
// backslash.
std::string displayValue(std::string_view value)
{
    const std::string escaped = miniredis::log::printable(value, 200);
    std::string out;
    out.reserve(escaped.size());
    for (std::size_t i = 0; i < escaped.size();) {
        if (escaped.compare(i, 4, "\\x5c") == 0) {
            out += '\\';
            i += 4;
        } else {
            out += escaped[i];
            ++i;
        }
    }
    return out;
}

} // namespace

std::vector<SettingView> settingViews(const Config& config)
{
    std::vector<SettingView> out;
    for (const SettingInfo& setting : kSettings) {
        if (!usedBy(setting, config.program)) {
            continue;
        }
        const RawValue* value = config.raw.find(setting.variable);
        SettingView view;
        view.key = std::string(setting.fileKey);
        view.variable = std::string(setting.variable);
        view.value = value != nullptr ? value->text : std::string(setting.defaultText);
        if (setting.secret && value != nullptr) {
            view.value = "***";
        }
        view.value = displayValue(view.value);
        view.source = value != nullptr ? describeOrigin(*value) : std::string("default");
        view.description = std::string(setting.description);
        view.reloadable = setting.reloadable;
        out.push_back(std::move(view));
    }
    return out;
}

std::string describe(const Config& config)
{
    std::ostringstream out;
    out << "# Effective configuration of " << programName(config.program);
    if (config.configFile) {
        out << " (configuration file: " << config.configFile->string() << ')';
    }
    out << "\n# precedence: command line > environment > file > default\n";
    for (const SettingInfo& setting : kSettings) {
        if (!usedBy(setting, config.program)) {
            continue;
        }
        const RawValue* value = config.raw.find(setting.variable);
        std::string shown = value != nullptr ? value->text : std::string(setting.defaultText);
        if (setting.secret && value != nullptr) {
            shown = "***";
        }
        out << setting.fileKey << " = " << displayValue(shown) << "    # "
            << (value != nullptr ? describeOrigin(*value) : std::string("default"))
            << (setting.reloadable ? ", reloadable" : "") << '\n';
    }
    return out.str();
}

std::string usage(Program program)
{
    std::ostringstream out;
    out << "Usage: " << programName(program) << " [options]\n\n"
        << "Options:\n"
        << "  --config <file>   Read settings from this file (also MINIREDIS_CONFIG)\n"
        << "  --print-config    Print the effective settings and where each came from, then exit\n"
        << "  --check-config    Validate the settings, then exit (status 0 if valid)\n"
        << "  --help            Show this text\n\n"
        << "Settings (command line > environment variable > file > default):\n";
    for (const SettingInfo& setting : kSettings) {
        if (!usedBy(setting, program)) {
            continue;
        }
        out << "  " << (setting.flag.empty() ? std::string_view("(no option)") : setting.flag)
            << (setting.flag.empty() ? "\n      " : " <value>\n      ") << setting.variable
            << ", file: " << setting.fileKey
            << ", default " << setting.defaultText << (setting.reloadable ? ", reloadable" : "") << "\n      "
            << setting.description << '\n';
    }
    out << "\nSee docs/configuration.md.\n";
    return out.str();
}

Startup loadForStartup(Program program, const std::vector<std::string>& arguments,
                       const EnvironmentLookup& environment, const std::vector<std::string>& environmentNames,
                       std::ostream& out, std::ostream& errors)
{
    Startup startup;
    const ConfigLoader loader(program, environment, environmentNames);
    LoadResult loaded = loader.load(arguments);
    startup.warnings = loaded.warnings;
    if (loaded.commandLine.help) {
        out << usage(program);
        startup.exitCode = 0;
        return startup;
    }
    const std::string prefix = std::string(programName(program)) + ": ";
    if (!loaded.errors.empty()) {
        for (const std::string& error : loaded.errors) {
            errors << prefix << "invalid configuration: " << error << '\n';
        }
        startup.exitCode = 1;
        return startup;
    }
    const bool touchFiles = !loaded.commandLine.printConfig;
    ValidationResult validated = ConfigValidator::validate(program, loaded.raw, touchFiles);
    if (!validated.config) {
        for (const std::string& error : validated.errors) {
            errors << prefix << "invalid configuration: " << error << '\n';
        }
        startup.exitCode = 1;
        return startup;
    }
    validated.config->configFile = loaded.configFile;
    loaded.warnings.insert(loaded.warnings.end(), validated.warnings.begin(), validated.warnings.end());
    startup.warnings = loaded.warnings;
    if (loaded.commandLine.printConfig) {
        for (const std::string& warning : loaded.warnings) {
            errors << prefix << "warning: " << warning << '\n';
        }
        out << describe(*validated.config);
        startup.exitCode = 0;
        return startup;
    }
    if (loaded.commandLine.checkConfig) {
        for (const std::string& warning : loaded.warnings) {
            errors << prefix << "warning: " << warning << '\n';
        }
        out << prefix << "configuration is valid\n";
        startup.exitCode = 0;
        return startup;
    }
    startup.config = std::move(validated.config);
    return startup;
}

std::string applyLogging(const LogConfig& log)
{
    miniredis::log::Logger& logger = miniredis::log::logger();
    logger.setLevel(log.level);
    logger.setConsole(log.console);
    if (!log.file) {
        logger.closeFile();
        return "";
    }
    return logger.openFile(*log.file, log.maxFileBytes, log.maxFiles);
}

namespace {

std::atomic<bool> g_reloadRequested{false};

extern "C" void onReloadSignal(int)
{
    g_reloadRequested.store(true);
}

} // namespace

ConfigReloader::ConfigReloader(Program program, std::vector<std::string> arguments, EnvironmentLookup environment,
                               Config current, Apply apply)
    : program_(program), arguments_(std::move(arguments)), environment_(std::move(environment)),
      current_(std::move(current)), apply_(std::move(apply)), lastCheck_(std::chrono::steady_clock::now())
{
    fileTime_ = fileTime();
}

void ConfigReloader::installSignalHandler()
{
#ifndef _WIN32
    std::signal(SIGHUP, onReloadSignal);
#endif
}

void ConfigReloader::request() noexcept
{
    g_reloadRequested.store(true);
}

std::optional<fs::file_time_type> ConfigReloader::fileTime() const
{
    if (!current_.configFile) {
        return std::nullopt;
    }
    std::error_code error;
    const auto time = fs::last_write_time(*current_.configFile, error);
    if (error) {
        return std::nullopt;
    }
    return time;
}

bool ConfigReloader::poll()
{
    if (g_reloadRequested.exchange(false)) {
        (void)reload("reload requested");
        return true;
    }
    const auto now = std::chrono::steady_clock::now();
    if (!current_.configFile || now - lastCheck_ < std::chrono::seconds(1)) {
        return false;
    }
    lastCheck_ = now;
    const auto time = fileTime();
    if (time == fileTime_) {
        return false;
    }
    fileTime_ = time;
    (void)reload("configuration file changed");
    return true;
}

bool ConfigReloader::reload(const std::string& reason)
{
    const ConfigLoader loader(program_, environment_);
    LoadResult loaded = loader.load(arguments_);
    std::vector<std::string> errors = loaded.errors;
    std::optional<Config> next;
    if (errors.empty()) {
        ValidationResult validated = ConfigValidator::validate(program_, loaded.raw);
        errors = validated.errors;
        next = std::move(validated.config);
    }
    if (!next) {
        std::string joined;
        for (const std::string& error : errors) {
            joined += (joined.empty() ? "" : "; ") + error;
        }
        miniredis::log::error("config", "Reload (" + reason + ") rejected; the running settings stay: " + joined);
        return false;
    }
    for (const std::string& warning : loaded.warnings) {
        miniredis::log::warning("config", warning);
    }
    Config updated = current_;
    std::vector<std::string> applied;
    for (const SettingInfo& setting : kSettings) {
        if (!usedBy(setting, program_)) {
            continue;
        }
        const RawValue* before = current_.raw.find(setting.variable);
        const RawValue* after = loaded.raw.find(setting.variable);
        const bool changed = (before == nullptr) != (after == nullptr) ||
                             (before != nullptr && after != nullptr && before->text != after->text);
        if (!changed) {
            continue;
        }
        if (setting.reloadable) {
            applied.emplace_back(setting.fileKey);
            if (after != nullptr) {
                updated.raw.set(setting.variable, *after);
            } else {
                updated.raw.erase(setting.variable);
            }
        } else {
            miniredis::log::warning("config", std::string(setting.fileKey) +
                                                  " changed, but it applies only at start-up; restart to use it");
        }
    }
    updated.log = next->log;
    updated.maxMemoryBytes = next->maxMemoryBytes;
    current_ = std::move(updated);
    if (applied.empty()) {
        miniredis::log::info("config", "Reload (" + reason + "): no reloadable setting changed");
        return true;
    }
    if (apply_) {
        apply_(current_);
    }
    std::string list;
    for (const std::string& key : applied) {
        list += (list.empty() ? "" : ", ") + key;
    }
    miniredis::log::info("config", "Reload (" + reason + ") applied: " + list);
    return true;
}

std::vector<std::string> processEnvironmentNames()
{
    std::vector<std::string> names;
    const auto consider = [&](std::string_view entry) {
        const std::size_t equals = entry.find('=');
        if (equals == 0 || equals == std::string_view::npos) {
            return;
        }
        std::string name(entry.substr(0, equals));
        if (name.rfind("MINIREDIS_", 0) == 0) {
            names.push_back(std::move(name));
        }
    };
#ifdef _WIN32
    if (LPCH block = GetEnvironmentStringsA()) {
        for (const char* entry = block; *entry != '\0'; entry += std::char_traits<char>::length(entry) + 1) {
            consider(entry);
        }
        FreeEnvironmentStringsA(block);
    }
#else
    for (char** entry = environ; entry != nullptr && *entry != nullptr; ++entry) {
        consider(*entry);
    }
#endif
    return names;
}

std::optional<std::string> processEnvironment(const std::string& name)
{
    if (const char* value = std::getenv(name.c_str())) {
        return std::string(value);
    }
    return std::nullopt;
}

} // namespace miniredis::config
