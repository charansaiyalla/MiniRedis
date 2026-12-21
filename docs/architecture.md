# Architecture

MiniRedis is organised as four layers plus a small `main` function that builds them and connects them. Each layer lives in its own namespace and directory, and depends only on the layer directly below it.

## A. High-level architecture

```mermaid
flowchart LR
    User(["User / script"])
    CLI["CLI<br/>miniredis::cli"]
    Parser["Parser<br/>miniredis::parser"]
    Processor["CommandProcessor<br/>miniredis::processor"]
    Storage["StorageEngine<br/>miniredis::storage"]

    User -- "text lines on stdin" --> CLI
    CLI -- "raw line" --> Parser
    Parser -- "Command or ParseError" --> CLI
    CLI -- "Command" --> Processor
    Processor -- "set / get / remove / exists / size / clear" --> Storage
    Storage -- "values, flags, counts" --> Processor
    Processor -- "CommandResult" --> CLI
    CLI -- "prompt and reply on stdout" --> User
```

The CLI is the only layer that talks to the outside world. It reads a line, asks the Parser to turn it into a structured `Command`, hands that to the CommandProcessor, and prints the `CommandResult`. The Parser and the CommandProcessor never call each other; the CLI coordinates them. Only the CommandProcessor touches the StorageEngine.

## B. Module responsibilities

### 1. CLI (`include/cli/CLI.hpp`, `src/cli/CLI.cpp`)

- **Responsibility:** the read–eval–print loop. It prints the banner and the prompt, reads lines, skips blank lines, sends each line to the Parser and then to the CommandProcessor, and formats the reply. It stops on `EXIT`, `QUIT` or end of input.
- **Inputs:** an `std::istream` of text lines.
- **Outputs:** an `std::ostream` with the banner, prompts, replies and `Error: …` lines.
- **Dependencies:** `Parser` (to parse), `CommandProcessor` (to execute), and the two injected streams.
- **Should not:** interpret command arguments, access storage, or use `std::cin`/`std::cout` directly.
- **Design decisions:**
  - Streams are injected, so tests drive the loop with `std::istringstream`/`std::ostringstream`.
  - The prompt is flushed before every read, so it is visible while the program waits.
  - One trailing `\r` is stripped from each line, to handle CRLF input.
  - Parse errors and processor errors are both shown with an `Error: ` prefix.

### 2. Parser (`include/parser/Parser.hpp`, `src/parser/Parser.cpp`, plus the command table in `include/parser/CommandTable.hpp`, `src/parser/CommandTable.cpp`)

- **Responsibility:** convert one line of text into a `Command` (type + arguments) or a `ParseError` with a user-readable message.
- **Inputs:** `const std::string&`, one line without its line terminator.
- **Outputs:** `ParseResult` = `std::variant<Command, ParseError>`.
- **Dependencies:** none outside the standard library.
- **Should not:** execute commands, touch storage, perform I/O, or throw for ordinary bad input.
- **Design decisions:**
  - Stateless, with a `const` member function.
  - Command names are case-insensitive; arguments are kept byte for byte.
  - `SET` takes the rest of the line as its value, so values may contain spaces.
  - Argument counts are checked here, so the user gets a usage hint.
  - All 18 commands are described once, in the command table: name, type, argument rule (none, one key, key + rest of line, one or more keys, key-value pairs), usage and summary. The processor and HELP/COMMANDS read the same table.

### 3. CommandProcessor (`include/processor/CommandProcessor.hpp`, `src/processor/CommandProcessor.cpp`)

- **Responsibility:** execute a `Command` against the StorageEngine and describe the outcome as a `CommandResult` (`SUCCESS`, `ERROR` or `EXIT`, plus a message).
- **Inputs:** `const Command&`.
- **Outputs:** `CommandResult`.
- **Dependencies:** `StorageEngine` (held by reference), the `Command`/`CommandType` types from the parser header, and the command table (for validation, HELP and COMMANDS).
- **Should not:** parse text, perform I/O, or let exceptions escape for malformed commands.
- **Design decisions:**
  - It validates the argument count and non-empty keys again, defensively. A `Command` built by hand (for example in a test) therefore produces an `ERROR` result rather than undefined behaviour or an exception from the storage engine.
  - `EXIT` and `QUIT` are reported as an `EXIT` status; the processor does not end the program itself. The CLI stops on it, the HTTP server does not.

