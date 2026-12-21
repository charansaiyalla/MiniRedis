# Design decisions and trade-offs

This document explains the main technical decisions visible in the code, and what each one gains and costs. Where alternatives are mentioned, they are alternatives that are reasonable in principle. Only the Phase 14 alternatives were actually measured, and those measurements are linked.

## Language and build

### C++20
- **Decision:** the project is written in standard C++20, without compiler extensions (`CMAKE_CXX_STANDARD 20`, `CMAKE_CXX_EXTENSIONS OFF`).
- **Reason:** learning modern C++ systems programming is a goal of the project. The code relies on C++20 features:
  - defaulted `operator==` on `Command` and `ParseError`;
  - `std::unordered_map::contains`;
  - `std::string::ends_with` and `std::format` (benchmark only).

  It also uses the C++17 vocabulary types `std::string_view`, `std::optional` and `std::variant`.
- **Benefits:** expressive code with value semantics and no manual memory management; widely supported by current compilers.
- **Limitations:** older compilers cannot build the project.

### CMake
- **Decision:** CMake (3.20 or newer) describes the build. The code is split into a static library and the executables that link it.
- **Reason:** CMake is the de facto standard for C++ projects. It integrates testing (CTest) and can generate build files for any platform.
- **Benefits:**
  - The application, tests and benchmark all link the same `miniredis_core` library.
  - Shared warning flags come from one INTERFACE target.
  - `compile_commands.json` is generated for tooling.
- **Limitations:** CMake has its own language to learn. Some settings, such as the C++ standard, are fixed in `CMakeLists.txt` rather than configurable.

### Ninja
- **Decision:** the documented workflow uses the Ninja generator.
- **Reason:** fast incremental builds, and simple to install on Windows (MSYS2) and Linux.
- **Benefits:** quick rebuilds; single-configuration builds with an explicit `CMAKE_BUILD_TYPE`.
- **Limitations:** an extra tool to install. Nothing in the project requires Ninja; other generators should work but have not been tested.

### Standard library only
- **Decision:** no third-party libraries in the product, the tests or the benchmark.
- **Reason:** the project is about understanding what happens underneath. Fewer dependencies also mean nothing to download or keep in version sync, and nothing that could break the build.
- **Benefits:** the project builds from a fresh clone with only a compiler, CMake and Ninja. All code that runs is either the project's own code or the standard library.
- **Limitations:**
  - The tests use a minimal built-in harness instead of a framework such as GoogleTest, so there are no fixtures, parameterised tests or test filtering inside an executable.
  - The benchmark harness is hand-written instead of using Google Benchmark.

## Architecture

### Layered architecture: separate CLI, Parser, CommandProcessor and StorageEngine
- **Decision:** four modules with one responsibility each and dependencies pointing in one direction ([architecture.md](architecture.md)).
- **Reason:** I/O, syntax, command semantics and storage change for different reasons. Keeping them apart allows each to be understood, tested and replaced on its own.
- **Benefits:**
  - The StorageEngine and Parser have no project dependencies and are tested in isolation.
  - The CLI is tested entirely in memory.
  - A different front end (for example a network server) could reuse the Parser, CommandProcessor and StorageEngine unchanged.
- **Limitations:**
  - There are more types and files than a single-file program would need.
  - Some checks are duplicated on purpose: both the parser and the processor validate argument counts.

### Constructor dependency injection with a composition root
- **Decision:** `CommandProcessor` receives a `StorageEngine&`; `CLI` receives the parser, processor and streams. `main.cpp` creates and connects everything.
- **Reason:** objects should not create their own collaborators. Otherwise tests could not substitute string streams or fresh engines.
- **Benefits:** tests inject `std::istringstream`/`std::ostringstream` and their own engines. Object lifetimes are visible in one place.
- **Limitations:**
  - The injected references are non-owning, so callers must keep the referenced objects alive. The headers document this, and `main` declares objects in dependency order.
  - Concrete types are injected rather than interfaces, so substituting a different storage implementation would need a code change. That was not a goal.

## Data structures

