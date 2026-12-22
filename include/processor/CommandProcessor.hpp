#pragma once

#include <string>

#include "parser/Parser.hpp"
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

struct CommandResult {
    CommandStatus status;
    std::string message;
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

    [[nodiscard]] CommandResult execute(const miniredis::parser::Command& command);

private:
    // Runs a command that validate() accepted.
    [[nodiscard]] CommandResult dispatch(const miniredis::parser::Command& command);

    miniredis::storage::StorageEngine& storage_;
};

} // namespace miniredis::processor
