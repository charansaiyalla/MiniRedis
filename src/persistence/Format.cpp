#include "persistence/Format.hpp"

#include <cstring>

namespace miniredis::persistence {

namespace {

using miniredis::storage::Mutation;

constexpr std::string_view kAofMagic = "MRDBAOF1";
constexpr std::string_view kSnapshotMagic = "MRDBSNP1";

void putU32(std::string& out, std::uint32_t value)
{
    for (int i = 0; i < 4; ++i) {
        out += static_cast<char>((value >> (8 * i)) & 0xFFU);
    }
}

void putU64(std::string& out, std::uint64_t value)
{
    for (int i = 0; i < 8; ++i) {
        out += static_cast<char>((value >> (8 * i)) & 0xFFU);
    }
}

void putI64(std::string& out, std::int64_t value)
{
    putU64(out, static_cast<std::uint64_t>(value));
}

void putString(std::string& out, std::string_view text)
{
    putU32(out, static_cast<std::uint32_t>(text.size()));
    out.append(text);
}

// Bounds-checked little-endian reader.
class Reader {
public:
    explicit Reader(std::string_view data) : data_(data) {}
    [[nodiscard]] std::size_t remaining() const { return data_.size() - pos_; }
    [[nodiscard]] std::size_t position() const { return pos_; }
    bool u8(std::uint8_t& value)
    {
        if (remaining() < 1) {
            return false;
        }
        value = static_cast<std::uint8_t>(data_[pos_++]);
        return true;
    }
    bool u32(std::uint32_t& value)
    {
        if (remaining() < 4) {
            return false;
        }
        value = 0;
        for (int i = 0; i < 4; ++i) {
            value |= static_cast<std::uint32_t>(static_cast<std::uint8_t>(data_[pos_++])) << (8 * i);
        }
        return true;
    }
    bool u64(std::uint64_t& value)
    {
        if (remaining() < 8) {
            return false;
        }
        value = 0;
        for (int i = 0; i < 8; ++i) {
            value |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(data_[pos_++])) << (8 * i);
        }
        return true;
    }
    bool i64(std::int64_t& value)
    {
        std::uint64_t raw = 0;
        if (!u64(raw)) {
            return false;
        }
        value = static_cast<std::int64_t>(raw);
        return true;
    }
    bool string(std::string& value)
    {
        std::uint32_t length = 0;
        if (!u32(length) || remaining() < length) {
            return false;
        }
        value.assign(data_.substr(pos_, length));
        pos_ += length;
        return true;
    }
    bool bytes(std::string_view& value, std::size_t length)
    {
        if (remaining() < length) {
            return false;
        }
        value = data_.substr(pos_, length);
        pos_ += length;
        return true;
    }

private:
    std::string_view data_;
    std::size_t pos_ = 0;
};

std::int64_t absoluteExpiry(const std::optional<std::chrono::milliseconds>& ttl, std::int64_t wallNowMs)
{
    return ttl ? wallNowMs + ttl->count() : kNoExpiry;
}

bool validKind(std::uint8_t kind)
{
    return kind >= static_cast<std::uint8_t>(Mutation::Kind::Set) &&
           kind <= static_cast<std::uint8_t>(Mutation::Kind::Persist);
}

bool decodePayload(std::string_view payload, AofRecord& record)
{
    Reader reader(payload);
    std::uint32_t count = 0;
    if (!reader.u64(record.sequence) || !reader.u32(count)) {
        return false;
    }
    // Each mutation needs at least 25 bytes: a hostile count cannot make
    // this allocate more than the payload justifies.
    if (count > payload.size() / 25 + 1) {
        return false;
    }
    record.mutations.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        StoredMutation mutation;
        std::uint8_t kind = 0;
        if (!reader.u8(kind) || !validKind(kind) || !reader.u64(mutation.version) ||
            !reader.i64(mutation.expiresAt) || !reader.string(mutation.key) || !reader.string(mutation.value)) {
            return false;
        }
        mutation.kind = static_cast<Mutation::Kind>(kind);
        record.mutations.push_back(std::move(mutation));
    }
    return reader.remaining() == 0;
}

} // namespace

std::string encodeAofHeader(std::uint64_t segment)
{
    std::string header(kAofMagic);
    putU32(header, kFormatVersion);
    putU64(header, segment);
    putU32(header, crc32(header));
    return header;
}

