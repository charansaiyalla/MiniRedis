// Configuration tests: file syntax, precedence (default < file < environment
// < command line), validation with the origin of each bad value, port
// conflicts, file-system checks, --print-config output and runtime reload.

#include "config/Config.hpp"

#include "support/TestHarness.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace miniredis::config;
namespace fs = std::filesystem;

namespace {

using Variables = std::map<std::string, std::string>;

EnvironmentLookup environmentOf(Variables variables)
{
    return [variables = std::move(variables)](const std::string& name) -> std::optional<std::string> {
        const auto it = variables.find(name);
        return it == variables.end() ? std::nullopt : std::optional<std::string>(it->second);
    };
}

fs::path scratch(const std::string& name)
{
    const fs::path directory = fs::temp_directory_path() / "miniredis_config_tests";
    fs::create_directories(directory);
    return directory / name;
}

fs::path writeFile(const std::string& name, const std::string& text)
{
    const fs::path path = scratch(name);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
    return path;
}

bool contains(const std::vector<std::string>& lines, const std::string& part)
{
    for (const std::string& line : lines) {
        if (line.find(part) != std::string::npos) {
            return true;
        }
    }
    return false;
}

ValidationResult loadAndValidate(Program program, const std::vector<std::string>& arguments,
                                 const Variables& environment = {})
{
    const ConfigLoader loader(program, environmentOf(environment));
    const LoadResult loaded = loader.load(arguments);
    if (!loaded.errors.empty()) {
        return {std::nullopt, loaded.errors, {}};
    }
    return ConfigValidator::validate(program, loaded.raw, false);
}

void fileSyntax()
{
    RawConfig raw;
    std::vector<std::string> errors;
    std::vector<std::string> warnings;
    ConfigLoader::parseFile("# comment\n"
                            "; another comment\n"
                            "\n"
                            "[tcp]\n"
                            "port = 7000\r\n"
                            "  workers=4  \n"
                            "[log]\n"
                            "level = debug\n"
                            "file = \"logs/with # hash.log\"\n"
                            "memory.max_memory = 64mb\n"
                            "[http]\n"
                            "port = 9000\n",
                            "test.conf", Program::TcpServer, raw, errors, warnings);
    CHECK(errors.empty());
    CHECK(raw.lookup("MINIREDIS_TCP_PORT") == std::optional<std::string>("7000"));
    CHECK(raw.lookup("MINIREDIS_TCP_WORKERS") == std::optional<std::string>("4"));
    CHECK(raw.lookup("MINIREDIS_LOG_LEVEL") == std::optional<std::string>("debug"));
    CHECK(raw.lookup("MINIREDIS_LOG_FILE") == std::optional<std::string>("logs/with # hash.log"));
    CHECK(raw.lookup("MINIREDIS_MAX_MEMORY") == std::optional<std::string>("64mb"));
    // http.port is for MiniRedisServer: a warning, not applied.
    CHECK(!raw.lookup("PORT").has_value());
    CHECK(contains(warnings, "test.conf: not used by MiniRedisTcpServer, ignored: http.port"));
    CHECK(warnings.size() == 1);
    const RawValue* port = raw.find("MINIREDIS_TCP_PORT");
    CHECK(port != nullptr && port->source == Source::File && port->origin == "test.conf:5");
}

void fileErrorsNameTheLine()
{
    RawConfig raw;
    std::vector<std::string> errors;
    std::vector<std::string> warnings;
    ConfigLoader::parseFile("[tcp]\n"
                            "prot = 1\n"
                            "[nosuch]\n"
                            "just text\n"
                            "[tcp\n"
                            "[tcp]\n"
                            "port = 1\n"
                            "port = 2\n"
                            "host = \"unterminated\n",
                            "bad.conf", Program::TcpServer, raw, errors, warnings);
    CHECK(contains(errors, "bad.conf:2: unknown setting 'tcp.prot'"));
    CHECK(contains(errors, "bad.conf:3: unknown section [nosuch]"));
    CHECK(contains(errors, "bad.conf:4: expected 'key = value'"));
    CHECK(contains(errors, "bad.conf:5: a section header must end with ']'"));
    CHECK(contains(errors, "bad.conf:8: 'tcp.port' is set twice"));
    CHECK(contains(errors, "bad.conf:9: unterminated quoted value"));
    CHECK(errors.size() == 6);
}

void precedenceFileEnvironmentCommandLine()
{
    const fs::path file = writeFile("precedence.conf", "[tcp]\nport = 7001\nworkers = 3\nmax_connections = 50\n"
                                                       "[log]\nlevel = warning\n");
    const Variables environment{{"MINIREDIS_CONFIG", file.string()},
                                {"MINIREDIS_TCP_WORKERS", "5"},
                                {"MINIREDIS_TCP_MAX_CONNECTIONS", "60"}};
    const ConfigLoader loader(Program::TcpServer, environmentOf(environment));
    const LoadResult loaded = loader.load({"--tcp-max-connections", "70", "--log-level=error"});
    CHECK(loaded.errors.empty());
    CHECK(loaded.configFile == std::optional<fs::path>(file));
    const ValidationResult result = ConfigValidator::validate(Program::TcpServer, loaded.raw, false);
    CHECK(result.config.has_value());
    if (!result.config) {
        return;
    }
    const Config& config = *result.config;
    CHECK(config.tcp.port == 7001);                // file only
    CHECK(config.tcp.workerCount == 5);            // environment beats file
    CHECK(config.tcp.maxConnections == 70);        // command line beats both
    CHECK(config.log.level == miniredis::log::Level::Error);
    CHECK(config.resp.port == 6381);               // default
    CHECK(config.persistence.enabled == false);    // default
    CHECK(config.raw.find("MINIREDIS_TCP_MAX_CONNECTIONS")->source == Source::CommandLine);
    CHECK(config.raw.find("MINIREDIS_TCP_WORKERS")->source == Source::Environment);
    // --config beats MINIREDIS_CONFIG.
    const fs::path other = writeFile("other.conf", "[tcp]\nport = 7002\n");
    const LoadResult chosen = loader.load({"--config", other.string()});
    CHECK(chosen.raw.lookup("MINIREDIS_TCP_PORT") == std::optional<std::string>("7002"));
}

void commandLineErrors()
{
    const ConfigLoader loader(Program::TcpServer, environmentOf({}));
    const LoadResult loaded = loader.load({"--tcp-port", "--bogus", "--http-port", "9000", "--tcp-workers"});
    // "--tcp-port" takes "--bogus" as its value: that is the user's input,
    // rejected later by validation; the unknown flag is not consumed twice.
    CHECK(contains(loaded.errors, "--http-port is not used by MiniRedisTcpServer"));
    CHECK(contains(loaded.errors, "--tcp-workers needs a value"));
    const LoadResult unknown = loader.load({"--nope"});
    CHECK(contains(unknown.errors, "unknown option '--nope'"));
    const LoadResult missing = loader.load({"--config", scratch("does-not-exist.conf").string()});
    CHECK(contains(missing.errors, "cannot be read"));
}

void validationNamesWhereTheValueCameFrom()
{
    const fs::path file = writeFile("invalid.conf", "[tcp]\nport = 70000\n[log]\nlevel = loud\n");
    const ValidationResult result =
        loadAndValidate(Program::TcpServer, {"--config", file.string(), "--max-memory", "lots"},
                        {{"MINIREDIS_AOF_FSYNC", "sometimes"}});
    CHECK(!result.config.has_value());
    // Every problem is reported, each with its origin.
    CHECK(contains(result.errors, "MINIREDIS_LOG_LEVEL must be debug, info, warning, error or fatal, got 'loud' "
                                  "(log.level, set in " + file.string() + ":4)"));
    CHECK(contains(result.errors, "MINIREDIS_TCP_PORT must be a number between 0 and 65535, got '70000' (tcp.port, "
                                  "set in " + file.string() + ":2)"));
    CHECK(contains(result.errors, "(memory.max_memory, set on the command line (--max-memory))"));
    CHECK(contains(result.errors, "MINIREDIS_AOF_FSYNC must be always, everysec or no"));
    CHECK(result.errors.size() == 4);
}

void portConflictsAreRejected()
{
    const ValidationResult same = loadAndValidate(Program::HttpServer, {"--http-port", "6380"});
    CHECK(contains(same.errors, "port conflict: the line protocol server (MINIREDIS_TCP_PORT) and the HTTP server "
                                "(PORT) would both listen on port 6380"));
    const ValidationResult resp = loadAndValidate(Program::TcpServer, {"--resp-port", "6380"});
    CHECK(contains(resp.errors, "port conflict"));
    // Different addresses may share a port; port 0 never conflicts.
    CHECK(loadAndValidate(Program::HttpServer, {"--http-port", "6380", "--http-host", "192.168.1.5"}).config);
    CHECK(loadAndValidate(Program::HttpServer, {"--http-port", "0", "--tcp-port", "0", "--resp-port", "0"}).config);
    // A disabled server does not count.
    CHECK(loadAndValidate(Program::HttpServer, {"--http-port", "6381", "--resp-enabled", "off"}).config);
    CHECK(loadAndValidate(Program::HttpServer, {"--http-port", "6380", "--http-host", "0.0.0.0"}).errors.size() == 1);
}

void securitySettings()
{
    const ValidationResult on = loadAndValidate(Program::HttpServer, {"--auth", "on", "--data-dir", "store"},
                                                {{"MINIREDIS_ADMIN_PASSWORD", "first-admin-pw"}});
    CHECK(on.config && on.config->security.enabled);
    CHECK(on.config->security.usersFile == fs::path("store") / "users.db"); // follows the data directory
    CHECK(on.config->security.initialAdminPassword == std::optional<std::string>("first-admin-pw"));
    CHECK(on.config->http.rateLimitPerSecond == 50 && !on.config->http.secureCookies);
    // The CLI has no authentication at all.
    CHECK(!loadAndValidate(Program::Cli, {}).config->security.enabled);
    CHECK(contains(loadAndValidate(Program::Cli, {"--auth", "on"}).errors, "--auth"));
    // Secrets are never accepted on the command line (process lists show it).
    CHECK(!loadAndValidate(Program::TcpServer, {"--admin-password", "first-admin-pw"}).errors.empty());
    // Bad values, each named.
    const ValidationResult bad = loadAndValidate(
        Program::HttpServer, {"--auth", "maybe", "--login-max-failures", "0", "--login-lockout", "x",
                              "--session-timeout", "5", "--admin-user", "bad name", "--http-rate-limit", "-1",
                              "--secure-cookies", "sometimes"},
        {{"MINIREDIS_ADMIN_PASSWORD", "short"}});
    // Six security errors, and the HTTP settings report their first error.
    CHECK(bad.errors.size() == 7);
    CHECK(contains(bad.errors, "MINIREDIS_ADMIN_PASSWORD: passwords need at least 8 characters"));
    for (const std::string& error : bad.errors) {
        CHECK(error.find("short'") == std::string::npos); // the password itself is never echoed
    }
    // Credentials cannot go to every origin.
    CHECK(contains(loadAndValidate(Program::HttpServer, {"--auth", "on", "--allowed-origins", "*"}).errors,
                   "cannot be '*' when MINIREDIS_AUTH is on"));
    CHECK(loadAndValidate(Program::HttpServer, {"--allowed-origins", "*"}).config);
    // No login on a public address is allowed, with a warning.
    const ValidationResult open = loadAndValidate(Program::HttpServer, {"--http-host", "0.0.0.0"});
    CHECK(open.config && contains(open.warnings, "authentication is off"));
    CHECK(contains(open.warnings, "HTTP on 0.0.0.0"));
    CHECK(loadAndValidate(Program::HttpServer, {}).warnings.empty());
    CHECK(loadAndValidate(Program::HttpServer, {"--http-host", "0.0.0.0", "--auth", "on"}).warnings.empty());
}

void loggingNeedsADestination()
{
    const ValidationResult nowhere = loadAndValidate(Program::Cli, {"--log-console", "off"});
    CHECK(contains(nowhere.errors, "log records would go nowhere"));
    CHECK(loadAndValidate(Program::Cli, {"--log-console", "off", "--log-file", "x.log"}).config);
    const ValidationResult limits =
        loadAndValidate(Program::Cli, {"--log-max-size", "1kb", "--log-max-files", "0"});
    CHECK(limits.errors.size() == 2);
}

void fileSystemChecks()
{
    // A data directory that is a file cannot be used.
    const fs::path blocker = writeFile("not-a-directory", "x");
    const ConfigLoader loader(Program::Cli, environmentOf({}));
    const LoadResult loaded = loader.load({"--persistence", "on", "--data-dir", blocker.string()});
    const ValidationResult result = ConfigValidator::validate(Program::Cli, loaded.raw, true);
    CHECK(contains(result.errors, "MINIREDIS_DATA_DIR: data directory"));
    // A writable directory is created and accepted; it is checked only when
    // persistence is on.
    const fs::path created = scratch("created-data-dir");
    std::error_code ignored;
    fs::remove_all(created, ignored);
    const LoadResult good = loader.load({"--persistence", "on", "--data-dir", created.string()});
    CHECK(ConfigValidator::validate(Program::Cli, good.raw, true).config.has_value());
    CHECK(fs::is_directory(created));
    const LoadResult off = loader.load({"--data-dir", blocker.string()});
    CHECK(ConfigValidator::validate(Program::Cli, off.raw, true).config.has_value());
    // The log file's directory too.
    const LoadResult log = loader.load({"--log-file", (blocker / "x.log").string()});
    CHECK(contains(ConfigValidator::validate(Program::Cli, log.raw, true).errors, "MINIREDIS_LOG_FILE"));
}

void unknownEnvironmentVariablesAreReported()
{
    const ConfigLoader loader(Program::TcpServer, environmentOf({{"MINIREDIS_TCP_PROT", "1"}}),
                              {"MINIREDIS_TCP_PROT", "MINIREDIS_CONFIG", "MINIREDIS_TCP_PORT"});
    const LoadResult loaded = loader.load({});
    CHECK(contains(loaded.warnings, "unknown variable MINIREDIS_TCP_PROT"));
    CHECK(loaded.warnings.size() == 1);
}

void everyProgramReadsOnlyItsSettings()
{
    // The CLI has no network settings.
    CHECK(contains(ConfigLoader(Program::Cli, environmentOf({})).load({"--tcp-port", "1"}).errors,
                   "--tcp-port is not used by MiniRedis"));
    // Environment variables for other programs are ignored, not applied.
    const ConfigLoader loader(Program::Cli, environmentOf({{"MINIREDIS_TCP_PORT", "70000"}}));
    CHECK(loadAndValidate(Program::Cli, {}, {{"MINIREDIS_TCP_PORT", "70000"}}).config.has_value());
    (void)loader;
    const std::string help = usage(Program::Cli);
    CHECK(help.find("--persistence") != std::string::npos);
    CHECK(help.find("--tcp-port") == std::string::npos);
    CHECK(usage(Program::HttpServer).find("--http-port") != std::string::npos);
}

void defaultsMatchTheModules()
{
    const ValidationResult result = loadAndValidate(Program::HttpServer, {});
    CHECK(result.config.has_value());
    if (!result.config) {
        return;
    }
    const Config& config = *result.config;
    const auto defaultOf = [](std::string_view variable) { return std::string(findByVariable(variable)->defaultText); };
    CHECK(std::to_string(config.tcp.port) == defaultOf("MINIREDIS_TCP_PORT"));
    CHECK(std::to_string(config.resp.port) == defaultOf("MINIREDIS_RESP_PORT"));
    CHECK(std::to_string(config.http.port) == defaultOf("PORT"));
    CHECK(config.tcp.host == defaultOf("MINIREDIS_TCP_HOST"));
    CHECK(config.http.host == defaultOf("MINIREDIS_HOST"));
    CHECK(std::to_string(config.tcp.maxConnections) == defaultOf("MINIREDIS_TCP_MAX_CONNECTIONS"));
    CHECK(std::to_string(config.persistence.snapshotInterval.count()) == defaultOf("MINIREDIS_SNAPSHOT_INTERVAL"));
    CHECK(config.persistence.dataDirectory.string() == defaultOf("MINIREDIS_DATA_DIR"));
    CHECK(config.persistence.rewriteBytes == 64ULL * 1024 * 1024);
    CHECK(config.log.maxFileBytes == 10ULL * 1024 * 1024);
    CHECK(std::to_string(config.log.maxFiles) == defaultOf("MINIREDIS_LOG_MAX_FILES"));
    CHECK(!config.maxMemoryBytes.has_value());
    CHECK(config.tcpEnabled && config.respEnabled);
}

void printConfigShowsSources()
{
    const fs::path file = writeFile("print.conf", "[tcp]\nport = 7100\n");
    std::ostringstream out;
    std::ostringstream errors;
    const Startup startup =
        loadForStartup(Program::TcpServer, {"--config", file.string(), "--tcp-workers", "2", "--print-config"},
                       environmentOf({{"MINIREDIS_LOG_LEVEL", "debug"}}), {}, out, errors);
    CHECK(!startup.config.has_value());
    CHECK(startup.exitCode == 0);
    const std::string text = out.str();
    CHECK(text.find("tcp.port = 7100    # set in " + file.string() + ":2") != std::string::npos);
    CHECK(text.find("tcp.workers = 2    # set on the command line (--tcp-workers)") != std::string::npos);
    CHECK(text.find("log.level = debug    # set in the environment, reloadable") != std::string::npos);
    CHECK(text.find("resp.port = 6381    # default") != std::string::npos);
    CHECK(text.find("http.port") == std::string::npos);

    // Paths are shown as written: a Windows path keeps its backslashes
    // (they are not escaped as \x5c, unlike client text in log lines).
    const std::string directory = fs::temp_directory_path().string();
    std::ostringstream pathOut;
    const Startup paths = loadForStartup(Program::TcpServer, {"--print-config"},
                                         environmentOf({{"MINIREDIS_DATA_DIR", directory}}), {}, pathOut, errors);
    CHECK(paths.exitCode == 0);
    CHECK(pathOut.str().find("persistence.data_dir = " + directory + "    # set in the environment") !=
          std::string::npos);
    CHECK(pathOut.str().find("\\x5c") == std::string::npos);

    std::ostringstream checkOut;
    const Startup bad = loadForStartup(Program::TcpServer, {"--tcp-port", "x", "--check-config"}, environmentOf({}),
                                       {}, checkOut, errors);
    CHECK(bad.exitCode == 1);
    CHECK(errors.str().find("MiniRedisTcpServer: invalid configuration: MINIREDIS_TCP_PORT") != std::string::npos);
    const Startup good =
        loadForStartup(Program::TcpServer, {"--check-config"}, environmentOf({}), {}, checkOut, errors);
    CHECK(good.exitCode == 0 && !good.config);
    CHECK(checkOut.str().find("configuration is valid") != std::string::npos);
    std::ostringstream helpOut;
    const Startup help = loadForStartup(Program::Cli, {"--help"}, environmentOf({}), {}, helpOut, errors);
    CHECK(help.exitCode == 0 && helpOut.str().find("Usage: MiniRedis") != std::string::npos);
    const Startup run = loadForStartup(Program::Cli, {}, environmentOf({}), {}, helpOut, errors);
    CHECK(run.config.has_value());
}

void reloadAppliesOnlyReloadableSettings()
{
    const fs::path file = writeFile("reload.conf", "[log]\nlevel = info\n[memory]\nmax_memory = 1mb\n[tcp]\nport = 7200\n");
    const auto environment = environmentOf({});
    const std::vector<std::string> arguments{"--config", file.string()};
    const LoadResult loaded = ConfigLoader(Program::TcpServer, environment).load(arguments);
    ValidationResult initial = ConfigValidator::validate(Program::TcpServer, loaded.raw, false);
    CHECK(initial.config.has_value());
    if (!initial.config) {
        return;
    }
    initial.config->configFile = file;
    int applied = 0;
    Config seen;
    ConfigReloader reloader(Program::TcpServer, arguments, environment, *initial.config, [&](const Config& updated) {
        ++applied;
        seen = updated;
    });
    CHECK(!reloader.poll()); // nothing changed

    writeFile("reload.conf", "[log]\nlevel = debug\n[memory]\nmax_memory = 2mb\n[tcp]\nport = 7300\n");
    CHECK(reloader.reload("test"));
    CHECK(applied == 1);
    CHECK(seen.log.level == miniredis::log::Level::Debug);
    CHECK(seen.maxMemoryBytes == std::optional<std::size_t>(2 * 1024 * 1024));
    CHECK(seen.tcp.port == 7200); // restart-only: unchanged
    CHECK(reloader.current().tcp.port == 7200);

    // An invalid file is rejected as a whole.
    writeFile("reload.conf", "[log]\nlevel = error\n[memory]\nmax_memory = huge\n");
    CHECK(!reloader.reload("test"));
    CHECK(applied == 1);
    CHECK(reloader.current().log.level == miniredis::log::Level::Debug);

    // request() makes the next poll reload.
    writeFile("reload.conf", "[log]\nlevel = warning\n");
    ConfigReloader::request();
    CHECK(reloader.poll());
    CHECK(applied == 2);
    CHECK(seen.log.level == miniredis::log::Level::Warning);
    CHECK(!seen.maxMemoryBytes.has_value()); // removed from the file: back to no limit
}

} // namespace

int main()
{
    const miniredis::testing::TestList tests = {
        {"file syntax", fileSyntax},
        {"file errors name the line", fileErrorsNameTheLine},
        {"precedence: file < environment < command line", precedenceFileEnvironmentCommandLine},
        {"command-line errors", commandLineErrors},
        {"validation names where the value came from", validationNamesWhereTheValueCameFrom},
        {"port conflicts are rejected", portConflictsAreRejected},
        {"security settings", securitySettings},
        {"logging needs a destination", loggingNeedsADestination},
        {"file-system checks", fileSystemChecks},
        {"unknown environment variables are reported", unknownEnvironmentVariablesAreReported},
        {"every program reads only its settings", everyProgramReadsOnlyItsSettings},
        {"defaults match the modules", defaultsMatchTheModules},
        {"--print-config shows sources", printConfigShowsSources},
        {"reload applies only reloadable settings", reloadAppliesOnlyReloadableSettings},
    };
    return miniredis::testing::runTests(tests);
}
