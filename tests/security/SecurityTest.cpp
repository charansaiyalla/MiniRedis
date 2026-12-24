// Tests of authentication and authorisation (include/security/Security.hpp):
// roles and command classification, Argon2id hashing through libsodium, the
// users file, failed-login limits, browser sessions, and the TCP guard over
// real connections (RESP and the line protocol).
//
// Most tests are negative: they check what must be refused.

#include "client/Client.hpp"
#include "log/Logger.hpp"
#include "net/TcpClient.hpp"
#include "net/TcpServer.hpp"
#include "net/WireProtocol.hpp"
#include "net/RespProtocol.hpp"
#include "parser/CommandTable.hpp"
#include "security/Security.hpp"
#include "server/MiniRedisService.hpp"

#include "support/TestHarness.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

using namespace miniredis::security;
using namespace std::chrono_literals;
using miniredis::client::Client;
using miniredis::processor::Reply;
namespace fs = std::filesystem;

namespace {

constexpr const char* kAdminPassword = "correct horse battery";

fs::path freshDirectory(const std::string& name)
{
    const fs::path directory = fs::temp_directory_path() / ("miniredis_security_" + name);
    std::error_code ignored;
    fs::remove_all(directory, ignored);
    fs::create_directories(directory);
    return directory;
}

std::string readFile(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

SecurityConfig enabledConfig(const fs::path& directory)
{
    SecurityConfig config;
    config.enabled = true;
    config.usersFile = directory / "users.db";
    config.initialAdminPassword = kAdminPassword;
    config.maxFailures = 3;
    config.lockout = 60s;
    return config;
}

// Collects log records (to check what is, and is not, logged).
struct LogCapture {
    LogCapture()
    {
        miniredis::log::logger().setSink([this](std::string_view line) {
            const std::lock_guard lock(mutex);
            text += std::string(line) + '\n';
        });
    }
    ~LogCapture() { miniredis::log::logger().setSink({}); }
    LogCapture(const LogCapture&) = delete;
    LogCapture& operator=(const LogCapture&) = delete;

    std::string all()
    {
        const std::lock_guard lock(mutex);
        return text;
    }

    std::mutex mutex;
    std::string text;
};

bool isError(const std::optional<Reply>& reply, std::string_view prefix)
{
    return reply && reply->type == Reply::Type::Error && reply->text.rfind(prefix, 0) == 0;
}

// --- Roles and access ---------------------------------------------------------------

void everyCommandIsClassified()
{
    // Default deny means an unclassified command is refused to everyone;
    // every real command must therefore have a level.
    for (const auto& info : miniredis::parser::commandTable()) {
        const Access access = commandAccess(info.type);
        CHECK(access != Access::Denied);
        // A command that writes is never readable by read-only users.
        if (info.writes) {
            CHECK(access == Access::Write || access == Access::Admin);
        }
    }
    CHECK(commandAccess(static_cast<miniredis::parser::CommandType>(9999)) == Access::Denied);
}

void roleMatrix()
{
    CHECK(allows(Role::ReadOnly, Access::Read));
    CHECK(!allows(Role::ReadOnly, Access::Write));
    CHECK(!allows(Role::ReadOnly, Access::Admin));
    CHECK(allows(Role::ReadWrite, Access::Write));
    CHECK(!allows(Role::ReadWrite, Access::Admin));
    CHECK(allows(Role::Admin, Access::Admin));
    for (const Role role : {Role::ReadOnly, Role::ReadWrite, Role::Admin}) {
        CHECK(!allows(role, Access::Denied));
        CHECK(parseRole(roleName(role)) == role);
    }
    CHECK(parseRole("Read-Write") == Role::ReadWrite);
    CHECK(!parseRole("root"));
    CHECK(!parseRole(""));
}

// --- Cryptography -------------------------------------------------------------------

void passwordHashing()
{
    const std::string hash = hashPassword("s3cret-password");
    CHECK(hash.rfind("$argon2id$", 0) == 0);
    CHECK(hash.find("s3cret-password") == std::string::npos);
    CHECK(verifyPassword(hash, "s3cret-password"));
    CHECK(!verifyPassword(hash, "s3cret-passwore"));
    CHECK(!verifyPassword(hash, ""));
    // A random salt: the same password never gives the same hash.
    CHECK(hashPassword("s3cret-password") != hash);
    // Malformed or foreign hashes are refused, not crashed on.
    CHECK(!verifyPassword("", "x"));
    CHECK(!verifyPassword("$2b$10$abcdefghijklmnopqrstuv", "x"));
    CHECK(!verifyPassword("$argon2id$garbage", "x"));
    CHECK(!verifyPassword(std::string(500, '$'), "x"));
}

void tokensAndComparison()
{
    const std::string a = randomToken(32);
    const std::string b = randomToken(32);
    CHECK(a.size() == 64);
    CHECK(a != b);
    CHECK(a.find_first_not_of("0123456789abcdef") == std::string::npos);
    CHECK(constantTimeEquals(a, a));
    CHECK(!constantTimeEquals(a, b));
    CHECK(!constantTimeEquals(a, a.substr(1)));
    CHECK(constantTimeEquals("", ""));
}

void namesAndPasswordRules()
{
    CHECK(checkUserName("alice").empty());
    CHECK(checkUserName("ops.team-1_x").empty());
    CHECK(!checkUserName("").empty());
    CHECK(!checkUserName(std::string(65, 'a')).empty());
    CHECK(!checkUserName("al ice").empty());
    CHECK(!checkUserName("a/b").empty());
    CHECK(!checkUserName("al\nice").empty());
    CHECK(checkPassword("12345678").empty());
    CHECK(!checkPassword("1234567").empty());
    CHECK(!checkPassword(std::string(1025, 'x')).empty());
}

// --- Users file -----------------------------------------------------------------------

void userStorePersistsHashesOnly()
{
    const fs::path directory = freshDirectory("store");
    const fs::path file = directory / "users.db";
    {
        UserStore store(file);
        CHECK(store.size() == 0);
        store.add("admin", "admin-password", Role::Admin);
        store.add("reader", "reader-password", Role::ReadOnly);
        CHECK(store.size() == 2);
        CHECK(store.find("reader")->role == Role::ReadOnly);
        CHECK(!store.find("nobody"));
        CHECK(store.list().at(0).passwordHash.empty()); // list() never exposes hashes
    }
    const std::string content = readFile(file);
    CHECK(content.find("admin-password") == std::string::npos);
    CHECK(content.find("reader-password") == std::string::npos);
    CHECK(content.find("reader readonly $argon2id$") != std::string::npos);
    CHECK(!fs::exists(directory / "users.db.tmp"));

    UserStore reloaded(file);
    CHECK(reloaded.size() == 2);
    CHECK(verifyPassword(reloaded.find("reader")->passwordHash, "reader-password"));
    reloaded.setPassword("reader", "new-password");
    reloaded.setRole("reader", Role::ReadWrite);
    UserStore again(file);
    CHECK(verifyPassword(again.find("reader")->passwordHash, "new-password"));
    CHECK(again.find("reader")->role == Role::ReadWrite);
}

void userStoreRefusals()
{
    const fs::path directory = freshDirectory("refusals");
    UserStore store(directory / "users.db");
    store.add("admin", "admin-password", Role::Admin);
    CHECK_THROWS_AS(store.add("admin", "another-password", Role::ReadOnly), SecurityError); // exists
    CHECK_THROWS_AS(store.add("bad name", "password1", Role::ReadOnly), SecurityError);
    CHECK_THROWS_AS(store.add("short", "short", Role::ReadOnly), SecurityError);
    CHECK_THROWS_AS(store.remove("ghost"), SecurityError);
    CHECK_THROWS_AS(store.setRole("ghost", Role::Admin), SecurityError);
    CHECK_THROWS_AS(store.setPassword("admin", "short"), SecurityError);
    // The last admin can be neither removed nor demoted...
    CHECK_THROWS_AS(store.remove("admin"), SecurityError);
    CHECK_THROWS_AS(store.setRole("admin", Role::ReadWrite), SecurityError);
    CHECK(store.find("admin")->role == Role::Admin);
    // ...but can once there is another.
    store.add("second", "second-password", Role::Admin);
    store.setRole("admin", Role::ReadOnly);
    store.remove("admin");
    CHECK(store.size() == 1);
}

void malformedUsersFileNamesTheLine()
{
    const fs::path directory = freshDirectory("malformed");
    const auto expectError = [&](const std::string& content, const std::string& fragment) {
        {
            std::ofstream out(directory / "users.db", std::ios::binary | std::ios::trunc);
            out << content;
        }
        try {
            UserStore store(directory / "users.db");
            CHECK(false); // must throw
        } catch (const SecurityError& error) {
            const std::string message = error.what();
            CHECK(message.find(fragment) != std::string::npos);
        }
    };
    const std::string hash = hashPassword("password1");
    expectError("# comment\nalice admin\n", "users.db:2: expected");
    expectError("alice root " + hash + "\n", "users.db:1: unknown role");
    expectError("alice admin plaintext\n", "not an Argon2id hash");
    expectError("alice admin " + hash + "\nalice readonly " + hash + "\n", "listed twice");
    expectError("al/ice admin " + hash + "\n", "users.db:1:");
    expectError("alice admin " + hash + " extra\n", "expected");
}

// --- Limits and sessions -------------------------------------------------------------------

void throttleLocksOutAndRecovers()
{
    LoginThrottle throttle(3, 60s);
    const auto start = LoginThrottle::Clock::now();
    CHECK(!throttle.blocked("user:a", start));
    throttle.failure("user:a", start);
    throttle.failure("user:a", start + 1s);
    CHECK(!throttle.blocked("user:a", start + 1s));
    throttle.failure("user:a", start + 2s);
    const auto wait = throttle.blocked("user:a", start + 3s);
    CHECK(wait && wait->count() == 59);
    CHECK(!throttle.blocked("user:b", start + 3s)); // others unaffected
    CHECK(!throttle.blocked("user:a", start + 63s)); // the lockout ends
    // Failures spread wider than the window do not add up.
    LoginThrottle slow(3, 10s);
    slow.failure("k", start);
    slow.failure("k", start + 11s);
    slow.failure("k", start + 22s);
    CHECK(!slow.blocked("k", start + 22s));
    // A success clears the count.
    LoginThrottle cleared(2, 60s);
    cleared.failure("k", start);
    cleared.success("k");
    cleared.failure("k", start);
    CHECK(!cleared.blocked("k", start));
}

void sessionsExpireAndAreRevocable()
{
    SessionStore store(60s, 3600s);
    const auto start = SessionStore::Clock::now();
    const auto created = store.create("alice", start);
    CHECK(created.token.size() == 64);
    CHECK(created.csrfToken.size() == 64);
    CHECK(created.token != created.csrfToken);
    const auto session = store.touch(created.token, start + 30s);
    CHECK(session && session->user == "alice" && session->csrfToken == created.csrfToken);
    // Idle timeout is measured from the last use.
    CHECK(store.touch(created.token, start + 80s));
    CHECK(!store.touch(created.token, start + 200s));
    CHECK(store.size() == 0);
    // Absolute lifetime, however active.
    SessionStore shortLived(60s, 120s);
    const auto token = shortLived.create("bob", start).token;
    for (int s = 30; s <= 120; s += 30) {
        CHECK(shortLived.touch(token, start + std::chrono::seconds(s)));
    }
    CHECK(!shortLived.touch(token, start + 121s));
    // Unknown, malformed and revoked tokens.
    CHECK(!store.touch("", start));
    CHECK(!store.touch(std::string(64, '0'), start));
    CHECK(!store.touch("short", start));
    const auto a = store.create("carol", start).token;
    const auto b = store.create("carol", start).token;
    const auto c = store.create("dave", start).token;
    store.remove(a);
    CHECK(!store.touch(a, start));
    store.removeUser("carol");
    CHECK(!store.touch(b, start));
    CHECK(store.touch(c, start));
}

// --- Security facade --------------------------------------------------------------------------

void firstStartNeedsAnAdminPassword()
{
    const fs::path directory = freshDirectory("first_start");
    SecurityConfig config = enabledConfig(directory);
    config.initialAdminPassword.reset();
    try {
        Security security(config);
        CHECK(false);
    } catch (const SecurityError& error) {
        CHECK(std::string(error.what()).find("MINIREDIS_ADMIN_PASSWORD") != std::string::npos);
    }
    CHECK(!fs::exists(config.usersFile)); // nothing was created
    // A password that is too short is not accepted either.
    config.initialAdminPassword = "short";
    CHECK_THROWS_AS(Security{config}, SecurityError);

    config.initialAdminPassword = kAdminPassword;
    {
        LogCapture logs;
        Security security(config);
        CHECK(security.users().find("admin")->role == Role::Admin);
        CHECK(logs.all().find(kAdminPassword) == std::string::npos);
    }
    // Later starts ignore the variable (and say so).
    config.initialAdminPassword = "another-password";
    LogCapture logs;
    Security again(config);
    CHECK(again.users().size() == 1);
    CHECK(logs.all().find("MINIREDIS_ADMIN_PASSWORD is ignored") != std::string::npos);
    CHECK(again.login("admin", "another-password", "1.2.3.4").error == "invalid username-password pair");
}

void loginOutcomesDoNotRevealUsers()
{
    const fs::path directory = freshDirectory("login");
    Security security(enabledConfig(directory));
    LogCapture logs;
    const LoginResult ok = security.login("admin", kAdminPassword, "10.0.0.1");
    CHECK(ok.identity && ok.identity->user == "admin" && ok.identity->role == Role::Admin);
    const LoginResult wrong = security.login("admin", "wrong-password", "10.0.0.1");
    const LoginResult unknown = security.login("nobody", "wrong-password", "10.0.0.2");
    CHECK(!wrong.identity && !unknown.identity);
    CHECK(wrong.error == unknown.error); // same answer whether the user exists
    const std::string logged = logs.all();
    CHECK(logged.find("Failed login for user 'admin' from 10.0.0.1") != std::string::npos);
    CHECK(logged.find("wrong-password") == std::string::npos);
    CHECK(logged.find(kAdminPassword) == std::string::npos);
}

void repeatedFailuresAreThrottled()
{
    const fs::path directory = freshDirectory("throttle");
    Security security(enabledConfig(directory)); // 3 failures
    for (int i = 0; i < 3; ++i) {
        CHECK(!security.login("admin", "wrong-password", "10.0.0.9").throttled);
    }
    // Locked: even the right password is refused, without being checked.
    const LoginResult locked = security.login("admin", kAdminPassword, "10.0.0.9");
    CHECK(locked.throttled && !locked.identity);
    CHECK(locked.error.find("too many failed login attempts") != std::string::npos);
    // The address is locked for other names too.
    CHECK(security.login("someone", "x-password", "10.0.0.9").throttled);
    // Per user name as well: another address cannot keep guessing admin.
    CHECK(security.login("admin", kAdminPassword, "10.0.0.10").throttled);
}

void identityFollowsRoleChanges()
{
    const fs::path directory = freshDirectory("identity");
    Security security(enabledConfig(directory));
    security.users().add("eve", "eve-password", Role::ReadWrite);
    CHECK(security.identity("eve")->role == Role::ReadWrite);
    security.users().setRole("eve", Role::ReadOnly);
    CHECK(security.identity("eve")->role == Role::ReadOnly);
    security.users().remove("eve");
    CHECK(!security.identity("eve"));
}

void disabledSecurityHasNoUsers()
{
    Security security(SecurityConfig{});
    CHECK(!security.enabled());
    CHECK_THROWS_AS((void)&security.users(), SecurityError);
    CHECK(!security.login("admin", "whatever1", "x").identity);
}

// --- Guard ------------------------------------------------------------------------------------

void guardWithAuthenticationOff()
{
    ClientSession session;
    CHECK(!guardRequest(nullptr, session, {"SET", "k", "v"}, ""));
    CHECK(!guardRequest(nullptr, session, {"FLUSHDB"}, ""));
    CHECK(isError(guardRequest(nullptr, session, {"AUTH", "x"}, ""), "authentication is not enabled"));
    CHECK(isError(guardRequest(nullptr, session, {"USERS"}, ""), "authentication is not enabled"));
}

void guardEnforcesRoles()
{
    const fs::path directory = freshDirectory("guard");
    Security security(enabledConfig(directory));
    security.users().add("reader", "reader-password", Role::ReadOnly);
    security.users().add("writer", "writer-password", Role::ReadWrite);
    const auto run = [&](ClientSession& session, std::vector<std::string> args) {
        return guardRequest(&security, session, args, "127.0.0.1");
    };

    ClientSession anonymous;
    CHECK(isError(run(anonymous, {"GET", "k"}), "NOAUTH"));
    CHECK(isError(run(anonymous, {"PING"}), "NOAUTH"));
    CHECK(isError(run(anonymous, {"WHOAMI"}), "NOAUTH"));
    CHECK(isError(run(anonymous, {"USERS"}), "NOAUTH"));
    CHECK(isError(run(anonymous, {"NOSUCHCOMMAND"}), "NOAUTH"));
    CHECK(!run(anonymous, {"QUIT"})); // public
    CHECK(isError(run(anonymous, {"AUTH"}), "wrong number of arguments"));
    CHECK(isError(run(anonymous, {"AUTH", "reader", "nope-nope"}), "WRONGPASS"));
    CHECK(isError(run(anonymous, {"AUTH", "reader-password"}), "WRONGPASS")); // user "default"

    ClientSession reader;
    CHECK(run(reader, {"auth", "reader", "reader-password"})->text == "OK");
    CHECK(run(reader, {"WHOAMI"})->text == "reader");
    CHECK(!run(reader, {"GET", "k"}));
    CHECK(!run(reader, {"mget", "a", "b"}));
    CHECK(isError(run(reader, {"SET", "k", "v"}), "NOPERM"));
    CHECK(isError(run(reader, {"INCR", "k"}), "NOPERM"));
    CHECK(isError(run(reader, {"USERS"}), "NOPERM"));
    CHECK(isError(run(reader, {"PASSWD", "writer", "hijacked-pw"}), "NOPERM"));
    // A second connection of the same user is logged out by a password
    // change on the first; the first stays logged in.
    ClientSession readerElsewhere;
    CHECK(run(readerElsewhere, {"AUTH", "reader", "reader-password"})->text == "OK");
    CHECK(run(reader, {"PASSWD", "reader-password-2"})->text == "OK");
    CHECK(!run(reader, {"GET", "k"}));
    CHECK(isError(run(readerElsewhere, {"GET", "k"}), "NOAUTH"));

    ClientSession writer;
    CHECK(run(writer, {"AUTH", "writer", "writer-password"})->text == "OK");
    CHECK(!run(writer, {"SET", "k", "v"}));
    CHECK(!run(writer, {"DELETE", "k"}));
    CHECK(isError(run(writer, {"FLUSHDB"}), "NOPERM"));
    CHECK(isError(run(writer, {"CLEAR"}), "NOPERM"));
    CHECK(isError(run(writer, {"USERADD", "x", "admin", "x-password"}), "NOPERM"));

    ClientSession admin;
    CHECK(run(admin, {"AUTH", "admin", kAdminPassword})->text == "OK");
    CHECK(!run(admin, {"FLUSHDB"}));
    const auto users = run(admin, {"USERS"});
    CHECK(users && users->type == Reply::Type::Array && users->elements.size() == 3);
    CHECK(run(admin, {"USERADD", "temp", "readwrite", "temp-password"})->text == "OK");
    CHECK(isError(run(admin, {"USERADD", "temp", "readwrite", "temp-password"}), "user 'temp' already exists"));
    CHECK(isError(run(admin, {"USERADD", "x", "superuser", "x-password"}), "unknown role"));
    CHECK(isError(run(admin, {"USERADD", "x", "admin"}), "wrong number of arguments"));
    CHECK(isError(run(admin, {"USERDEL", "admin"}), "'admin' is the last admin"));
    CHECK(run(admin, {"USERROLE", "writer", "readonly"})->text == "OK");
    // The writer's open connection sees the new role at once.
    CHECK(isError(run(writer, {"SET", "k", "v"}), "NOPERM"));
    CHECK(run(admin, {"USERDEL", "writer"})->text == "OK");
    // A deleted user's connection is logged out.
    CHECK(isError(run(writer, {"GET", "k"}), "NOAUTH"));
    CHECK(run(admin, {"PASSWD", "reader", "reset-password"})->text == "OK");
    // An administrator's reset logs the user's open connections out.
    CHECK(isError(run(reader, {"GET", "k"}), "NOAUTH"));
    // An admin who resets their own password stays logged in.
    CHECK(run(admin, {"PASSWD", "admin", "admin-password-2"})->text == "OK");
    CHECK(!run(admin, {"FLUSHDB"}));

    // LOGOUT, and a failed AUTH, end a login.
    CHECK(run(admin, {"LOGOUT"})->text == "OK");
    CHECK(isError(run(admin, {"GET", "k"}), "NOAUTH"));
    CHECK(run(reader, {"AUTH", "reader", "reset-password"})->text == "OK");
    CHECK(isError(run(reader, {"AUTH", "reader", "wrong-wrong"}), "WRONGPASS"));
    CHECK(isError(run(reader, {"GET", "k"}), "NOAUTH"));
}

// --- Over real connections ----------------------------------------------------------------------

miniredis::net::TcpServerConfig serverConfig()
{
    miniredis::net::TcpServerConfig config;
    config.port = 0;
    config.workerCount = 2;
    config.maxConnections = 16;
    return config;
}

void respConnectionsAuthenticateSeparately()
{
    const fs::path directory = freshDirectory("resp");
    Security security(enabledConfig(directory));
    security.users().add("reader", "reader-password", Role::ReadOnly);
    miniredis::server::MiniRedisService service;
    LogCapture logs;
    miniredis::net::TcpServer server(miniredis::net::makeRespProtocol(1 << 20),
                                     miniredis::net::respServiceHandler(service, &security), serverConfig());
    const std::uint16_t port = server.start();

    Client first("127.0.0.1", port);
    Client second("127.0.0.1", port);
    const Reply denied = first.execute({"SET", "k", "v"});
    CHECK(denied.type == Reply::Type::Error && denied.text == "NOAUTH Authentication required.");
    const Reply wrong = first.execute({"AUTH", "admin", "not-the-password"});
    CHECK(wrong.type == Reply::Type::Error && wrong.text.rfind("WRONGPASS ", 0) == 0);
    CHECK(first.execute({"AUTH", "admin", kAdminPassword}) == Reply::simple("OK"));
    CHECK(first.execute({"SET", "k", "v"}) == Reply::simple("OK"));
    // Logging in on one connection does not log in another.
    CHECK(second.execute({"GET", "k"}).text == "NOAUTH Authentication required.");
    CHECK(second.execute({"AUTH", "reader", "reader-password"}) == Reply::simple("OK"));
    CHECK(second.execute({"GET", "k"}) == Reply::bulk("v"));
    const Reply noperm = second.execute({"SET", "k", "w"});
    CHECK(noperm.type == Reply::Type::Error && noperm.text.rfind("NOPERM ", 0) == 0);
    CHECK(second.execute({"WHOAMI"}) == Reply::bulk("reader"));
    // A binary-safe password with spaces works over RESP.
    CHECK(first.execute({"USERADD", "spaced", "readonly", "pass word\twith\r\nbreaks"}) == Reply::simple("OK"));
    Client third("127.0.0.1", port);
    CHECK(third.execute({"AUTH", "spaced", "pass word\twith\r\nbreaks"}) == Reply::simple("OK"));
    // A new connection starts logged out, even from the same address.
    Client fourth("127.0.0.1", port);
    CHECK(fourth.execute({"GET", "k"}).text == "NOAUTH Authentication required.");
    server.stop();

    const std::string logged = logs.all();
    CHECK(logged.find("Failed login for user 'admin' from 127.0.0.1") != std::string::npos);
    CHECK(logged.find("not-the-password") == std::string::npos);
    CHECK(logged.find(kAdminPassword) == std::string::npos);
    CHECK(logged.find("reader-password") == std::string::npos);
    CHECK(logged.find("pass word") == std::string::npos);
}

void lineProtocolAuthenticates()
{
    const fs::path directory = freshDirectory("line");
    Security security(enabledConfig(directory));
    miniredis::server::MiniRedisService service;
    miniredis::net::TcpServer server(miniredis::net::serviceLineHandler(service, &security), serverConfig());
    const std::uint16_t port = server.start();
    miniredis::net::TcpClient client("127.0.0.1", port, 5000);
    auto response = client.request("SET k v");
    CHECK(response.status == miniredis::net::ResponseStatus::Error);
    CHECK(response.payload == "NOAUTH Authentication required.");
    response = client.request("AUTH admin wrong-password");
    CHECK(response.status == miniredis::net::ResponseStatus::Error);
    response = client.request("AUTH admin " + std::string(kAdminPassword).substr(0, 7)); // "correct"
    CHECK(response.status == miniredis::net::ResponseStatus::Error);
    // Passwords with spaces cannot be sent over the line protocol (it splits
    // at spaces): use RESP. A password without spaces:
    security.users().add("ops", "ops-password", Role::ReadWrite);
    response = client.request("AUTH ops ops-password");
    CHECK(response.status == miniredis::net::ResponseStatus::Ok && response.payload == "OK");
    response = client.request("SET k some value");
    CHECK(response.status == miniredis::net::ResponseStatus::Ok);
    response = client.request("WHOAMI");
    CHECK(response.payload == "ops");
    response = client.request("FLUSHDB");
    CHECK(response.status == miniredis::net::ResponseStatus::Error && response.payload.rfind("NOPERM", 0) == 0);
    response = client.request("QUIT");
    CHECK(response.status == miniredis::net::ResponseStatus::Bye);
    server.stop();
}

void unauthenticatedServersBehaveAsBefore()
{
    miniredis::server::MiniRedisService service;
    Security disabled{SecurityConfig{}};
    miniredis::net::TcpServer server(miniredis::net::makeRespProtocol(1 << 20),
                                     miniredis::net::respServiceHandler(service, &disabled), serverConfig());
    const std::uint16_t port = server.start();
    Client client("127.0.0.1", port);
    CHECK(client.execute({"SET", "k", "v"}) == Reply::simple("OK"));
    CHECK(client.execute({"FLUSHDB"}).type != Reply::Type::Error);
    const Reply auth = client.execute({"AUTH", "x"});
    CHECK(auth.type == Reply::Type::Error && auth.text == "ERR authentication is not enabled on this server");
    server.stop();
}

} // namespace

int main()
{
    // Argon2id at full cost takes ~0.1 s and 64 MiB per hash; the tests
    // check behaviour, not cost.
    useMinimumHashCostForTesting();
    return miniredis::testing::runTests({
        {"every command is classified", everyCommandIsClassified},
        {"role matrix", roleMatrix},
        {"password hashing (Argon2id)", passwordHashing},
        {"tokens and constant-time comparison", tokensAndComparison},
        {"user name and password rules", namesAndPasswordRules},
        {"the users file holds hashes only", userStorePersistsHashesOnly},
        {"user store refusals", userStoreRefusals},
        {"a malformed users file names the line", malformedUsersFileNamesTheLine},
        {"the throttle locks out and recovers", throttleLocksOutAndRecovers},
        {"sessions expire and are revocable", sessionsExpireAndAreRevocable},
        {"a first start needs an admin password", firstStartNeedsAnAdminPassword},
        {"login outcomes do not reveal users", loginOutcomesDoNotRevealUsers},
        {"repeated failures are throttled", repeatedFailuresAreThrottled},
        {"identity follows role changes", identityFollowsRoleChanges},
        {"disabled security has no users", disabledSecurityHasNoUsers},
        {"guard with authentication off", guardWithAuthenticationOff},
        {"guard enforces roles", guardEnforcesRoles},
        {"RESP connections authenticate separately", respConnectionsAuthenticateSeparately},
        {"the line protocol authenticates", lineProtocolAuthenticates},
        {"unauthenticated servers behave as before", unauthenticatedServersBehaveAsBefore},
    });
}
