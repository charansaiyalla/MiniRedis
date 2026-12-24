#include "security/Security.hpp"

#include <sodium.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <fstream>
#include <semaphore>
#include <sstream>
#include <system_error>
#include <utility>

#include "log/Logger.hpp"
#include "parser/CommandTable.hpp"
#include "persistence/FileIo.hpp"

namespace miniredis::security {

namespace {

namespace fs = std::filesystem;
using miniredis::processor::Reply;

constexpr std::size_t kMaxThrottleKeys = 100000;
constexpr std::size_t kMaxSessions = 10000;

std::atomic<bool> g_minimumCost{false};

// Argon2id with libsodium's "interactive" cost needs 64 MiB per hash. At
// most this many run at once, so a burst of logins cannot exhaust memory;
// the others wait.
std::counting_semaphore<2> g_hashSlots{2};

class HashSlot {
public:
    HashSlot() { g_hashSlots.acquire(); }
    ~HashSlot() { g_hashSlots.release(); }
    HashSlot(const HashSlot&) = delete;
    HashSlot& operator=(const HashSlot&) = delete;
};

std::string lower(std::string_view text)
{
    std::string out(text);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

std::string upper(std::string_view text)
{
    std::string out(text);
    for (char& c : out) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return out;
}

std::string_view header()
{
    return "# MiniRedis users: one per line, \"name role argon2id-hash\". Managed by the server\n"
           "# (USERADD, USERDEL, USERROLE, PASSWD, /api/users); edit only while it is stopped.\n";
}

} // namespace

// --- Roles and access --------------------------------------------------------

std::string_view roleName(Role role) noexcept
{
    switch (role) {
    case Role::ReadOnly: return "readonly";
    case Role::ReadWrite: return "readwrite";
    case Role::Admin: return "admin";
    }
    return "unknown";
}

std::optional<Role> parseRole(std::string_view text)
{
    const std::string value = lower(text);
    if (value == "readonly" || value == "read-only") {
        return Role::ReadOnly;
    }
    if (value == "readwrite" || value == "read-write") {
        return Role::ReadWrite;
    }
    if (value == "admin") {
        return Role::Admin;
    }
    return std::nullopt;
}

Access commandAccess(miniredis::parser::CommandType type) noexcept
{
    using T = miniredis::parser::CommandType;
    // No default: a new command type is a compiler warning (-Wswitch) here
    // until it is classified, and Denied at run time.
    switch (type) {
    case T::GET:
    case T::EXISTS:
    case T::MGET:
    case T::TTL:
    case T::SIZE:
    case T::DBSIZE:
    case T::PING:
    case T::INFO:
    case T::COMMANDS:
    case T::HELP:
        return Access::Read;
    case T::SET:
    case T::DELETE:
    case T::MSET:
    case T::INCR:
    case T::DECR:
    case T::EXPIRE:
    case T::PERSIST:
        return Access::Write;
    case T::CLEAR:
    case T::FLUSHDB:
        return Access::Admin;
    case T::QUIT:
    case T::EXIT:
        return Access::Public;
    case T::CLUSTER:
        return Access::Read; // the subcommand decides; see requestAccess
    }
    return Access::Denied;
}

Access requestAccess(miniredis::parser::CommandType type, std::string_view subcommand) noexcept
{
    if (type != miniredis::parser::CommandType::CLUSTER) {
        return commandAccess(type);
    }
    // Inspecting the cluster needs a login; changing it needs an admin.
    static constexpr std::string_view kReadOnly[] = {"INFO",    "NODES",      "HEALTH",      "SHARDS", "ROUTING",
                                                     "KEYSLOT", "MIGRATIONS", "REPLICATION", "HELP",   "MYID"};
    for (const std::string_view name : kReadOnly) {
        if (name.size() == subcommand.size() &&
            std::equal(name.begin(), name.end(), subcommand.begin(), [](char a, char b) {
                return a == std::toupper(static_cast<unsigned char>(b));
            })) {
            return Access::Read;
        }
    }
    return Access::Admin;
}

bool allows(Role role, Access access) noexcept
{
    switch (access) {
    case Access::Public:
    case Access::Read: return true;
    case Access::Write: return role == Role::ReadWrite || role == Role::Admin;
    case Access::Admin: return role == Role::Admin;
    case Access::Denied: return false;
    }
    return false;
}

// --- Cryptography --------------------------------------------------------------

void initialiseCrypto()
{
    // Safe to call repeatedly and from several threads.
    if (sodium_init() < 0) {
        throw SecurityError("cannot initialise libsodium (no secure random source?)");
    }
}

std::string hashPassword(std::string_view password)
{
    initialiseCrypto();
    const bool minimum = g_minimumCost.load(std::memory_order_relaxed);
    const unsigned long long ops = minimum ? crypto_pwhash_OPSLIMIT_MIN : crypto_pwhash_OPSLIMIT_INTERACTIVE;
    const std::size_t memory = minimum ? crypto_pwhash_MEMLIMIT_MIN : crypto_pwhash_MEMLIMIT_INTERACTIVE;
    char out[crypto_pwhash_STRBYTES];
    const HashSlot slot;
    if (crypto_pwhash_str_alg(out, password.data(), password.size(), ops, memory, crypto_pwhash_ALG_ARGON2ID13) !=
        0) {
        throw SecurityError("cannot hash the password (out of memory)");
    }
    return out;
}

bool verifyPassword(const std::string& hash, std::string_view password)
{
    initialiseCrypto();
    if (hash.rfind("$argon2id$", 0) != 0 || hash.size() >= crypto_pwhash_STRBYTES) {
        return false;
    }
    const HashSlot slot;
    return crypto_pwhash_str_verify(hash.c_str(), password.data(), password.size()) == 0;
}

void useMinimumHashCostForTesting()
{
    g_minimumCost.store(true, std::memory_order_relaxed);
}

std::string randomToken(std::size_t bytes)
{
    initialiseCrypto();
    std::string raw(bytes, '\0');
    randombytes_buf(raw.data(), raw.size());
    std::string hex(bytes * 2 + 1, '\0');
    sodium_bin2hex(hex.data(), hex.size(), reinterpret_cast<const unsigned char*>(raw.data()), raw.size());
    hex.pop_back(); // the terminating NUL
    sodium_memzero(raw.data(), raw.size());
    return hex;
}

std::string hmacSha256Hex(std::string_view key, std::string_view message)
{
    initialiseCrypto();
    crypto_auth_hmacsha256_state state;
    unsigned char mac[crypto_auth_hmacsha256_BYTES];
    crypto_auth_hmacsha256_init(&state, reinterpret_cast<const unsigned char*>(key.data()), key.size());
    crypto_auth_hmacsha256_update(&state, reinterpret_cast<const unsigned char*>(message.data()), message.size());
    crypto_auth_hmacsha256_final(&state, mac);
    sodium_memzero(&state, sizeof state);
    std::string hex(sizeof mac * 2 + 1, '\0');
    sodium_bin2hex(hex.data(), hex.size(), mac, sizeof mac);
    hex.pop_back();
    return hex;
}

bool constantTimeEquals(std::string_view a, std::string_view b) noexcept
{
    if (a.size() != b.size()) {
        return false; // lengths of tokens are public
    }
    return a.empty() || sodium_memcmp(a.data(), b.data(), a.size()) == 0;
}

std::string checkUserName(std::string_view name)
{
    if (name.empty() || name.size() > 64) {
        return "user names have 1 to 64 characters";
    }
    for (const char c : name) {
        if (std::isalnum(static_cast<unsigned char>(c)) == 0 && c != '.' && c != '_' && c != '-') {
            return "user names may contain only letters, digits, '.', '_' and '-'";
        }
    }
    return "";
}

std::string checkPassword(std::string_view password)
{
    if (password.size() < 8) {
        return "passwords need at least 8 characters";
    }
    if (password.size() > 1024) {
        return "passwords have at most 1024 bytes";
    }
    return "";
}

// --- UserStore -----------------------------------------------------------------

UserStore::UserStore(fs::path file) : file_(std::move(file))
{
    std::error_code error;
    if (!fs::exists(file_, error)) {
        return;
    }
    std::ifstream in(file_, std::ios::binary);
    if (!in) {
        throw SecurityError("cannot read the users file " + file_.string());
    }
    std::string line;
    std::size_t number = 0;
    while (std::getline(in, line)) {
        ++number;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty() || line.front() == '#') {
            continue;
        }
        std::istringstream fields(line);
        User user;
        std::string role;
        std::string extra;
        fields >> user.name >> role >> user.passwordHash;
        const auto where = [&] { return file_.string() + ":" + std::to_string(number) + ": "; };
        if (user.passwordHash.empty() || (fields >> extra)) {
            throw SecurityError(where() + "expected \"name role hash\"");
        }
        if (const std::string problem = checkUserName(user.name); !problem.empty()) {
            throw SecurityError(where() + problem);
        }
        const auto parsed = parseRole(role);
        if (!parsed) {
            throw SecurityError(where() + "unknown role '" + miniredis::log::printable(role) +
                                "' (readonly, readwrite or admin)");
        }
        user.role = *parsed;
        if (user.passwordHash.rfind("$argon2id$", 0) != 0) {
            throw SecurityError(where() + "the password hash is not an Argon2id hash");
        }
        if (users_.count(user.name) != 0) {
            throw SecurityError(where() + "user '" + user.name + "' is listed twice");
        }
        users_.emplace(user.name, std::move(user));
    }
}

std::optional<User> UserStore::find(std::string_view name) const
{
    const std::shared_lock lock(mutex_);
    const auto it = users_.find(std::string(name));
    if (it == users_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::vector<User> UserStore::list() const
{
    const std::shared_lock lock(mutex_);
    std::vector<User> out;
    out.reserve(users_.size());
    for (const auto& [name, user] : users_) {
        out.push_back(User{name, user.role, {}});
    }
    return out;
}

std::size_t UserStore::size() const
{
    const std::shared_lock lock(mutex_);
    return users_.size();
}

std::size_t UserStore::adminsLocked(const std::map<std::string, User>& users) const
{
    return static_cast<std::size_t>(
        std::count_if(users.begin(), users.end(), [](const auto& entry) { return entry.second.role == Role::Admin; }));
}

void UserStore::saveLocked(const std::map<std::string, User>& users) const
{
    std::string content(header());
    for (const auto& [name, user] : users) {
        content += name;
        content += ' ';
        content += roleName(user.role);
        content += ' ';
        content += user.passwordHash;
        content += '\n';
    }
    const fs::path temporary = file_.string() + ".tmp";
    try {
        if (file_.has_parent_path()) {
            fs::create_directories(file_.parent_path());
        }
        {
            miniredis::persistence::File out(temporary, miniredis::persistence::File::Mode::Truncate);
            out.write(content);
            out.sync();
        }
#ifndef _WIN32
        // Hashes are not passwords, but there is no reason to let anyone
        // else read them (offline guessing).
        fs::permissions(temporary, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace);
#endif
        miniredis::persistence::replaceFile(temporary, file_);
        miniredis::persistence::syncDirectory(file_.has_parent_path() ? file_.parent_path() : fs::path("."));
    } catch (const std::exception& error) {
        std::error_code ignored;
        fs::remove(temporary, ignored);
        throw SecurityError(std::string("cannot save the users file: ") + error.what());
    }
}

void UserStore::add(const std::string& name, std::string_view password, Role role)
{
    if (std::string problem = checkUserName(name); !problem.empty()) {
        throw SecurityError(problem);
    }
    if (std::string problem = checkPassword(password); !problem.empty()) {
        throw SecurityError(problem);
    }
    std::string hash = hashPassword(password); // slow: outside the lock
    const std::unique_lock lock(mutex_);
    if (users_.count(name) != 0) {
        throw SecurityError("user '" + name + "' already exists");
    }
    std::map<std::string, User> next = users_;
    next.emplace(name, User{name, role, std::move(hash)});
    saveLocked(next);
    users_ = std::move(next);
}

void UserStore::remove(const std::string& name)
{
    const std::unique_lock lock(mutex_);
    const auto it = users_.find(name);
    if (it == users_.end()) {
        throw SecurityError("no user '" + miniredis::log::printable(name) + "'");
    }
    std::map<std::string, User> next = users_;
    next.erase(name);
    if (it->second.role == Role::Admin && adminsLocked(next) == 0) {
        throw SecurityError("'" + name + "' is the last admin and cannot be removed");
    }
    saveLocked(next);
    users_ = std::move(next);
}

void UserStore::setRole(const std::string& name, Role role)
{
    const std::unique_lock lock(mutex_);
    const auto it = users_.find(name);
    if (it == users_.end()) {
        throw SecurityError("no user '" + miniredis::log::printable(name) + "'");
    }
    std::map<std::string, User> next = users_;
    next[name].role = role;
    if (it->second.role == Role::Admin && adminsLocked(next) == 0) {
        throw SecurityError("'" + name + "' is the last admin and must stay admin");
    }
    saveLocked(next);
    users_ = std::move(next);
}

void UserStore::setPassword(const std::string& name, std::string_view password)
{
    if (std::string problem = checkPassword(password); !problem.empty()) {
        throw SecurityError(problem);
    }
    std::string hash = hashPassword(password);
    const std::unique_lock lock(mutex_);
    if (users_.count(name) == 0) {
        throw SecurityError("no user '" + miniredis::log::printable(name) + "'");
    }
    std::map<std::string, User> next = users_;
    next[name].passwordHash = std::move(hash);
    saveLocked(next);
    users_ = std::move(next);
}

// --- LoginThrottle -------------------------------------------------------------

LoginThrottle::LoginThrottle(unsigned maxFailures, std::chrono::seconds lockout)
    : maxFailures_(maxFailures == 0 ? 1 : maxFailures), lockout_(lockout)
{
}

std::optional<std::chrono::seconds> LoginThrottle::blocked(const std::string& key, Clock::time_point now) const
{
    const std::lock_guard lock(mutex_);
    const auto it = entries_.find(key);
    if (it == entries_.end() || it->second.blockedUntil <= now) {
        return std::nullopt;
    }
    const auto left = std::chrono::ceil<std::chrono::seconds>(it->second.blockedUntil - now);
    return std::max(left, std::chrono::seconds(1));
}

void LoginThrottle::failure(const std::string& key, Clock::time_point now)
{
    const std::lock_guard lock(mutex_);
    if (entries_.size() >= kMaxThrottleKeys && entries_.count(key) == 0) {
        // Forget keys whose window has passed; if all are recent, the
        // oldest go (an attacker with that many addresses gains little).
        for (auto it = entries_.begin(); it != entries_.end();) {
            it = (now - it->second.first > lockout_ && it->second.blockedUntil <= now) ? entries_.erase(it)
                                                                                         : std::next(it);
        }
        if (entries_.size() >= kMaxThrottleKeys) {
            entries_.erase(entries_.begin());
        }
    }
    Entry& entry = entries_[key];
    if (entry.failures == 0 || now - entry.first > lockout_) {
        entry.failures = 0;
        entry.first = now;
    }
    ++entry.failures;
    if (entry.failures >= maxFailures_) {
        entry.blockedUntil = now + lockout_;
        entry.failures = 0;
    }
}

void LoginThrottle::success(const std::string& key)
{
    const std::lock_guard lock(mutex_);
    entries_.erase(key);
}

// --- SessionStore ----------------------------------------------------------------

SessionStore::SessionStore(std::chrono::seconds idleTimeout, std::chrono::seconds lifetime)
    : idleTimeout_(idleTimeout), lifetime_(lifetime)
{
}

std::string SessionStore::keyOf(const std::string& token)
{
    unsigned char digest[crypto_generichash_BYTES];
    crypto_generichash(digest, sizeof digest, reinterpret_cast<const unsigned char*>(token.data()), token.size(),
                       nullptr, 0);
    return std::string(reinterpret_cast<const char*>(digest), sizeof digest);
}

void SessionStore::pruneLocked(Clock::time_point now)
{
    for (auto it = sessions_.begin(); it != sessions_.end();) {
        const bool expired = now - it->second.lastSeen > idleTimeout_ || now - it->second.created > lifetime_;
        it = expired ? sessions_.erase(it) : std::next(it);
    }
}

SessionStore::Created SessionStore::create(const std::string& user, Clock::time_point now)
{
    initialiseCrypto();
    Created created{randomToken(32), randomToken(32)};
    const std::lock_guard lock(mutex_);
    if (sessions_.size() >= kMaxSessions) {
        pruneLocked(now);
        if (sessions_.size() >= kMaxSessions) {
            // Still full: the least recently used session goes.
            const auto oldest = std::min_element(sessions_.begin(), sessions_.end(), [](const auto& a, const auto& b) {
                return a.second.lastSeen < b.second.lastSeen;
            });
            if (oldest != sessions_.end()) {
                sessions_.erase(oldest);
            }
        }
    }
    sessions_[keyOf(created.token)] = Session{user, created.csrfToken, now, now};
    return created;
}

std::optional<Session> SessionStore::touch(const std::string& token, Clock::time_point now)
{
    if (token.size() != 64) {
        return std::nullopt;
    }
    const std::string key = keyOf(token);
    const std::lock_guard lock(mutex_);
    const auto it = sessions_.find(key);
    if (it == sessions_.end()) {
        return std::nullopt;
    }
    if (now - it->second.lastSeen > idleTimeout_ || now - it->second.created > lifetime_) {
        sessions_.erase(it);
        return std::nullopt;
    }
    it->second.lastSeen = now;
    return it->second;
}

void SessionStore::remove(const std::string& token)
{
    const std::string key = keyOf(token);
    const std::lock_guard lock(mutex_);
    sessions_.erase(key);
}

void SessionStore::removeUser(const std::string& user, const std::string& keepToken)
{
    const std::string keep = keepToken.empty() ? std::string() : keyOf(keepToken);
    const std::lock_guard lock(mutex_);
    for (auto it = sessions_.begin(); it != sessions_.end();) {
        it = it->second.user == user && it->first != keep ? sessions_.erase(it) : std::next(it);
    }
}

std::size_t SessionStore::size() const
{
    const std::lock_guard lock(mutex_);
    return sessions_.size();
}

// --- Security --------------------------------------------------------------------

Security::Security(SecurityConfig config)
    : config_(std::move(config)), throttle_(config_.maxFailures, config_.lockout),
      sessions_(config_.sessionIdle, config_.sessionLifetime)
{
    if (!config_.enabled) {
        return;
    }
    initialiseCrypto();
    users_ = std::make_unique<UserStore>(config_.usersFile);
    if (users_->size() == 0) {
        if (!config_.initialAdminPassword) {
            throw SecurityError("authentication is on but " + config_.usersFile.string() +
                                " has no users. Start once with MINIREDIS_ADMIN_PASSWORD set to create the "
                                "first administrator ('" +
                                config_.adminUser + "'), then remove the variable.");
        }
        users_->add(config_.adminUser, *config_.initialAdminPassword, Role::Admin);
        miniredis::log::warning("security", "Created the first administrator '" + config_.adminUser + "' in " +
                                                config_.usersFile.string() +
                                                "; remove MINIREDIS_ADMIN_PASSWORD from the environment");
    } else if (config_.initialAdminPassword) {
        miniredis::log::warning("security", "MINIREDIS_ADMIN_PASSWORD is ignored: users already exist; remove it");
    }
    // Unknown users get the same verification cost as known ones, so the
    // time of a reply does not reveal which names exist.
    dummyHash_ = hashPassword(randomToken(16));
}

UserStore& Security::users()
{
    if (!users_) {
        throw SecurityError("authentication is not enabled on this server");
    }
    return *users_;
}

LoginResult Security::login(const std::string& user, std::string_view password, const std::string& client)
{
    LoginResult result;
    if (!config_.enabled) {
        result.error = "authentication is not enabled on this server";
        return result;
    }
    const auto now = LoginThrottle::Clock::now();
    const std::string userKey = "user:" + user;
    const std::string clientKey = "client:" + client;
    std::optional<std::chrono::seconds> wait = throttle_.blocked(userKey, now);
    if (const auto clientWait = throttle_.blocked(clientKey, now)) {
        wait = std::max(wait.value_or(std::chrono::seconds(0)), *clientWait);
    }
    if (wait) {
        loginsThrottled_.fetch_add(1, std::memory_order_relaxed);
        result.throttled = true;
        result.error = "too many failed login attempts; try again in " + std::to_string(wait->count()) + " seconds";
        miniredis::log::warning("security", "Login refused (throttled) for user '" + miniredis::log::printable(user) +
                                                "' from " + miniredis::log::printable(client));
        return result;
    }
    // Counted as a failure before the (slow) password check and cleared if
    // it succeeds: concurrent attempts cannot all pass the check above
    // before any of them is counted.
    throttle_.failure(userKey, now);
    throttle_.failure(clientKey, now);
    const std::optional<User> found = users_->find(user);
    const bool valid = verifyPassword(found ? found->passwordHash : dummyHash_, password) && found.has_value();
    if (!valid) {
        loginsFailed_.fetch_add(1, std::memory_order_relaxed);
        result.error = "invalid username-password pair";
        miniredis::log::warning("security", "Failed login for user '" + miniredis::log::printable(user) + "' from " +
                                                miniredis::log::printable(client));
        return result;
    }
    loginsSucceeded_.fetch_add(1, std::memory_order_relaxed);
    throttle_.success(userKey);
    throttle_.success(clientKey);
    result.identity = Identity{found->name, found->role};
    miniredis::log::info("security", "User '" + found->name + "' logged in from " + miniredis::log::printable(client));
    return result;
}

Security::LoginCounts Security::loginCounts() const noexcept
{
    return {loginsSucceeded_.load(std::memory_order_relaxed), loginsFailed_.load(std::memory_order_relaxed),
            loginsThrottled_.load(std::memory_order_relaxed)};
}

std::optional<Identity> Security::identity(const std::string& user) const
{
    if (!users_) {
        return std::nullopt;
    }
    const std::optional<User> found = users_->find(user);
    if (!found) {
        return std::nullopt;
    }
    return Identity{found->name, found->role};
}

// --- Connection guard ----------------------------------------------------------------

namespace {

Reply wrongArguments(std::string_view usage)
{
    return Reply::error("wrong number of arguments (usage: " + std::string(usage) + ")");
}

std::optional<Reply> adminCommand(Security& security, const std::string& command,
                                  const std::vector<std::string>& args, const Identity& who)
{
    UserStore& users = security.users();
    const auto audit = [&](const std::string& what) {
        miniredis::log::info("security", "'" + who.user + "' " + what);
    };
    try {
        if (command == "USERS") {
            if (args.size() != 1) {
                return wrongArguments("USERS");
            }
            std::vector<Reply> items;
            for (const User& user : users.list()) {
                items.push_back(Reply::bulk(user.name + " " + std::string(roleName(user.role))));
            }
            return Reply::array(std::move(items));
        }
        if (command == "USERADD") {
            if (args.size() != 4) {
                return wrongArguments("USERADD name role password");
            }
            const auto role = parseRole(args[2]);
            if (!role) {
                return Reply::error("unknown role (readonly, readwrite or admin)");
            }
            users.add(args[1], args[3], *role);
            audit("added user '" + args[1] + "' (" + std::string(roleName(*role)) + ")");
            return Reply::simple("OK");
        }
        if (command == "USERDEL") {
            if (args.size() != 2) {
                return wrongArguments("USERDEL name");
            }
            users.remove(args[1]);
            security.sessions().removeUser(args[1]);
            audit("removed user '" + miniredis::log::printable(args[1]) + "'");
            return Reply::simple("OK");
        }
        if (command == "USERROLE") {
            if (args.size() != 3) {
                return wrongArguments("USERROLE name role");
            }
            const auto role = parseRole(args[2]);
            if (!role) {
                return Reply::error("unknown role (readonly, readwrite or admin)");
            }
            users.setRole(args[1], *role);
            audit("set the role of '" + miniredis::log::printable(args[1]) + "' to " + std::string(roleName(*role)));
            return Reply::simple("OK");
        }
    } catch (const SecurityError& error) {
        return Reply::error(error.what());
    }
    return std::nullopt;
}

} // namespace

std::optional<Reply> guardRequest(Security* security, ClientSession& session, const std::vector<std::string>& arguments,
                                  const std::string& client)
{
    if (arguments.empty()) {
        return std::nullopt; // the parser reports the empty command
    }
    const std::string command = upper(arguments.front());
    const bool securityCommand = command == "AUTH" || command == "WHOAMI" || command == "LOGOUT" ||
                                 command == "USERS" || command == "USERADD" || command == "USERDEL" ||
                                 command == "USERROLE" || command == "PASSWD";
    const bool enabled = security != nullptr && security->enabled();
    if (!enabled) {
        if (securityCommand) {
            return Reply::error("authentication is not enabled on this server");
        }
        return std::nullopt;
    }

    if (command == "AUTH") {
        // AUTH password (the user "default", as in Redis) or AUTH user password.
        if (arguments.size() != 2 && arguments.size() != 3) {
            return wrongArguments("AUTH [user] password");
        }
        const std::string user = arguments.size() == 3 ? arguments[1] : std::string("default");
        const std::string& password = arguments.back();
        LoginResult result = security->login(user, password, client);
        if (!result.identity) {
            session.user.reset(); // a failed AUTH logs the connection out
            return Reply::error((result.throttled ? "" : "WRONGPASS ") + result.error);
        }
        session.user = result.identity->user;
        const auto stored = security->users().find(*session.user);
        session.passwordHash = stored ? stored->passwordHash : std::string();
        return Reply::simple("OK");
    }

    // The user may have been removed (or changed role, or had the password
    // changed) since AUTH.
    std::optional<Identity> who;
    if (session.user) {
        who = security->identity(*session.user);
        const auto user = who ? security->users().find(*session.user) : std::nullopt;
        if (!who || !user || user->passwordHash != session.passwordHash) {
            who.reset();
            session.user.reset();
            session.passwordHash.clear();
        }
    }

    if (command == "WHOAMI") {
        if (!who) {
            return Reply::error("NOAUTH Authentication required.");
        }
        return Reply::bulk(who->user);
    }
    if (command == "LOGOUT") {
        session.user.reset();
        return Reply::simple("OK");
    }

    const miniredis::parser::CommandInfo* info = miniredis::parser::findCommand(arguments.front());
    const Access access = securityCommand ? (command == "PASSWD" ? Access::Read : Access::Admin)
                          : info != nullptr ? requestAccess(info->type, arguments.size() > 1 ? arguments[1] : "")
                                            : Access::Read; // unknown: let the parser report it
    if (access == Access::Public) {
        return std::nullopt;
    }
    if (!who) {
        return Reply::error("NOAUTH Authentication required.");
    }
    if (!allows(who->role, access)) {
        miniredis::log::info("security", "'" + who->user + "' (" + std::string(roleName(who->role)) +
                                             ") was refused " + miniredis::log::printable(command, 16));
        return Reply::error("NOPERM user '" + who->user + "' has no permission to run '" + lower(command) + "'");
    }

    if (command == "PASSWD") {
        // PASSWD newpassword (own), or PASSWD name newpassword (admin).
        try {
            if (arguments.size() == 2) {
                security->users().setPassword(who->user, arguments[1]);
                // Other logins of this user end; this connection stays.
                security->sessions().removeUser(who->user);
                if (const auto user = security->users().find(who->user)) {
                    session.passwordHash = user->passwordHash;
                }
                miniredis::log::info("security", "'" + who->user + "' changed their password");
                return Reply::simple("OK");
            }
            if (arguments.size() == 3) {
                if (who->role != Role::Admin && arguments[1] != who->user) {
                    return Reply::error("NOPERM only an admin can change another user's password");
                }
                security->users().setPassword(arguments[1], arguments[2]);
                security->sessions().removeUser(arguments[1]);
                if (arguments[1] == who->user) {
                    if (const auto user = security->users().find(who->user)) {
                        session.passwordHash = user->passwordHash; // this connection stays logged in
                    }
                }
                miniredis::log::info("security", "'" + who->user + "' changed the password of '" +
                                                     miniredis::log::printable(arguments[1]) + "'");
                return Reply::simple("OK");
            }
        } catch (const SecurityError& error) {
            return Reply::error(error.what());
        }
        return wrongArguments("PASSWD [name] password");
    }
    if (securityCommand) {
        return adminCommand(*security, command, arguments, *who);
    }
    return std::nullopt;
}

} // namespace miniredis::security
