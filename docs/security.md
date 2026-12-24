# Security

How MiniRedis authenticates users, authorises commands and hardens its servers. Code: `include/security/Security.hpp` and `src/security/Security.cpp` (users, roles, hashing, limits, sessions, TCP guard), and `src/server/HttpServer.cpp` (HTTP sessions, CSRF, headers, rate limiting). Tests: `tests/security/SecurityTest.cpp` and `tests/server/HttpSecurityTest.cpp`.

## Contents

1. [Summary](#1-summary)
2. [Turning authentication on](#2-turning-authentication-on)
3. [Users and roles](#3-users-and-roles)
4. [Passwords](#4-passwords)
5. [TCP and RESP: AUTH and the user commands](#5-tcp-and-resp-auth-and-the-user-commands)
6. [HTTP: sessions, cookies and CSRF](#6-http-sessions-cookies-and-csrf)
7. [Failed logins and rate limits](#7-failed-logins-and-rate-limits)
8. [Hardening of the HTTP API](#8-hardening-of-the-http-api)
9. [TLS](#9-tls)
10. [What is logged](#10-what-is-logged)
11. [Why libsodium](#11-why-libsodium)
12. [Limitations](#12-limitations)

## 1. Summary

| Aspect | What MiniRedis does |
|---|---|
| Authentication | Optional (`MINIREDIS_AUTH=on`). Users with a name, a role and an Argon2id password hash. |
| Default | Off, for compatibility with local development. The servers print `Authentication: off` and warn when they listen on a non-loopback address without it. |
| First administrator | Created only from `MINIREDIS_ADMIN_PASSWORD` on a first start with no users. There is no default password: without the variable, the start-up fails and explains how to create one. |
| Roles | `readonly`, `readwrite`, `admin`. Default deny: a command that is not classified is refused to everyone. |
| TCP and RESP | `AUTH`, `WHOAMI`, `LOGOUT`; `USERS`, `USERADD`, `USERDEL`, `USERROLE` (admin); `PASSWD`. The login is per connection. |
| HTTP | `POST /api/login` sets an `HttpOnly; SameSite=Strict` session cookie. Every state-changing request also needs an `X-CSRF-Token` header. Nothing is stored in `localStorage`. |
| Password storage | libsodium `crypto_pwhash_str` (Argon2id, 64 MiB, 2 passes, random salt). Verification is constant-time. |
| Brute force | Five failures per user name or client address lock that name or address for 60 s (both configurable). |
| HTTP hardening | Security headers, exact-origin CORS with credentials, blocked writes from foreign origins, a per-client rate limit (50 requests/s). |
| TLS | Not built in. Terminate TLS in front of the server (see [section 9](#9-tls)). |
| CLI | The local `MiniRedis` program never authenticates: it is a single-user program run by the owner of its data. |

## 2. Turning authentication on

Settings (all programs except the CLI; full list in [configuration.md](configuration.md#3-settings)):

| Setting | Default | Meaning |
|---|---|---|
| `MINIREDIS_AUTH` / `security.auth` / `--auth` | `off` | Require a login |
| `MINIREDIS_USERS_FILE` / `security.users_file` | `<data_dir>/users.db` | The users file |
| `MINIREDIS_ADMIN_USER` / `security.admin_user` | `admin` | Name of the first administrator |
| `MINIREDIS_ADMIN_PASSWORD` / `security.admin_password` | none | Password of the first administrator; environment or file only, never a command-line option |
| `MINIREDIS_LOGIN_MAX_FAILURES` | `5` | Failures before a lockout |
| `MINIREDIS_LOGIN_LOCKOUT` | `60` | Lockout in seconds |
| `MINIREDIS_SESSION_TIMEOUT` | `1800` | Idle seconds before a browser session ends (HTTP) |
| `MINIREDIS_SECURE_COOKIES` | `off` | Mark the session cookie `Secure` (HTTPS only) |
| `MINIREDIS_HTTP_RATE_LIMIT` | `50` | HTTP requests per second per client address (0 = no limit) |

First start:

```powershell
$env:MINIREDIS_AUTH = "on"
$env:MINIREDIS_ADMIN_PASSWORD = "a long passphrase"
.\build\MiniRedisServer.exe
```

The server creates `admin` in `data\users.db`, logs a warning, and asks you to remove the variable. On later starts the variable is ignored, with a warning if it is still set. Changing an existing password is done with `PASSWD` or `PUT /api/users/<name>`, not with the variable.

With `MINIREDIS_AUTH=on`, `MINIREDIS_ALLOWED_ORIGINS` cannot be `*`: browsers send cookies only to origins that are named.

## 3. Users and roles

| Command or endpoint | `readonly` | `readwrite` | `admin` |
|---|:-:|:-:|:-:|
| `GET`, `MGET`, `EXISTS`, `TTL`, `SIZE`, `DBSIZE`, `PING`, `INFO`, `HELP`, `COMMANDS`; `GET /api/keys`, `GET /api/stats` | yes | yes | yes |
| `SET`, `MSET`, `DELETE`, `INCR`, `DECR`, `EXPIRE`, `PERSIST` | no | yes | yes |
| `CLEAR`, `FLUSHDB` | no | no | yes |
| `CLUSTER INFO`, `NODES`, `HEALTH`, `MYID`, `REPLICATION`, `SHARDS`, `KEYSLOT`, `ROUTING`, `MIGRATIONS`, `HELP`; `GET /api/cluster` | yes | yes | yes |
| `CLUSTER SETUP`, `MIGRATE`, `REBALANCE`, `PROMOTE`, `UNFENCE`, `FORGET` | no | no | yes |
| `USERS`, `USERADD`, `USERDEL`, `USERROLE`; `GET/POST /api/users`, `DELETE /api/users/<name>` | no | no | yes |
| `PASSWD <new>` and `PUT /api/users/<own name>` with a password (your own password) | yes | yes | yes |
| `QUIT`, `EXIT`, `AUTH`; `GET /api/health`, `GET /api/session`, `POST /api/login`, `POST /api/logout` | no login needed | | |

- **Default deny.** `security::commandAccess()` is an exhaustive `switch` over every `CommandType`, with no `default` branch. A new command is a compiler warning (an error in the strict build) until it is classified, and is refused at run time. A test checks that every command in the table is classified, and that no command that writes is readable.
- **Roles apply at once.** Each request looks up the user's current role. A role change affects open connections and sessions immediately; a deleted user is logged out everywhere.
- **The last admin** can be neither deleted nor demoted.
- **User names** have 1 to 64 characters: letters, digits, `.`, `_` and `-`.

**The users file** (`users.db`) is text, one user per line: `name role hash`. Only hashes are stored. Every change is written to `users.db.tmp`, synced, and moved over the old file (the same atomic replace as snapshots, [persistence.md](persistence.md)). A change that cannot be saved is not made, and the client gets the error. On POSIX the file is created with mode `0600`. A malformed file stops the start-up with the file name and line number. Edit the file only while the server is stopped.

## 4. Passwords

- **Hashing:** libsodium `crypto_pwhash_str_alg` with Argon2id, the "interactive" cost (64 MiB of memory, 2 passes) and a random 16-byte salt. The cost parameters are stored in the hash string, so they can be raised later without breaking old hashes.
- **Verification:** `crypto_pwhash_str_verify`, constant-time in the password. For an unknown user name, a dummy hash is verified, so the time of a reply does not reveal which names exist. The error message is the same in both cases.
- **Memory bound:** at most two hashes are computed at a time (a semaphore). A burst of login attempts waits instead of allocating 64 MiB each.
- **Rules:** 8 to 1024 bytes, any bytes. Over RESP a password may contain spaces and line breaks. The line protocol splits at spaces, so passwords with spaces need RESP.
- **Tokens:** session and CSRF tokens are 32 bytes from `randombytes_buf` (the operating system's secure source), hex-encoded. Sessions are stored under a BLAKE2b hash of the token, so lookups do not leak the token through timing, and a memory dump holds no usable tokens.

## 5. TCP and RESP: AUTH and the user commands

The login belongs to the connection: each connection starts logged out, and logging in on one does not log in another. The server keeps a small context per connection (`net::ConnectionContext`). The worker running a connection's requests is the only thread that touches it.

| Command | Reply |
|---|---|
| `AUTH user password` | `+OK`, or `-WRONGPASS invalid username-password pair` (a failed `AUTH` also logs the connection out) |
| `AUTH password` | As in Redis, for the user `default` |
| `WHOAMI` | The user name, or `-NOAUTH Authentication required.` |
| `LOGOUT` | `+OK`; the connection is logged out |
| `USERS` | An array of `"name role"` (admin) |
| `USERADD name role password` | `+OK` (admin) |
| `USERDEL name` | `+OK` (admin; also ends that user's browser sessions) |
| `USERROLE name role` | `+OK` (admin) |
| `PASSWD password` / `PASSWD name password` | Your own password; anyone's (admin, ends their browser sessions) |

Errors use Redis's codes, so client libraries can tell them apart: `NOAUTH` (not logged in), `WRONGPASS` (bad credentials), `NOPERM` (role too low). Throttled logins and other errors are `ERR`. With authentication off, the security commands answer `ERR authentication is not enabled on this server`, and everything else works as before.

`MiniRedisClient --user name` logs in first. The password comes from `MINIREDIS_PASSWORD` or from a prompt that does not echo; it is never accepted as an argument, where other users could see it in the process list. `AUTH`, `WHOAMI` and the user commands can also be typed at the prompt.

## 6. HTTP: sessions, cookies and CSRF

```
POST /api/login   {"username": "...", "password": "..."}
  200  {"authEnabled":true,"authenticated":true,"username":"...","role":"...","csrfToken":"..."}
       Set-Cookie: mr_session=<token>; Path=/; HttpOnly; SameSite=Strict; Max-Age=43200[; Secure]
  401  invalid username or password      429  too many failed attempts (Retry-After)

GET  /api/session  -> the same shape; authenticated:false without a valid cookie
POST /api/logout   -> ends the session and clears the cookie
```

- **The token is in an `HttpOnly` cookie,** so page scripts cannot read it, and an XSS bug cannot steal it. The GUI keeps nothing in `localStorage` or `sessionStorage`. After a reload it asks `GET /api/session` who it is.
- **`SameSite=Strict`:** the browser does not send the cookie with requests started by other sites.
- **CSRF token:** every `POST`, `PUT` and `DELETE` (except login and logout) must send the session's CSRF token in `X-CSRF-Token`, which is compared in constant time. A page from another origin can neither read the token (CORS) nor set the header without a preflight, which is refused.
- **Foreign origins cannot write:** a state-changing request whose `Origin` is not in `MINIREDIS_ALLOWED_ORIGINS` gets 403 before it is handled. This also blocks login CSRF. Requests without `Origin` come from non-browser clients and are not affected.
- **Lifetime:** a session ends after 30 minutes idle (`MINIREDIS_SESSION_TIMEOUT`) or 12 hours in all, at logout, when its user is deleted, and when that user's password changes: an admin's reset ends all of the user's sessions; a user who changes their own password keeps the session they changed it from and every other session of theirs ends. The same holds over TCP and RESP: a connection authenticated with the old password is logged out at its next command (`PASSWD` by the user keeps its own connection). Sessions are kept in memory, so a restart logs everyone out.
- **No session fixation:** every login creates a new session and drops the one in the request's cookie.
- **Responses:** 401 means not logged in, 403 means the CSRF token is wrong or the role is too low, and 429 means throttled.

User management: `GET /api/users`, `POST /api/users {"username","password","role"}`, `PUT /api/users/<name> {"role"?, "password"?}`, `DELETE /api/users/<name>`; details in [api.md](api.md#security-endpoints).

## 7. Failed logins and rate limits

- **Login throttle** (`LoginThrottle`): failures are counted per user name and per client address. After `MINIREDIS_LOGIN_MAX_FAILURES` (5) within `MINIREDIS_LOGIN_LOCKOUT` (60 s), that name or address is refused for 60 s, without the password being checked. Each attempt is counted as a failure **before** the (slow) password check and cleared if it succeeds, so many parallel attempts cannot all pass the check before any failure is recorded. A success clears the count.
  - Counting by name stops distributed guessing of one account.
  - Counting by address stops one client trying many names.
  - The cost is that anyone can lock a known name out for a minute. The lockout is short for that reason.
  - At most 100,000 keys are tracked.
- **HTTP rate limit:** a token bucket per client address. It allows `MINIREDIS_HTTP_RATE_LIMIT` requests per second (50), in bursts of up to twice that; above it the answer is 429 with `Retry-After`. `GET /api/health` is exempt, so load balancers keep working. Behind a proxy all clients share the proxy's address (see [section 12](#12-limitations)).
- **TCP:** the existing connection limit, request size limits and idle timeout ([reliability.md](reliability.md)) apply to RESP and the line protocol. `AUTH` is throttled like an HTTP login.

## 8. Hardening of the HTTP API

Every response carries:

| Header | Value | Why |
|---|---|---|
| `X-Content-Type-Options` | `nosniff` | JSON is never sniffed as HTML |
| `X-Frame-Options` | `DENY` | No framing (clickjacking) |
| `Content-Security-Policy` | `default-src 'none'; frame-ancestors 'none'` | The API serves no active content |
| `Referrer-Policy` | `no-referrer` | URLs do not leak |
| `Cache-Control` | `no-store` | Data and session answers are not cached |

CORS allows only the exact origins in `MINIREDIS_ALLOWED_ORIGINS`, with `Access-Control-Allow-Credentials: true`. It never uses a wildcard while authentication is on. Request bodies are limited (1 MiB), and command lines cannot contain line breaks.

**DNS rebinding.** While the HTTP server listens on a loopback address (the default), it answers only requests whose `Host` header names a loopback host (`localhost`, `127.0.0.1`, `[::1]`, any port) or the host of an allowed origin; any other `Host` gets **421 Misdirected Request**. A web page on a hostile domain whose DNS name was re-pointed to 127.0.0.1 therefore cannot read or change a local server, even with authentication off. When the server listens on another address (behind a proxy, in a container), the `Host` is not checked.

**Wrong protocol on the TCP ports.** The line protocol port closes a connection as soon as it receives an HTTP request line or a `Host:` header, before any later line runs (`This port speaks the MiniRedis line protocol, not HTTP; closing`), so a browser cannot be used to send commands to it from a web page. RESP needs a `*` array prefix, which no browser request starts with.

## 9. TLS

MiniRedis has **no built-in TLS**: passwords and data cross the network in clear text unless something in front encrypts them. This is a deliberate choice for this project:

- Adding TLS would mean a second large dependency (OpenSSL), certificate handling and a TLS path in the custom TCP server. That is more code to get wrong than the problem justifies here.
- The standard alternative is well tested: terminate TLS at a proxy and keep the servers on loopback or a private network.

| Front end | How to encrypt it |
|---|---|
| HTTP API | A reverse proxy (nginx, Caddy, Traefik) or the platform: Render serves `https://` and forwards to the container. Then set `MINIREDIS_SECURE_COOKIES=on`. |
| RESP and the line protocol | `stunnel` or an SSH tunnel (`ssh -L 6381:127.0.0.1:6381 host`), with the servers on `127.0.0.1` (the default). |

Without TLS, use authentication only on trusted networks. On the loopback interface, which is the default, nothing leaves the machine.

### Cluster bus

Traffic between cluster nodes ([cluster.md](cluster.md#the-cluster-bus)) uses its own port and never shares one with clients.

- **Authentication.** Every bus connection starts with a mutual challenge-response over `MINIREDIS_CLUSTER_SECRET` (at least 16 characters): both sides send random nonces and prove knowledge of the secret with HMAC-SHA-256 (libsodium's `crypto_auth_hmacsha256`) over the nonces and both node ids. The secret is never sent. Proofs are compared in constant time (`sodium_memcmp`).
- **Authorization.** Only authenticated nodes of the same cluster name can send any other message. Client roles do not apply on the bus: a node that knows the secret is fully trusted. The access check happens once, on the node a client talks to, before a command is forwarded.
- **No encryption or integrity protection** after the handshake. **Cluster authentication is not transport security:** the handshake proves that both ends know the secret, but everything after it (keys, values, votes, lease confirmations, shard maps) travels in clear text without a MAC. Someone who can watch the bus sees all data; someone who can modify or inject traffic in flight on an established connection could alter commands, replication records or coordination messages, and so break the ownership guarantees of [replication.md](replication.md#coordinated-promotion). Keep the bus on a private, trusted network: the Docker Compose file puts it on an internal Docker network with no route to the host ([deployment.md](deployment.md#docker-compose-cluster)). The server warns at start-up when the bus listens on a non-loopback address.
- **Secret handling.** The secret has no command-line option (process arguments are visible to other users), is shown as `***` by `--print-config` and the configuration API, and is never logged. Rotating it requires restarting every node with the new secret; nodes with different secrets cannot talk.
- **Limits.** The bus has its own connection limit (512), message size limit (64 MiB) and worker pool, so internal traffic cannot exhaust client resources and the other way round.

## 10. What is logged

Logged (component `security`):
- logins, with the user name and client address;
- failed and throttled logins (WARNING);
- refused commands (the command name only);
- every user change, with who made it;
- the creation of the first administrator.

Never logged: passwords, hashes, tokens, command arguments and values. The logger also masks `password=…`, `token: …`, `Authorization: …` and similar patterns in any message ([configuration.md](configuration.md#6-logging)). Tests capture the log and check that no password appears in it.

## 11. Why libsodium

The step required a maintained library for password hashing, with no cryptography written for MiniRedis. Before it was added, the options were:

| Option | For | Against |
|---|---|---|
| **libsodium** (chosen) | Argon2id, a constant-time compare and a secure random source in one small library (about 270 KiB); a stable, misuse-resistant API; packaged for MSYS2, Debian/Ubuntu (`libsodium-dev`) and Homebrew | No TLS |
| OpenSSL | scrypt and TLS from one library | About 8 MiB; a large, error-prone API; TLS still needs certificate management |
| Windows CNG (PBKDF2) | No new dependency on Windows | Not Argon2id or scrypt; nothing equivalent on Linux without a library |

libsodium is now the project's one required third-party library. CMake looks for it next to the compiler and stops with installation instructions if it is missing ([build_and_installation.md](build_and_installation.md#prerequisites)). The HTTP build's header-only libraries are unchanged.

## 12. Limitations

- No TLS (see [section 9](#9-tls)), on the client ports or on the cluster bus. Cluster authentication is not encryption.
- One database for all users: roles limit what a user may do, not which keys they see. There are no per-key permissions.
- HTTP sessions are kept in memory: a restart logs everyone out. There is no "remember me".
- The rate limit and the address throttle see the connecting address. Behind a reverse proxy that is the proxy's address, so all clients share one bucket. `X-Forwarded-For` is deliberately not trusted, because any client can forge it.
- Lockout by user name lets an attacker deny a known user logins for the lockout period.
- No password expiry, no complexity rules beyond the length, no multi-factor authentication, and no audit trail beyond the log.
- The users file is protected by file permissions on POSIX only; on Windows it inherits the data directory's permissions.
