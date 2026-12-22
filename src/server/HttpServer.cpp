#include "server/HttpServer.hpp"

#include "log/Logger.hpp"
#include "metrics/Metrics.hpp"
#include "parser/CommandTable.hpp"
#include "security/Security.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <limits>
#include <chrono>
#include <exception>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

// Third-party, header-only: cpp-httplib (HTTP) and nlohmann/json (JSON).
// They are included as system headers (see CMakeLists.txt), so the project's
// strict warning flags apply to MiniRedis code only.
#include <httplib.h>
#include <nlohmann/json.hpp>

namespace miniredis::server {

namespace {

using nlohmann::json;
using miniredis::processor::CommandResult;
using miniredis::processor::CommandStatus;

constexpr const char* kJsonType = "application/json";

// Keys and values are always valid UTF-8 when they arrive through this API
// (the JSON parser rejects anything else), but the replace handler makes
// sure a response can never fail to serialise.
std::string toText(const json& body)
{
    return body.dump(-1, ' ', false, json::error_handler_t::replace);
}

void sendJson(httplib::Response& res, int status, const json& body)
{
    res.status = status;
    res.set_content(toText(body), kJsonType);
}

void sendError(httplib::Response& res, int status, const std::string& message)
{
    sendJson(res, status, json{{"status", "error"}, {"error", message}});
}

// The response body for an executed command. Mirrors CommandResult: the
// HTTP request itself succeeded (200); "status" says how the command went.
json commandResultToJson(const CommandResult& result)
{
    switch (result.status) {
    case CommandStatus::SUCCESS:
        return json{{"status", "success"}, {"output", result.message}};
    case CommandStatus::ERROR:
        return json{{"status", "error"}, {"error", result.message}};
    case CommandStatus::EXIT:
        // EXIT ends a session, not the shared server: other clients may be
        // connected. The client decides what to do with it.
        return json{{"status", "exit"}, {"output", result.message}};
    }
    return json{{"status", "error"}, {"error", "Unknown command status."}};
}

// The methods each API path supports (OPTIONS is answered for every path by
// the CORS handler), or nullptr for an unknown path.
const char* allowedMethods(const std::string& path)
{
    if (path == "/api/command" || path == "/api/login" || path == "/api/logout") {
        return "POST, OPTIONS";
    }
    if (path == "/api/health" || path == "/api/keys" || path == "/api/stats" || path == "/api/session" ||
        path == "/api/metrics" || path == "/metrics" || path == "/api/info") {
        return "GET, OPTIONS";
    }
    if (path == "/api/users") {
        return "GET, POST, OPTIONS";
    }
    if (path.rfind("/api/users/", 0) == 0) {
        return "PUT, DELETE, OPTIONS";
    }
    return nullptr;
}

#ifndef MINIREDIS_HTTP_VERSION
#define MINIREDIS_HTTP_VERSION "unknown"
#endif
#ifndef MINIREDIS_HTTP_BUILD_TYPE
#define MINIREDIS_HTTP_BUILD_TYPE "unknown"
#endif

std::string compilerName()
{
#if defined(__clang__)
    return "Clang " __clang_version__;
#elif defined(__GNUC__)
    return "GCC " __VERSION__;
#elif defined(_MSC_VER)
    return "MSVC " + std::to_string(_MSC_VER);
#else
    return "unknown";
#endif
}

std::string platformName()
{
#if defined(_WIN32)
    return "Windows";
#elif defined(__linux__)
    return "Linux";
#elif defined(__APPLE__)
    return "macOS";
#else
    return "other";
#endif
}

constexpr const char* kSessionCookie = "mr_session";

// The value of one cookie from the Cookie header, or "".
std::string cookieValue(const httplib::Request& req, std::string_view name)
{
    const std::string header = req.get_header_value("Cookie");
    std::size_t start = 0;
    while (start < header.size()) {
        std::size_t end = header.find(';', start);
        if (end == std::string::npos) {
            end = header.size();
        }
        std::string_view part(header.data() + start, end - start);
        while (!part.empty() && part.front() == ' ') {
            part.remove_prefix(1);
        }
        if (part.size() > name.size() && part.substr(0, name.size()) == name && part[name.size()] == '=') {
            return std::string(part.substr(name.size() + 1));
        }
        start = end + 1;
    }
    return "";
}

bool isStateChanging(const std::string& method)
{
    return method == "POST" || method == "PUT" || method == "DELETE" || method == "PATCH";
}

// Requests per second per client address: a token bucket each, holding at
// most two seconds' worth.
class RateLimiter {
public:
    explicit RateLimiter(unsigned perSecond) : perSecond_(perSecond) {}