### 4. StorageEngine (`include/storage/StorageEngine.hpp`, `src/storage/StorageEngine.cpp`)

- **Responsibility:** own the data and provide `set`, `setMany`, `get`, `incrementBy`, `remove`, `exists`, `version`, `size` and `clear`, and keep a version number for every entry.
- **Inputs:** keys and values as `const std::string&`.
- **Outputs:** `std::optional<std::string>` from `get`, `IncrementResult` (new value or error) from `incrementBy`, `std::optional<std::uint64_t>` from `version`, `bool` from `remove` and `exists`, `std::size_t` from `size`.
- **Dependencies:** none outside the standard library.
- **Should not:** know about commands, text formats or I/O.
- **Design decisions:**
  - One private `std::unordered_map<std::string, Entry>`, where the private `Entry` holds the value and its version. One counter per engine gives every successful write the next version number; numbers are never reused.
  - Empty keys are rejected with `std::invalid_argument` by every key-taking method. They signal a programming error, not user input.
  - `get` returns a copy, so callers never hold references into the map.

### 5. Main application / composition root (`src/main.cpp`)

- **Responsibility:** configure the standard streams, create one object of each layer in dependency order, connect them, and run the CLI.
- **Should not:** contain business logic.
- **Design decisions:**
  - All objects are local variables of `main`, so their lifetimes are automatic and nested correctly.
  - `std::ios::sync_with_stdio(false)` and `std::cin.tie(nullptr)` are set before any I/O, for console throughput (see [performance.md](performance.md)).

## C. Command execution flow

1. **User enters a command.** For example, the user types `SET city Paris` and presses Enter. With redirected input, the next line of the file is used instead.
2. **CLI reads input.** `CLI::run` has already printed `miniredis> ` and flushed it. `std::getline` returns the line. One trailing `\r` is removed, and if the line is empty or only whitespace, the loop just prompts again.
3. **Parser interprets the input.**
   - `Parser::parse` reads the first whitespace-delimited token (`SET`) and looks it up case-insensitively in the command table of 18 commands.
   - For `SET`, the next token is the key (`city`). Everything after the single separator character that follows the key is the value (`Paris`).
   - The result is `Command{CommandType::SET, {"city", "Paris"}}`. If anything is wrong, the result is a `ParseError` instead; the CLI prints `Error: <message>` and goes back to step 2.
4. **CommandProcessor executes the structured command.** `execute` validates the argument count and the key, then dispatches on `CommandType`.
5. **StorageEngine performs the operation.** Here that is `set("city", "Paris")`, which inserts the key or overwrites its value and gives the entry the next version number.
6. **The result travels back.** The processor returns `CommandResult{CommandStatus::SUCCESS, "OK"}`.
7. **CLI displays the result.**
   - `SUCCESS`: the CLI prints the message followed by a newline.
   - `ERROR`: it prints `Error: <message>`.
   - `EXIT` (from `EXIT` or `QUIT`): it prints the message and returns from `run`, which ends the program.
   - In every other case it prompts again.

## D. Diagrams

### Component dependencies

Arrows point from a component to what it depends on. There are no cycles: the parser and storage engine depend only on the standard library.

```mermaid
flowchart TD
    main["main.cpp<br/>(composition root)"]
    CLI["cli::CLI"]
    Proc["processor::CommandProcessor"]
    Parser["parser::Parser<br/>Command, ParseError, ParseResult,<br/>command table"]
    Store["storage::StorageEngine"]
    STL["C++ standard library"]

    main --> CLI
    main --> Proc
    main --> Parser
    main --> Store
    CLI --> Parser
    CLI --> Proc
    Proc --> Store
    Proc -- "uses Command, CommandType,<br/>command table" --> Parser
    Parser --> STL
    Store --> STL
```

