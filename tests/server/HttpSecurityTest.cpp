// Negative tests of the HTTP API's security (docs/security.md): sessions in
// HttpOnly cookies, CSRF tokens, roles, user management, login throttling,
// origin checks, rate limiting and hardening headers. Runs the real HTTP
// server in-process on a free loopback port.

#include "security/Security.hpp"
#include "server/HttpServer.hpp"
#include "server/MiniRedisService.hpp"
#include "server/ServerConfig.hpp"

#include "support/TestHarness.hpp"

#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#include <httplib.h>
#include <nlohmann/json.hpp>

using nlohmann::json;
using namespace miniredis::security;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

constexpr const char* kOrigin = "http://gui.test";
constexpr const char* kAdminPassword = "admin-password-1";

// One server with authentication on, for the whole file.
struct Fixture {
    explicit Fixture(unsigned rateLimit = 0, bool secureCookies = false, std::string metricsToken = "")
    {
        const fs::path directory = fs::temp_directory_path() / "miniredis_http_security";
        std::error_code ignored;
        fs::remove_all(directory, ignored);
        fs::create_directories(directory);
        SecurityConfig securityConfig;
        securityConfig.enabled = true;
        securityConfig.usersFile = directory / "users.db";
        securityConfig.initialAdminPassword = kAdminPassword;
        securityConfig.maxFailures = 3;
        securityConfig.lockout = 30s;
        security = std::make_unique<Security>(securityConfig);
        security->users().add("reader", "reader-password", Role::ReadOnly);
        security->users().add("writer", "writer-password", Role::ReadWrite);

        miniredis::server::ServerConfig config;
        config.host = "127.0.0.1";
        config.port = 0;
        config.allowedOrigins = {kOrigin};
        config.rateLimitPerSecond = rateLimit;
        config.secureCookies = secureCookies;
        config.metricsToken = std::move(metricsToken);
        server = std::make_unique<miniredis::server::HttpServer>(service, config, security.get());
        port = server->bind();
        thread = std::thread([this] { server->listen(); });
        server->waitUntilReady();
    }
    ~Fixture()
    {
        server->stop();
        thread.join();
    }
    Fixture(const Fixture&) = delete;
    Fixture& operator=(const Fixture&) = delete;

    [[nodiscard]] std::unique_ptr<httplib::Client> client() const
    {
        auto c = std::make_unique<httplib::Client>("127.0.0.1", port);
        c->set_connection_timeout(5);
        c->set_read_timeout(10);
        return c;
    }

    miniredis::server::MiniRedisService service;
    std::unique_ptr<Security> security;
    std::unique_ptr<miniredis::server::HttpServer> server;
    int port = 0;
    std::thread thread;
};

// A browser-like session: keeps the cookie and the CSRF token.
struct Browser {
    explicit Browser(const Fixture& fixture) : http(fixture.client()) {}

    httplib::Headers headers(bool withCsrf = true) const
    {
        httplib::Headers h{{"Origin", kOrigin}};
        if (!cookie.empty()) {
            h.emplace("Cookie", cookie);
        }
        if (withCsrf && !csrf.empty()) {
            h.emplace("X-CSRF-Token", csrf);
        }
        return h;
    }

    httplib::Result login(const std::string& user, const std::string& password)
    {
        auto result = http->Post("/api/login", headers(), json{{"username", user}, {"password", password}}.dump(),
                                 "application/json");
        if (result && result->status == 200) {
            const std::string setCookie = result->get_header_value("Set-Cookie");
            cookie = setCookie.substr(0, setCookie.find(';'));
            csrf = json::parse(result->body)["csrfToken"].get<std::string>();
        }
        return result;
    }

    httplib::Result command(const std::string& line, bool withCsrf = true)
    {
        return http->Post("/api/command", headers(withCsrf), json{{"command", line}}.dump(), "application/json");
    }

