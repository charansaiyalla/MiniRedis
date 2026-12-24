# Configuration and logging

The three MiniRedis programs share one configuration system:

- `MiniRedis`, the interactive CLI;
- `MiniRedisTcpServer`;
- `MiniRedisServer`, which serves HTTP, TCP and RESP.

`MiniRedisClient` is a client. It reads only its own command-line arguments,
never server settings.

The code lives in `include/config/Config.hpp` and `src/config/Config.cpp`.
The tests are in `tests/config/ConfigTest.cpp` (CTest `Config`).

## 1. Where a setting comes from

Each setting can be given in four places. When it is given in more than one,
the highest place in this list wins:

1. **Command line**: `--tcp-port 7000` or `--tcp-port=7000`.
2. **Environment variable**: `MINIREDIS_TCP_PORT=7000`.
3. **Configuration file**: `port = 7000` in a `[tcp]` section.
4. **Built-in default**.

The configuration file is used only when you name it, with `--config <file>`
or the `MINIREDIS_CONFIG` variable (`--config` wins if both are set). No
directories are searched, so it is always clear which file is in effect.

Every program also accepts four more options:

| Option | Effect |
|---|---|
| `--help` | Lists every setting the program uses: flag, variable, file key, default, and whether it is reloadable |
| `--print-config` | Prints the value in effect for every setting, and where each value came from, then exits |
| `--check-config` | Validates everything, then exits: status 0 and `configuration is valid`, or status 1 and the errors |
| `--config <file>` | Reads that file |

Example:

```powershell
.\build\MiniRedisTcpServer.exe --config miniredis.conf --tcp-workers 2 --print-config
```

```
# Effective configuration of MiniRedisTcpServer (configuration file: miniredis.conf)
# precedence: command line > environment > file > default
log.level = debug    # set in the environment, reloadable
...
tcp.port = 7100    # set in miniredis.conf:2
tcp.workers = 2    # set on the command line (--tcp-workers)
resp.port = 6381    # default
```

## 2. The configuration file

The file uses an INI-like format. `miniredis.conf.example` lists every key
with its default value.

```ini
# A comment; lines starting with ; are comments too.
[log]
level = info
file = "logs/miniredis.log"

[tcp]
port = 6380
workers = 0
```

- **Keys.** A `[section]` line is followed by `key = value` lines. A key may
  also be written in full, as `tcp.port = 6380`, before any section.
- **Spaces.** Spaces around keys and values are ignored. Quote a value to
  keep spaces at its ends.
- **Comments.** Only whole lines are comments. A `#` after a value is part
  of the value, so `port = 6380 # x` is rejected as an invalid port.
- **Errors.** These are errors, each reported with its line number:
  - an unknown section;
  - an unknown key;
  - a key given twice;
  - a line that is not `key = value`;
  - an unterminated quote.
- **Other programs' keys.** One file can serve every program. Keys that
  belong to another program (such as `[http]` for `MiniRedisTcpServer`) are
  listed in a single warning and ignored.

## 3. Settings

