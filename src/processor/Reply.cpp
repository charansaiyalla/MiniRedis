#include "processor/Reply.hpp"

#include <cstddef>
#include <string>
#include <utility>

namespace miniredis::processor {

bool Reply::operator==(const Reply& other) const
{
    if (type != other.type) {
        return false;
    }
    switch (type) {
    case Type::SimpleString:
    case Type::Error:
    case Type::BulkString:
        return text == other.text;
    case Type::Integer:
        return integer == other.integer;
    case Type::Null:
        return true;
    case Type::Array:
        if (elements.size() != other.elements.size()) {
            return false;
        }
        for (std::size_t i = 0; i < elements.size(); ++i) {
            if (!(elements[i] == other.elements[i])) {
                return false;
            }
        }
        return true;
    }
    return false;
}

namespace {

void renderArray(std::vector<Reply>& elements, std::string& out, std::size_t depth)
{
    const std::string indent(depth * 3, ' ');
    for (std::size_t i = 0; i < elements.size(); ++i) {
        if (i > 0) {
            out += '\n';
        }
        out += indent;
        out += std::to_string(i + 1);
        out += ") ";
        Reply& element = elements[i];
        if (element.type == Reply::Type::Array) {
            if (element.elements.empty()) {
                out += "(empty array)";
            } else {
                out += '\n';
                renderArray(element.elements, out, depth + 1);
            }
        } else {
            out += renderReply(std::move(element));
        }
    }
}

} // namespace

std::string renderReply(Reply reply)
{
    switch (reply.type) {
    case Reply::Type::SimpleString:
    case Reply::Type::Error:
    case Reply::Type::BulkString:
        return std::move(reply.text);
    case Reply::Type::Integer:
        return std::to_string(reply.integer);
    case Reply::Type::Null:
        return "(nil)";
    case Reply::Type::Array: {
        if (reply.elements.empty()) {
            return "(empty array)";
        }
        std::string out;
        renderArray(reply.elements, out, 0);
        return out;
    }
    }
    return {};
}

} // namespace miniredis::processor
