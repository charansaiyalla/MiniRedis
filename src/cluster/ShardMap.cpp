#include "cluster/ShardMap.hpp"

#include <algorithm>
#include <cinttypes>
#include <cstdio>

#include "persistence/FileIo.hpp"

namespace miniredis::cluster {

std::uint16_t crc16(std::string_view data) noexcept
{
    // CRC-16/XMODEM: polynomial 0x1021, initial value 0, no reflection,
    // no final XOR. Check value: crc16("123456789") == 0x31C3.
    std::uint16_t crc = 0;
    for (const char c : data) {
        crc = static_cast<std::uint16_t>(crc ^ (static_cast<std::uint16_t>(static_cast<unsigned char>(c)) << 8));
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x8000U) != 0 ? static_cast<std::uint16_t>((crc << 1) ^ 0x1021U)
                                       : static_cast<std::uint16_t>(crc << 1);
        }
    }
    return crc;
}

std::string_view hashTag(std::string_view key) noexcept
{
    const std::size_t open = key.find('{');
    if (open == std::string_view::npos) {
        return key;
    }
    const std::size_t close = key.find('}', open + 1);
    if (close == std::string_view::npos || close == open + 1) {
        return key; // no closing brace, or "{}": the whole key
    }
    return key.substr(open + 1, close - open - 1);
}

std::uint16_t keySlot(std::string_view key) noexcept
{
    return static_cast<std::uint16_t>(crc16(hashTag(key)) % kSlotCount);
}

std::string SlotRange::text() const
{
    return first == last ? std::to_string(first) : std::to_string(first) + '-' + std::to_string(last);
}

std::optional<SlotRange> parseSlotRange(std::string_view text)
{
    const std::size_t dash = text.find('-');
    const auto first = parseUnsigned(text.substr(0, dash));
    const auto last = dash == std::string_view::npos ? first : parseUnsigned(text.substr(dash + 1));
    if (!first || !last || *first > *last || *last >= kSlotCount) {
        return std::nullopt;
    }
    return SlotRange{static_cast<std::uint16_t>(*first), static_cast<std::uint16_t>(*last)};
}

std::optional<std::vector<SlotRange>> parseSlotRanges(std::string_view text)
{
    std::vector<SlotRange> ranges;
    while (!text.empty()) {
        const std::size_t comma = text.find(',');
        const auto range = parseSlotRange(text.substr(0, comma));
        if (!range) {
            return std::nullopt;
        }
        ranges.push_back(*range);
        text = comma == std::string_view::npos ? std::string_view{} : text.substr(comma + 1);
    }
    if (ranges.empty()) {
        return std::nullopt;
    }
    return ranges;
}

std::string slotRangesText(const std::vector<SlotRange>& ranges)
{
    std::string text;
    for (const SlotRange& range : ranges) {
        if (!text.empty()) {
            text += ',';
        }
        text += range.text();
    }
    return text;
}

ShardMap::ShardMap() : slots_(kSlotCount, kUnassigned) {}

std::optional<NodeId> ShardMap::owner(std::uint16_t slot) const
{
    if (slot >= kSlotCount || slots_[slot] == kUnassigned) {
        return std::nullopt;
    }
    return nodes_[slots_[slot]];
}

void ShardMap::assign(SlotRange range, const NodeId& node)
{
    auto it = std::find(nodes_.begin(), nodes_.end(), node);
    if (it == nodes_.end()) {
        nodes_.push_back(node);
        it = std::prev(nodes_.end());
    }
    const auto index = static_cast<std::uint16_t>(it - nodes_.begin());
    for (std::size_t slot = range.first; slot <= range.last && slot < kSlotCount; ++slot) {
        slots_[slot] = index;
    }
}

void ShardMap::unassign(SlotRange range)
{
    for (std::size_t slot = range.first; slot <= range.last && slot < kSlotCount; ++slot) {
        slots_[slot] = kUnassigned;
    }
}