| File key | Variable | Flag | Default | Programs | Reload |
|---|---|---|---|---|---|
| `log.level` | `MINIREDIS_LOG_LEVEL` | `--log-level` | `info` | all | yes |
| `log.console` | `MINIREDIS_LOG_CONSOLE` | `--log-console` | `on` | all | yes |
| `log.file` | `MINIREDIS_LOG_FILE` | `--log-file` | none | all | yes |
| `log.max_size` | `MINIREDIS_LOG_MAX_SIZE` | `--log-max-size` | `10mb` (64kb–1gb) | all | yes |
| `log.max_files` | `MINIREDIS_LOG_MAX_FILES` | `--log-max-files` | `5` (1–100) | all | yes |
| `memory.max_memory` | `MINIREDIS_MAX_MEMORY` | `--max-memory` | no limit | all | yes |
| `persistence.enabled` | `MINIREDIS_PERSISTENCE` | `--persistence` | `off` | all | restart |
| `persistence.data_dir` | `MINIREDIS_DATA_DIR` | `--data-dir` | `data` | all | restart |
| `persistence.fsync` | `MINIREDIS_AOF_FSYNC` | `--aof-fsync` | `everysec` | all | restart |
| `persistence.snapshot_interval` | `MINIREDIS_SNAPSHOT_INTERVAL` | `--snapshot-interval` | `300` | all | restart |
| `persistence.aof_rewrite_size` | `MINIREDIS_AOF_REWRITE_SIZE` | `--aof-rewrite-size` | `64mb` | all | restart |
| `persistence.truncate_corrupt` | `MINIREDIS_AOF_TRUNCATE_CORRUPT` | `--aof-truncate-corrupt` | `no` | all | restart |
| `tcp.enabled` | `MINIREDIS_TCP_ENABLED` | `--tcp-enabled` | `on` | HTTP server | restart |
| `tcp.host` | `MINIREDIS_TCP_HOST` | `--tcp-host` | `127.0.0.1` | servers | restart |
| `tcp.port` | `MINIREDIS_TCP_PORT` | `--tcp-port` | `6380` | servers | restart |
| `tcp.workers` | `MINIREDIS_TCP_WORKERS` | `--tcp-workers` | `0` (hardware threads) | servers | restart |
| `tcp.max_connections` | `MINIREDIS_TCP_MAX_CONNECTIONS` | `--tcp-max-connections` | `1024` | servers | restart |
| `tcp.max_line` | `MINIREDIS_TCP_MAX_LINE` | `--tcp-max-line` | `64kb` | servers | restart |
| `tcp.max_response` | `MINIREDIS_TCP_MAX_RESPONSE` | `--tcp-max-response` | `64mb` | servers | restart |
| `tcp.idle_timeout` | `MINIREDIS_TCP_IDLE_TIMEOUT` | `--tcp-idle-timeout` | `0` (never) | servers | restart |
| `resp.enabled` | `MINIREDIS_RESP_ENABLED` | `--resp-enabled` | `on` | servers | restart |
| `resp.host` | `MINIREDIS_RESP_HOST` | `--resp-host` | `tcp.host` | servers | restart |
| `resp.port` | `MINIREDIS_RESP_PORT` | `--resp-port` | `6381` | servers | restart |
| `resp.max_request` | `MINIREDIS_RESP_MAX_REQUEST` | `--resp-max-request` | `8mb` | servers | restart |
| `http.host` | `MINIREDIS_HOST` | `--http-host` | `127.0.0.1` | HTTP server | restart |
| `http.port` | `PORT` | `--http-port` | `8080` | HTTP server | restart |
| `http.allowed_origins` | `MINIREDIS_ALLOWED_ORIGINS` | `--allowed-origins` | `http://localhost:5173,http://127.0.0.1:5173` | HTTP server | restart |
| `http.rate_limit` | `MINIREDIS_HTTP_RATE_LIMIT` | `--http-rate-limit` | `50` | HTTP server | restart |
| `http.secure_cookies` | `MINIREDIS_SECURE_COOKIES` | `--secure-cookies` | `off` | HTTP server | restart |
| `metrics.enabled` | `MINIREDIS_METRICS` | `--metrics` | `on` | servers | restart |
| `metrics.token` | `MINIREDIS_METRICS_TOKEN` | (none: secret) | none | HTTP server | restart |
| `security.auth` | `MINIREDIS_AUTH` | `--auth` | `off` | servers | restart |
| `security.users_file` | `MINIREDIS_USERS_FILE` | `--users-file` | `<data_dir>/users.db` | servers | restart |
| `security.admin_user` | `MINIREDIS_ADMIN_USER` | `--admin-user` | `admin` | servers | restart |
| `security.admin_password` | `MINIREDIS_ADMIN_PASSWORD` | (none: secret) | none | servers | first start only |
| `security.max_failures` | `MINIREDIS_LOGIN_MAX_FAILURES` | `--login-max-failures` | `5` | servers | restart |
| `security.lockout` | `MINIREDIS_LOGIN_LOCKOUT` | `--login-lockout` | `60` | servers | restart |
| `security.session_timeout` | `MINIREDIS_SESSION_TIMEOUT` | `--session-timeout` | `1800` | HTTP server | restart |
| `cluster.enabled` | `MINIREDIS_CLUSTER` | `--cluster` | `off` | servers | restart |
| `cluster.name` | `MINIREDIS_CLUSTER_NAME` | `--cluster-name` | `miniredis` | servers | restart |
| `cluster.node_id` | `MINIREDIS_NODE_ID` | `--node-id` | generated once | servers | restart |
| `cluster.host` | `MINIREDIS_CLUSTER_HOST` | `--cluster-host` | `127.0.0.1` | servers | restart |
| `cluster.port` | `MINIREDIS_CLUSTER_PORT` | `--cluster-port` | `16381` | servers | restart |
| `cluster.advertise` | `MINIREDIS_CLUSTER_ADVERTISE` | `--cluster-advertise` | host:port | servers | restart |
| `cluster.peers` | `MINIREDIS_CLUSTER_PEERS` | `--cluster-peers` | none | servers | restart |
| `cluster.secret` | `MINIREDIS_CLUSTER_SECRET` | (none: secret) | none | servers | restart |
| `cluster.dir` | `MINIREDIS_CLUSTER_DIR` | `--cluster-dir` | `<data_dir>/cluster` | servers | restart |
| `cluster.connect_timeout` | `MINIREDIS_CLUSTER_CONNECT_TIMEOUT` | `--cluster-connect-timeout` | `2000` ms | servers | restart |
| `cluster.request_timeout` | `MINIREDIS_CLUSTER_REQUEST_TIMEOUT` | `--cluster-request-timeout` | `5000` ms | servers | restart |
| `cluster.heartbeat` | `MINIREDIS_CLUSTER_HEARTBEAT` | `--cluster-heartbeat` | `1000` ms | servers | restart |
| `cluster.failure_timeout` | `MINIREDIS_CLUSTER_FAILURE_TIMEOUT` | `--cluster-failure-timeout` | `5000` ms | servers | restart |
| `replication.role` | `MINIREDIS_CLUSTER_ROLE` | `--cluster-role` | `primary` | servers | first start only |
| `replication.replica_of` | `MINIREDIS_REPLICA_OF` | `--replica-of` | none | servers | restart |
| `replication.backlog` | `MINIREDIS_REPL_BACKLOG` | `--repl-backlog` | `16mb` | servers | restart |
| `replication.min_replicas` | `MINIREDIS_MIN_REPLICAS` | `--min-replicas` | `0` | servers | restart |
| `replication.ack_timeout` | `MINIREDIS_REPLICA_ACK_TIMEOUT` | `--replica-ack-timeout` | `1000` ms | servers | restart |
| `replication.replica_reads` | `MINIREDIS_REPLICA_READS` | `--replica-reads` | `synced` | servers | restart |
| `replication.max_lag` | `MINIREDIS_REPLICA_MAX_LAG` | `--replica-max-lag` | `5000` ms | servers | restart |
| `replication.voters` | `MINIREDIS_CLUSTER_VOTERS` | `--cluster-voters` | none | servers | restart (every node, same list) |
| `replication.lease` | `MINIREDIS_CLUSTER_LEASE` | `--cluster-lease` | `3000` ms | servers | restart |

