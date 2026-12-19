# Command reference

MiniRedis reads one command per line and writes one reply per command. All output strings below are copied from the source code (`src/parser/Parser.cpp`, `src/processor/CommandProcessor.cpp`, `src/cli/CLI.cpp`), and they are checked by the unit and end-to-end tests.

## General rules

| Rule | Behaviour |
|---|---|
| Command names | **Case-insensitive**: `SET`, `set` and `Set` are the same command. |
| Keys and values | **Case-sensitive** and stored exactly as typed: `User` and `user` are different keys. |
| Separators | Any whitespace (spaces or tabs). Leading whitespace is ignored. |
| Keys | One whitespace-free token, so a key cannot contain spaces when typed at the prompt. A key may look like a command name (`SET SET x` is valid). |
| `SET` values | Everything after the single separator that follows the key, kept verbatim: spaces, including leading and trailing ones, and special characters. A value cannot contain a line break. |
| Empty value | `SET key ` with exactly one trailing space stores an empty string. |
| Missing key | `GET` prints `(nil)`; `DELETE` and `EXISTS` print `0`. |
| Errors | Printed as `Error: <message>`. The session continues normally. |
| Blank lines | Empty or whitespace-only lines are ignored, and the prompt is shown again. |
| Line endings | LF and CRLF are both accepted; one trailing `\r` is removed. |
| End of input | Ends the session cleanly, the same as `EXIT` but without the goodbye message. |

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

## SIZE

**Syntax:** `SIZE`

Returns the number of stored keys as a decimal number.

- **Errors:** any argument, for example `Error: Wrong number of arguments for SIZE: expected 0, got 1. Usage: SIZE`.

```
miniredis> SIZE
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

## HELP

**Syntax:** `HELP`

Prints the list of commands. The output is exactly:

```
Available commands (command names are case-insensitive):
  SET key value   Store value under key, replacing any existing value.
  GET key         Return the value stored under key, or (nil) if missing.
  DELETE key      Remove key. Returns 1 if it was removed, 0 if missing.
  EXISTS key      Returns 1 if key exists, 0 otherwise.
  SIZE            Return the number of stored keys.
  CLEAR           Remove all keys.
  HELP            Show this help message.
  EXIT            Quit MiniRedis.
```

- **Errors:** any argument gives `Error: Wrong number of arguments for HELP: expected 0, got 1. Usage: HELP`.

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
| Wrong number of arguments | `Error: Wrong number of arguments for NAME: expected N, got M. Usage: <syntax>` |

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