    std::unique_ptr<httplib::Client> http;
    std::string cookie;
    std::string csrf;
};

int status(const httplib::Result& result)
{
    return result ? result->status : -1;
}

void everythingButHealthNeedsALogin(const Fixture& fixture)
{
    auto c = fixture.client();
    CHECK(status(c->Get("/api/health")) == 200);
    CHECK(status(c->Get("/api/keys")) == 401);
    CHECK(status(c->Get("/api/stats")) == 401);
    CHECK(status(c->Get("/api/users")) == 401);
    CHECK(status(c->Get("/api/cluster")) == 401);
    CHECK(status(c->Post("/api/command", R"({"command":"GET k"})", "application/json")) == 401);
    CHECK(status(c->Post("/api/command", R"({"command":"PING"})", "application/json")) == 401);
    CHECK(status(c->Post("/api/command", R"({"command":"NOSUCH"})", "application/json")) == 401);
    // A made-up or stale cookie is no better.
    httplib::Headers forged{{"Cookie", "mr_session=" + std::string(64, 'a')}};
    CHECK(status(c->Get("/api/keys", forged)) == 401);
    const auto session = c->Get("/api/session");
    CHECK(status(session) == 200);
    const json body = json::parse(session->body);
    CHECK(body["authEnabled"] == true && body["authenticated"] == false && body["csrfToken"].is_null());
}

void loginSetsAHardenedCookie(const Fixture& fixture)
{
    Browser browser(fixture);
    const auto result = browser.login("admin", kAdminPassword);
    CHECK(status(result) == 200);
    const std::string cookie = result->get_header_value("Set-Cookie");
    CHECK(cookie.rfind("mr_session=", 0) == 0);
    CHECK(cookie.find("HttpOnly") != std::string::npos);
    CHECK(cookie.find("SameSite=Strict") != std::string::npos);
    CHECK(cookie.find("Path=/") != std::string::npos);
    CHECK(cookie.find("Secure") == std::string::npos); // off unless configured
    const json body = json::parse(result->body);
    CHECK(body["username"] == "admin" && body["role"] == "admin");
    // The session token is only in the cookie, never in the body.
    CHECK(result->body.find(browser.cookie.substr(11)) == std::string::npos);
    CHECK(body.find("password") == body.end());
    CHECK(status(browser.http->Get("/api/keys", browser.headers())) == 200);
    const auto session = browser.http->Get("/api/session", browser.headers());
    CHECK(json::parse(session->body)["csrfToken"] == browser.csrf);
}

void wrongCredentialsAreRefusedAlike(const Fixture& fixture)
{
    Browser a(fixture);
    Browser b(fixture);
    const auto wrongPassword = a.login("reader", "not-the-password");
    const auto unknownUser = b.login("nobody-here", "not-the-password");
    CHECK(status(wrongPassword) == 401 && status(unknownUser) == 401);
    CHECK(wrongPassword->body == unknownUser->body);
    CHECK(wrongPassword->get_header_value("Set-Cookie").empty());
    auto c = fixture.client();
    CHECK(status(c->Post("/api/login", "not json", "application/json")) == 400);
    CHECK(status(c->Post("/api/login", R"({"username":"admin"})", "application/json")) == 400);
    CHECK(status(c->Post("/api/login", R"({"username":"admin","password":5})", "application/json")) == 400);
}

void writesNeedTheCsrfToken(const Fixture& fixture)
{
    Browser browser(fixture);
    CHECK(status(browser.login("writer", "writer-password")) == 200);
    CHECK(status(browser.command("SET k v", /*withCsrf=*/false)) == 403);
    httplib::Headers wrong = browser.headers(false);
    wrong.emplace("X-CSRF-Token", std::string(64, '0'));
    CHECK(status(browser.http->Post("/api/command", wrong, R"({"command":"SET k v"})", "application/json")) == 403);
    CHECK(status(browser.command("SET k v")) == 200);
    // Another session's token does not work either.
    Browser other(fixture);
    CHECK(status(other.login("writer", "writer-password")) == 200);
    httplib::Headers mixed = browser.headers(false);
    mixed.emplace("X-CSRF-Token", other.csrf);
    CHECK(status(browser.http->Post("/api/command", mixed, R"({"command":"SET k w"})", "application/json")) == 403);
    // Reads (GET) do not need it.
    CHECK(status(browser.http->Get("/api/stats", browser.headers(false))) == 200);
}