Notes:
- **Value formats.**
  - Flags accept `on`/`off`, `yes`/`no`, `true`/`false` or `1`/`0`.
  - Sizes accept bytes, or a number with `kb`, `mb` or `gb` (1024-based).
- **`PORT` has no `MINIREDIS_` prefix.** Hosting platforms such as Render
  set that variable name.
- **More detail elsewhere:** persistence in [persistence.md](persistence.md),
  TCP and RESP in [networking.md](networking.md) and
  [protocol.md](protocol.md), HTTP in [api.md](api.md), security in
  [security.md](security.md), the cluster in [cluster.md](cluster.md),
  [replication.md](replication.md) and [sharding.md](sharding.md).
- **Cluster checks.** With `cluster.enabled` on: the secret must have at
  least 16 characters, a replica needs `replication.replica_of`, the
  heartbeat must fit at least twice into the failure timeout, the cluster
  port must not clash with a client port, and the cluster directory must be
  writable. A bus on a non-loopback address logs a warning (the bus is
  authenticated but not encrypted).
- **Secrets.** `security.admin_password` has no command-line option, because
  other users can see a process's arguments. `--print-config` shows it as
  `***`, and validation errors never repeat it. The same holds for
  `cluster.secret`.
- **Security checks.** With `security.auth` on, `http.allowed_origins` cannot be
  `*`, and the users file's directory must be writable. With it off, a server
  listening on an address other than loopback logs a warning at start-up.

## 4. Validation

All settings are validated before anything starts. Every problem is reported
at once, not just the first. Each message names the setting and where its
value came from, then the program exits with status 1. For example:

