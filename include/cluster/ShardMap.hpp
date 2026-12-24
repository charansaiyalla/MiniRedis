#pragma once

// Sharding metadata (docs/sharding.md).
//
// Partitioning: hash slots. Every key belongs to one of 16384 slots:
//
//     slot = CRC16(key) mod 16384
//
// with CRC-16/XMODEM (polynomial 0x1021, initial value 0) - a fixed,
// documented function with the same result on every platform and build,
// unlike std::hash. If the key contains a non-empty "{...}" section, only
// the part between the first '{' and the next '}' is hashed (a hash tag),
// so related keys can be placed in the same slot on purpose:
// user:{42}:name and user:{42}:email share a slot.
//
// Slots rather than consistent hashing on a ring: ownership is an explicit,
// versioned table that every node can compare exactly, moving load means
// moving whole slots (no key rehashing), and a migration has a precise unit
// of work and of ownership change.
//
// The shard map assigns slots to primary nodes. Each change produces a new
// version (never reused); nodes adopt the highest version they see. Two
// maps with the same version but different content are a conflict: nodes
// never silently pick one (see ClusterNode).

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cluster/ClusterTypes.hpp"

namespace miniredis::cluster {

inline constexpr std::uint16_t kSlotCount = 16384;

[[nodiscard]] std::uint16_t crc16(std::string_view data) noexcept;
// The part of the key that is hashed: the hash tag if there is one.
[[nodiscard]] std::string_view hashTag(std::string_view key) noexcept;
[[nodiscard]] std::uint16_t keySlot(std::string_view key) noexcept;

struct SlotRange {
    std::uint16_t first = 0;
    std::uint16_t last = 0; // inclusive

    [[nodiscard]] std::size_t size() const noexcept { return std::size_t(last) - first + 1; }
    [[nodiscard]] bool contains(std::uint16_t slot) const noexcept { return slot >= first && slot <= last; }
    [[nodiscard]] std::string text() const; // "5" or "0-5460"
    bool operator==(const SlotRange&) const = default;
};
// "5" or "first-last" (first <= last < 16384).
[[nodiscard]] std::optional<SlotRange> parseSlotRange(std::string_view text);
// Comma-separated ranges, e.g. "0-99,200".
[[nodiscard]] std::optional<std::vector<SlotRange>> parseSlotRanges(std::string_view text);
[[nodiscard]] std::string slotRangesText(const std::vector<SlotRange>& ranges);

class ShardMap {
public:
    ShardMap();

    [[nodiscard]] std::uint64_t version() const noexcept { return version_; }
    void setVersion(std::uint64_t version) noexcept { version_ = version; }
    // No map yet (version 0): the cluster is not sharded.
    [[nodiscard]] bool empty() const noexcept { return version_ == 0; }

    // The node owning `slot`, or nullopt if unassigned.
    [[nodiscard]] std::optional<NodeId> owner(std::uint16_t slot) const;
    void assign(SlotRange range, const NodeId& node);
    void unassign(SlotRange range);

    // Maximal runs of slots with the same owner, in slot order (unassigned
    // runs left out).
    [[nodiscard]] std::vector<std::pair<SlotRange, NodeId>> ranges() const;
    [[nodiscard]] std::size_t slotsOwnedBy(const NodeId& node) const;
    [[nodiscard]] std::size_t assignedSlots() const;
    [[nodiscard]] std::vector<NodeId> owners() const; // sorted, unique

    // CRC-32 of the ownership (not the version), as 8 hex characters: two
    // maps with equal hashes assign every slot identically.
    [[nodiscard]] std::string hash() const;

    // Text form, kept in the cluster directory and sent between nodes:
    //   MRSHARDS 1
    //   version <n>
    //   <range> <node id>      (one line per range)
    [[nodiscard]] std::string encode() const;
    [[nodiscard]] static std::optional<ShardMap> decode(std::string_view text, std::string& error);


private:
    static constexpr std::uint16_t kUnassigned = 0xFFFF;
    std::uint64_t version_ = 0;
    std::vector<NodeId> nodes_;        // owner table
    std::vector<std::uint16_t> slots_; // index into nodes_, or kUnassigned
};

} // namespace miniredis::cluster