void appendAofRecord(std::string& out, std::uint64_t sequence, const std::vector<Mutation>& group,
                     std::int64_t wallNowMs)
{
    std::string payload;
    putU64(payload, sequence);
    putU32(payload, static_cast<std::uint32_t>(group.size()));
    for (const Mutation& mutation : group) {
        payload += static_cast<char>(mutation.kind);
        putU64(payload, mutation.version);
        putI64(payload, absoluteExpiry(mutation.ttl, wallNowMs));
        putString(payload, mutation.key);
        putString(payload, mutation.value);
    }
    if (payload.size() > kMaxRecordBytes) {
        // Recovery would reject it (and the length field is 32 bits).
        throw std::length_error("a write group of " + std::to_string(payload.size()) +
                                " bytes exceeds the append-only file's record limit of " +
                                std::to_string(kMaxRecordBytes) + " bytes");
    }
    out += 'R';
    putU32(out, static_cast<std::uint32_t>(payload.size()));
    putU32(out, crc32(payload));
    out += payload;
}

std::optional<AofRecord> decodeAofRecord(std::string_view bytes)
{
    Reader reader(bytes);
    std::uint8_t type = 0;
    std::uint32_t length = 0;
    std::uint32_t checksum = 0;
    std::string_view payload;
    if (!reader.u8(type) || !reader.u32(length) || !reader.u32(checksum) || type != 'R' ||
        length > kMaxRecordBytes || !reader.bytes(payload, length) ||
        bytes.size() != kRecordHeaderBytes + length || crc32(payload) != checksum) {
        return std::nullopt;
    }
    AofRecord record;
    if (!decodePayload(payload, record)) {
        return std::nullopt;
    }
    return record;
}

AofScan scanAof(std::string_view content, bool lastSegment)
{
    AofScan scan;
    if (content.empty()) {
        return scan; // created, but the process ended before the header
    }
    const auto damaged = [&](std::string problem, std::uint64_t at, bool canBeTail) {
        scan.end = (lastSegment && canBeTail) ? AofScan::End::TruncatedTail : AofScan::End::Corrupt;
        scan.problem = std::move(problem) + " at byte " + std::to_string(at);
        return scan;
    };
    if (content.size() < kAofHeaderBytes) {
        return damaged("incomplete header", 0, true);
    }
    Reader header(content.substr(0, kAofHeaderBytes));
    std::string_view magic;
    std::uint32_t format = 0;
    std::uint32_t storedCrc = 0;
    (void)header.bytes(magic, kAofMagic.size());
    (void)header.u32(format);
    (void)header.u64(scan.segment);
    (void)header.u32(storedCrc);
    if (magic != kAofMagic) {
        scan.end = AofScan::End::Corrupt;
        scan.problem = "not a MiniRedis append-only file";
        return scan;
    }
    if (crc32(content.substr(0, kAofHeaderBytes - 4)) != storedCrc) {
        scan.end = AofScan::End::Corrupt;
        scan.problem = "header checksum mismatch";
        return scan;
    }
    if (format != kFormatVersion) {
        scan.end = AofScan::End::Incompatible;
        scan.problem = "format version " + std::to_string(format) + " (this build reads version " +
                       std::to_string(kFormatVersion) + ")";
        return scan;
    }
    std::size_t pos = kAofHeaderBytes;
    scan.validBytes = pos;
    while (pos < content.size()) {
        Reader reader(content.substr(pos));
        std::uint8_t type = 0;
        std::uint32_t length = 0;
        std::uint32_t checksum = 0;
        if (!reader.u8(type) || !reader.u32(length) || !reader.u32(checksum)) {
            return damaged("incomplete record header", pos, true);
        }
        if (type != 'R') {
            return damaged("invalid record marker", pos, false);
        }
        if (length > kMaxRecordBytes) {
            return damaged("invalid record length " + std::to_string(length), pos, false);
        }
        std::string_view payload;
        if (!reader.bytes(payload, length)) {
            return damaged("incomplete record", pos, true);
        }
        const bool atEnd = pos + kRecordHeaderBytes + length == content.size();
        if (crc32(payload) != checksum) {
            // A torn final write can leave garbage in the last record; only
            // that one may be dropped as a damaged tail.
            return damaged("record checksum mismatch", pos, atEnd);
        }
        AofRecord record;
        if (!decodePayload(payload, record)) {
            return damaged("malformed record", pos, false);
        }
        scan.records.push_back(std::move(record));
        pos += kRecordHeaderBytes + length;
        scan.validBytes = pos;
    }
    return scan;
}