```
MiniRedisTcpServer: invalid configuration: MINIREDIS_TCP_PORT must be a number between 0 and 65535, got '70000' (tcp.port, set in miniredis.conf:2)
MiniRedisTcpServer: invalid configuration: MINIREDIS_MAX_MEMORY: ... (memory.max_memory, set on the command line (--max-memory))
```

Validation checks:

- **Each value:**
  - range and format, using the same parsers the modules always used, so a
    value means the same thing wherever it is written;
  - worker count, queue and connection limits, request and response sizes;
  - timeouts;
  - log level and sizes.
- **Port conflicts.** Two of a program's servers on the same port, on the
  same or an overlapping address (`0.0.0.0` overlaps everything), are an
  error. Port `0` (any free port) never conflicts, and a disabled server is
  not counted.
- **Directories, only those that will be used:**
  - with persistence on, the data directory is created if needed and must
    be writable;
  - with a log file, its directory is created if needed and must be
    writable.
- **Logging has a destination.** `log.console = off` without `log.file` is
  an error, because records would go nowhere.
- **Unknown `MINIREDIS_*` environment variables** cause a warning (probably
  a misspelling), not an error. A variable used only by another program is
  ignored.

Nothing falls back to a default silently. An invalid value is never
replaced by the default; it stops start-up.

## 5. Reloading while a server runs

`MiniRedisTcpServer` and `MiniRedisServer` re-read their configuration in two
cases:

- **On `SIGHUP`** (Linux, macOS: `kill -HUP <pid>`). The handler only sets a
  flag; the main loop does the reload.
- **When the configuration file's modification time changes**, checked once
  a second. This works on every platform and is how to reload on Windows,
  which has no `SIGHUP`: edit and save the file.

A reload reads everything again (file, environment, command line), then
handles the result:

- **Valid:** the reloadable settings take effect at once:
  - **logging:** level, console, file, rotation size and count; the log
    file is reopened;
  - **memory limit:** lowering it evicts least recently used keys
    immediately, and with persistence on, those evictions are recorded.
- **Restart-only setting changed:** logged as a `WARNING` (`tcp.port
  changed, but it applies only at start-up; restart to use it`). The
  running value stays.
- **Invalid:** the whole reload is rejected and logged as an `ERROR`. The
  running settings stay unchanged.

Ports, addresses, thread counts, limits and persistence are restart-only.
Changing them safely would mean rebinding sockets, resizing thread pools or
reopening the data files while clients are connected. The interactive CLI
does not reload.

## 6. Logging

Each record is one line:

```
2026-12-22T10:15:30.123Z WARNING [tcp/line] (thread 14) Connection limit reached (1024 connections); refusing clients
```

It holds the UTC timestamp with milliseconds, the severity, the component,
the thread, and the message. Error records carry the error's details, for
example `...: cannot write data/appendonly.3.aof: No space left on device`.

- **Severities:** `DEBUG`, `INFO`, `WARNING`, `ERROR` and `FATAL`.
  - `FATAL` is used for errors that end the program, such as a failed
    recovery or a server that cannot start.
  - Records below `log.level` are dropped before any formatting, so a
    disabled `DEBUG` call costs one atomic load.
- **Destinations:** standard error (`log.console`), a file (`log.file`), or
  both. Records are written under one mutex, so lines from different
  threads never interleave.
- **Rotation.** Before a record would take the file past `log.max_size`,
  the files are renamed: `miniredis.log` → `miniredis.log.1` →
  `miniredis.log.2` …. Up to `log.max_files` old files are kept; the oldest
  is deleted. A reload reopens the file, which also works with external
  tools such as `logrotate` (rename the file, then send `SIGHUP`).
- **Failures.** If the log file cannot be opened, written or rotated (disk
  full, permissions), logging continues on standard error. One `ERROR`
  record says why, and the file is retried every 30 seconds. Logging never
  stops the server.
- **Redaction:**
  - A record never contains a password, token or other secret. Text such
    as `password=…`, `token: …`, `secret=…`, `api_key=…` or `Authorization:
    …` has its value replaced by `***`, and the `AUTH` command's arguments
    are never logged.
  - Command arguments, keys and values are not logged.
  - Client-supplied text that must appear (a malformed request, an unknown
    option) is truncated, with control and non-ASCII bytes escaped as
    `\xNN`. Binary data can therefore never corrupt a log line or forge
    another record.
