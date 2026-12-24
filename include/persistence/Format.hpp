#pragma once

// On-disk formats of the append-only file (AOF) and the snapshot. All
// integers are little-endian; strings are length-prefixed (binary-safe).
// Expiry times are absolute wall-clock times (Unix milliseconds), so a
// restart, however long after, expires keys at the right moment.
//
// AOF segment  appendonly.<segment>.aof
//   header  "MRDBAOF1"  u32 format=1  u64 segment  u32 crc32(previous 20 bytes)
//   record  'R'  u32 length  u32 crc32(payload)  payload[length]
//   payload u64 sequence  u32 count  count x mutation
//   mutation u8 kind  u64 version  i64 expiresAt (or INT64_MIN: none)
//            u32 keyLength key  u32 valueLength value
//   One record holds every mutation of one write operation, so a torn
//   write can never apply half of an MSET.
//
// Snapshot  dump.mrdb
//   "MRDBSNP1"  u32 format=1  u64 coversSegment  u64 lastSequence
//   u64 lastVersion  i64 createdAt  u64 count
//   count x (u64 version  i64 expiresAt  u32 keyLength key  u32 valueLength value)
//   u32 crc32(everything before)
//   Entries are in recency order, least recently used first. The snapshot
//   contains every change in segments <= coversSegment.

#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "persistence/FileIo.hpp"
#include "storage/StorageEngine.hpp"

namespace miniredis::persistence {

inline constexpr std::uint32_t kFormatVersion = 1;
inline constexpr std::size_t kAofHeaderBytes = 24;
inline constexpr std::size_t kRecordHeaderBytes = 9;
inline constexpr std::uint32_t kMaxRecordBytes = 1U << 30; // 1 GiB
inline constexpr std::int64_t kNoExpiry = std::numeric_limits<std::int64_t>::min();

// A mutation as stored: the expiry is absolute.
struct StoredMutation {
    miniredis::storage::Mutation::Kind kind = miniredis::storage::Mutation::Kind::Set;
    std::string key;
    std::string value;
    std::uint64_t version = 0;
    std::int64_t expiresAt = kNoExpiry; // Unix ms
};

struct AofRecord {
    std::uint64_t sequence = 0;
    std::vector<StoredMutation> mutations;
};

[[nodiscard]] std::string encodeAofHeader(std::uint64_t segment);
// Appends one record. ttl values are converted with `wallNowMs`.
void appendAofRecord(std::string& out, std::uint64_t sequence, const std::vector<miniredis::storage::Mutation>& group,
                     std::int64_t wallNowMs);

// Decodes exactly one record as appendAofRecord wrote it (marker, length,
// checksum, payload; nothing before or after). nullopt if it is not one
// valid record. Replication sends records in this format.
[[nodiscard]] std::optional<AofRecord> decodeAofRecord(std::string_view bytes);

// Result of reading one segment.
struct AofScan {
    enum class End {
        Clean,         // every byte is part of a valid record
        TruncatedTail, // the last record is incomplete or torn (crash during a write)
        Corrupt,       // an invalid record with more data after it, or an invalid header
        Incompatible,  // a header with another format version
    };
    End end = End::Clean;
    std::uint64_t segment = 0;
    std::uint64_t validBytes = 0; // length of the valid prefix
    std::string problem;          // for TruncatedTail, Corrupt, Incompatible
    std::vector<AofRecord> records;
};

// Reads a segment's content. A damaged end counts as a truncated tail only
// when `lastSegment` is true and nothing follows the damaged record.
[[nodiscard]] AofScan scanAof(std::string_view content, bool lastSegment);

// Snapshot writing, streamed in chunks with a running checksum.
class SnapshotWriter {
public:
    SnapshotWriter(File& file, std::uint64_t coversSegment, std::uint64_t lastSequence, std::uint64_t lastVersion,
                   std::int64_t createdAtMs, std::uint64_t count);
    void add(const miniredis::storage::SnapshotEntry& entry, std::int64_t wallNowMs);
    // Writes the checksum. Every entry announced in the constructor must
    // have been added.
    void finish();

private:
    void flushIfLarge();
    File& file_;
    std::string buffer_;
    std::uint32_t crc_ = 0;
    std::uint64_t expected_;
    std::uint64_t added_ = 0;
};

class FormatError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct LoadedSnapshot {
    std::uint64_t coversSegment = 0;
    std::uint64_t lastSequence = 0;
    std::uint64_t lastVersion = 0;
    std::int64_t createdAt = 0;
    struct Entry {
        std::string key;
        std::string value;
        std::uint64_t version = 0;
        std::int64_t expiresAt = kNoExpiry;
    };
    std::vector<Entry> entries;
};

// Throws FormatError ("not a MiniRedis snapshot", "incompatible snapshot
// format version N", "checksum mismatch", "truncated") for a bad file.
[[nodiscard]] LoadedSnapshot decodeSnapshot(std::string_view content);

} // namespace miniredis::persistence