    // True if the request may go ahead.
    bool allow(const std::string& client)
    {
        if (perSecond_ == 0) {
            return true;
        }
        using Clock = std::chrono::steady_clock;
        const Clock::time_point now = Clock::now();
        const double capacity = 2.0 * perSecond_;
        const std::lock_guard lock(mutex_);
        if (buckets_.size() > 10000) {
            // Forget clients that have been quiet long enough to be full.
            for (auto it = buckets_.begin(); it != buckets_.end();) {
                it = now - it->second.last > std::chrono::seconds(10) ? buckets_.erase(it) : std::next(it);
            }
        }
        auto [it, inserted] = buckets_.try_emplace(client, Bucket{capacity, now});
        Bucket& bucket = it->second;
        if (!inserted) {
            const double elapsed = std::chrono::duration<double>(now - bucket.last).count();
            bucket.tokens = std::min(capacity, bucket.tokens + elapsed * perSecond_);
            bucket.last = now;
        }
        if (bucket.tokens < 1.0) {
            return false;
        }
        bucket.tokens -= 1.0;
        return true;
    }

private:
    struct Bucket {
        double tokens;
        std::chrono::steady_clock::time_point last;
    };
    unsigned perSecond_;
    std::mutex mutex_;
    std::unordered_map<std::string, Bucket> buckets_;
};

using miniredis::security::Access;
using miniredis::security::Identity;
using miniredis::security::Role;

// When the current request started (set in the pre-routing handler; a
// request is handled on one thread from start to end).
thread_local std::chrono::steady_clock::time_point t_requestStart;

json histogramJson(const miniredis::metrics::Histogram::Snapshot& h)
{
    const auto micros = [](double nanos) { return nanos / 1000.0; };
    // Per-bucket (not cumulative) counts and upper bounds in microseconds;
    // the last bucket has no bound. Lets a client compute percentiles for
    // the interval between two readings.
    json bounds = json::array();
    for (const auto bound : h.upperBoundsNanos) {
        bounds.push_back(micros(double(bound)));
    }
    return json{{"count", h.count},
                {"boundsMicros", std::move(bounds)},
                {"counts", h.counts},
                {"sumSeconds", double(h.sumNanos) / 1e9},
                {"avgMicros", micros(h.averageNanos())},
                {"minMicros", micros(double(h.minNanos))},
                {"maxMicros", micros(double(h.maxNanos))},
                {"p50Micros", micros(h.quantileNanos(0.50))},
                {"p95Micros", micros(h.quantileNanos(0.95))},
                {"p99Micros", micros(h.quantileNanos(0.99))}};
}

// Every family, by name: {"type", "help", "series": [{"labels", "value"} or
// {"labels", <histogram summary>}]}.
json metricsJson(const std::vector<miniredis::metrics::Family>& families)
{
    json out = json::object();
    for (const auto& family : families) {
        json series = json::array();
        for (const auto& sample : family.samples) {
            json labels = json::object();
            for (const auto& [key, value] : sample.labels) {
                labels[key] = value;
            }
            json entry{{"labels", std::move(labels)}};
            if (sample.histogram) {
                entry["histogram"] = histogramJson(*sample.histogram);
            } else {
                entry["value"] = sample.value;
            }
            series.push_back(std::move(entry));
        }
        out[family.name] = json{{"type", std::string(miniredis::metrics::typeName(family.type))},
                                {"help", family.help},
                                {"series", std::move(series)}};
    }
    return out;
}

bool isOriginAllowed(const ServerConfig& config, const std::string& origin)
{
    return std::any_of(config.allowedOrigins.begin(), config.allowedOrigins.end(),
                       [&origin](const std::string& allowed) { return allowed == "*" || allowed == origin; });
}

} // namespace

struct HttpServer::Impl {
    Impl(MiniRedisService& serviceRef, ServerConfig configValue, miniredis::security::Security* securityRef)
        : service(serviceRef), config(std::move(configValue)), security(securityRef),
          limiter(config.rateLimitPerSecond)
    {
        registerMetrics();
        health.add(processProbe());
        health.add([] { return ComponentHealth{"http", HealthState::Ok, "serving requests"}; });
        health.add(databaseProbe(service));
        health.add(expiryProbe(service));
        if (service.persistenceStatus()) {
            health.add(persistenceProbe(service));
        }
        configure();
    }

    void configure();
    void configureSecurityRoutes();
    void configureMetricsRoutes();
    void registerMetrics();
    void recordRequest(int status);
    void handleCommand(const httplib::Request& req, httplib::Response& res);

    [[nodiscard]] bool authEnabled() const { return security != nullptr && security->enabled(); }
    // Who sent the request, if it may do something needing `access`;
    // otherwise writes the 401/403 response and returns nullopt. With
    // authentication off, everyone is an anonymous admin.
    std::optional<Identity> authorize(const httplib::Request& req, httplib::Response& res, Access access);
    void setSessionCookie(httplib::Response& res, const std::string& token, std::chrono::seconds maxAge) const;

