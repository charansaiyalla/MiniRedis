# Architecture

MiniRedis is organised as four layers plus a small `main` function that builds them and connects them. Each layer lives in its own namespace and directory, and depends only on the layer directly below it. The HTTP server (section F) and the TCP server with its thread pool (section G) are further front ends on top of the same layers. Persistence (section H) and the cluster (section I) attach to them through narrow interfaces.

## A. High-level architecture

```mermaid
flowchart LR
    User(["User / script"])
    CLI["CLI<br/>miniredis::cli"]
    Parser["Parser<br/>miniredis::parser"]
    Processor["CommandProcessor<br/>miniredis::processor"]
    Storage["StorageEngine<br/>miniredis::storage"]
    Expiry["ExpiryWorker<br/>background thread"]

    User -- "text lines on stdin" --> CLI
    CLI -- "raw line" --> Parser
    Parser -- "Command or ParseError" --> CLI
    CLI -- "Command" --> Processor
    Processor -- "set / get / expire / ttl / remove / stats ..." --> Storage
    Expiry -- "removeExpired (every 100 ms)" --> Storage
    Storage -- "values, flags, counts" --> Processor
    Processor -- "CommandResult" --> CLI
    CLI -- "prompt and reply on stdout" --> User
```

The CLI is the only layer that talks to the outside world. It reads a line, asks the Parser to turn it into a structured `Command`, hands that to the CommandProcessor, and prints the `CommandResult`. The Parser and the CommandProcessor never call each other; the CLI coordinates them. Only the CommandProcessor touches the StorageEngine on behalf of commands; the `ExpiryWorker` thread also calls it, to remove expired keys in the background. The StorageEngine is thread-safe (one internal mutex), so the two threads can share it.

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
  - All 22 commands are described once, in the command table: name, type, argument rule (none, one key, key + rest of line, key + one argument, one or more keys, key-value pairs), usage and summary. The processor and HELP/COMMANDS read the same table.
  - `SET key value EX seconds` is recognised only when the line ends with `EX <word>` after a value; the parser then produces four arguments (`key`, `value`, `"EX"`, `seconds`). The number itself is validated by the processor.

### 3. CommandProcessor (`include/processor/CommandProcessor.hpp`, `src/processor/CommandProcessor.cpp`)

- **Responsibility:** execute a `Command` against the StorageEngine and describe the outcome as a `CommandResult` (`SUCCESS`, `ERROR` or `EXIT`, plus a message).
- **Inputs:** `const Command&`.
- **Outputs:** `CommandResult`.
- **Dependencies:** `StorageEngine` (held by reference), the `Command`/`CommandType` types from the parser header, and the command table (for validation, HELP and COMMANDS).
- **Should not:** parse text, perform I/O, or let exceptions escape for malformed commands.
- **Design decisions:**
  - It validates the argument count and non-empty keys again, defensively. A `Command` built by hand (for example in a test) therefore produces an `ERROR` result rather than undefined behaviour or an exception from the storage engine.
  - `EXIT` and `QUIT` are reported as an `EXIT` status; the processor does not end the program itself. The CLI stops on it, the HTTP server does not.
  - It validates TTL seconds (1 to 100 years) before calling the engine, and catches the engine's `MemoryLimitError`, turning a write that cannot fit into an `ERROR` result.
  - `MGET` uses the engine's `getMany`, so all keys are read under one lock (atomic), and `INFO` reads one `stats()` snapshot.

### 4. StorageEngine (`include/storage/StorageEngine.hpp`, `src/storage/StorageEngine.cpp`)