### `std::unordered_map<std::string, Entry>` for storage
- **Decision:** the StorageEngine is a thin wrapper around one standard hash map from key to a private `Entry` (the value plus its version number, see [Entry versions](#entry-versions)).
- **Reason:** a key-value store needs fast lookup by key. The order of keys is never needed, since no command lists or ranges over keys.
- **Benefits:** average O(1) insert, lookup and erase, and a well-tested implementation. `insert_or_assign` and `contains` map directly onto `SET` and `EXISTS`.
- **Limitations** (measured in [performance_analysis.md](performance_analysis.md)):
  - One heap node per entry, about 110 bytes of overhead for short data (about 100 before Step 2 added the 8-byte version).
  - Cache misses at large sizes.
  - Rehash pauses while growing.
  - Memory is not returned after deletion.
- **Alternatives:**
  - `std::map`: ordered, O(log n), more overhead per node.
  - An open-addressing hash table: fewer cache misses, but custom code or a dependency.
  - These were rejected as unnecessary for the project's goals ([bottleneck_analysis.md](bottleneck_analysis.md), candidate 10); they were not benchmarked.

### Entry versions
- **Decision:** each stored entry is a private `Entry { std::string value; std::uint64_t version; }`. One counter per engine stamps every successful write with the next number (the first write gets 1). Reads and failed writes do not change it, `remove` and `clear` do not reset it, so a number is never reused within an engine.
- **Reason:** later features need to know whether a key changed: optimistic checks in the style of Redis `WATCH`, change tracking, or a future persistence log. Recording it now costs little and is easy to test.
- **Benefits:** a cheap, exact answer to "has this key been written since I last looked?". The rules are covered by unit tests (`StorageEngineTest.cpp`).
- **Limitations:**
  - No command shows or uses versions yet; they are reachable only through `StorageEngine::version()`.
  - The node is 8 bytes larger (88 instead of 80 bytes), which raised the measured overhead for short entries from 102.8 to 110.8 bytes ([performance.md](performance.md#step-2-memory-re-measurement)).
  - Versions are per engine and are lost on exit, like the data.
- **Alternatives:** a timestamp (not unique and not monotonic across clock changes), or a per-key counter (cannot order writes to different keys).

### One command table shared by parser, processor and help
- **Decision:** `src/parser/CommandTable.cpp` lists every command once: name, `CommandType`, argument rule, usage and summary. The parser, the processor's validation, `HELP` and `COMMANDS` all read it.
- **Reason:** before Step 2 the names, argument counts and help text lived in three places that had to be kept in step by hand. With 18 commands that would invite mistakes.
- **Benefits:** HELP and COMMANDS cannot drift from what the parser accepts. A test checks that every `CommandType` has exactly one row and that every usage line parses.
- **Limitations:** execution is still a `switch` in `CommandProcessor::execute`, so a new command needs an enum value, a row and a case. The compiler's `-Wswitch` warning (an error in the strict build) catches a missing case.

### MSET values are single tokens
- **Decision:** `MSET` splits its arguments on whitespace, so its values cannot contain spaces or be empty. `SET` keeps its rule that the rest of the line is the value.
- **Reason:** a line-based syntax without quoting cannot tell where one multi-word value ends and the next key begins. Adding quoting would change how every existing command is parsed.
- **Alternatives:** quoted strings (a larger parser change, possible future work), or the Redis protocol.

### INCR and DECR on text values
- **Decision:** values stay strings. `INCR`/`DECR` parse a strict signed 64-bit decimal (`std::from_chars`, whole string, optional `-`, no `+`, no spaces), check the addition against the limits before doing it, and store the result as text. A missing key counts as 0, as in Redis.
- **Reason:** one value type keeps the engine simple, and checking first avoids signed-overflow undefined behaviour.
- **Benefits:** a failed INCR or DECR changes nothing: not the value, not its version, not the counter.

### `std::vector<std::string>` for command arguments
- **Decision:** `Command::arguments` is a vector holding exactly the command's operands.
- **Reason:** one simple representation works for commands with 0, 1 or 2 arguments, and supports equality comparison in tests.
- **Benefits:** uniform validation (`arguments.size()`), easy to extend to commands with more operands.
- **Limitations:** one small heap allocation per parsed command. This was measured as negligible next to I/O. Replacing the vector would change the public `Command` type ([bottleneck_analysis.md](bottleneck_analysis.md), candidate 6).

### `std::optional<std::string>` for missing values
- **Decision:** `StorageEngine::get` returns `std::nullopt` for a missing key.
- **Reason:** "missing" and "present but empty" must be distinguishable. `std::optional` expresses that in the type without a sentinel value or an out-parameter.
- **Benefits:** an empty stored value (`""`) is never confused with a missing key. The returned value is an independent copy, so it cannot dangle.
- **Limitations:** returning by value copies the string. That is free for short strings (stored inline), but costs an allocation and a copy for values over 15 bytes.

### `std::variant<Command, ParseError>` for parse results
- **Decision:** `Parser::parse` returns either a command or an error, as `ParseResult`.
- **Reason:** invalid input is an expected, ordinary outcome of parsing user text, not an exceptional event.
- **Benefits:** the caller is forced to handle both cases (`std::get_if` in the CLI); there are no exceptions on the normal error path; both alternatives are simple comparable structs that are easy to test.
- **Limitations:** a little more syntax at the call site than a thrown exception would need.

### `enum class` for command types and statuses
- **Decision:** `CommandType` and `CommandStatus` are scoped enumerations.
- **Reason:** a closed set of named values, with no implicit conversion to integers and no name clashes.
- **Benefits:** the `switch` statements handle every enumerator, and the compiler warns (`-Wswitch`) if one is missed. Values outside the enumeration are still handled defensively (`Unknown command type.`).
- **Limitations:** the enumerators `ERROR` and `DELETE` clash with macros defined by `<windows.h>`. Only the benchmark includes that header, and it undefines the macros after including it.

## Engineering decisions

### RAII and no manual memory management
- **Decision:** every resource is owned by a standard container or string. Production code contains no `new`, `delete`, `malloc` or smart pointers.
- **Reason:** correctness by construction. Nothing can leak or be freed twice, including when an exception is thrown.
- **Benefits:** the lifetime rules are simple, and the code is short.
- **Limitations:** no fine control over allocation (see "custom allocators" below).

### Single-threaded
- **Decision:** the program handles one command at a time on one thread. `StorageEngine` is documented as not thread-safe.
- **Reason:** there is exactly one client, the person or script on standard input, so concurrency would add complexity and no benefit.
- **Benefits:** no locks, no data races, deterministic behaviour and simple tests.
- **Limitations:** the program cannot serve several clients or use several cores. Adding concurrency later would require synchronising access to the engine.

### Errors returned as results
- **Decision:**
  - Parsing errors are `ParseError` values.
  - Execution errors are `CommandResult`s with status `ERROR`.
  - Exceptions are used only by `StorageEngine` for a programming error (an empty key), and the processor validates input so that this exception never escapes it.
- **Reason:** bad user input is expected and frequent. Results make every error path explicit and keep the read–eval–print loop free of `try`/`catch`.
- **Benefits:** after any error the session simply continues, and every error message is tested.
- **Limitations:** an unexpected exception, such as running out of memory, is not caught and ends the program.

### No custom memory allocators
- **Decision:** the standard allocator is used everywhere.
- **Reason:** the Phase 14 measurements showed that, for the real program, console I/O costs far more than allocation. The allocations that were wasteful (duplicate copies) were removed directly instead.
- **Benefits:** simpler code, and no allocator bugs.
- **Limitations:**
  - One heap allocation per stored entry, plus one per long key or value.
  - Memory freed by deletions stays in the C runtime heap.
  - A pool or arena allocator could reduce both, but this was not implemented or measured.

### Volatile in-memory storage
- **Decision:** data lives only in process memory and is lost when the program ends.
- **Reason:** the project's focus is the in-memory engine and its architecture. Persistence is a separate, substantial feature (file formats, crash consistency).
- **Benefits:** maximum simplicity and speed, and no file I/O.
- **Limitations:** no durability at all. See [limitations_and_future_scope.md](limitations_and_future_scope.md).

### Console I/O configuration
- **Decision:** `main` disables C stdio synchronisation and unties `std::cin` from `std::cout`, but the CLI keeps flushing the prompt before every read.
- **Reason:** measured: piped command throughput rose by 26–31% with byte-identical output ([comparison.md](benchmark_results/comparison.md#5-console-io-option-b)). Also removing the per-prompt flush would have been faster still (about 6× in a scratch experiment), but it would change interactive behaviour that the tests verify. That option was considered and rejected ([bottleneck_analysis.md](bottleneck_analysis.md), candidate 1).
- **Benefits:** faster scripted use, and no change for interactive use.
- **Limitations:** code added later must not mix C stdio (`printf`, `puts`) with the C++ streams.
