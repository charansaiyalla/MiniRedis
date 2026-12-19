# Module reference

This is a reference for each module as currently implemented. Signatures are copied from the public headers. Helpers in unnamed namespaces are internal to their `.cpp` file and are described only where they explain behaviour. For how the modules fit together, see [architecture.md](architecture.md); for the user-visible command syntax, see [commands.md](commands.md).

All modules are compiled into the static library target `miniredis_core` (see `CMakeLists.txt`). Include paths are relative to `include/`, for example `#include "storage/StorageEngine.hpp"`.

---

## Storage Engine

| | |
|---|---|
| Header | `include/storage/StorageEngine.hpp` |
| Source | `src/storage/StorageEngine.cpp` |
| Namespace | `miniredis::storage` |
| Main type | `class StorageEngine` |
| Dependencies | Standard library only (`<unordered_map>`, `<string>`, `<optional>`, `<stdexcept>`) |

```cpp
class StorageEngine {
public:
    void set(const std::string& key, const std::string& value);
    [[nodiscard]] std::optional<std::string> get(const std::string& key) const;
    bool remove(const std::string& key);
    [[nodiscard]] bool exists(const std::string& key) const;
    [[nodiscard]] std::size_t size() const;
    void clear();
private:
    std::unordered_map<std::string, std::string> data_;
};
```

**Data structure.** All data is held in one `std::unordered_map<std::string, std::string>`, a hash table with average O(1) insert, lookup and erase. The engine is default-constructible and has no configuration. Copying or moving an engine copies or moves its whole contents (compiler-generated special members).

| Method | Behaviour |
|---|---|
| `set(key, value)` | Inserts the key, or replaces the value of an existing key (`insert_or_assign`, a single lookup). Key and value are copied into the map. |
| `get(key)` | Returns `std::optional<std::string>` holding a **copy** of the value, or `std::nullopt` if the key is absent. |
| `remove(key)` | Erases the key. Returns `true` if it was present, `false` otherwise. (The user command is `DELETE`; `delete` is a C++ keyword, so the method is called `remove`.) |
| `exists(key)` | Returns `true` if the key is present. |
| `size()` | Returns the number of stored entries (O(1)). |
| `clear()` | Removes all entries. |

