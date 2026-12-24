#include "parser/CommandTable.hpp"

#include <array>
#include <cctype>

namespace miniredis::parser {

namespace {

using R = ArgumentRule;
using T = CommandType;

// The single list of supported commands. Adding a command means adding a
// CommandType, a row here and its execution in CommandProcessor; parsing,
// validation, HELP and COMMANDS follow from this row.
constexpr std::array kCommands{
    CommandInfo{"SET", T::SET, R::KeyAndValue, "SET key value [EX seconds]",
                "Store value under key, replacing any value and TTL. EX sets a TTL.", true},
    CommandInfo{"GET", T::GET, R::Key, "GET key",
                "Return the value stored under key, or (nil) if missing."},
    CommandInfo{"DELETE", T::DELETE, R::Key, "DELETE key",
                "Remove key. Returns 1 if it was removed, 0 if missing.", true},
    CommandInfo{"EXISTS", T::EXISTS, R::Key, "EXISTS key", "Returns 1 if key exists, 0 otherwise."},
    CommandInfo{"MSET", T::MSET, R::KeyValuePairs, "MSET key value [key value ...]",
                "Store several pairs. Values cannot be empty or contain spaces (use SET).", true},
    CommandInfo{"MGET", T::MGET, R::Keys, "MGET key [key ...]",
                "Return one numbered line per key: its value, or (nil) if missing."},
    CommandInfo{"INCR", T::INCR, R::Key, "INCR key",
                "Add 1 to the integer stored under key (missing counts as 0).", true},
    CommandInfo{"DECR", T::DECR, R::Key, "DECR key",
                "Subtract 1 from the integer stored under key (missing counts as 0).", true},
    CommandInfo{"EXPIRE", T::EXPIRE, R::KeyAndArgument, "EXPIRE key seconds",
                "Make key expire after seconds. Returns 1, or 0 if key is missing.", true},
    CommandInfo{"TTL", T::TTL, R::Key, "TTL key",
                "Seconds left before key expires (rounded up); -1 no TTL, -2 missing."},
    CommandInfo{"PERSIST", T::PERSIST, R::Key, "PERSIST key",
                "Remove the TTL of key. Returns 1 if one was removed, 0 otherwise.", true},
    CommandInfo{"SIZE", T::SIZE, R::None, "SIZE", "Return the number of stored keys."},
    CommandInfo{"DBSIZE", T::DBSIZE, R::None, "DBSIZE", "Same as SIZE."},
    CommandInfo{"CLEAR", T::CLEAR, R::None, "CLEAR", "Remove all keys.", true},
    CommandInfo{"FLUSHDB", T::FLUSHDB, R::None, "FLUSHDB", "Same as CLEAR.", true},
    CommandInfo{"PING", T::PING, R::None, "PING", "Reply PONG if the database is responding."},
    CommandInfo{"INFO", T::INFO, R::None, "INFO", "Show basic database information."},
    CommandInfo{"COMMANDS", T::COMMANDS, R::None, "COMMANDS", "List all commands with their syntax."},
    CommandInfo{"CLUSTER", T::CLUSTER, R::Subcommand, "CLUSTER subcommand [arg ...]",
                "Cluster status and administration; CLUSTER HELP lists the subcommands."},
    CommandInfo{"HELP", T::HELP, R::None, "HELP", "Show this help message."},
    CommandInfo{"QUIT", T::QUIT, R::None, "QUIT", "End this session."},
    CommandInfo{"EXIT", T::EXIT, R::None, "EXIT", "Quit MiniRedis."},
};

bool equalsIgnoringCase(std::string_view a, std::string_view b)
{
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        // <cctype> functions are undefined for negative char values (e.g.
        // UTF-8 bytes when char is signed), so go through unsigned char.
        if (std::toupper(static_cast<unsigned char>(a[i])) != std::toupper(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

} // namespace

std::span<const CommandInfo> commandTable()
{
    return kCommands;
}

const CommandInfo* findCommand(std::string_view name)
{
    for (const CommandInfo& info : kCommands) {
        if (equalsIgnoringCase(info.name, name)) {
            return &info;
        }
    }
    return nullptr;
}

const CommandInfo* findCommand(CommandType type)
{
    for (const CommandInfo& info : kCommands) {
        if (info.type == type) {
            return &info;
        }
    }
    return nullptr;
}

std::string describeArgumentMismatch(ArgumentRule rule, std::size_t count)
{
    switch (rule) {
    case ArgumentRule::None:
        return count == 0 ? "" : "0";
    case ArgumentRule::Key:
        return count == 1 ? "" : "1";
    case ArgumentRule::KeyAndValue:
        // SET key value, or SET key value EX seconds.
        return (count == 2 || count == 4) ? "" : "2 (or 4 with EX)";
    case ArgumentRule::KeyAndArgument:
        return count == 2 ? "" : "2";
    case ArgumentRule::Keys:
        return count >= 1 ? "" : "at least 1";
    case ArgumentRule::KeyValuePairs:
        return (count >= 2 && count % 2 == 0) ? "" : "an even number, at least 2";
    case ArgumentRule::Subcommand:
        return count >= 1 ? "" : "at least 1";
    }
    return "a valid number";
}

bool isKeyPosition(ArgumentRule rule, std::size_t position)
{
    switch (rule) {
    case ArgumentRule::None:
    case ArgumentRule::Subcommand:
        return false;
    case ArgumentRule::Key:
    case ArgumentRule::KeyAndValue:
    case ArgumentRule::KeyAndArgument:
        return position == 0;
    case ArgumentRule::Keys:
        return true;
    case ArgumentRule::KeyValuePairs:
        return position % 2 == 0;
    }
    return false;
}

} // namespace miniredis::parser
