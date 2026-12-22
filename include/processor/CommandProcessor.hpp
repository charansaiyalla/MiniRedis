#pragma once

#include <optional>
#include <string>

#include "parser/Parser.hpp"
#include "processor/Reply.hpp"
#include "storage/StorageEngine.hpp"

namespace miniredis::processor {

// Outcome category of an executed command.
//   SUCCESS - the command ran; message holds its reply.
//   ERROR   - the command was rejected; message explains why.
//   EXIT    - the user ended the session (EXIT or QUIT); message holds the
//             farewell. A caller serving one user (the CLI) stops its loop;
//             a server ends only that client's session and keeps running.
enum class CommandStatus {
    SUCCESS,
    ERROR,
    EXIT,
};

// A command's outcome as text: what the CLI prints, the line protocol sends
// and the HTTP API returns. message is renderReply() of the typed reply.
struct CommandResult {
    CommandStatus status;
    std::string message;
};

// A command's outcome with its typed reply (for the RESP protocol).
//   SUCCESS - reply is the command's reply
//   ERROR   - reply is an Error holding the message
//   EXIT    - reply is a SimpleString holding the farewell ("Session closed.")
struct ReplyResult {
    CommandStatus status;
    Reply reply;
};

// Consulted around every command that can change data (CommandInfo::writes)
// when installed with setWriteGate. Persistence uses it so a write is never
// reported as successful when it could not be made durable:
//   beforeWrite: an error message refuses the command before it runs (e.g.
//                the append-only file failed earlier);
//   afterWrite:  runs after a successful write; an error message replaces
//                the command's reply (the change is in memory, but could
//                not be made durable as configured).
class WriteGate {
public:
    virtual ~WriteGate() = default;
    [[nodiscard]] virtual std::optional<std::string> beforeWrite() = 0;
    [[nodiscard]] virtual std::optional<std::string> afterWrite() = 0;
};

// Executes parsed commands against a StorageEngine and reports the outcome.
//
// Performs no I/O and never parses raw text. Commands are validated
// defensively (argument counts, empty keys) even though the Parser already
// checks them, so a malformed Command yields an ERROR result instead of
// undefined behaviour or an escaping exception.
//
// Thread safety: execute() may be called from several threads at once. The
// processor holds no state besides the engine reference, and every command
// is exactly one call into the (thread-safe) StorageEngine, so each command
// is atomic.
class CommandProcessor {
public:
    // storage must outlive this processor; it is referenced, not owned.
    explicit CommandProcessor(miniredis::storage::StorageEngine& storage);

    // Installs a gate (nullptr removes it). The gate must outlive its use;
    // install it before commands run concurrently.
    void setWriteGate(WriteGate* gate) noexcept { gate_ = gate; }

    // The outcome as text (renderReply of executeReply's reply).
    [[nodiscard]] CommandResult execute(const miniredis::parser::Command& command);

    // The outcome with its typed reply.
    [[nodiscard]] ReplyResult executeReply(const miniredis::parser::Command& command);

private:
    // Runs a command that validate() accepted.
    [[nodiscard]] ReplyResult dispatch(const miniredis::parser::Command& command);

    miniredis::storage::StorageEngine& storage_;
    WriteGate* gate_ = nullptr;
};

} // namespace miniredis::processor
