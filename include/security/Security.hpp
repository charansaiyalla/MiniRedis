#pragma once

// Authentication and authorisation for the MiniRedis servers
// (docs/security.md).
//
//   - Users have a name, a role and an Argon2id password hash (libsodium's
//     crypto_pwhash_str); passwords are never stored or logged.
//   - Roles: ReadOnly (read commands), ReadWrite (also writes), Admin (also
//     FLUSHDB/CLEAR and user management). Every command has a required
//     access level; a command without one is refused (default deny).
//   - Failed logins are limited per user name and per client address.
//   - Users are kept in a text file next to the data, replaced atomically
//     on every change.
//
// Authentication is optional (security.auth, default off), so the local
// development set-up keeps working; with it off every client has full
// access and the servers say so at start-up.
//
// The local CLI (MiniRedis) never authenticates: it is a single-user
// program run by the owner of its data.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "parser/Parser.hpp"
#include "processor/Reply.hpp"

namespace miniredis::security {

class SecurityError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// --- Roles and access --------------------------------------------------------

enum class Role { ReadOnly, ReadWrite, Admin };

[[nodiscard]] std::string_view roleName(Role role) noexcept; // "readonly", "readwrite", "admin"
// Accepts readonly, readwrite, admin (any case; also read-only, read-write).
[[nodiscard]] std::optional<Role> parseRole(std::string_view text);

// What a command needs.
enum class Access {
    Public, // no login needed (QUIT, AUTH)
    Read,   // ReadOnly and above
    Write,  // ReadWrite and above
    Admin,  // Admin only
    Denied, // not classified: nobody (default deny)
};

// The access a data command needs. Every CommandType is classified here;
// an unclassified value is Denied.
[[nodiscard]] Access commandAccess(miniredis::parser::CommandType type) noexcept;
// What one request needs: commandAccess(type), except for CLUSTER, where
// the read-only subcommands (INFO, NODES, HEALTH, SHARDS, ROUTING, KEYSLOT,
// MIGRATIONS, REPLICATION, MYID, HELP) need Read and every other one Admin.
[[nodiscard]] Access requestAccess(miniredis::parser::CommandType type, std::string_view subcommand) noexcept;
[[nodiscard]] bool allows(Role role, Access access) noexcept;

// --- Cryptography (libsodium) ------------------------------------------------

// Initialises libsodium; called by everything below. Throws SecurityError
// if the library cannot start (no secure random source).
void initialiseCrypto();

// An Argon2id hash string ("$argon2id$v=19$m=...") of `password`, with a
// random salt and the cost parameters embedded.
[[nodiscard]] std::string hashPassword(std::string_view password);
// True if `password` matches `hash` (constant time in the password).
// False for a malformed hash.
[[nodiscard]] bool verifyPassword(const std::string& hash, std::string_view password);
// For tests only: use libsodium's minimum Argon2id cost for new hashes.
void useMinimumHashCostForTesting();

// `bytes` random bytes from the operating system's secure source, as hex.
[[nodiscard]] std::string randomToken(std::size_t bytes = 32);
// HMAC-SHA-256 of `message` under `key` (libsodium), as 64 hex characters.
// The cluster's node-to-node handshake proves knowledge of the shared
// cluster secret with it.
[[nodiscard]] std::string hmacSha256Hex(std::string_view key, std::string_view message);
// Equality that takes the same time wherever the first difference is.
[[nodiscard]] bool constantTimeEquals(std::string_view a, std::string_view b) noexcept;

// "" or why the value is not acceptable.
[[nodiscard]] std::string checkUserName(std::string_view name);   // 1-64 of [A-Za-z0-9._-]
[[nodiscard]] std::string checkPassword(std::string_view password); // 8-1024 bytes

// --- Users -------------------------------------------------------------------

struct User {
    std::string name;
    Role role = Role::ReadOnly;
    std::string passwordHash;
};

// The users, kept in a file. Thread-safe. Every change is written to a
// temporary file, synced and moved over the old one before it takes effect,
// so the file is always complete; a change that cannot be saved is not made.
class UserStore {
public:
    // Loads `file` (a missing file means no users). Throws SecurityError
    // for a malformed file, naming the line.
    explicit UserStore(std::filesystem::path file);

    [[nodiscard]] std::optional<User> find(std::string_view name) const;
    // Every user, sorted by name, without the hashes.
    [[nodiscard]] std::vector<User> list() const;
    [[nodiscard]] std::size_t size() const;
    [[nodiscard]] const std::filesystem::path& file() const noexcept { return file_; }

    // Each throws SecurityError with a message for the client: invalid
    // name, password or role, user exists or is missing, the last admin
    // cannot be removed or demoted, or the file cannot be written.
    void add(const std::string& name, std::string_view password, Role role);
    void remove(const std::string& name);
    void setRole(const std::string& name, Role role);
    void setPassword(const std::string& name, std::string_view password);

private:
    void saveLocked(const std::map<std::string, User>& users) const;
    [[nodiscard]] std::size_t adminsLocked(const std::map<std::string, User>& users) const;

    std::filesystem::path file_;
    mutable std::shared_mutex mutex_;
    std::map<std::string, User> users_;
};

// --- Failed-login limits -------------------------------------------------------

// Counts failed logins per key (a user name, a client address). After
// maxFailures within `lockout`, the key is refused for `lockout`. Thread-safe;
// keeps at most a bounded number of keys.
class LoginThrottle {
public:
    using Clock = std::chrono::steady_clock;

