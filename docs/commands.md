# Command reference

MiniRedis reads one command per line and writes one reply per command. All output strings below are copied from the source code (`src/parser/CommandTable.cpp`, `src/parser/Parser.cpp`, `src/processor/CommandProcessor.cpp`, `src/cli/CLI.cpp`), and they are checked by the unit and end-to-end tests.

There are 18 commands:

| Group | Commands |
|---|---|
| Single key | [SET](#set), [GET](#get), [DELETE](#delete), [EXISTS](#exists) |
| Several keys | [MSET](#mset), [MGET](#mget) |
| Counters | [INCR](#incr), [DECR](#decr) |
| Whole database | [SIZE](#size), [DBSIZE](#dbsize), [CLEAR](#clear), [FLUSHDB](#flushdb) |
| Information | [PING](#ping), [INFO](#info), [COMMANDS](#commands), [HELP](#help) |
| Session | [QUIT](#quit), [EXIT](#exit) |

The names follow Redis, but replies are MiniRedis's own plain-text format, not the Redis protocol.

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
| Blank lines | Empty or whitespace-only lines are ignored, and the prompt is shown again. |
| Line endings | LF and CRLF are both accepted; one trailing `\r` is removed. |
| End of input | Ends the session cleanly, the same as `EXIT` but without the goodbye message. |
| Versions | Every stored entry carries an internal version number that each write updates. It is not shown by any command yet (see [design_decisions.md](design_decisions.md#entry-versions)). |

When typed interactively, a command appears after the prompt `miniredis> `, and the reply is printed on the next line. The examples below show what a terminal displays.

---

## SET

**Syntax:** `SET key value`

Stores `value` under `key`, replacing any existing value.

- **Arguments:** `key` is a non-empty token. `value` is the rest of the line after one separator, and may be empty or contain spaces.
- **Success output:** `OK`, for both a new key and an overwrite.
- **Errors:**
  - `SET` alone: `Error: SET requires a key and a value. Usage: SET key value`
  - `SET key` with nothing after the key: `Error: SET requires a value after the key. Usage: SET key value`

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
- **All or nothing:** an invalid command stores nothing. Each pair gets its own version number, in order.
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

Removes all keys.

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
| `keys` | Number of stored keys (same as `SIZE`) |
| `data_bytes` | Total length of all keys and values, in bytes |
| `estimated_memory_bytes` | An **estimate** of the store's memory, computed from container sizes. It is not measured from the operating system. |
| `commands` | Number of supported commands (18) |

```
miniredis> INFO
name:MiniRedis
version:1.0.0
keys:7
data_bytes:68
estimated_memory_bytes:720
commands:18
```

## COMMANDS

**Syntax:** `COMMANDS`

Prints the syntax of every command, one per line, in the same order as HELP:

```
SET key value
GET key
DELETE key
EXISTS key
MSET key value [key value ...]
MGET key [key ...]
INCR key
DECR key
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
  SET key value                    Store value under key, replacing any existing value.
  GET key                          Return the value stored under key, or (nil) if missing.
  DELETE key                       Remove key. Returns 1 if it was removed, 0 if missing.
  EXISTS key                       Returns 1 if key exists, 0 otherwise.
  MSET key value [key value ...]   Store several pairs. Values cannot be empty or contain spaces (use SET).
  MGET key [key ...]               Return one numbered line per key: its value, or (nil) if missing.
  INCR key                         Add 1 to the integer stored under key (missing counts as 0).
  DECR key                         Subtract 1 from the integer stored under key (missing counts as 0).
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

```
miniredis> QUIT
Session closed.
```

## EXIT

**Syntax:** `EXIT`

Prints `Exiting MiniRedis.` and ends the program with exit code 0. Any further input is not read. All stored data is discarded, because there is no persistence.

- **Errors:** any argument gives `Error: Wrong number of arguments for EXIT: expected 0, got 1. Usage: EXIT`, and the session continues.

```
miniredis> EXIT
Exiting MiniRedis.
```

---

## Errors common to all input

| Input | Output |
|---|---|
| An unknown command, e.g. `FOO bar` | `Error: Unknown command 'FOO'. Type HELP for a list of commands.` |
| Wrong number of arguments | `Error: Wrong number of arguments for NAME: expected N, got M. Usage: <syntax>`. For MGET, N is `at least 1`; for MSET, `an even number, at least 2`. |
| A value that INCR or DECR cannot use | `Error: Value is not an integer or is out of range.` or `Error: Increment or decrement would overflow.` |

`NAME` is always the upper-case command name, even if it was typed in lower case. Blank lines are skipped silently, so the parser's "empty command" error never reaches the user through the CLI.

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
Error: SET requires a value after the key. Usage: SET key value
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