    MiniRedisService& service;
    ServerConfig config;
    miniredis::security::Security* security;
    RateLimiter limiter;
    HealthMonitor health;
    // HTTP metrics, in the service's registry.
    std::array<miniredis::metrics::Counter*, 5> requestsByClass{}; // 1xx .. 5xx
    miniredis::metrics::Histogram* requestLatency = nullptr;
    miniredis::metrics::Counter* rateLimited = nullptr;
    std::atomic<int> boundPort{-1};
    httplib::Server server;
    // Last: removed before the members they read.
    std::vector<miniredis::metrics::Registration> registrations;
};

void HttpServer::Impl::registerMetrics()
{
    auto& registry = service.metrics();
    for (std::size_t i = 0; i < requestsByClass.size(); ++i) {
        requestsByClass[i] = &registry.counter("miniredis_http_requests_total", "HTTP requests answered, by status class",
                                               {{"code", std::to_string(i + 1) + "xx"}});
    }
    requestLatency = &registry.histogram("miniredis_http_request_duration_seconds",
                                         "Time from routing an HTTP request to writing its response");
    rateLimited = &registry.counter("miniredis_http_rate_limited_total", "HTTP requests refused by the rate limit");
    if (security == nullptr || !security->enabled()) {
        return;
    }
    using miniredis::metrics::Type;
    miniredis::security::Security* s = security;
    registrations.push_back(registry.function(Type::Counter, "miniredis_logins_total", "Login attempts by outcome",
                                              {{"result", "success"}},
                                              [s] { return double(s->loginCounts().succeeded); }));
    registrations.push_back(registry.function(Type::Counter, "miniredis_logins_total", "Login attempts by outcome",
                                              {{"result", "failure"}},
                                              [s] { return double(s->loginCounts().failed); }));
    registrations.push_back(registry.function(Type::Counter, "miniredis_logins_total", "Login attempts by outcome",
                                              {{"result", "throttled"}},
                                              [s] { return double(s->loginCounts().throttled); }));
    registrations.push_back(registry.function(Type::Gauge, "miniredis_http_sessions", "Browser sessions open", {},
                                              [s] { return double(s->sessions().size()); }));
}

void HttpServer::Impl::recordRequest(int status)
{
    if (!service.metrics().enabled()) {
        return;
    }
    const int index = status / 100 - 1;
    if (index >= 0 && index < static_cast<int>(requestsByClass.size())) {
        requestsByClass[static_cast<std::size_t>(index)]->inc();
    }
    requestLatency->observe(std::chrono::steady_clock::now() - t_requestStart);
}

void HttpServer::Impl::configureMetricsRoutes()
{
    // Prometheus text format. Protected by a bearer token if one is set
    // (Prometheus cannot log in); otherwise like any read when
    // authentication is on.
    server.Get("/metrics", [this](const httplib::Request& req, httplib::Response& res) {
        if (!config.metricsEnabled) {
            sendError(res, 404, "Metrics are disabled (MINIREDIS_METRICS=off).");
            return;
        }
        if (!config.metricsToken.empty()) {
            const std::string header = req.get_header_value("Authorization");
            const std::string expected = "Bearer " + config.metricsToken;
            if (!miniredis::security::constantTimeEquals(header, expected)) {
                res.set_header("WWW-Authenticate", "Bearer");
                sendError(res, 401, "A valid metrics token is required.");
                return;
            }
        } else if (!authorize(req, res, Access::Read)) {
            return;
        }
        res.status = 200;
        res.set_content(service.metrics().renderPrometheus(), "text/plain; version=0.0.4; charset=utf-8");
    });

    // The same data as JSON, with histogram summaries (avg, min, max and
    // estimated P50/P95/P99), for the GUI. Always needs a login when
    // authentication is on.
    server.Get("/api/metrics", [this](const httplib::Request& req, httplib::Response& res) {
        if (!config.metricsEnabled) {
            sendError(res, 404, "Metrics are disabled (MINIREDIS_METRICS=off).");
            return;
        }
        if (!authorize(req, res, Access::Read)) {
            return;
        }
        const auto families = service.metrics().collect();
        // Overall command latency (all commands) for dashboards.
        json latency = nullptr;
        for (const auto& family : families) {
            if (family.name == "miniredis_command_duration_seconds" && !family.samples.empty() &&
                family.samples.front().histogram) {
                latency = histogramJson(*family.samples.front().histogram);
            }
        }
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        sendJson(res, 200,
                 json{{"timestampMs", std::chrono::duration_cast<std::chrono::milliseconds>(now).count()},
                      {"commandLatency", std::move(latency)},
                      {"metrics", metricsJson(families)}});
    });
}

std::optional<Identity> HttpServer::Impl::authorize(const httplib::Request& req, httplib::Response& res,
                                                    Access access)
{
    if (!authEnabled()) {
        return Identity{"", Role::Admin};
    }
    const std::string token = cookieValue(req, kSessionCookie);
    const auto session = token.empty() ? std::nullopt
                                       : security->sessions().touch(token, std::chrono::steady_clock::now());
    if (!session) {
        sendError(res, 401, "Authentication required.");
        return std::nullopt;
    }
    // The role may have changed since the login; a removed user is logged out.
    const std::optional<Identity> who = security->identity(session->user);
    if (!who) {
        security->sessions().remove(token);
        sendError(res, 401, "Authentication required.");
        return std::nullopt;
    }
    // CSRF: a state-changing request must carry the session's token in a
    // header, which a page from another origin cannot set or read.
    if (isStateChanging(req.method) &&
        !miniredis::security::constantTimeEquals(req.get_header_value("X-CSRF-Token"), session->csrfToken)) {
        sendError(res, 403, "Missing or invalid CSRF token.");
        return std::nullopt;
    }
    if (!miniredis::security::allows(who->role, access)) {
        sendError(res, 403,
                  "Your role (" + std::string(miniredis::security::roleName(who->role)) + ") does not allow this.");
        return std::nullopt;
    }
    return who;
}

void HttpServer::Impl::setSessionCookie(httplib::Response& res, const std::string& token,
                                        std::chrono::seconds maxAge) const
{
    std::string cookie = std::string(kSessionCookie) + "=" + token + "; Path=/; HttpOnly; SameSite=Strict; Max-Age=" +
                         std::to_string(maxAge.count());
    if (config.secureCookies) {
        cookie += "; Secure";
    }
    res.set_header("Set-Cookie", cookie);
}

void HttpServer::Impl::configure()
{
    server.set_payload_max_length(config.maxRequestBodyBytes);

    // CORS. Browsers only let a page read responses from another origin if
    // the response names that origin. Requests without an Origin header
    // (curl, tests, server-to-server) are not affected.
    // Every answered request, whatever handled it, ends here.
    server.set_logger([this](const httplib::Request&, const httplib::Response& res) { recordRequest(res.status); });

    server.set_pre_routing_handler([this](const httplib::Request& req, httplib::Response& res) {
        t_requestStart = std::chrono::steady_clock::now();
        // Hardening headers on every response: the API serves JSON only,
        // which must not be sniffed as HTML, framed, cached or referred.
        res.set_header("X-Content-Type-Options", "nosniff");
        res.set_header("X-Frame-Options", "DENY");
        res.set_header("Content-Security-Policy", "default-src 'none'; frame-ancestors 'none'");
        res.set_header("Referrer-Policy", "no-referrer");
        res.set_header("Cache-Control", "no-store");

        const std::string origin = req.get_header_value("Origin");
        const bool allowed = !origin.empty() && isOriginAllowed(config, origin);
        if (allowed) {
            res.set_header("Access-Control-Allow-Origin", origin);
            res.set_header("Access-Control-Allow-Credentials", "true");
            res.set_header("Vary", "Origin");
        }
        if (req.method == "OPTIONS") {
            // CORS preflight.
            if (!allowed) {
                sendError(res, 403, "Origin not allowed.");
                return httplib::Server::HandlerResponse::Handled;
            }
            res.status = 204;
            res.set_header("Access-Control-Allow-Methods", "GET, POST, PUT, DELETE, OPTIONS");
            res.set_header("Access-Control-Allow-Headers", "Content-Type, X-CSRF-Token");
            res.set_header("Access-Control-Max-Age", "600");
            return httplib::Server::HandlerResponse::Handled;
        }
        // A browser page from an origin that is not allowed must not change
        // anything, even if it cannot read the answer (login CSRF, blind
        // writes). Clients without an Origin header are not browsers.
        if (!origin.empty() && !allowed && isStateChanging(req.method)) {
            sendError(res, 403, "Origin not allowed.");
            return httplib::Server::HandlerResponse::Handled;
        }
        if (req.path != "/api/health" && !limiter.allow(req.remote_addr)) {
            rateLimited->inc();
            res.set_header("Retry-After", "1");
            sendError(res, 429, "Too many requests; slow down.");
            return httplib::Server::HandlerResponse::Handled;
        }
        return httplib::Server::HandlerResponse::Unhandled;
    });

    configureSecurityRoutes();
    configureMetricsRoutes();

    // Component health. "ok" and "degraded" answer 200 (the server is
    // usable); "down" answers 503, so load balancers and `docker` health
    // checks treat the instance as unhealthy.
    server.Get("/api/health", [this](const httplib::Request&, httplib::Response& res) {
        const HealthReport report = health.check();
        json components = json::array();
        for (const ComponentHealth& component : report.components) {
            components.push_back(json{{"name", component.name},
                                      {"status", std::string(healthStateName(component.state))},
                                      {"detail", component.detail}});
        }
        sendJson(res, report.overall == HealthState::Down ? 503 : 200,
                 json{{"status", std::string(healthStateName(report.overall))},
                      {"service", "MiniRedis"},
                      {"uptimeSeconds", report.uptime.count()},
                      {"components", std::move(components)}});
    });

    server.Post("/api/command",
                [this](const httplib::Request& req, httplib::Response& res) { handleCommand(req, res); });

    server.Get("/api/keys", [this](const httplib::Request& req, httplib::Response& res) {
        if (!authorize(req, res, Access::Read)) {
            return;
        }
        // Pages (docs/api.md): ?after=<last key of the previous page>
        // &match=<glob>&limit=<1..keyListLimit>&valueLimit=<bytes>. Without
        // parameters: the first keyListLimit keys with full values.
        std::size_t limit = config.keyListLimit;
        std::size_t valueLimit = std::numeric_limits<std::size_t>::max();
        const auto number = [&](const char* name, std::size_t max, std::size_t& out) {
            if (!req.has_param(name)) {
                return true;
            }
            const std::string text = req.get_param_value(name);
            std::size_t value = 0;
            const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
            if (error != std::errc{} || end != text.data() + text.size() || value < 1 || value > max) {
                sendError(res, 400, std::string("Query parameter '") + name + "' must be a number from 1 to " +
                                        std::to_string(max) + ".");
                return false;
            }
            out = value;
            return true;
        };
        if (!number("limit", config.keyListLimit, limit) || !number("valueLimit", 1U << 20U, valueLimit)) {
            return;
        }
        const std::string after = req.get_param_value("after");
        const std::string match = req.get_param_value("match");
        if (match.size() > 256) {
            sendError(res, 400, "Query parameter 'match' is longer than 256 bytes.");
            return;
        }
        const auto page = service.scanKeys(after, match, limit, valueLimit);
        json entries = json::array();
        for (const auto& entry : page.entries) {
            json item{{"key", entry.key},
                      {"value", entry.value},
                      {"valueBytes", entry.valueBytes},
                      {"valueTruncated", entry.value.size() < entry.valueBytes},
                      {"ttlMs", nullptr}};
            if (entry.ttl) {
                item["ttlMs"] = std::max<std::int64_t>(0, entry.ttl->count());
            }
            entries.push_back(std::move(item));
        }
        json body{{"total", page.total},
                  {"matched", page.matched},
                  {"returned", page.entries.size()},
                  {"limit", limit},
                  {"truncated", page.more},
                  {"nextCursor", nullptr},
                  {"entries", std::move(entries)}};
        if (page.more && !page.entries.empty()) {
            body["nextCursor"] = page.entries.back().key;
        }
        sendJson(res, 200, body);
    });

    // What this server is and how it is set up: for the GUI's Server Info
    // page. The configuration (secrets masked) is shown to administrators,
    // or to everyone when authentication is off.
    server.Get("/api/info", [this](const httplib::Request& req, httplib::Response& res) {
        const auto identity = authorize(req, res, Access::Read);
        if (!identity) {
            return;
        }
        const HealthReport report = health.check();
        json components = json::array();
        for (const ComponentHealth& component : report.components) {
            components.push_back(json{{"name", component.name},
                                      {"status", std::string(healthStateName(component.state))},
                                      {"detail", component.detail}});
        }
        json body{{"service", "MiniRedis"},
                  {"version", MINIREDIS_HTTP_VERSION},
                  {"compiler", compilerName()},
                  {"platform", platformName()},
                  {"buildType", MINIREDIS_HTTP_BUILD_TYPE},
                  {"uptimeSeconds", report.uptime.count()},
                  {"status", std::string(healthStateName(report.overall))},
                  {"components", std::move(components)},
                  {"http", json{{"host", config.host},
                                {"port", boundPort.load()},
                                {"rateLimitPerSecond", config.rateLimitPerSecond},
                                {"secureCookies", config.secureCookies},
                                {"allowedOrigins", config.allowedOrigins}}},
                  {"listeners", config.infoListeners},
                  {"authEnabled", security != nullptr && security->enabled()},
                  {"metricsEnabled", config.metricsEnabled},
                  {"persistenceEnabled", service.persistenceStatus().has_value()},
                  {"commands", miniredis::parser::commandTable().size()},
                  {"configuration", nullptr}};
        const bool admin = security == nullptr || !security->enabled() || identity->role == Role::Admin;
        if (admin) {
            json settings = json::array();
            for (const auto& setting : config.infoSettings) {
                settings.push_back(json{{"key", setting.key},
                                        {"value", setting.value},
                                        {"source", setting.source},
                                        {"description", setting.description},
                                        {"reloadable", setting.reloadable}});
            }
            body["configuration"] = std::move(settings);
        }
        sendJson(res, 200, body);
    });

    server.Get("/api/stats", [this](const httplib::Request& req, httplib::Response& res) {
        if (!authorize(req, res, Access::Read)) {
            return;
        }
        const Stats stats = service.stats();
        json body{{"keys", stats.keys},
                  {"dataBytes", stats.dataBytes},
                  {"estimatedMemoryBytes", stats.estimatedMemoryBytes},
                  {"maxMemoryBytes", nullptr},
                  {"expiringKeys", stats.expiringKeys},
                  {"expiredKeys", stats.expiredKeys},
                  {"evictedKeys", stats.evictedKeys},
                  {"processMemoryBytes", nullptr}};
        if (stats.maxMemoryBytes) {
            body["maxMemoryBytes"] = *stats.maxMemoryBytes;
        }
        if (stats.processMemoryBytes) {
            body["processMemoryBytes"] = *stats.processMemoryBytes;
        }
        body["persistence"] = json{{"enabled", false}};
        if (const auto persistence = service.persistenceStatus()) {
            const auto optionalTime = [](const std::optional<std::int64_t>& value) -> json {
                return value ? json(*value) : json(nullptr);
            };
            body["persistence"] = json{
                {"enabled", true},
                {"healthy", persistence->healthy},
                {"failure", persistence->failure},
                {"fsync", std::string(miniredis::persistence::fsyncPolicyName(persistence->fsync))},
                {"aofSegment", persistence->segment},
                {"aofBytesSinceSnapshot", persistence->aofBytes},
                {"lastSequence", persistence->lastSequence},
                {"writtenSequence", persistence->writtenSequence},
                {"syncedSequence", persistence->syncedSequence},
                {"lastSyncUnixMs", optionalTime(persistence->lastSyncUnixMs)},
                {"lastSnapshotUnixMs", optionalTime(persistence->lastSnapshotUnixMs)},
                {"lastSnapshotBytes", persistence->lastSnapshotBytes},
                {"lastSnapshotMs", persistence->lastSnapshotDuration.count()},
                {"snapshots", persistence->snapshots},
                {"snapshotFailures", persistence->snapshotFailures},
                {"recoveredKeys", persistence->recovery.keys},
                {"recoveryMs", persistence->recovery.duration.count()},
            };
        }
        sendJson(res, 200, body);
    });

    // Unknown routes, wrong methods and oversized bodies get a JSON body
    // too, unless a handler already wrote one.
    server.set_error_handler([](const httplib::Request& req, httplib::Response& res) {
        // cpp-httplib answers 404 for a known path with the wrong method;
        // report it as 405 with the methods the path does support.
        if (res.status == 404) {
            if (const char* allowed = allowedMethods(req.path)) {
                res.status = 405;
                res.set_header("Allow", allowed);
            }
        }
        if (res.body.empty()) {
            std::string message = "Request failed.";
            switch (res.status) {
            case 404: message = "Not found."; break;
            case 405: message = "Method not allowed."; break;
            case 413: message = "Request body too large."; break;
            default: break;
            }
            sendError(res, res.status, message);
        }
        return httplib::Server::HandlerResponse::Handled;
    });

    server.set_exception_handler([](const httplib::Request& req, httplib::Response& res, std::exception_ptr error) {
        // Error isolation: the request fails, the server carries on. The
        // path is logged, never the body (it may hold values).
        std::string what = "unknown exception";
        try {
            if (error) {
                std::rethrow_exception(error);
            }
        } catch (const std::exception& e) {
            what = e.what();
        } catch (...) {
        }
        log::error("http", req.method + " " + log::printable(req.path) + " failed: " + what);
        sendError(res, 500, "Internal server error.");
    });
}

void HttpServer::Impl::handleCommand(const httplib::Request& req, httplib::Response& res)
{
    const json body = json::parse(req.body, nullptr, /*allow_exceptions=*/false);
    if (body.is_discarded()) {
        sendError(res, 400, "Request body must be valid JSON.");
        return;
    }
    if (!body.is_object() || !body.contains("command") || !body["command"].is_string()) {
        sendError(res, 400, "Request body must be a JSON object with a string field \"command\".");
        return;
    }
    const std::string command = body["command"].get<std::string>();
    // One request is one command line, as in the CLI. Line breaks would let
    // a value contain characters the CLI can never produce.
    if (command.find_first_of("\r\n") != std::string::npos) {
        sendError(res, 400, "The command must be a single line.");
        return;
    }
    // The access the command needs; an unknown command needs only a login
    // (the processor then reports it as unknown).
    const std::size_t start = command.find_first_not_of(" \t");
    const std::string name =
        start == std::string::npos ? std::string() : command.substr(start, command.find_first_of(" \t", start) - start);
    const auto* info = miniredis::parser::findCommand(name);
    const Access access = info != nullptr ? miniredis::security::commandAccess(info->type) : Access::Read;
    if (!authorize(req, res, access == Access::Public ? Access::Read : access)) {
        return;
    }
    sendJson(res, 200, commandResultToJson(service.execute(command)));
}

void HttpServer::Impl::configureSecurityRoutes()
{
    // The caller's login state; also how the GUI learns the CSRF token
    // after a page reload (the cookie itself is not readable by scripts).
    server.Get("/api/session", [this](const httplib::Request& req, httplib::Response& res) {
        if (!authEnabled()) {
            sendJson(res, 200,
                     json{{"authEnabled", false}, {"authenticated", true}, {"username", nullptr},
                          {"role", "admin"}, {"csrfToken", nullptr}});
            return;
        }
        const std::string token = cookieValue(req, kSessionCookie);
        const auto session = token.empty() ? std::nullopt
                                           : security->sessions().touch(token, std::chrono::steady_clock::now());
        const auto who = session ? security->identity(session->user) : std::nullopt;
        if (!who) {
            sendJson(res, 200,
                     json{{"authEnabled", true}, {"authenticated", false}, {"username", nullptr}, {"role", nullptr},
                          {"csrfToken", nullptr}});
            return;
        }
        sendJson(res, 200,
                 json{{"authEnabled", true},
                      {"authenticated", true},
                      {"username", who->user},
                      {"role", std::string(miniredis::security::roleName(who->role))},
                      {"csrfToken", session->csrfToken}});
    });

    server.Post("/api/login", [this](const httplib::Request& req, httplib::Response& res) {
        if (!authEnabled()) {
            sendError(res, 400, "Authentication is not enabled on this server.");
            return;
        }
        const json body = json::parse(req.body, nullptr, /*allow_exceptions=*/false);
        if (!body.is_object() || !body.contains("username") || !body["username"].is_string() ||
            !body.contains("password") || !body["password"].is_string()) {
            sendError(res, 400, "Request body must be a JSON object with string fields \"username\" and \"password\".");
            return;
        }
        const auto result = security->login(body["username"].get<std::string>(),
                                            body["password"].get<std::string>(), req.remote_addr);
        if (!result.identity) {
            if (result.throttled) {
                res.set_header("Retry-After", std::to_string(security->config().lockout.count()));
            }
            sendError(res, result.throttled ? 429 : 401,
                      result.throttled ? result.error + "." : "Invalid username or password.");
            return;
        }
        // A new session on every login (no fixation): any old one is dropped.
        if (const std::string old = cookieValue(req, kSessionCookie); !old.empty()) {
            security->sessions().remove(old);
        }
        const auto created = security->sessions().create(result.identity->user, std::chrono::steady_clock::now());
        setSessionCookie(res, created.token, security->config().sessionLifetime);
        sendJson(res, 200,
                 json{{"authEnabled", true},
                      {"authenticated", true},
                      {"username", result.identity->user},
                      {"role", std::string(miniredis::security::roleName(result.identity->role))},
                      {"csrfToken", created.csrfToken}});
    });

    server.Post("/api/logout", [this](const httplib::Request& req, httplib::Response& res) {
        if (authEnabled()) {
            if (const std::string token = cookieValue(req, kSessionCookie); !token.empty()) {
                security->sessions().remove(token);
            }
            setSessionCookie(res, "", std::chrono::seconds(0));
        }
        sendJson(res, 200, json{{"status", "success"}});
    });

    const auto userJson = [](const miniredis::security::User& user) {
        return json{{"username", user.name}, {"role", std::string(miniredis::security::roleName(user.role))}};
    };
    const auto requireAuthEnabled = [this](httplib::Response& res) {
        if (!authEnabled()) {
            sendError(res, 400, "Authentication is not enabled on this server.");
            return false;
        }
        return true;
    };

    server.Get("/api/users", [this, userJson, requireAuthEnabled](const httplib::Request& req, httplib::Response& res) {
        if (!requireAuthEnabled(res) || !authorize(req, res, Access::Admin)) {
            return;
        }
        json users = json::array();
        for (const auto& user : security->users().list()) {
            users.push_back(userJson(user));
        }
        sendJson(res, 200, json{{"users", std::move(users)}});
    });

    server.Post("/api/users", [this, requireAuthEnabled](const httplib::Request& req, httplib::Response& res) {
        if (!requireAuthEnabled(res)) {
            return;
        }
        const auto who = authorize(req, res, Access::Admin);
        if (!who) {
            return;
        }
        const json body = json::parse(req.body, nullptr, /*allow_exceptions=*/false);
        if (!body.is_object() || !body.contains("username") || !body["username"].is_string() ||
            !body.contains("password") || !body["password"].is_string() || !body.contains("role") ||
            !body["role"].is_string()) {
            sendError(res, 400, "Request body must have string fields \"username\", \"password\" and \"role\".");
            return;
        }
        const auto role = miniredis::security::parseRole(body["role"].get<std::string>());
        if (!role) {
            sendError(res, 400, "Unknown role (readonly, readwrite or admin).");
            return;
        }
        const std::string name = body["username"].get<std::string>();
        try {
            security->users().add(name, body["password"].get<std::string>(), *role);
        } catch (const miniredis::security::SecurityError& error) {
            sendError(res, 400, error.what());
            return;
        }
        log::info("security", "'" + who->user + "' added user '" + name + "' (" +
                                  std::string(miniredis::security::roleName(*role)) + ")");
        sendJson(res, 201, json{{"username", name}, {"role", std::string(miniredis::security::roleName(*role))}});
    });

    server.Put(R"(/api/users/([A-Za-z0-9._-]{1,64}))", [this, requireAuthEnabled](const httplib::Request& req,
                                                                                  httplib::Response& res) {
        if (!requireAuthEnabled(res)) {
            return;
        }
        const std::string name = req.matches[1];
        // Anyone may change their own password; everything else is admin's.
        const auto who = authorize(req, res, Access::Read);
        if (!who) {
            return;
        }
        const json body = json::parse(req.body, nullptr, /*allow_exceptions=*/false);
        if (!body.is_object() || (body.contains("role") && !body["role"].is_string()) ||
            (body.contains("password") && !body["password"].is_string()) ||
            (!body.contains("role") && !body.contains("password"))) {
            sendError(res, 400, "Request body must have a string field \"role\" and/or \"password\".");
            return;
        }
        const bool self = name == who->user;
        if (who->role != Role::Admin && (!self || body.contains("role"))) {
            sendError(res, 403, "Your role (" + std::string(miniredis::security::roleName(who->role)) +
                                    ") does not allow this.");
            return;
        }
        try {
            if (body.contains("role")) {
                const auto role = miniredis::security::parseRole(body["role"].get<std::string>());
                if (!role) {
                    sendError(res, 400, "Unknown role (readonly, readwrite or admin).");
                    return;
                }
                security->users().setRole(name, *role);
                log::info("security", "'" + who->user + "' set the role of '" + name + "' to " +
                                          std::string(miniredis::security::roleName(*role)));
            }
            if (body.contains("password")) {
                security->users().setPassword(name, body["password"].get<std::string>());
                if (!self) {
                    security->sessions().removeUser(name); // a reset password logs the user out
                }
                log::info("security", "'" + who->user + "' changed the password of '" + name + "'");
            }
        } catch (const miniredis::security::SecurityError& error) {
            sendError(res, 400, error.what());
            return;
        }
        const auto user = security->users().find(name);
        sendJson(res, 200, user ? json{{"username", user->name},
                                       {"role", std::string(miniredis::security::roleName(user->role))}}
                                : json{{"username", name}});
    });

    server.Delete(R"(/api/users/([A-Za-z0-9._-]{1,64}))", [this, requireAuthEnabled](const httplib::Request& req,
                                                                                     httplib::Response& res) {
        if (!requireAuthEnabled(res)) {
            return;
        }
        const auto who = authorize(req, res, Access::Admin);
        if (!who) {
            return;
        }
        const std::string name = req.matches[1];
        try {
            security->users().remove(name);
        } catch (const miniredis::security::SecurityError& error) {
            sendError(res, 400, error.what());
            return;
        }
        security->sessions().removeUser(name);
        log::info("security", "'" + who->user + "' removed user '" + name + "'");
        sendJson(res, 200, json{{"status", "success"}});
    });
}

HttpServer::HttpServer(MiniRedisService& service, ServerConfig config, miniredis::security::Security* security)
    : impl_(std::make_unique<Impl>(service, std::move(config), security))
{
}

HttpServer::~HttpServer() = default;

int HttpServer::bind()
{
    const int port = impl_->config.port == 0
                         ? impl_->server.bind_to_any_port(impl_->config.host)
                         : (impl_->server.bind_to_port(impl_->config.host, impl_->config.port) ? impl_->config.port : -1);
    impl_->boundPort.store(port);
    return port;
}

bool HttpServer::listen()
{
    return impl_->server.listen_after_bind();
}

void HttpServer::stop()
{
    impl_->server.stop();
}

HealthMonitor& HttpServer::health()
{
    return impl_->health;
}

void HttpServer::waitUntilReady() const
{
    impl_->server.wait_until_ready();
}

} // namespace miniredis::server