void rolesLimitCommands(const Fixture& fixture)
{
    Browser reader(fixture);
    CHECK(status(reader.login("reader", "reader-password")) == 200);
    CHECK(status(reader.command("GET k")) == 200);
    CHECK(status(reader.command("SET k v")) == 403);
    CHECK(status(reader.command("  set k v")) == 403); // case and spaces do not slip through
    // Every separator the parser accepts is a separator for the access
    // check too (a vertical tab or form feed must not hide the command).
    CHECK(status(reader.command("FLUSHDB\f")) == 403);
    CHECK(status(reader.command("SET\vk v")) == 403);
    CHECK(status(reader.command("CLUSTER\vSETUP")) == 403);
    CHECK(status(reader.command("\fINCR n")) == 403);
    CHECK(status(reader.command("INCR n")) == 403);
    CHECK(status(reader.command("FLUSHDB")) == 403);
    CHECK(status(reader.http->Get("/api/users", reader.headers())) == 403);
    // Cluster status is readable; cluster administration is for admins
    // (the subcommand decides, however it is spelled).
    CHECK(status(reader.http->Get("/api/cluster", reader.headers())) == 200);
    CHECK(status(reader.command("CLUSTER INFO")) == 200);
    CHECK(status(reader.command("cluster nodes")) == 200);
    CHECK(status(reader.command("CLUSTER SETUP")) == 403);
    CHECK(status(reader.command("cluster  promote force")) == 403);
    CHECK(status(reader.command("CLUSTER MIGRATE 0-10 abc")) == 403);
    CHECK(status(reader.command("CLUSTER FORGET abc")) == 403);

    Browser writer(fixture);
    CHECK(status(writer.login("writer", "writer-password")) == 200);
    CHECK(status(writer.command("SET k v")) == 200);
    CHECK(status(writer.command("CLEAR")) == 403);
    CHECK(status(writer.command("CLUSTER UNFENCE")) == 403);
    CHECK(status(writer.command("CLUSTER REBALANCE")) == 403);
    CHECK(status(writer.http->Post("/api/users", writer.headers(),
                                   R"({"username":"x","password":"x-password","role":"admin"})",
                                   "application/json")) == 403);
}