At build level, the five `.cpp` files of the four modules (the parser has two: `Parser.cpp` and `CommandTable.cpp`) are compiled into the static library `miniredis_core`. The `MiniRedis` executable (`src/main.cpp`) and every test executable link against it.

### SET command sequence

```mermaid
sequenceDiagram
    actor User
    participant CLI as cli::CLI
    participant P as parser::Parser
    participant CP as processor::CommandProcessor
    participant SE as storage::StorageEngine

    CLI->>User: "miniredis> " (flushed)
    User->>CLI: "SET city Paris"
    CLI->>P: parse("SET city Paris")
    P-->>CLI: Command{SET, {"city", "Paris"}}
    CLI->>CP: execute(command)
    CP->>CP: validate (2 arguments, non-empty key)
    CP->>SE: set("city", "Paris")
    SE-->>CP: (inserted or overwritten)
    CP-->>CLI: CommandResult{SUCCESS, "OK"}
    CLI->>User: "OK"
```

### GET command sequence

```mermaid
sequenceDiagram
    actor User
    participant CLI as cli::CLI
    participant P as parser::Parser
    participant CP as processor::CommandProcessor
    participant SE as storage::StorageEngine

    CLI->>User: "miniredis> " (flushed)
    User->>CLI: "GET city"
    CLI->>P: parse("GET city")
    P-->>CLI: Command{GET, {"city"}}
    CLI->>CP: execute(command)
    CP->>SE: get("city")
    alt key present
        SE-->>CP: optional holding a copy of "Paris"
        CP-->>CLI: CommandResult{SUCCESS, "Paris"} (value moved in)
        CLI->>User: "Paris"
    else key missing
        SE-->>CP: std::nullopt
        CP-->>CLI: CommandResult{SUCCESS, "(nil)"}
        CLI->>User: "(nil)"
    end
```

### Application startup and object construction

```mermaid
sequenceDiagram
    participant M as main()
    participant IO as std::cin / std::cout
    participant SE as StorageEngine
    participant P as Parser
    participant CP as CommandProcessor
    participant C as CLI

    M->>IO: sync_with_stdio(false), cin.tie(nullptr)
    M->>SE: construct (empty map)
    M->>P: construct (stateless)
    M->>CP: construct(storage&)
    M->>C: construct(parser&, processor&, cin, cout)
    M->>C: run()
    C->>IO: banner, prompts, replies until EXIT or EOF
    C-->>M: return
    Note over M,C: Locals are destroyed in reverse order:<br/>CLI, CommandProcessor, Parser, StorageEngine
    M-->>M: return 0
```

## E. Design principles

- **Separation of concerns.** Text handling (CLI, Parser), command semantics (CommandProcessor) and data storage (StorageEngine) are in separate modules. For example, a change to the error message format touches the parser or processor, never the storage engine.
- **Single responsibility.** Each class has one reason to change: the CLI for interaction, the Parser for syntax, the CommandProcessor for command semantics, the StorageEngine for data management.
- **Dependency direction.** Dependencies point one way: from the user-facing layer towards the data layer. The StorageEngine and the Parser have no project dependencies at all, so they can be tested and reused on their own.
- **Composition root.** `main.cpp` is the only place where concrete objects are created and connected. No class creates its own collaborators.
- **Dependency injection.** `CommandProcessor` receives its `StorageEngine&`, and `CLI` receives its `Parser&`, `CommandProcessor&`, `std::istream&` and `std::ostream&`, through the constructor. Tests inject string streams and fresh engines in exactly the same way. This is plain constructor injection with concrete types; there are no interfaces or containers.
- **RAII.** All resources are owned by objects with automatic lifetime: the map inside `StorageEngine` and the strings inside it. Production code contains no `new`, `delete` or manual memory management.
- **Encapsulation.** `StorageEngine`'s map and its `Entry` type are private, and access goes through its public methods. The parser's helpers (`Scanner`) and the processor's helpers are in unnamed namespaces inside the `.cpp` files, invisible to other modules. The command table is shared on purpose through `parser/CommandTable.hpp`, and its rows are read-only.
- **Const correctness.**
  - `Parser::parse`, `StorageEngine::get`, `StorageEngine::exists` and `StorageEngine::size` are `const`. Inputs are taken as `const&`.
  - Results that must not be ignored are marked `[[nodiscard]]`: `parse`, `get`, `exists`, `size` and `execute`.