- **Responsibility:** own the data and provide `set` (optionally with a TTL), `setMany`, `get`, `getMany`, `incrementBy`, `remove`, `exists`, `version`, `expire`, `ttl`, `persist`, `removeExpired`, `size`, `clear`, `setMaxMemory`, `stats` and `verifyIntegrity`; keep a version number for every entry; expire keys; account memory and evict least recently used keys under a limit; and make all of this safe to call from several threads.
- **Inputs:** keys and values as `const std::string&`; TTLs as `std::chrono::milliseconds`.
- **Outputs:** `std::optional<std::string>` from `get`, `IncrementResult` (new value or error) from `incrementBy`, `std::optional<std::uint64_t>` from `version`, `TtlInfo` from `ttl`, `bool` from `remove`, `exists`, `expire` and `persist`, `std::size_t` from `size`, a `Stats` snapshot from `stats`.
- **Dependencies:** none outside the standard library (and the platform's thread support).
- **Should not:** know about commands, text formats or I/O.
- **Design decisions:**
  - One private `std::unordered_map<std::string, Entry>`, where the private `Entry` holds the value, its version, an optional position in the expiry index and its position in the LRU list. One counter per engine gives every successful write the next version number; numbers are never reused.
  - An expiry index (`std::multimap` by deadline) and an LRU list (`std::list`, most recent first) point at the map's keys. Running totals of data and estimated memory are updated on every change; `verifyIntegrity()` recomputes them for tests.
  - One `std::mutex`, taken by every public method; private helpers assume it is held. The clock is injectable for tests.
  - Details: [design_decisions.md](design_decisions.md#ttl-monotonic-clock-expiry-index-lazy-plus-active-removal-step-3).
  - Empty keys are rejected with `std::invalid_argument` by every key-taking method. They signal a programming error, not user input.
  - `get` returns a copy, so callers never hold references into the map.

### 5. Main application / composition root (`src/main.cpp`)

- **Responsibility:** configure the standard streams, create one object of each layer in dependency order, connect them, and run the CLI.
- **Should not:** contain business logic.
- **Design decisions:**
  - All objects are local variables of `main`, so their lifetimes are automatic and nested correctly.
  - `std::ios::sync_with_stdio(false)` and `std::cin.tie(nullptr)` are set before any I/O, for console throughput (see [performance.md](performance.md)).
  - It reads `MINIREDIS_MAX_MEMORY`; an invalid value is reported on stderr and the program exits with code 1 before anything is created.
  - It starts an `ExpiryWorker` right after the engine, so the worker is stopped (and its thread joined) before the engine is destroyed.

## C. Command execution flow

1. **User enters a command.** For example, the user types `SET city Paris` and presses Enter. With redirected input, the next line of the file is used instead.
2. **CLI reads input.** `CLI::run` has already printed `miniredis> ` and flushed it. `std::getline` returns the line. One trailing `\r` is removed, and if the line is empty or only whitespace, the loop just prompts again.
3. **Parser interprets the input.**
   - `Parser::parse` reads the first whitespace-delimited token (`SET`) and looks it up case-insensitively in the command table of 22 commands.
   - For `SET`, the next token is the key (`city`). Everything after the single separator character that follows the key is the value (`Paris`).
   - The result is `Command{CommandType::SET, {"city", "Paris"}}`. If anything is wrong, the result is a `ParseError` instead; the CLI prints `Error: <message>` and goes back to step 2.
4. **CommandProcessor executes the structured command.** `execute` validates the argument count and the key, then dispatches on `CommandType`.
5. **StorageEngine performs the operation.** Here that is `set("city", "Paris")`. Under its lock it removes up to 20 expired keys, makes room under the memory limit if one is set (evicting least recently used keys), inserts the key or overwrites its value, removes any TTL, gives the entry the next version number and moves it to the front of the LRU list.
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

    participant EW as ExpiryWorker
    M->>IO: sync_with_stdio(false), cin.tie(nullptr)
    M->>M: read MINIREDIS_MAX_MEMORY (exit 1 if invalid)
    M->>SE: construct (empty map), setMaxMemory(limit)
    M->>EW: construct(storage&): starts the background thread
    M->>P: construct (stateless)
    M->>CP: construct(storage&)
    M->>C: construct(parser&, processor&, cin, cout)
    M->>C: run()
    C->>IO: banner, prompts, replies until EXIT or EOF
    C-->>M: return
    Note over M,C: Locals are destroyed in reverse order:<br/>CLI, CommandProcessor, Parser, ExpiryWorker (thread stopped and joined), StorageEngine
    M-->>M: return 0
```

## E. Design principles

- **Separation of concerns.** Text handling (CLI, Parser), command semantics (CommandProcessor) and data storage (StorageEngine) are in separate modules. For example, a change to the error message format touches the parser or processor, never the storage engine.
- **Single responsibility.** Each class has one reason to change: the CLI for interaction, the Parser for syntax, the CommandProcessor for command semantics, the StorageEngine for data management.
- **Dependency direction.** Dependencies point one way: from the user-facing layer towards the data layer. The StorageEngine and the Parser have no project dependencies at all, so they can be tested and reused on their own.
- **Composition root.** `main.cpp` is the only place where concrete objects are created and connected. No class creates its own collaborators.
- **Dependency injection.** `CommandProcessor` receives its `StorageEngine&`, and `CLI` receives its `Parser&`, `CommandProcessor&`, `std::istream&` and `std::ostream&`, through the constructor. Tests inject string streams and fresh engines in exactly the same way. This is plain constructor injection with concrete types; there are no interfaces or containers.
- **RAII.** All resources are owned by objects with automatic lifetime: the containers inside `StorageEngine` and the strings inside them, the engine's mutex, and the `ExpiryWorker`'s `std::jthread`, which is stopped and joined by its destructor. Production code contains no `new`, `delete` or manual memory management.
- **Encapsulation.** `StorageEngine`'s map and its `Entry` type are private, and access goes through its public methods. The parser's helpers (`Scanner`) and the processor's helpers are in unnamed namespaces inside the `.cpp` files, invisible to other modules. The command table is shared on purpose through `parser/CommandTable.hpp`, and its rows are read-only.
- **Const correctness.**
  - `Parser::parse`, `StorageEngine::get`, `StorageEngine::exists` and `StorageEngine::size` are `const`. Inputs are taken as `const&`.
  - The engine's `const` methods are *logically* const: they never change any value or TTL a caller can see, but they may remove already-expired keys, update LRU order and take the mutex, so those members are `mutable`.
  - Results that must not be ignored are marked `[[nodiscard]]`: `parse`, `get`, `exists`, `size` and `execute`.
- **Non-owning references and object lifetime.**
  - `CommandProcessor` and `CLI` hold references, not owned objects or copies. Every referenced object must therefore outlive the object that refers to it.
  - `main` guarantees this by declaring the objects in dependency order, so they are destroyed in reverse.
  - The constraint is documented in the headers (`CommandProcessor.hpp`, `CLI.hpp`).

No formal design-pattern framework is used. The structure is a straightforward layered design with constructor injection.

## F. Web GUI and HTTP server

The web GUI adds a second front end next to the CLI. It changes none of the four layers. The only addition to `StorageEngine` for the GUI was two read-only methods, `entries()` and `memoryEstimate()`; since Step 4 the service reads its statistics from `stats()`.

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
    Service -- "entries(), stats()" --> Storage
    Expiry["ExpiryWorker"] -- "removeExpired" --> Storage

    User -- "stdin" --> CLI
    CLI --> Parser
    CLI --> Processor
```

The diagram shows the shared *code*. At run time, `MiniRedis` (the CLI) and `MiniRedisServer` are separate processes, each with its own `StorageEngine`.

- **`MiniRedisService`** (`include/server/MiniRedisService.hpp`) plays the role the CLI plays for a terminal. It owns one `StorageEngine` (with the memory limit from the configuration), a `Parser`, a `CommandProcessor` and an `ExpiryWorker`. It turns a command line into a `CommandResult` with the same parse-then-execute steps as `CLI::handleLine`. Since the TCP server was added it has **no lock of its own**: the Parser is stateless, the CommandProcessor holds only its engine reference, and every command is one call into the thread-safe engine. So each command is atomic, and requests from any number of HTTP and TCP threads run concurrently, serialised only by the engine's lock. It has no network code and is tested without a network.
- **`HttpServer`** (`include/server/HttpServer.hpp`) maps HTTP routes to service calls and converts results to JSON. It also handles CORS, request validation and error responses. cpp-httplib and nlohmann/json appear only in `HttpServer.cpp`; the header uses the pimpl idiom, so nothing else depends on them.
- **`ServerConfig`** reads `MINIREDIS_HOST`, `PORT`, `MINIREDIS_ALLOWED_ORIGINS` and `MINIREDIS_MAX_MEMORY`.
- **`src/server_main.cpp`** is the composition root of `MiniRedisServer`. It creates the service first, then the HTTP server and the TCP server ([section G](#g-tcp-server-and-thread-pool)), so the service outlives both.
- **The browser** holds no data of its own. `web/src/api/client.ts` is the only module that calls the API; every figure and entry on screen is the last server response. See [web_gui.md](web_gui.md) and [api.md](api.md).

Design choices and their trade-offs:

| Choice | Reason | Trade-off |
| --- | --- | --- |
| No service mutex; only the engine's lock | Parser and processor are stateless and every command is one engine call, so a second lock added nothing but contention | Commands still take turns inside the engine |
| `EXIT` and `QUIT` do not stop the server | The server is shared, so one client must not end everyone's session | Differs from the CLI, which stops on either |
| Server option OFF by default | The CLI, tests and benchmarks stay offline, with no third-party code | Building the server needs `-DMINIREDIS_BUILD_SERVER=ON` and a download |
| Key listing capped at 1000 per request | Bounded response size | Listing more keys takes several paged requests (`after`, `match`, `limit`) |

## G. TCP server and thread pool

The TCP server is a third front end, with two protocols on two ports: a line protocol (one command per line; length-prefixed `OK`/`ERR`/`BYE` responses) and a RESP2 subset ([protocol.md](protocol.md)). Like the HTTP server, it changes none of the four layers. The line protocol calls `MiniRedisService::execute` through a `LineHandler`. RESP calls `MiniRedisService::executeArguments`, which parses an argument vector (`Parser::parseArguments`) and returns the processor's typed `Reply` instead of text. `TcpServer` gets framing and error frames from a `WireProtocol` object, so connection handling, limits, batching and shutdown are shared by both protocols.

```mermaid
flowchart LR
    Clients(["TCP clients<br/>MiniRedisClient, scripts"])
    IO["TcpServer I/O thread<br/>miniredis::net<br/>poll / WSAPoll"]
    Pool["ThreadPool<br/>miniredis::concurrency"]
    Service["MiniRedisService"]
    Storage["StorageEngine"]
    Browser(["Browser"])
    Http["HttpServer"]

    Clients -- "request lines" --> IO
    IO -- "batch of a connection's lines" --> Pool
    Pool -- "execute(line)" --> Service
    Pool -- "encoded responses + wake-up" --> IO
    IO -- "OK / ERR / BYE frames" --> Clients
    Browser --> Http --> Service
    Service --> Storage
```

- **`ThreadPool`** (`include/concurrency/ThreadPool.hpp`): fixed workers and a bounded FIFO queue. `submit` returns a `std::future` and blocks when the queue is full; `trySubmit` does not block. Shutdown drains the queue and joins every worker. It is generic: it knows nothing about MiniRedis.
- **`Socket`** (`include/net/Socket.hpp`): RAII sockets over Winsock 2 or BSD sockets; all platform code lives in `Socket.cpp`.
- **`LineFramer`, `encodeResponse`, `ResponseDecoder`** (`include/net/LineProtocol.hpp`): the protocol, as pure functions and classes without sockets, so they are unit-tested on their own.
- **`TcpServer`** (`include/net/TcpServer.hpp`): one I/O thread owns the listener and every connection (non-blocking sockets). It reads into each connection's framer, hands up to 64 complete lines at a time to the pool, and writes the responses that workers hand back. A connection has at most one batch running, so its responses keep request order. Idle connections use no thread. A `ConnectionLimiter` caps open connections with RAII slots.
- **`TcpClient`** (`include/net/TcpClient.hpp`): a blocking line-protocol client, used by `MiniRedisClient --line`, the tests and the benchmark.
- **`client::Client`** (`include/client/Client.hpp`): the RESP client library, with connect and operation timeouts, pipelining and no automatic retry.
- **Composition roots:**
  - `src/tcp_server_main.cpp` (`MiniRedisTcpServer`) creates a service and a TCP server;
  - `src/server_main.cpp` (`MiniRedisServer`) gives one service to both the HTTP and the TCP server, so they share one database;
  - `src/client_main.cpp` is `MiniRedisClient`.

Each process has its own database: the CLI, `MiniRedisTcpServer` and `MiniRedisServer` never share data with one another. Design, protocol, limits and shutdown: [networking.md](networking.md).

## H. Persistence

Persistence is optional (`MINIREDIS_PERSISTENCE=on`). It sits beside the four layers rather than between them, and connects through two narrow interfaces:

- **`StorageEngine::setJournal`**: under its own lock, the engine reports each write operation's changes as one group of `Mutation`s. That includes evictions; expiries are not recorded, because stored expiry times are absolute. The `PersistenceManager` encodes the group into one checksummed AOF record.
- **`StorageEngine::setWriteGuard`**: in a coordinated cluster, the cluster node installs a check that runs under the engine lock at the start of every client write, before anything changes. It is the write's commit point: a primary that lost its write lease refuses the write there, so a stalled request can never change data after ownership moved ([replication.md](replication.md#write-leases)).
- **`processor::WriteGate`**: for the commands marked `writes` in the command table, the `CommandProcessor` calls `beforeWrite()` (refused after a disk failure) and `afterWrite()`. With `fsync always`, `afterWrite()` waits for the record's `fsync`; it reports an error if the write could not be persisted.

```mermaid
flowchart LR
    Proc["CommandProcessor"] -- "beforeWrite / afterWrite" --> PM["PersistenceManager"]
    Proc --> Engine["StorageEngine"]
    Engine -- "journal(group) under the lock" --> PM
    PM -- "writer thread: write + fsync" --> AOF[("appendonly.N.aof")]
    PM -- "maintenance thread: snapshot" --> Snap[("dump.mrdb")]
    Snap -. "recovery at start-up" .-> Engine
    AOF -. "replay" .-> Engine
```

`MiniRedisService` owns the manager when persistence is on, and so does `main.cpp` for the CLI. Recovery runs in the service's constructor, before the expiry worker starts and before any server listens. Shutdown closes persistence (final snapshot, flush) after the servers stop. Design, formats, durability guarantees and recovery rules: [persistence.md](persistence.md).

| Choice | Reason | Trade-off |
| --- | --- | --- |
| One I/O thread + worker pool | Thousands of mostly idle connections need no threads; parsing and formatting for different clients overlap on the workers (database calls take turns under the engine lock) | One thread does all socket work: a throughput ceiling (about 50–85k requests/s here) |
| `poll`/`WSAPoll` | Portable, in the standard system libraries | O(connections) per wake-up; `epoll`/IOCP scale better |
| At most one task in flight per connection | Responses stay in request order with no sequence numbers | One client's pipelined commands run one batch at a time |
| Loopback socket pair to wake the I/O thread | Works with `WSAPoll`, which accepts only sockets | Two extra sockets per server |
| Own line protocol, kept next to RESP | Simple to read, type and test; length prefixes make any payload safe | Requests are text: no binary keys or values |
| RESP2 subset on a separate port, not detected | Binary-safe, typed, pipelined; the port says which protocol is spoken, so no input is ever misread | A second port to configure |
| Typed `Reply` in the processor, rendered to text for the CLI | One implementation of every command for all front ends | The CLI text and RESP must be kept consistent; tests compare them |

## I. Cluster

Clustering is optional (`MINIREDIS_CLUSTER=on`, servers only). All of it is in the `miniredis_cluster` library (`include/cluster/`, `src/cluster/`, namespace `miniredis::cluster`). Like persistence, it attaches to the existing layers through three narrow interfaces instead of changing them, so with clustering off nothing in the command path changes:

- **`server::CommandRouter`** (`MiniRedisService::setRouter`): called for every parsed command before it runs. The cluster answers `CLUSTER` subcommands itself, forwards a command whose keys belong to another node and returns that node's reply, refuses it (`CROSSSLOT`, `TRYAGAIN`, `READONLY`, `CLUSTERDOWN`, `REPLICALAG`), or lets it run locally.
- **`processor::WriteGate`** (`MiniRedisService::addWriteGate`, chained after persistence): `beforeWrite` refuses writes while fenced or without enough replicas (`min_replicas`); `afterWrite` waits for replica acknowledgements.
- **`StorageEngine::setObserver`**: like the persistence journal, the engine reports each write's mutations under its own lock. On a primary they are appended to the replication log, so the log has exactly the engine's order.

```mermaid
flowchart LR
    Clients["TCP / RESP / HTTP clients"] --> Service["MiniRedisService"]
    Service -- "route(command)" --> Node["ClusterNode"]
    Service -- "beforeWrite / afterWrite" --> Node
    Service --> Proc["CommandProcessor"] --> Engine["StorageEngine"]
    Engine -- "observer(mutations)" --> Log["ReplicationLog"]
    Node --- Log
    Node --- Members["Membership"]
    Node --- Map["ShardMap"]
    Node --- Store["NodeStore<br/>(cluster dir)"]
    Node -- "cluster bus (RESP framing, HMAC handshake)" --> Peers["other nodes"]
```

**Modules.**

| Module | Responsibility | Depends on |
|---|---|---|
| `ClusterTypes` | Node ids, states and transition table, endpoints, configuration, bus message format and handshake proofs | `security` (HMAC) |
| `ShardMap` | CRC16 slots, hash tags, slot ranges, the versioned map and its hash | nothing |
| `Membership` | Members, heartbeat bookkeeping, suspicion-based states (with an injectable clock for tests) | `ClusterTypes` |
| `ReplicationLog` | The ordered, byte-bounded, checksummed history, with a long-poll for replicas | `persistence` (record encoding, CRC-32) |
| `NodeStore` | Atomic files for the node's id, epoch, role, known peers, shard map and migrations | `persistence` (file I/O) |
| `ClusterNode` (+ `Replication.cpp`, `Sharding.cpp`) | Ties them together: the bus server and client pool, heartbeats, fencing, replication on both sides, routing, migration, `CLUSTER` commands, status for the API and metrics | all of the above, `net`, `client`, `server` (interfaces only), `storage` |

The dependency direction stays one way: the cluster depends on the server's interfaces, the engine and the network code; none of them depends on the cluster. `HttpServer` takes an optional `ClusterNode*` only to serve `GET /api/cluster`.

**Threads.** A cluster node adds: the bus's `TcpServer` (its own I/O thread, worker pool and connection limit, separate from the client servers); one thread per peer for heartbeats; a monitor thread (failure detection, fencing, map conflict review); on a replica, the replication thread; and at most one migration thread. All are owned by `ClusterNode` and joined in `stop()`.

**Locking.** The order is fixed and documented at the top of `src/cluster/ClusterNodeImpl.hpp`: the write barrier, then `persistMutex_`, then `mutex_` (node metadata), then the smaller locks. No cluster lock is held during network I/O or an engine call, except the write barrier, which a write holds (shared) while it runs so that a migration can wait for writes already admitted.

**Ownership and shutdown.** `tcp_server_main.cpp` and `server_main.cpp` construct the `ClusterNode` after the service and register it as router and write gate. On shutdown they stop the client servers first, then the cluster node, which announces that it is leaving, stops its threads and the bus, saves its state and unregisters itself from the service. Persistence then writes its final snapshot, and only after that does the node record a clean shutdown: a restart with that mark resumes replication from its offset (partial resync), one without it (a crash) does a full resync. The cluster's files are in their own directory (`<data_dir>/cluster`), written with the same temporary-file-and-rename pattern as snapshots.

Details: [cluster.md](cluster.md), [replication.md](replication.md), [sharding.md](sharding.md).