std::vector<std::pair<SlotRange, NodeId>> ShardMap::ranges() const
{
    std::vector<std::pair<SlotRange, NodeId>> result;
    std::size_t slot = 0;
    while (slot < kSlotCount) {
        const std::uint16_t index = slots_[slot];
        std::size_t end = slot;
        while (end + 1 < kSlotCount && slots_[end + 1] == index) {
            ++end;
        }
        if (index != kUnassigned) {
            result.push_back({SlotRange{static_cast<std::uint16_t>(slot), static_cast<std::uint16_t>(end)}, nodes_[index]});
        }
        slot = end + 1;
    }
    return result;
}

std::size_t ShardMap::slotsOwnedBy(const NodeId& node) const
{
    const auto it = std::find(nodes_.begin(), nodes_.end(), node);
    if (it == nodes_.end()) {
        return 0;
    }
    const auto index = static_cast<std::uint16_t>(it - nodes_.begin());
    return static_cast<std::size_t>(std::count(slots_.begin(), slots_.end(), index));
}

std::size_t ShardMap::assignedSlots() const
{
    return static_cast<std::size_t>(kSlotCount - std::count(slots_.begin(), slots_.end(), kUnassigned));
}

std::vector<NodeId> ShardMap::owners() const
{
    std::vector<NodeId> result;
    for (const auto& [range, node] : ranges()) {
        if (std::find(result.begin(), result.end(), node) == result.end()) {
            result.push_back(node);
        }
    }
    std::sort(result.begin(), result.end());
    return result;
}

std::string ShardMap::hash() const
{
    std::string material;
    for (const auto& [range, node] : ranges()) {
        material += range.text();
        material += ' ';
        material += node;
        material += '\n';
    }
    char text[9];
    std::snprintf(text, sizeof text, "%08" PRIx32, miniredis::persistence::crc32(material));
    return text;
}

std::string ShardMap::encode() const
{
    std::string text = "MRSHARDS 1\nversion " + std::to_string(version_) + '\n';
    for (const auto& [range, node] : ranges()) {
        text += range.text();
        text += ' ';
        text += node;
        text += '\n';
    }
    return text;
}

std::optional<ShardMap> ShardMap::decode(std::string_view text, std::string& error)
{
    ShardMap map;
    std::size_t lineNumber = 0;
    bool sawVersion = false;
    std::vector<bool> seen(kSlotCount, false);
    while (!text.empty()) {
        const std::size_t newline = text.find('\n');
        std::string_view line = text.substr(0, newline);
        text = newline == std::string_view::npos ? std::string_view{} : text.substr(newline + 1);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        ++lineNumber;
        const auto fail = [&](const std::string& what) {
            error = "shard map line " + std::to_string(lineNumber) + ": " + what;
            return std::nullopt;
        };
        if (lineNumber == 1) {
            if (line != "MRSHARDS 1") {
                return fail("not a MiniRedis shard map (format 1)");
            }
            continue;
        }
        if (line.empty()) {
            continue;
        }
        const std::size_t space = line.find(' ');
        if (space == std::string_view::npos) {
            return fail("expected two fields");
        }
        const std::string_view first = line.substr(0, space);
        const std::string_view second = line.substr(space + 1);
        if (first == "version") {
            const auto version = parseUnsigned(second);
            if (!version || sawVersion) {
                return fail("invalid version");
            }
            map.version_ = *version;
            sawVersion = true;
            continue;
        }
        const auto range = parseSlotRange(first);
        if (!range || !isValidNodeId(second)) {
            return fail("invalid range or node id");
        }
        for (std::size_t slot = range->first; slot <= range->last; ++slot) {
            if (seen[slot]) {
                return fail("slot " + std::to_string(slot) + " assigned twice");
            }
            seen[slot] = true;
        }
        map.assign(*range, NodeId(second));
    }
    if (lineNumber == 0 || !sawVersion) {
        error = "shard map without a version";
        return std::nullopt;
    }
    return map;
}

} // namespace miniredis::cluster