- **Non-owning references and object lifetime.**
  - `CommandProcessor` and `CLI` hold references, not owned objects or copies. Every referenced object must therefore outlive the object that refers to it.
  - `main` guarantees this by declaring the objects in dependency order, so they are destroyed in reverse.
  - The constraint is documented in the headers (`CommandProcessor.hpp`, `CLI.hpp`).

No formal design-pattern framework is used. The structure is a straightforward layered design with constructor injection.

## F. Web GUI and HTTP server

The web GUI adds a second front end next to the CLI. It changes none of the four layers. The only addition to `StorageEngine` is two read-only methods, `entries()` and `memoryEstimate()`.

```mermaid
flowchart LR
    Browser(["Browser<br/>React GUI (web/)"])
    Http["HttpServer<br/>miniredis::server"]
    Service["MiniRedisService<br/>miniredis::server"]
    Parser["Parser"]
    Processor["CommandProcessor"]
    Storage["StorageEngine"]
    User(["User / script"])
    CLI["CLI"]

    Browser -- "JSON over HTTP" --> Http
    Http --> Service
    Service -- "raw line" --> Parser
    Service -- "Command" --> Processor
    Processor --> Storage
    Service -- "entries(), size(), memoryEstimate()" --> Storage

    User -- "stdin" --> CLI
    CLI --> Parser
    CLI --> Processor
```

The diagram shows the shared *code*. At run time, `MiniRedis` (the CLI) and `MiniRedisServer` are separate processes, each with its own `StorageEngine`.

- **`MiniRedisService`** (`include/server/MiniRedisService.hpp`) plays the role the CLI plays for a terminal: it owns one `StorageEngine`, `Parser` and `CommandProcessor`, and turns a command line into a `CommandResult` with the same parse-then-execute steps as `CLI::handleLine`. Every public method holds one `std::mutex`, so concurrent HTTP requests reach the single-threaded engine one at a time. It has no HTTP code and is tested without a network.
- **`HttpServer`** (`include/server/HttpServer.hpp`) maps HTTP routes to service calls and converts results to JSON. It also handles CORS, request validation and error responses. cpp-httplib and nlohmann/json appear only in `HttpServer.cpp`; the header uses the pimpl idiom, so nothing else depends on them.
- **`ServerConfig`** reads `MINIREDIS_HOST`, `PORT` and `MINIREDIS_ALLOWED_ORIGINS`.
- **`src/server_main.cpp`** is the composition root of `MiniRedisServer`. It creates the service first and the server second, so the service outlives the server.
- **The browser** holds no data of its own. `web/src/api/client.ts` is the only module that calls the API; every figure and entry on screen is the last server response. See [web_gui.md](web_gui.md) and [api.md](api.md).

Design choices and their trade-offs:

| Choice | Reason | Trade-off |
| --- | --- | --- |
| One global mutex | Simplest correct way to share a non-thread-safe engine | No parallelism between requests |
| `EXIT` and `QUIT` do not stop the server | The server is shared, so one client must not end everyone's session | Differs from the CLI, which stops on either |
| Server option OFF by default | The CLI, tests and benchmarks stay offline, with no third-party code | Building the server needs `-DMINIREDIS_BUILD_SERVER=ON` and a download |
| Key listing capped at 1000 | Bounded response size | No paging yet |