SnapshotWriter::SnapshotWriter(File& file, std::uint64_t coversSegment, std::uint64_t lastSequence,
                               std::uint64_t lastVersion, std::int64_t createdAtMs, std::uint64_t count)
    : file_(file), expected_(count)
{
    buffer_.append(kSnapshotMagic);
    putU32(buffer_, kFormatVersion);
    putU64(buffer_, coversSegment);
    putU64(buffer_, lastSequence);
    putU64(buffer_, lastVersion);
    putI64(buffer_, createdAtMs);
    putU64(buffer_, count);
}

void SnapshotWriter::add(const miniredis::storage::SnapshotEntry& entry, std::int64_t wallNowMs)
{
    putU64(buffer_, entry.version);
    putI64(buffer_, absoluteExpiry(entry.ttl, wallNowMs));
    putString(buffer_, entry.key);
    putString(buffer_, entry.value);
    ++added_;
    flushIfLarge();
}

void SnapshotWriter::flushIfLarge()
{
    if (buffer_.size() >= 1024 * 1024) {
        crc_ = crc32(buffer_, crc_);
        file_.write(buffer_);
        buffer_.clear();
    }
}

void SnapshotWriter::finish()
{
    if (added_ != expected_) {
        throw FormatError("snapshot writer: " + std::to_string(added_) + " entries added, " +
                          std::to_string(expected_) + " announced");
    }
    crc_ = crc32(buffer_, crc_);
    putU32(buffer_, crc_);
    file_.write(buffer_);
    buffer_.clear();
}

LoadedSnapshot decodeSnapshot(std::string_view content)
{
    if (content.size() < kSnapshotMagic.size() || content.substr(0, kSnapshotMagic.size()) != kSnapshotMagic) {
        throw FormatError("not a MiniRedis snapshot");
    }
    Reader reader(content);
    std::string_view magic;
    std::uint32_t format = 0;
    (void)reader.bytes(magic, kSnapshotMagic.size());
    if (!reader.u32(format)) {
        throw FormatError("truncated header");
    }
    if (format != kFormatVersion) {
        throw FormatError("incompatible snapshot format version " + std::to_string(format) +
                          " (this build reads version " + std::to_string(kFormatVersion) + ")");
    }
    if (content.size() < 4) {
        throw FormatError("truncated");
    }
    std::uint32_t stored = 0;
    {
        Reader tail(content.substr(content.size() - 4));
        (void)tail.u32(stored);
    }
    if (crc32(content.substr(0, content.size() - 4)) != stored) {
        throw FormatError("checksum mismatch (the file is damaged or incomplete)");
    }
    LoadedSnapshot snapshot;
    std::uint64_t count = 0;
    Reader body(content.substr(0, content.size() - 4));
    (void)body.bytes(magic, kSnapshotMagic.size());
    (void)body.u32(format);
    if (!body.u64(snapshot.coversSegment) || !body.u64(snapshot.lastSequence) || !body.u64(snapshot.lastVersion) ||
        !body.i64(snapshot.createdAt) || !body.u64(count)) {
        throw FormatError("truncated header");
    }
    // Each entry needs at least 24 bytes.
    if (count > body.remaining() / 24 + 1) {
        throw FormatError("entry count " + std::to_string(count) + " does not fit the file");
    }
    snapshot.entries.reserve(static_cast<std::size_t>(count));
    for (std::uint64_t i = 0; i < count; ++i) {
        LoadedSnapshot::Entry entry;
        if (!body.u64(entry.version) || !body.i64(entry.expiresAt) || !body.string(entry.key) ||
            !body.string(entry.value)) {
            throw FormatError("truncated entry " + std::to_string(i));
        }
        snapshot.entries.push_back(std::move(entry));
    }
    if (body.remaining() != 0) {
        throw FormatError("unexpected bytes after the last entry");
    }
    return snapshot;
}

} // namespace miniredis::persistence
