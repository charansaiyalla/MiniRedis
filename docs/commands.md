# Command reference

MiniRedis reads one command per line and writes one reply per command. All output strings below are copied from the source code (`src/parser/CommandTable.cpp`, `src/parser/Parser.cpp`, `src/processor/CommandProcessor.cpp`, `src/cli/CLI.cpp`), and they are checked by the unit and end-to-end tests.

There are 22 commands:

| Group | Commands |
|---|---|
| Single key | [SET](#set), [GET](#get), [DELETE](#delete), [EXISTS](#exists) |
| Several keys | [MSET](#mset), [MGET](#mget) |
| Counters | [INCR](#incr), [DECR](#decr) |
| Expiry (TTL) | [EXPIRE](#expire), [TTL](#ttl), [PERSIST](#persist), and `SET ... EX seconds` |
| Whole database | [SIZE](#size), [DBSIZE](#dbsize), [CLEAR](#clear), [FLUSHDB](#flushdb) |
| Information | [PING](#ping), [INFO](#info), [COMMANDS](#commands), [HELP](#help) |
| Session | [QUIT](#quit), [EXIT](#exit) |
| Cluster | [CLUSTER](#cluster) |

The names follow Redis, but replies are MiniRedis's own plain-text format, not the Redis protocol.

The same commands, with the same output, are available in three places:
- the CLI (`MiniRedis`), described here;
- the HTTP API ([api.md](api.md));
- the TCP server (`MiniRedisTcpServer`, `MiniRedisServer`), where each reply is wrapped in an `OK`/`ERR`/`BYE` frame ([networking.md](networking.md#2-the-line-protocol)), or sent as a typed RESP reply on the RESP port ([protocol.md](protocol.md#3-replies-of-each-command)).

## General rules

| Rule | Behaviour |
|---|---|
| Command names | **Case-insensitive**: `SET`, `set` and `Set` are the same command. |
| Keys and values | **Case-sensitive** and stored exactly as typed: `User` and `user` are different keys. |
| Separators | Any whitespace (spaces or tabs). Leading whitespace is ignored. |
| Keys | One whitespace-free token, so a key cannot contain spaces when typed at the prompt. A key may look like a command name (`SET SET x` is valid). |
| `SET` values | Everything after the single separator that follows the key, kept verbatim: spaces, including leading and trailing ones, and special characters. A value cannot contain a line break. |
| Empty value | `SET key ` with exactly one trailing space stores an empty string. |
| `MSET` values | One whitespace-free token each, so they cannot contain spaces and cannot be empty. Use `SET` for such values. |
| Missing key | `GET` prints `(nil)`; `MGET` prints `(nil)` on that key's line; `DELETE` and `EXISTS` print `0`; `INCR` and `DECR` treat it as `0`. |
| Errors | Printed as `Error: <message>`. The session continues normally. |
| Blank lines | Empty or whitespace-only lines are ignored, and the prompt is shown again. Over TCP they are answered with the "Empty command" error instead, so every request line gets exactly one response. |
| Line endings | LF and CRLF are both accepted; one trailing `\r` is removed. |
| End of input | Ends the session cleanly, the same as `EXIT` but without the goodbye message. |
| Versions | Every stored entry carries an internal version number that each write updates. It is not shown by any command yet (see [design_decisions.md](design_decisions.md#entry-versions)). |
| Expired keys | A key whose TTL has run out behaves exactly like a missing key for every command, including `SIZE`, `INFO` and the web GUI, from the instant its deadline is reached. See [Expiry](#expiry-ttl). |
| Memory limit | When `MINIREDIS_MAX_MEMORY` is set, writes may evict least recently used keys, and a write that cannot fit even in an empty store is refused. See [Memory limit and eviction](#memory-limit-and-eviction). |

When typed interactively, a command appears after the prompt `miniredis> `, and the reply is printed on the next line. The examples below show what a terminal displays.

---

## SET

**Syntax:** `SET key value [EX seconds]`

Stores `value` under `key`, replacing any existing value **and removing any TTL**. With `EX seconds`, the key also gets a TTL of that many seconds.

- **Arguments:** `key` is a non-empty token. `value` is the rest of the line after one separator, and may be empty or contain spaces.
- **The EX option:** the line is read as `SET key value EX seconds` only when its **last two words** are `EX` (any case) and one more word, and there is a value before them. Then `seconds` must be a whole number from 1 to 3153600000 (100 years).
  - Anything else is stored verbatim as before: `SET literal value EX` stores `value EX`, and `SET a b PX 10` stores `b PX 10`. MiniRedis has no other SET options.
  - Consequence: a value that itself ends with `EX <word>` is read as the option. `SET k foo EX bar` is therefore rejected as an invalid expire time. To store such a value, add a real option after it: `SET k foo EX bar EX 100` stores `foo EX bar` with a TTL of 100 seconds.
- **Success output:** `OK`, for both a new key and an overwrite.
- **Errors (nothing is changed):**
  - `SET` alone: `Error: SET requires a key and a value. Usage: SET key value [EX seconds]`
  - `SET key` with nothing after the key: `Error: SET requires a value after the key. Usage: SET key value [EX seconds]`
  - `SET key EX 10` (no value before `EX`): `Error: SET requires a value before EX. Usage: SET key value [EX seconds]`
  - an invalid number of seconds (`0`, `-5`, `1.5`, `abc`, more than 100 years): `Error: Invalid expire time: must be a whole number of seconds from 1 to 3153600000.`

```
miniredis> SET user:1 Alice Smith
OK
miniredis> SET user:1 Bob
OK
miniredis> SET greeting   hello  world
OK
miniredis> GET greeting
  hello  world
```

In the last example, the first space after `greeting` is the separator. The value is therefore `  hello  world`, starting with two spaces.

```
miniredis> SET session abc123 EX 300
OK
miniredis> TTL session
300
miniredis> SET note meet at noon ex 120
OK
miniredis> GET note
meet at noon
miniredis> SET literal value EX
OK
miniredis> GET literal
value EX
miniredis> SET k EX 10
Error: SET requires a value before EX. Usage: SET key value [EX seconds]
```

## GET

**Syntax:** `GET key`

Returns the value stored under `key`.

- **Success output:** the value, or an empty line if the value is empty. If the key does not exist, the output is `(nil)`.
- **Errors:** wrong argument count, for example `Error: Wrong number of arguments for GET: expected 1, got 0. Usage: GET key`.
- **Note:** a key whose value is the literal text `(nil)` also prints `(nil)`. Use `EXISTS` to tell the two cases apart.

```
miniredis> GET user:1
Bob
miniredis> GET nobody
(nil)
miniredis> get USER:1
(nil)
```

## DELETE

**Syntax:** `DELETE key`

Removes `key` and its value.

- **Success output:** `1` if the key existed and was removed, `0` if it did not exist.
- **Errors:** wrong argument count, for example `Error: Wrong number of arguments for DELETE: expected 1, got 2. Usage: DELETE key`.

```
miniredis> DELETE user:1
1
miniredis> DELETE user:1
0
```

## EXISTS

**Syntax:** `EXISTS key`

Reports whether `key` is stored.

- **Success output:** `1` if it exists (even with an empty value), `0` otherwise.
- **Errors:** wrong argument count, for example `Error: Wrong number of arguments for EXISTS: expected 1, got 0. Usage: EXISTS key`.

```
miniredis> EXISTS greeting
1
miniredis> EXISTS nobody
0
```

## MSET

**Syntax:** `MSET key value [key value ...]`

Stores several key-value pairs in one command, replacing existing values.

- **Arguments:** one or more pairs. Every key and every value is a single whitespace-free token, so values cannot contain spaces or be empty; use `SET` for those.
- **Success output:** `OK`.
- **Duplicates:** if a key appears more than once, the last pair wins.
- **All or nothing:** an invalid command stores nothing. Each pair gets its own version number, in order. Under a memory limit, MSET either stores every pair (evicting other keys if needed) or, if the pairs cannot fit at all, stores nothing.
- **TTL:** every key written by MSET loses any TTL it had, as with `SET`.
- **Errors:** a missing or extra token, for example `Error: Wrong number of arguments for MSET: expected an even number, at least 2, got 3. Usage: MSET key value [key value ...]`. `MSET greeting hello world` is rejected the same way, because `world` counts as a third token.

```
miniredis> MSET user:101 Arjun user:102 Rahul
OK
miniredis> MSET a 1 b
Error: Wrong number of arguments for MSET: expected an even number, at least 2, got 3. Usage: MSET key value [key value ...]
```

## MGET

**Syntax:** `MGET key [key ...]`

Returns the values of one or more keys, one numbered line per key, in the order the keys were given. Duplicates are repeated.

- **Success output:** `N) value` for a stored key, `N) (nil)` for a missing one. An empty value prints as `N) ` with nothing after the space.
- **Errors:** no keys, `Error: Wrong number of arguments for MGET: expected at least 1, got 0. Usage: MGET key [key ...]`.

```
miniredis> MGET user:101 user:102 user:103
1) Arjun
2) Rahul
3) (nil)
```

## INCR

**Syntax:** `INCR key`

Adds 1 to the integer stored under `key`, stores the result as text and prints it.

- **Missing key:** treated as `0`, so the result is `1` and the key is created.
- **Accepted values:** a signed 64-bit decimal integer written with an optional leading `-` and digits only, such as `42`, `-7` or `007`. A `+` sign, spaces, decimals, exponents and hexadecimal are rejected.
- **Success output:** the new value.
- **Errors (nothing is changed):**
  - not an integer, or outside the 64-bit range: `Error: Value is not an integer or is out of range.`
  - the result would pass 9223372036854775807: `Error: Increment or decrement would overflow.`
  - wrong argument count: `Error: Wrong number of arguments for INCR: expected 1, got 0. Usage: INCR key`

```
miniredis> SET page:views 100
OK
miniredis> INCR page:views
101
miniredis> INCR visits
1
miniredis> SET name MiniRedis
OK
miniredis> INCR name
Error: Value is not an integer or is out of range.
```

## DECR

**Syntax:** `DECR key`

Subtracts 1 from the integer stored under `key`. The rules and errors are the same as for [INCR](#incr). A missing key gives `-1`, and going below -9223372036854775808 is reported as an overflow.

```
miniredis> SET counter 10
OK
miniredis> DECR counter
9
miniredis> DECR balance
-1
```

INCR and DECR **keep** a key's TTL: they change the counter, not its lifetime.

## EXPIRE

**Syntax:** `EXPIRE key seconds`

Gives `key` a TTL: it expires `seconds` seconds from now. A TTL that the key already had is replaced.

- **Arguments:** `seconds` is a whole number from 1 to 3153600000 (100 years). `0`, negative numbers, a `+` sign, decimals and text are rejected; MiniRedis does not use `EXPIRE key 0` to delete a key.
- **Success output:** `1` if the key exists (the TTL was set), `0` if it does not (nothing happens).
- **The value and its version are not changed**, and EXPIRE does not count as a use of the key for LRU eviction.
- **Errors (nothing is changed):**
  - an invalid number of seconds: `Error: Invalid expire time: must be a whole number of seconds from 1 to 3153600000.`
  - wrong argument count: `Error: Wrong number of arguments for EXPIRE: expected 2, got 1. Usage: EXPIRE key seconds`

```
miniredis> SET name Charan
OK
miniredis> EXPIRE name 60
1
miniredis> EXPIRE missing 10
0
miniredis> EXPIRE name 0
Error: Invalid expire time: must be a whole number of seconds from 1 to 3153600000.
```

## TTL

**Syntax:** `TTL key`

Prints how many seconds are left before `key` expires.

- **Success output:**
  - the remaining time in whole seconds, **rounded up**, so a key that still exists never shows `0` (a key with 0.4 s left shows `1`);
  - `-1` if the key exists but has no TTL;
  - `-2` if the key does not exist (or has just expired).
- **Errors:** wrong argument count, for example `Error: Wrong number of arguments for TTL: expected 1, got 0. Usage: TTL key`.
- TTL is a read, but it does not count as a use of the key for LRU eviction.

```
miniredis> SET session abc123 EX 300
OK
miniredis> TTL session
300
miniredis> SET name Charan
OK
miniredis> TTL name
-1
miniredis> TTL missing
-2
```

## PERSIST

**Syntax:** `PERSIST key`

Removes the TTL of `key`, so it is kept until deleted.

- **Success output:** `1` if a TTL was removed; `0` if the key has no TTL or does not exist.
- The value and its version are not changed.
- **Errors:** wrong argument count, for example `Error: Wrong number of arguments for PERSIST: expected 1, got 0. Usage: PERSIST key`.

```
miniredis> EXPIRE name 60
1
miniredis> PERSIST name
1
miniredis> PERSIST name
0
miniredis> TTL name
-1
```

## Expiry (TTL)

How keys with a TTL behave, for all commands:

| Topic | Behaviour |
|---|---|
| When a key expires | At the exact instant its deadline is reached (`deadline <= now`). From then on every command treats it as missing. |
| Clock | A monotonic clock (`std::chrono::steady_clock`), so changing the system time does not expire keys early or late. |
| Removal | **Lazy:** a command that finds an expired key removes it. **Active:** every write also removes up to 20 expired keys, and a background thread (`ExpiryWorker`) removes up to 2,000 more every 100 ms (10 batches of 200; any beyond that wait for the next round or are removed lazily). Removal never changes what commands see, only when the memory is reclaimed. |
| Writes that **remove** a TTL | `SET` without `EX`, `MSET`, `PERSIST` |
| Writes that **set** a TTL | `SET ... EX seconds`, `EXPIRE` |
| Writes that **keep** a TTL | `INCR`, `DECR` |
| Versions | `SET ... EX` creates a new version like any SET. `EXPIRE`, `PERSIST` and expiry itself do not change versions. |
| Counters | `INFO` shows `expiring_keys` (keys with a TTL now) and `expired_keys` (keys removed because their TTL ran out since the program started). |
| Persistence | Off by default: data, including TTLs, is lost when the program ends. With `MINIREDIS_PERSISTENCE=on`, values, versions and TTLs (as absolute expiry times) are kept across restarts ([persistence.md](persistence.md)). |

## Memory limit and eviction

By default MiniRedis has **no memory limit**. A limit is set when the program starts, with the environment variable `MINIREDIS_MAX_MEMORY` (the CLI, `MiniRedisServer` and `MiniRedisTcpServer` all read it):

| Value | Meaning |
|---|---|
| unset, empty, or `0` | no limit |
| `1048576` or `1048576b` | 1,048,576 bytes |
| `512kb`, `64mb`, `1gb` | binary units: 1 kb = 1024 bytes (case-insensitive) |
| anything else | the program prints an error and exits with code 1 (`MINIREDIS_MAX_MEMORY: invalid memory limit 'abc': expected a whole number of bytes, optionally followed by kb, mb or gb (0 = no limit)`) |

```powershell
$env:MINIREDIS_MAX_MEMORY = "64mb"; .\build\MiniRedis.exe
```

The limit applies to `estimated_memory_bytes`, the **estimate** shown by `INFO` (data plus container overhead), not to the memory the operating system reports for the process.

- **Policy: LRU.** When a write would go over the limit, MiniRedis first removes expired keys, then evicts the **least recently used** keys until the write fits. The keys being written are never evicted by their own write.
- **What counts as a use:** a successful `GET`, `MGET` (each key, in order), `SET`, `MSET`, `INCR` or `DECR`. `EXISTS`, `TTL`, `EXPIRE`, `PERSIST` and failed commands do not change the order.
- **Writes that cannot fit:** if a write needs more than the limit even after evicting every other key, it is refused and **nothing is changed**:

```
miniredis> SET big 000...000
Error: Out of memory: this write needs an estimated 653 bytes, more than max_memory_bytes (400) even after evicting every other key. Nothing was changed.
```

- **Counters:** `INFO` shows `max_memory_bytes`, `memory_usage_percent` and `evicted_keys`.
- **Hash-table buckets** count toward the estimate and are never released by deletions, so a very small limit can become impossible to meet once many keys have been stored. See [limitations_and_future_scope.md](limitations_and_future_scope.md).

## SIZE

**Syntax:** `SIZE`

Returns the number of stored keys as a decimal number.

- **Errors:** any argument, for example `Error: Wrong number of arguments for SIZE: expected 0, got 1. Usage: SIZE`.

```
miniredis> SIZE
2
```

## DBSIZE

**Syntax:** `DBSIZE`

The Redis name for [SIZE](#size): it returns the number of stored keys, with the same output and errors.

```
miniredis> DBSIZE
2
```

## CLEAR

**Syntax:** `CLEAR`

Removes all keys, including their TTLs. The `expired_keys` and `evicted_keys` counters are not reset.

- **Success output:** `OK`.
- **Errors:** any argument, for example `Error: Wrong number of arguments for CLEAR: expected 0, got 1. Usage: CLEAR`.

```
miniredis> CLEAR
OK
miniredis> SIZE
0
```

## FLUSHDB

**Syntax:** `FLUSHDB`

The Redis name for [CLEAR](#clear): it removes all keys and prints `OK`, with the same errors.

```
miniredis> FLUSHDB
OK
```

## PING

**Syntax:** `PING`

Checks that the database answers. It prints `PONG` and changes nothing. Unlike Redis, `PING` takes no message argument.

```
miniredis> PING
PONG
```

## INFO

**Syntax:** `INFO`

Prints basic facts about the database as `field:value` lines:

| Field | Meaning |
|---|---|
| `name` | Always `MiniRedis` |
| `version` | The project version from `CMakeLists.txt` (currently `1.0.0`) |
| `keys` | Number of stored keys (same as `SIZE`); expired keys are never counted |
| `expiring_keys` | Number of those keys that have a TTL |
| `expired_keys` | Keys removed because their TTL ran out, since the program started |
| `evicted_keys` | Keys removed to stay within the memory limit, since the program started |
| `data_bytes` | Total length of all keys and values, in bytes |
| `estimated_memory_bytes` | An **estimate** of the store's memory, computed from container sizes, including TTL and LRU bookkeeping. It is not measured from the operating system. |
| `max_memory_bytes` | The memory limit, or `0` for no limit |
| `memory_usage_percent` | `estimated_memory_bytes` as a percentage of the limit, truncated to one decimal. **Only shown when a limit is set.** |
| `eviction_policy` | Always `lru` |
| `commands` | Number of supported commands (21) |

All figures are taken at the same moment, so they are consistent with each other.

```
miniredis> INFO
name:MiniRedis
version:1.0.0
keys:7
expiring_keys:0
expired_keys:0
evicted_keys:0
data_bytes:68
estimated_memory_bytes:1056
max_memory_bytes:0
eviction_policy:lru
commands:21
```

With `MINIREDIS_MAX_MEMORY=400` and one key:

```
miniredis> INFO
name:MiniRedis
version:1.0.0
keys:1
expiring_keys:0
expired_keys:0
evicted_keys:0
data_bytes:2
estimated_memory_bytes:152
max_memory_bytes:400
memory_usage_percent:38.0
eviction_policy:lru
commands:21
```

The byte estimates depend on the standard library's container layout; the figures above are from GCC 16 (libstdc++) on 64-bit Windows.

## COMMANDS

**Syntax:** `COMMANDS`

Prints the syntax of every command, one per line, in the same order as HELP:

```
SET key value [EX seconds]
GET key
DELETE key
EXISTS key
MSET key value [key value ...]
MGET key [key ...]
INCR key
DECR key
EXPIRE key seconds
TTL key
PERSIST key
SIZE
DBSIZE
CLEAR
FLUSHDB
PING
INFO
COMMANDS
HELP
QUIT
EXIT
```

## HELP

**Syntax:** `HELP`

Prints the list of commands with a short description. HELP and COMMANDS are both generated from the command table in `src/parser/CommandTable.cpp`, so they always match the parser. The output is exactly:

```
Available commands (command names are case-insensitive):
  SET key value [EX seconds]       Store value under key, replacing any value and TTL. EX sets a TTL.
  GET key                          Return the value stored under key, or (nil) if missing.
  DELETE key                       Remove key. Returns 1 if it was removed, 0 if missing.
  EXISTS key                       Returns 1 if key exists, 0 otherwise.
  MSET key value [key value ...]   Store several pairs. Values cannot be empty or contain spaces (use SET).
  MGET key [key ...]               Return one numbered line per key: its value, or (nil) if missing.
  INCR key                         Add 1 to the integer stored under key (missing counts as 0).
  DECR key                         Subtract 1 from the integer stored under key (missing counts as 0).
  EXPIRE key seconds               Make key expire after seconds. Returns 1, or 0 if key is missing.
  TTL key                          Seconds left before key expires (rounded up); -1 no TTL, -2 missing.
  PERSIST key                      Remove the TTL of key. Returns 1 if one was removed, 0 otherwise.
  SIZE                             Return the number of stored keys.
  DBSIZE                           Same as SIZE.
  CLEAR                            Remove all keys.
  FLUSHDB                          Same as CLEAR.
  PING                             Reply PONG if the database is responding.
  INFO                             Show basic database information.
  COMMANDS                         List all commands with their syntax.
  HELP                             Show this help message.
  QUIT                             End this session.
  EXIT                             Quit MiniRedis.
```

- **Errors:** any argument gives `Error: Wrong number of arguments for HELP: expected 0, got 1. Usage: HELP`. The same applies to PING, INFO and COMMANDS.

## QUIT

**Syntax:** `QUIT`

Ends the current session and prints `Session closed.`.

- **In the CLI**, the session is the whole program, so `QUIT` stops MiniRedis exactly like `EXIT` (exit code 0, further input not read, data discarded).
- **Through the HTTP API**, `QUIT` is answered with `"status":"exit"` and the shared server keeps running, as for `EXIT` (see [api.md](api.md)).
- **Over TCP**, `QUIT` is answered with `BYE 15\r\nSession closed.\r\n` and the server closes that client's connection only. The server, other clients and the data are unaffected (see [networking.md](networking.md#6-sessions-limits-and-errors)).

```
miniredis> QUIT
Session closed.
```

## EXIT

**Syntax:** `EXIT`

Prints `Exiting MiniRedis.` and ends the program with exit code 0. Any further input is not read. Without persistence, all stored data is discarded. With `MINIREDIS_PERSISTENCE=on`, a final snapshot is written first and the data is there at the next start.

Through the HTTP API and over TCP, `EXIT` behaves like `QUIT`: it ends only the caller's session (over TCP: `BYE`, then that connection closes), and the shared server keeps running with its data.

- **Errors:** any argument gives `Error: Wrong number of arguments for EXIT: expected 0, got 1. Usage: EXIT`, and the session continues.

```
miniredis> EXIT
Exiting MiniRedis.
```

---

## CLUSTER

**Syntax:** `CLUSTER subcommand [arg ...]`

Cluster status and administration. The subcommands (`INFO`, `NODES`, `HEALTH`, `MYID`, `REPLICATION`, `SHARDS`, `KEYSLOT`, `ROUTING`, `MIGRATIONS`, `SETUP`, `MIGRATE`, `REBALANCE`, `PROMOTE`, `UNFENCE`, `FORGET`, `HELP`) are answered by a server running with `MINIREDIS_CLUSTER=on` and are described in [cluster.md](cluster.md#cluster-commands), [replication.md](replication.md) and [sharding.md](sharding.md). With authentication on, the read-only subcommands need read access and the administrative ones (`SETUP`, `MIGRATE`, `REBALANCE`, `PROMOTE`, `UNFENCE`, `FORGET`) the `admin` role.

Without clustering (the CLI, or a server with clustering off), `CLUSTER INFO` answers `cluster_enabled:0`, like a standalone Redis server, and every other subcommand is refused:

```
miniredis> CLUSTER INFO
cluster_enabled:0
miniredis> CLUSTER NODES
Error: This instance has cluster support disabled.
miniredis> CLUSTER
Error: Wrong number of arguments for CLUSTER: expected at least 1, got 0. Usage: CLUSTER subcommand [arg ...]
```

---

## Security commands (servers only)

With `MINIREDIS_AUTH=on`, `MiniRedisTcpServer` and `MiniRedisServer` require a login on every TCP and RESP connection. These commands are handled by the servers, not by the engine, so the local CLI (`MiniRedis`) does not have them. Details: [security.md](security.md#5-tcp-and-resp-auth-and-the-user-commands).

| Command | Who | Result |
|---|---|---|
| `AUTH user password` (or `AUTH password` for the user `default`) | anyone | `OK`, or `WRONGPASS invalid username-password pair` |
| `WHOAMI` | logged in | the user name |
| `LOGOUT` | anyone | `OK`; the connection is logged out |
| `PASSWD newpassword` | logged in | changes your own password |
| `PASSWD user newpassword` | admin | changes another user's password |
| `USERS` | admin | one `name role` line per user |
| `USERADD user role password` | admin | adds a user; roles: `readonly`, `readwrite`, `admin` |
| `USERDEL user` | admin | removes a user (not the last admin) |
| `USERROLE user role` | admin | changes a role (the last admin stays admin) |

Without a login, every command except `AUTH`, `LOGOUT`, `QUIT` and `EXIT` answers `NOAUTH Authentication required.`. A command the role does not allow answers `NOPERM ...`. `readonly` users may run the read commands, `readwrite` users may also write, and `CLEAR`/`FLUSHDB` need `admin`. With authentication off, the security commands answer `authentication is not enabled on this server`.

```
127.0.0.1:6381> GET greeting
Error: NOAUTH Authentication required.
127.0.0.1:6381> AUTH reader reader-password
OK
127.0.0.1:6381> SET greeting hello
Error: NOPERM user 'reader' has no permission to run 'set'
```

---

## Errors common to all input

| Input | Output |
|---|---|
| An unknown command, e.g. `FOO bar` | `Error: Unknown command 'FOO'. Type HELP for a list of commands.` |
| Wrong number of arguments | `Error: Wrong number of arguments for NAME: expected N, got M. Usage: <syntax>`. For MGET, N is `at least 1`; for MSET, `an even number, at least 2`. |
| A value that INCR or DECR cannot use | `Error: Value is not an integer or is out of range.` or `Error: Increment or decrement would overflow.` |

`NAME` is always the upper-case command name, even if it was typed in lower case. Blank lines are skipped silently, so the parser's "empty command" error never reaches the user through the CLI. Over TCP a blank line is answered with `Empty command. Type HELP for a list of commands.`, and a line longer than the server's limit (1 MiB by default) with `Request line too long (limit N bytes); closing the connection`.

## Complete interactive session

This session was produced by running the current `MiniRedis` executable. The first space after `SET empty` is significant: it stores an empty value, which `GET empty` prints as an empty line.

```
MiniRedis - In-Memory Key-Value Store
Type HELP for available commands.
miniredis> SET user:1 Alice Smith
OK
miniredis> GET user:1
Alice Smith
miniredis> get USER:1
(nil)
miniredis> EXISTS user:1
1
miniredis> SET greeting   hello  world
OK
miniredis> GET greeting
  hello  world
miniredis> SET empty 
OK
miniredis> GET empty

miniredis> SIZE
3
miniredis> DELETE user:1
1
miniredis> DELETE user:1
0
miniredis> GET user:1
(nil)
miniredis> SET onlykey
Error: SET requires a value after the key. Usage: SET key value [EX seconds]
miniredis> FOO bar
Error: Unknown command 'FOO'. Type HELP for a list of commands.
miniredis> SIZE now
Error: Wrong number of arguments for SIZE: expected 0, got 1. Usage: SIZE
miniredis> CLEAR
OK
miniredis> SIZE
0
miniredis> EXIT
Exiting MiniRedis.
```

## Running commands from a file

Input can be redirected. The commands are then not echoed, so each reply follows the prompt on the same line. For example, in PowerShell:

```powershell
"SET k v`nGET k`nSIZE" | .\build\MiniRedis.exe
```

prints:

```
MiniRedis - In-Memory Key-Value Store
Type HELP for available commands.
miniredis> OK
miniredis> v
miniredis> 1
miniredis> 
```

At end of input, MiniRedis prints a final newline after the last prompt and exits with code 0. The end-to-end tests (`tests/e2e/scenarios/`) contain more transcripts of this form.