void userManagement(const Fixture& fixture)
{
    Browser admin(fixture);
    CHECK(status(admin.login("admin", kAdminPassword)) == 200);
    const auto list = admin.http->Get("/api/users", admin.headers());
    CHECK(status(list) == 200);
    CHECK(json::parse(list->body)["users"].size() == 3);
    CHECK(list->body.find("argon2") == std::string::npos); // no hashes
    const auto create = [&](const std::string& body) {
        return admin.http->Post("/api/users", admin.headers(), body, "application/json");
    };
    CHECK(status(create(R"({"username":"temp","password":"temp-password","role":"readwrite"})")) == 201);
    CHECK(status(create(R"({"username":"temp","password":"temp-password","role":"readwrite"})")) == 400);
    CHECK(status(create(R"({"username":"bad name","password":"temp-password","role":"readonly"})")) == 400);
    CHECK(status(create(R"({"username":"weak","password":"short","role":"readonly"})")) == 400);
    CHECK(status(create(R"({"username":"x","password":"temp-password","role":"root"})")) == 400);
    CHECK(status(create(R"({"username":"x"})")) == 400);

    Browser temp(fixture);
    CHECK(status(temp.login("temp", "temp-password")) == 200);
    CHECK(status(temp.command("SET t 1")) == 200);
    // A role change applies to open sessions at once.
    CHECK(status(admin.http->Put("/api/users/temp", admin.headers(), R"({"role":"readonly"})", "application/json")) ==
          200);
    CHECK(status(temp.command("SET t 2")) == 403);
    // Users may change their own password, not their role or others'.
    CHECK(status(temp.http->Put("/api/users/temp", temp.headers(), R"({"password":"temp-password-2"})",
                                "application/json")) == 200);
    CHECK(status(temp.http->Put("/api/users/temp", temp.headers(), R"({"role":"admin"})", "application/json")) ==
          403);
    CHECK(status(temp.http->Put("/api/users/reader", temp.headers(), R"({"password":"hijacked-1"})",
                                "application/json")) == 403);
    // The last admin is protected.
    CHECK(status(admin.http->Delete("/api/users/admin", admin.headers())) == 400);
    CHECK(status(admin.http->Put("/api/users/admin", admin.headers(), R"({"role":"readonly"})",
                                 "application/json")) == 400);
    // Deleting a user ends their sessions.
    CHECK(status(admin.http->Delete("/api/users/temp", admin.headers())) == 200);
    CHECK(status(temp.http->Get("/api/keys", temp.headers())) == 401);
    CHECK(status(admin.http->Delete("/api/users/temp", admin.headers())) == 400);
    // Writes to users need the CSRF token too.
    CHECK(status(admin.http->Delete("/api/users/reader", admin.headers(false))) == 403);
}

void passwordChangeEndsOtherSessions(const Fixture& fixture)
{
    Browser admin(fixture);
    CHECK(status(admin.login("admin", kAdminPassword)) == 200);
    CHECK(status(admin.http->Post("/api/users", admin.headers(),
                                  R"({"username":"rotator","password":"rotator-password","role":"readwrite"})",
                                  "application/json")) == 201);
    Browser first(fixture);
    Browser second(fixture);
    CHECK(status(first.login("rotator", "rotator-password")) == 200);
    CHECK(status(second.login("rotator", "rotator-password")) == 200);
    // Changing one's own password keeps this session and ends the others.
    CHECK(status(first.http->Put("/api/users/rotator", first.headers(), R"({"password":"rotator-password-2"})",
                                 "application/json")) == 200);
    CHECK(status(first.command("SET r 1")) == 200);
    CHECK(status(second.command("SET r 2")) == 401);
    // An administrator's reset ends every session of the user.
    CHECK(status(admin.http->Put("/api/users/rotator", admin.headers(), R"({"password":"rotator-password-3"})",
                                 "application/json")) == 200);
    CHECK(status(first.command("SET r 3")) == 401);
    CHECK(status(admin.http->Delete("/api/users/rotator", admin.headers())) == 200);
}

void dnsRebindingIsRefused(const Fixture& fixture)
{
    // The server listens on 127.0.0.1: requests addressed to another host
    // name (a rebinding domain) are refused; loopback names are not.
    auto http = fixture.client();
    const auto foreign = http->Get("/api/health", httplib::Headers{{"Host", "attacker.example"}});
    CHECK(status(foreign) == 421);
    CHECK(status(http->Get("/api/health", httplib::Headers{{"Host", "attacker.example:" + std::to_string(fixture.port)}})) == 421);
    CHECK(status(http->Get("/api/health", httplib::Headers{{"Host", "localhost:" + std::to_string(fixture.port)}})) == 200);
    CHECK(status(http->Get("/api/health", httplib::Headers{{"Host", "127.0.0.1"}})) == 200);
    CHECK(status(http->Get("/api/health", httplib::Headers{{"Host", "[::1]:" + std::to_string(fixture.port)}})) == 200);
    // The host of an allowed origin (here http://gui.test) is accepted.
    CHECK(status(http->Get("/api/health", httplib::Headers{{"Host", "gui.test"}})) == 200);
}