    LoginThrottle(unsigned maxFailures, std::chrono::seconds lockout);

    // Seconds until the key may try again; nullopt if it may now.
    [[nodiscard]] std::optional<std::chrono::seconds> blocked(const std::string& key, Clock::time_point now) const;
    void failure(const std::string& key, Clock::time_point now);
    void success(const std::string& key);

private:
    struct Entry {
        unsigned failures = 0;
        Clock::time_point first;
        Clock::time_point blockedUntil;
    };

    unsigned maxFailures_;
    std::chrono::seconds lockout_;
    mutable std::mutex mutex_;
    std::unordered_map<std::string, Entry> entries_;
};

// --- HTTP sessions -------------------------------------------------------------

struct Session {
    std::string user;
    std::string csrfToken;
    std::chrono::steady_clock::time_point created;
    std::chrono::steady_clock::time_point lastSeen;
};

// Browser sessions, in memory (a restart logs everyone out). The map is
// keyed by a hash of the token, so lookups do not leak the token through
// timing and a memory dump does not contain usable tokens.
class SessionStore {
public:
    using Clock = std::chrono::steady_clock;

    SessionStore(std::chrono::seconds idleTimeout, std::chrono::seconds lifetime);

    struct Created {
        std::string token;
        std::string csrfToken;
    };
    [[nodiscard]] Created create(const std::string& user, Clock::time_point now);
    // The session for `token`, refreshed; nullopt if unknown or expired.
    [[nodiscard]] std::optional<Session> touch(const std::string& token, Clock::time_point now);
    void remove(const std::string& token);
    // Removes every session of `user`, except the one of `keepToken` (if
    // given: the session that changed its own password stays logged in).
    void removeUser(const std::string& user, const std::string& keepToken = {});
    [[nodiscard]] std::size_t size() const;

private:
    [[nodiscard]] static std::string keyOf(const std::string& token);
    void pruneLocked(Clock::time_point now);

    std::chrono::seconds idleTimeout_;
    std::chrono::seconds lifetime_;
    mutable std::mutex mutex_;
    std::unordered_map<std::string, Session> sessions_;
};

// --- Configuration and the facade -------------------------------------------------

struct SecurityConfig {
    bool enabled = false;
    // Default: <persistence.data_dir>/users.db (set by the configuration).
    std::filesystem::path usersFile = "data/users.db";
    std::string adminUser = "admin";
    // Creates adminUser when the users file has no users (first start).
    // Never has a default: without it, a first start with authentication on
    // fails and says how to create the first administrator.
    std::optional<std::string> initialAdminPassword;
    unsigned maxFailures = 5;
    std::chrono::seconds lockout{60};
    std::chrono::seconds sessionIdle{30 * 60};
    std::chrono::seconds sessionLifetime{12 * 60 * 60};
};

// Who a client is, as far as the servers are concerned.
struct Identity {
    std::string user;
    Role role = Role::ReadOnly;
};

// The result of a login attempt.
struct LoginResult {
    std::optional<Identity> identity;
    std::string error; // for the client: never says whether the user exists
    bool throttled = false;
};

// One per server process; shared by every front end. Thread-safe.
class Security {
public:
    // With config.enabled, opens the users file and creates the first
    // administrator if needed. Throws SecurityError if that is impossible.
    explicit Security(SecurityConfig config);

    [[nodiscard]] bool enabled() const noexcept { return config_.enabled; }
    [[nodiscard]] const SecurityConfig& config() const noexcept { return config_; }

    // Checks a name and password; `client` is the client's address, for the
    // per-address limit and the log. Logs failures (never the password).
    [[nodiscard]] LoginResult login(const std::string& user, std::string_view password, const std::string& client);

    // The current identity of a logged-in user name (roles may have changed
    // since the login; nullopt if the user was deleted).
    [[nodiscard]] std::optional<Identity> identity(const std::string& user) const;

    [[nodiscard]] UserStore& users();
    [[nodiscard]] SessionStore& sessions() noexcept { return sessions_; }

    // Login outcomes since start-up (for metrics).
    struct LoginCounts {
        std::uint64_t succeeded = 0;
        std::uint64_t failed = 0;
        std::uint64_t throttled = 0;
    };
    [[nodiscard]] LoginCounts loginCounts() const noexcept;

private:
    std::atomic<std::uint64_t> loginsSucceeded_{0};
    std::atomic<std::uint64_t> loginsFailed_{0};
    std::atomic<std::uint64_t> loginsThrottled_{0};
    SecurityConfig config_;
    std::unique_ptr<UserStore> users_;
    LoginThrottle throttle_;
    SessionStore sessions_;
    std::string dummyHash_; // verified for unknown users: same cost either way
};

// --- Connection guard (TCP line protocol and RESP) ----------------------------------

// The login state of one TCP connection.
struct ClientSession {
    std::optional<std::string> user;
    // The user's password hash when this connection logged in: a password
    // change elsewhere (or by an administrator) logs the connection out.
    std::string passwordHash;
};

// Runs before every request of a TCP connection. Handles the security
// commands (AUTH, WHOAMI, LOGOUT, USERS, USERADD, USERDEL, USERROLE, PASSWD)
// and refuses data commands the connection may not run. Returns the reply
// to send, or nullopt to run the request normally. `security` may be null
// (no authentication: only the security commands get a reply).
[[nodiscard]] std::optional<miniredis::processor::Reply> guardRequest(Security* security, ClientSession& session,
                                                                      const std::vector<std::string>& arguments,
                                                                      const std::string& client);

} // namespace miniredis::security