- **Empty key handling.** `set`, `get`, `remove` and `exists` call an internal `requireValidKey`. It throws `std::invalid_argument("StorageEngine: key must not be empty")` for an empty key. An empty key can never be stored. Treating it as an ordinary miss in `get`/`exists`/`remove` would hide a caller bug, so every key-taking method rejects it. A rejected call leaves the store unchanged (tested). `size` and `clear` take no key and never throw for this reason.
- **Empty values** are valid: `set("k", "")` stores an entry, and `get("k")` returns an engaged optional holding `""`. This is distinct from `std::nullopt` (missing key).
- **Keys and values** are arbitrary byte strings. They are case-sensitive, may contain spaces, special characters and embedded NUL bytes, and are stored exactly as given. All of this is covered by tests at the engine level; the CLI imposes extra limits (see [Parser](#parser)).
- **Ownership.** The engine owns copies of all keys and values. `get` returns an independent copy, so modifying the returned string does not affect the store (tested). No caller ever holds a reference into the map, so later `set`/`remove`/`clear` calls or rehashing cannot invalidate anything a caller holds.
- **Thread safety:** none. The class is documented as not thread-safe.

---

## Parser

| | |
|---|---|
| Header | `include/parser/Parser.hpp` |
| Source | `src/parser/Parser.cpp` |
| Namespace | `miniredis::parser` |
| Public types | `enum class CommandType`, `struct Command`, `struct ParseError`, `using ParseResult`, `class Parser` |
| Dependencies | Standard library only |

```cpp
enum class CommandType { SET, GET, DELETE, EXISTS, SIZE, CLEAR, HELP, EXIT };

struct Command {
    CommandType type;
    std::vector<std::string> arguments;
    bool operator==(const Command&) const = default;
};

struct ParseError {
    std::string message;
    bool operator==(const ParseError&) const = default;
};

using ParseResult = std::variant<Command, ParseError>;

class Parser {
public:
    [[nodiscard]] ParseResult parse(const std::string& input) const;
};
```

`Command::arguments` holds exactly the operands of the command: `{key, value}` for `SET`, `{key}` for `GET`/`DELETE`/`EXISTS`, and an empty vector for `SIZE`, `CLEAR`, `HELP` and `EXIT`.

**Behaviour of `parse`.** The function is stateless and has no side effects. It never throws for ordinary invalid input; a test checks this for a range of malformed lines.

- **Whitespace.** Tokens are separated by any run of characters for which `std::isspace` is true: space, tab, `\v`, `\f`, `\r`, `\n`. Leading whitespace before the command name is skipped, and trailing whitespace after the last argument of a fixed-arity command is ignored.
- **Command recognition.** The first token is upper-cased and compared with a fixed table of the eight command names, so `set`, `Set` and `SET` are all `CommandType::SET`. Only the command name is case-insensitive.
- **Case-sensitive arguments.** Keys and values are never changed: `GET User` and `GET user` refer to different keys.
- **`SET` arguments.**
  - The token after `SET` is the key.
  - The parser then consumes exactly **one** character, the separator that ended the key, and takes **everything after it, verbatim**, as the value. Extra spaces belong to the value, as do tabs and any later whitespace.

  | Input | Key | Value |
  |---|---|---|
  | `SET k hello world` | `k` | `hello world` |
  | `SET k  v` (two spaces) | `k` | ` v` (leading space kept) |
  | `SET k v ` (trailing space) | `k` | `v ` (trailing space kept) |
  | `SET k ` (one trailing space) | `k` | `` (empty value) |
- **Empty values.** To store an empty value, follow the key with exactly one whitespace character and nothing else. In practice that is `SET key ` with one trailing space; a single tab also works. `SET key` with nothing after the key is an error.
- **Fixed-arity commands** (`GET`, `DELETE`, `EXISTS`: one argument; `SIZE`, `CLEAR`, `HELP`, `EXIT`: none). All remaining tokens are collected and their number is checked.
- **Keys through the parser** are whitespace-free tokens and therefore never empty. A key cannot contain whitespace when entered through the parser.
- **Lines** are given to `parse` without their `\n`. The CLI also removes one trailing `\r` first. Called directly, a trailing `\r` after a fixed-arity command is treated as whitespace, but after `SET` it would be part of the value (tested as "carriage return when called directly").

**Errors** (`ParseError::message`, exact text):

| Situation | Message |
|---|---|
| Empty or whitespace-only input | `Empty command. Type HELP for a list of commands.` |
| Unknown first token `X` | `Unknown command 'X'. Type HELP for a list of commands.` (the token is quoted as typed) |
| `SET` with no key | `SET requires a key and a value. Usage: SET key value` |
| `SET key` with nothing after the key | `SET requires a value after the key. Usage: SET key value` |
| Wrong argument count for `NAME` | `Wrong number of arguments for NAME: expected N, got M. Usage: <usage>` |

The usage strings are `GET key`, `DELETE key`, `EXISTS key`, `SIZE`, `CLEAR`, `HELP` and `EXIT`. In the wrong-count message, `NAME` is always the canonical upper-case name (`get a b` reports `GET`).

**Implementation notes.**
- A private `Scanner` class walks the input as a `std::string_view` and hands out tokens without copying.
- Strings are only allocated for the final `Command` arguments.
- The command table is a `constexpr std::array` of name/type/usage entries, so adding a command means adding one row, plus a parsing rule if its arguments are special.

---

## Command Processor

| | |
|---|---|
| Header | `include/processor/CommandProcessor.hpp` |
| Source | `src/processor/CommandProcessor.cpp` |
| Namespace | `miniredis::processor` |
| Public types | `enum class CommandStatus`, `struct CommandResult`, `class CommandProcessor` |
| Dependencies | `parser/Parser.hpp` (for `Command`, `CommandType`), `storage/StorageEngine.hpp` |

```cpp
enum class CommandStatus { SUCCESS, ERROR, EXIT };

struct CommandResult {
    CommandStatus status;
    std::string message;
};

class CommandProcessor {
public:
    explicit CommandProcessor(miniredis::storage::StorageEngine& storage);
    [[nodiscard]] CommandResult execute(const miniredis::parser::Command& command);
private:
    miniredis::storage::StorageEngine& storage_;
};
```

**Construction.** The processor stores a reference to the engine and does not own it. The engine must outlive the processor. Several processors constructed with the same engine share its data (tested).

**`execute` results** (`SUCCESS` unless stated):

| Command | Storage call | `message` |
|---|---|---|
| `SET key value` | `set(key, value)` | `OK` |
| `GET key` | `get(key)` | The stored value (possibly empty), or `(nil)` if the key is missing |
| `DELETE key` | `remove(key)` | `1` if removed, `0` if it was missing |
| `EXISTS key` | `exists(key)` | `1` or `0` |
| `SIZE` | `size()` | The count in decimal, e.g. `3` |
| `CLEAR` | `clear()` | `OK` |
| `HELP` | none | The help text (see [commands.md](commands.md#help)) |
| `EXIT` | none | `Exiting MiniRedis.` with status **`EXIT`** |

**Validation and error handling.** Before dispatching, `execute` validates the command and returns status `ERROR` instead of calling storage:

| Problem | `message` |
|---|---|
| Wrong number of arguments | `Wrong number of arguments for NAME: expected N, got M.` |
| Empty key for SET/GET/DELETE/EXISTS | `NAME requires a non-empty key.` |
| `CommandType` value outside the enumeration (only possible through a cast) | `Unknown command type.` |

- The argument count is checked before the key.
- The parser already guarantees valid commands, so these errors are not reachable from the CLI. They protect callers who build `Command` values directly, and they ensure that `StorageEngine`'s `std::invalid_argument` never escapes `execute`.
- Errors are returned as values; the processor itself throws nothing.
- The CLI adds the `Error: ` prefix when displaying an `ERROR` result.

**Implementation notes.**
- `HELP` and `EXIT` do not touch storage.
- `GET` moves the string returned by `StorageEngine::get` into the result instead of copying it again. This was a Phase 14 optimisation, see [bottleneck_analysis.md](bottleneck_analysis.md).

---

## CLI

| | |
|---|---|
| Header | `include/cli/CLI.hpp` |
| Source | `src/cli/CLI.cpp` |
| Namespace | `miniredis::cli` |
| Main type | `class CLI` |
| Dependencies | `parser/Parser.hpp`, `processor/CommandProcessor.hpp`, `<istream>`, `<ostream>` |

```cpp
class CLI {
public:
    CLI(miniredis::parser::Parser& parser,
        miniredis::processor::CommandProcessor& processor,
        std::istream& input,
        std::ostream& output);
    void run();
private:
    bool handleLine(const std::string& line);
    const miniredis::parser::Parser& parser_;
    miniredis::processor::CommandProcessor& processor_;
    std::istream& input_;
    std::ostream& output_;
};
```

- **Stream injection.** The CLI never refers to `std::cin` or `std::cout`. It reads from and writes to the streams passed to its constructor; tests check that nothing else is used. `main` passes `std::cin` and `std::cout`; tests pass string streams. All four constructor arguments are held by reference and must outlive the `CLI` object.
  - Note: the constructor takes a non-const `Parser&`, but stores and uses it only as `const Parser&`, because `Parser::parse` is `const`. This inconsistency in the public signature is harmless, and was left unchanged in this documentation phase.
- **`run()` behaviour.**
  1. Writes the banner `MiniRedis - In-Memory Key-Value Store` and `Type HELP for available commands.`, each on its own line.
  2. Writes the prompt `miniredis> ` (no newline) and **flushes** the output stream, so the prompt is visible before blocking on input. A test verifies the flush before every read.
  3. Reads one line with `std::getline`. If that fails (end of input, or a stream that has already failed), it writes `\n` to finish the prompt line and returns.
  4. Removes **one** trailing `\r`, so CRLF input works when the stream does not translate line endings.
  5. Skips the line if it is empty or contains only whitespace, and goes back to step 2.
  6. Otherwise it calls `handleLine`, which parses and executes:
     - `ParseError`: writes `Error: <message>`, then continues.
     - `SUCCESS`: writes `<message>`, then continues. An empty value produces an empty line.
     - `ERROR`: writes `Error: <message>`, then continues.
     - `EXIT`: writes `<message>` (`Exiting MiniRedis.`), then `run()` returns. Any input after `EXIT` is never read.
- **Exceptions.** The CLI does not catch exceptions. None are expected: the parser does not throw for bad input, and the processor turns invalid commands into `ERROR` results. A failure such as `std::bad_alloc` would propagate out of `run()` and end the program.

---

## Main application

| | |
|---|---|
| Source | `src/main.cpp` (target `MiniRedis`) |

`main()` is the composition root:

```cpp
std::ios::sync_with_stdio(false);
std::cin.tie(nullptr);

miniredis::storage::StorageEngine storage;
miniredis::parser::Parser parser;
miniredis::processor::CommandProcessor processor(storage);
miniredis::cli::CLI cli(parser, processor, std::cin, std::cout);

cli.run();
return 0;
```

- **Stream configuration.** The two stream settings come first, before any I/O, because `sync_with_stdio` must be called before the streams are used.
  - Unsynchronising lets `std::cin`/`std::cout` use their own buffers instead of going through C stdio. MiniRedis never uses C stdio, so output cannot interleave wrongly.
  - Untying `std::cin` from `std::cout` stops every read from forcing a flush. The CLI still flushes the prompt explicitly, so interactive behaviour is unchanged.
  - See [performance.md](performance.md#console-io-optimisation) for the measured effect.
- **Construction order** follows the dependencies: storage, parser, processor (needs storage), CLI (needs parser and processor). Locals are destroyed in reverse order, so every referenced object outlives the objects that refer to it.
- **Exit status.** `main` returns `0` after `EXIT` and after end of input.