void logoutEndsTheSession(const Fixture& fixture)
{
    Browser browser(fixture);
    CHECK(status(browser.login("reader", "reader-password")) == 200);
    const auto out = browser.http->Post("/api/logout", browser.headers(), "", "application/json");
    CHECK(status(out) == 200);
    CHECK(out->get_header_value("Set-Cookie").find("Max-Age=0") != std::string::npos);
    CHECK(status(browser.http->Get("/api/keys", browser.headers())) == 401);
    // A second login gets a new session; the old cookie stays dead.
    const std::string old = browser.cookie;
    CHECK(status(browser.login("reader", "reader-password")) == 200);
    CHECK(browser.cookie != old);
}

void foreignOriginsCannotWrite(const Fixture& fixture)
{
    auto c = fixture.client();
    const httplib::Headers evil{{"Origin", "http://evil.test"}};
    // Not even a login attempt (login CSRF), and no CORS grant.
    const auto login = c->Post("/api/login", evil, json{{"username", "admin"}, {"password", kAdminPassword}}.dump(),
                               "application/json");
    CHECK(status(login) == 403);
    CHECK(login->get_header_value("Set-Cookie").empty());
    CHECK(login->get_header_value("Access-Control-Allow-Origin").empty());
    const auto preflight = c->Options("/api/command", evil);
    CHECK(status(preflight) == 403);
    // The allowed origin gets credentials, never a wildcard.
    const auto allowed = c->Options("/api/command", httplib::Headers{{"Origin", kOrigin}});
    CHECK(allowed->get_header_value("Access-Control-Allow-Origin") == kOrigin);
    CHECK(allowed->get_header_value("Access-Control-Allow-Credentials") == "true");
}

void hardeningHeaders(const Fixture& fixture)
{
    auto c = fixture.client();
    for (const auto& result : {c->Get("/api/health"), c->Get("/api/keys"), c->Get("/no/such/path")}) {
        CHECK(result);
        CHECK(result->get_header_value("X-Content-Type-Options") == "nosniff");
        CHECK(result->get_header_value("X-Frame-Options") == "DENY");
        CHECK(result->get_header_value("Cache-Control") == "no-store");
        CHECK(result->get_header_value("Referrer-Policy") == "no-referrer");
        CHECK(result->get_header_value("Content-Security-Policy").find("default-src 'none'") != std::string::npos);
    }
}

void loginThrottling(const Fixture& fixture)
{
    Browser attacker(fixture);
    for (int i = 0; i < 3; ++i) {
        CHECK(status(attacker.login("writer", "guess-" + std::to_string(i))) == 401);
    }
    const auto locked = attacker.login("writer", "writer-password");
    CHECK(status(locked) == 429);
    CHECK(!locked->get_header_value("Retry-After").empty());
}

void rateLimiting()
{
    const Fixture limited(/*rateLimit=*/5, /*secureCookies=*/true);
    auto c = limited.client();
    int ok = 0;
    int refused = 0;
    for (int i = 0; i < 40; ++i) {
        const int code = status(c->Get("/api/session"));
        (code == 429 ? refused : ok) += 1;
    }
    CHECK(ok >= 10 && ok <= 14); // a burst of 2 x 5, plus refills while sending
    CHECK(refused > 0);
    // Health checks are never limited.
    CHECK(status(c->Get("/api/health")) == 200);
    // ...and Secure cookies when configured.
    std::this_thread::sleep_for(1500ms);
    Browser browser(limited);
    const auto login = browser.login("admin", kAdminPassword);
    CHECK(status(login) == 200);
    CHECK(login->get_header_value("Set-Cookie").find("; Secure") != std::string::npos);
}

