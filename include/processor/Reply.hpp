#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace miniredis::processor {

// The typed result of a command, independent of how it is shown or sent.
//
// The CommandProcessor builds one Reply per command. Front ends turn it into
// their own format: the CLI, the line protocol and the HTTP API show
// renderReply()'s text (exactly the text MiniRedis has always printed); the
// RESP protocol encodes the type itself, so a client can tell a missing key
// (Null) from a value that happens to read "(nil)", and an integer from a
// string of digits.
//
// The types mirror RESP2's: simple string, error, integer, bulk string, null
// and array. Arrays may nest, although no command currently returns a nested
// array.
struct Reply {
    enum class Type {
        SimpleString, // short status text without line breaks, e.g. OK, PONG
        Error,        // error message without line breaks
        Integer,      // a signed 64-bit integer
        BulkString,   // arbitrary bytes (binary-safe; may be empty)
        Null,         // "no value", e.g. GET of a missing key
        Array,        // ordered elements of any type
    };

    Type type = Type::Null;
    std::string text;            // SimpleString, Error, BulkString
    std::int64_t integer = 0;    // Integer
    std::vector<Reply> elements; // Array

    [[nodiscard]] static Reply simple(std::string value) { return {Type::SimpleString, std::move(value), 0, {}}; }
    [[nodiscard]] static Reply error(std::string message) { return {Type::Error, std::move(message), 0, {}}; }
    [[nodiscard]] static Reply number(std::int64_t value) { return {Type::Integer, {}, value, {}}; }
    [[nodiscard]] static Reply bulk(std::string value) { return {Type::BulkString, std::move(value), 0, {}}; }
    [[nodiscard]] static Reply null() { return {}; }
    [[nodiscard]] static Reply array(std::vector<Reply> items) { return {Type::Array, {}, 0, std::move(items)}; }

    // Deep comparison (type, then the field that type uses). Defined out of
    // line: inlined, the recursive comparison trips GCC's -Wnull-dereference.
    [[nodiscard]] bool operator==(const Reply& other) const;
};

// The text MiniRedis shows for a reply at the CLI (and sends as the payload
// of the line protocol and the HTTP API):
//   simple string, error, bulk string -> the text itself
//   integer                           -> its decimal digits
//   null                              -> (nil)
//   array                             -> one numbered line per element,
//                                        "1) value", "2) (nil)", ...; a
//                                        nested array is indented by three
//                                        spaces per level
// Consumes the reply so that large values are moved, not copied.
[[nodiscard]] std::string renderReply(Reply reply);

} // namespace miniredis::processor