void metricsNeedALogin(const Fixture& fixture)
{
    auto c = fixture.client();
    CHECK(status(c->Get("/metrics")) == 401);
    CHECK(status(c->Get("/api/metrics")) == 401);
    Browser reader(fixture);
    CHECK(status(reader.login("reader", "reader-password")) == 200);
    CHECK(status(reader.http->Get("/metrics", reader.headers())) == 200);
    const auto json = reader.http->Get("/api/metrics", reader.headers());
    CHECK(status(json) == 200);
    // Login outcomes are counted; passwords and names are not in the data.
    CHECK(json->body.find("miniredis_logins_total") != std::string::npos);
    CHECK(json->body.find("reader-password") == std::string::npos);
}

void infoHidesConfigurationFromNonAdmins(const Fixture& fixture)
{
    auto c = fixture.client();
    CHECK(status(c->Get("/api/info")) == 401);
    Browser reader(fixture);
    CHECK(status(reader.login("reader", "reader-password")) == 200);
    const auto info = reader.http->Get("/api/info", reader.headers());
    CHECK(status(info) == 200);
    CHECK(info->body.find("\"configuration\":null") != std::string::npos);
    CHECK(info->body.find("\"authEnabled\":true") != std::string::npos);
    Browser admin(fixture);
    CHECK(status(admin.login("admin", kAdminPassword)) == 200);
    const auto full = admin.http->Get("/api/info", admin.headers());
    CHECK(status(full) == 200);
    CHECK(full->body.find("\"configuration\":[") != std::string::npos);
}

void metricsBearerToken()
{
    const std::string token = "0123456789abcdef-scrape";
    const Fixture withToken(0, false, token);
    auto c = withToken.client();
    CHECK(status(c->Get("/metrics")) == 401);
    CHECK(status(c->Get("/metrics", httplib::Headers{{"Authorization", "Bearer wrong-token-wrong-token"}})) == 401);
    CHECK(status(c->Get("/metrics", httplib::Headers{{"Authorization", token}})) == 401); // no scheme
    const auto ok = c->Get("/metrics", httplib::Headers{{"Authorization", "Bearer " + token}});
    CHECK(status(ok) == 200);
    CHECK(ok->body.find("# TYPE miniredis_logins_total counter") != std::string::npos);
    // The token opens /metrics only; the JSON API still needs a session.
    CHECK(status(c->Get("/api/metrics", httplib::Headers{{"Authorization", "Bearer " + token}})) == 401);
}

} // namespace

int main()
{
    useMinimumHashCostForTesting();
    const Fixture fixture;
    return miniredis::testing::runTests({
        {"everything but health needs a login", [&] { everythingButHealthNeedsALogin(fixture); }},
        {"login sets a hardened cookie", [&] { loginSetsAHardenedCookie(fixture); }},
        {"wrong credentials are refused alike", [&] { wrongCredentialsAreRefusedAlike(fixture); }},
        {"writes need the CSRF token", [&] { writesNeedTheCsrfToken(fixture); }},
        {"roles limit commands", [&] { rolesLimitCommands(fixture); }},
        {"user management", [&] { userManagement(fixture); }},
        {"logout ends the session", [&] { logoutEndsTheSession(fixture); }},
        {"a password change ends other sessions", [&] { passwordChangeEndsOtherSessions(fixture); }},
        {"DNS rebinding is refused", [&] { dnsRebindingIsRefused(fixture); }},
        {"foreign origins cannot write", [&] { foreignOriginsCannotWrite(fixture); }},
        {"hardening headers", [&] { hardeningHeaders(fixture); }},
        {"metrics need a login", [&] { metricsNeedALogin(fixture); }},
        {"server info hides the configuration from non-admins", [&] { infoHidesConfigurationFromNonAdmins(fixture); }},
        // Last with this fixture: it locks 127.0.0.1 out for 30 s.
        {"login throttling", [&] { loginThrottling(fixture); }},
        {"rate limiting and Secure cookies", rateLimiting},
        {"metrics bearer token", metricsBearerToken},
    });
}
