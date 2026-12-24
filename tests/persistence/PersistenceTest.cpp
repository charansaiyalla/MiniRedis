// Persistence tests: the on-disk formats, recovery from every kind of damage
// the design promises to handle, the write gate (never a false success),
// injected disk-full failures, snapshots under concurrent writes, and
// crash-restart runs of the real executables (killed without warning).

#include "client/Client.hpp"
#include "net/Socket.hpp"
#include "parser/Parser.hpp"
#include "persistence/FileIo.hpp"
#include "persistence/Format.hpp"
#include "persistence/PersistenceManager.hpp"
#include "processor/CommandProcessor.hpp"
#include "storage/StorageEngine.hpp"

#include "support/Process.hpp"
#include "support/TestHarness.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <variant>
#include <vector>

// windows.h (via support/Process.hpp) defines ERROR as a macro.
#ifdef ERROR
#undef ERROR
#endif

using namespace miniredis::persistence;
using namespace std::chrono_literals;
using miniredis::storage::Mutation;
using miniredis::storage::StorageEngine;
namespace fs = std::filesystem;

namespace {

// A fresh, empty directory per test.
fs::path freshDirectory(const std::string& name)
{
    const fs::path path = fs::temp_directory_path() / ("miniredis_persistence_" + name);
    std::error_code ignored;
    fs::remove_all(path, ignored);
    fs::create_directories(path);
    return path;
}

PersistenceConfig configFor(const fs::path& directory, FsyncPolicy fsync = FsyncPolicy::Always)
{
    PersistenceConfig config;
    config.enabled = true;
    config.dataDirectory = directory;
    config.fsync = fsync;
    config.snapshotInterval = 0s;
    config.rewriteBytes = 0;
    return config;
}

std::string readBytes(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void writeBytes(const fs::path& path, const std::string& bytes)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << bytes;
}

std::vector<fs::path> segments(const fs::path& directory)
{
    std::vector<fs::path> found;
    for (const auto& item : fs::directory_iterator(directory)) {
        const std::string name = item.path().filename().string();
        if (name.rfind("appendonly.", 0) == 0 && name.size() > 4 && name.substr(name.size() - 4) == ".aof") {
            found.push_back(item.path());
        }
    }
    std::sort(found.begin(), found.end());
    return found;
}

std::map<std::string, std::string> contents(const StorageEngine& engine)
{
    std::map<std::string, std::string> result;
    for (auto& [key, value] : engine.entries()) {
        result.emplace(std::move(key), std::move(value));
    }
    return result;
}

// Runs one command through a processor gated by `manager`.
miniredis::processor::CommandResult run(miniredis::processor::CommandProcessor& processor, const std::string& line)
{
    miniredis::parser::Parser parser;
    const auto parsed = parser.parse(line);
    if (const auto* error = std::get_if<miniredis::parser::ParseError>(&parsed)) {
        return {miniredis::processor::CommandStatus::ERROR, error->message};
    }
    return processor.execute(std::get<miniredis::parser::Command>(parsed));
}

// Opens `directory`, recovers into a new engine and returns the engine.
// The manager is stopped without a final snapshot, so the files stay as
// they are for the next step of a test.
struct Opened {
    std::unique_ptr<StorageEngine> engine = std::make_unique<StorageEngine>();
    std::unique_ptr<PersistenceManager> manager;
    RecoveryReport report;
};

Opened open([[maybe_unused]] const fs::path& directory, PersistenceConfig config, std::optional<std::size_t> maxMemory = {})
{
    Opened opened;
    config.snapshotOnShutdown = false;
    opened.manager = std::make_unique<PersistenceManager>(config);
    opened.report = opened.manager->recover(*opened.engine, maxMemory);
    return opened;
}

// --- Format --------------------------------------------------------------

// The table-sliced CRC-32 must equal the textbook bytewise one for every
// length, alignment and split (records are checksummed incrementally).
void crc32MatchesTheStandard()
{
    using miniredis::persistence::crc32;
    // Published CRC-32 (IEEE 802.3, reflected, as in zlib) test vectors.
    CHECK(crc32("123456789") == 0xCBF43926U); // the standard check value
    CHECK(crc32("") == 0U);
    CHECK(crc32("a") == 0xE8B7BE43U);
    CHECK(crc32("abc") == 0x352441C2U);
    CHECK(crc32("The quick brown fox jumps over the lazy dog") == 0x414FA339U);
    CHECK(crc32(std::string(32, '\0')) == 0x190A55ADU);
    CHECK(crc32(std::string(32, '\xff')) == 0xFF6CAB0BU);
    // Binary input: NUL bytes, CR/LF and high bytes are data like any other.
    CHECK(crc32(std::string("\x00\x01\x02\x00\xff\x00\x80\x00\r\n\x00", 11)) == 0x7B54732FU);
    // A large input (1 MiB + 3, so the 8-byte loop and the tail both run),
    // in one call and in uneven pieces. Expected value from zlib.
    std::string large((1U << 20U) + 3U, '\0');
    for (std::size_t i = 0; i < large.size(); ++i) {
        large[i] = static_cast<char>((i * 131 + 7) & 0xFF);
    }
    CHECK(crc32(large) == 0x46931F05U);
    std::uint32_t running = 0;
    for (std::size_t at = 0, piece = 1; at < large.size(); at += piece, piece = piece * 3 % 4093 + 1) {
        running = crc32(std::string_view(large).substr(at, piece), running);
    }
    CHECK(running == 0x46931F05U);
    const auto reference = [](std::string_view data, std::uint32_t previous) {
        std::uint32_t c = previous ^ 0xFFFFFFFFU;
        for (const char ch : data) {
            c ^= static_cast<unsigned char>(ch);
            for (int bit = 0; bit < 8; ++bit) {
                c = (c & 1U) != 0 ? 0xEDB88320U ^ (c >> 1) : c >> 1;
            }
        }
        return c ^ 0xFFFFFFFFU;
    };
    std::string data;
    for (int i = 0; i < 300; ++i) {
        data.push_back(static_cast<char>((i * 131 + 7) & 0xFF));
    }
    bool same = true;
    for (std::size_t offset = 0; offset < 8; ++offset) {
        for (std::size_t length = 0; offset + length <= data.size(); length += 7) {
            const std::string_view part(data.data() + offset, length);
            same = same && crc32(part) == reference(part, 0);
            const std::size_t split = length / 3;
            same = same && crc32(part.substr(split), crc32(part.substr(0, split))) == reference(part, 0);
        }
    }
    CHECK(same);
}

void aofRecordsRoundTripBinarySafe()
{
    const std::string binaryKey("k\0\r\n\xff", 5);
    const std::string binaryValue("\0v\r\nalue\x80", 10);
    std::string bytes = encodeAofHeader(7);
    std::vector<Mutation> first{{Mutation::Kind::Set, binaryKey, binaryValue, 3, std::nullopt},
                                {Mutation::Kind::Set, "b", "", 4, 5000ms}};
    std::vector<Mutation> second{{Mutation::Kind::Delete, binaryKey, {}, 0, std::nullopt},
                                 {Mutation::Kind::Clear, {}, {}, 0, std::nullopt}};
    appendAofRecord(bytes, 1, first, 1'000'000);
    appendAofRecord(bytes, 2, second, 1'000'000);
    const AofScan scan = scanAof(bytes, true);
    CHECK(scan.end == AofScan::End::Clean);
    CHECK(scan.segment == 7);
    CHECK(scan.validBytes == bytes.size());
    CHECK(scan.records.size() == 2);
    if (scan.records.size() == 2) {
        CHECK(scan.records[0].sequence == 1);
        CHECK(scan.records[0].mutations.size() == 2);
        CHECK(scan.records[0].mutations[0].key == binaryKey);
        CHECK(scan.records[0].mutations[0].value == binaryValue);
        CHECK(scan.records[0].mutations[0].version == 3);
        CHECK(scan.records[0].mutations[0].expiresAt == kNoExpiry);
        CHECK(scan.records[0].mutations[1].expiresAt == 1'005'000);
        CHECK(scan.records[1].mutations[1].kind == Mutation::Kind::Clear);
    }
}

void everyTruncationOfTheLastRecordIsATornTail()
{
    std::string bytes = encodeAofHeader(1);
    appendAofRecord(bytes, 1, {{Mutation::Kind::Set, "a", "1", 1, std::nullopt}}, 0);
    const std::size_t firstEnd = bytes.size();
    appendAofRecord(bytes, 2, {{Mutation::Kind::Set, "b", "2", 2, std::nullopt}}, 0);
    bool allTorn = true;
    for (std::size_t cut = firstEnd + 1; cut < bytes.size(); ++cut) {
        const AofScan scan = scanAof(std::string_view(bytes).substr(0, cut), true);
        allTorn = allTorn && scan.end == AofScan::End::TruncatedTail && scan.records.size() == 1 &&
                  scan.validBytes == firstEnd;
    }
    CHECK(allTorn);
    // The same damage in a segment that is not the last one is corruption.
    const AofScan middle = scanAof(std::string_view(bytes).substr(0, bytes.size() - 1), false);
    CHECK(middle.end == AofScan::End::Corrupt);
}

void damagedRecordsAreDetected()
{
    std::string bytes = encodeAofHeader(1);
    appendAofRecord(bytes, 1, {{Mutation::Kind::Set, "a", "1", 1, std::nullopt}}, 0);
    const std::size_t firstEnd = bytes.size();
    appendAofRecord(bytes, 2, {{Mutation::Kind::Set, "b", "2", 2, std::nullopt}}, 0);

    std::string middle = bytes;
    middle[kAofHeaderBytes + kRecordHeaderBytes + 3] ^= 0x01; // inside the first payload
    const AofScan corrupt = scanAof(middle, true);
    CHECK(corrupt.end == AofScan::End::Corrupt);
    CHECK(corrupt.records.empty());

    std::string last = bytes;
    last[bytes.size() - 1] ^= 0x01; // inside the last payload: a torn write
    const AofScan torn = scanAof(last, true);
    CHECK(torn.end == AofScan::End::TruncatedTail);
    CHECK(torn.validBytes == firstEnd);

    std::string header = bytes;
    header[3] = 'X';
    CHECK(scanAof(header, true).end == AofScan::End::Corrupt);

    // A header of another format version, with a correct checksum.
    std::string other = bytes.substr(0, kAofHeaderBytes - 4);
    other[8] = 2;
    std::string withCrc = other;
    const std::uint32_t crc = crc32(other);
    for (int i = 0; i < 4; ++i) {
        withCrc += static_cast<char>((crc >> (8 * i)) & 0xFFU);
    }
    CHECK(scanAof(withCrc, true).end == AofScan::End::Incompatible);
    CHECK(scanAof("", true).end == AofScan::End::Clean);
}

void snapshotFormatDetectsDamage()
{
    const fs::path directory = freshDirectory("snapshot_format");
    const fs::path path = directory / "s";
    {
        File file(path, File::Mode::Truncate);
        SnapshotWriter writer(file, 4, 10, 99, 1234, 2);
        writer.add({std::string("k\0", 2), std::string("\r\n", 2), 7, std::nullopt}, 1000);
        writer.add({"t", "x", 8, 2500ms}, 1000);
        writer.finish();
    }
    const std::string bytes = readBytes(path);
    const LoadedSnapshot loaded = decodeSnapshot(bytes);
    CHECK(loaded.coversSegment == 4);
    CHECK(loaded.lastSequence == 10);
    CHECK(loaded.lastVersion == 99);
    CHECK(loaded.entries.size() == 2);
    if (loaded.entries.size() == 2) {
        CHECK(loaded.entries[0].key == std::string("k\0", 2));
        CHECK(loaded.entries[0].value == "\r\n");
        CHECK(loaded.entries[1].expiresAt == 3500);
    }
    bool everyFlipDetected = true;
    for (std::size_t i = 12; i < bytes.size(); ++i) {
        std::string damaged = bytes;
        damaged[i] ^= 0x10;
        try {
            (void)decodeSnapshot(damaged);
            everyFlipDetected = false;
        } catch (const FormatError&) {
        }
    }
    CHECK(everyFlipDetected);
    CHECK_THROWS_AS((void)decodeSnapshot(bytes.substr(0, bytes.size() - 3)), FormatError);
    std::string newer = bytes;
    newer[8] = 9;
    try {
        (void)decodeSnapshot(newer);
        CHECK(false);
    } catch (const FormatError& error) {
        CHECK(std::string(error.what()).find("incompatible") != std::string::npos);
    }
}

// --- Recovery --------------------------------------------------------------

void writesSurviveARestart()
{
    const fs::path directory = freshDirectory("restart");
    std::uint64_t versionOfA = 0;
    {
        Opened first = open(directory, configFor(directory));
        first.manager->start(*first.engine);
        StorageEngine& engine = *first.engine;
        engine.set("a", "1");
        engine.set("bin", std::string("\0\r\n", 3));
        engine.set("ttl", "x", 60s);
        engine.setMany({{"m1", "v1"}, {"m2", "v2"}});
        (void)engine.incrementBy("n", 5);
        (void)engine.remove("m1");
        (void)engine.expire("a", 120s);
        (void)engine.persist("a");
        engine.set("gone", "soon");
        (void)engine.remove("gone");
        versionOfA = engine.version("a").value_or(0);
        first.manager->stop();
    }
    Opened second = open(directory, configFor(directory));
    StorageEngine& engine = *second.engine;
    CHECK(contents(engine) == (std::map<std::string, std::string>{
                                  {"a", "1"}, {"bin", std::string("\0\r\n", 3)}, {"m2", "v2"}, {"n", "5"}, {"ttl", "x"}}));
    CHECK(engine.version("a") == std::optional<std::uint64_t>(versionOfA));
    CHECK(engine.ttl("a").status == miniredis::storage::TtlStatus::NoExpiry);
    const auto ttl = engine.ttl("ttl");
    CHECK(ttl.status == miniredis::storage::TtlStatus::Expiring && ttl.remaining > 55s && ttl.remaining <= 60s);
    // New writes get versions after every recovered one.
    engine.set("new", "v");
    CHECK(engine.version("new").value_or(0) > versionOfA);
    CHECK(second.report.recordsReplayed == 10);
}

void missingAndEmptyFilesStartEmpty()
{
    const fs::path missing = fs::temp_directory_path() / "miniredis_persistence_missing" / "nested";
    std::error_code ignored;
    fs::remove_all(missing.parent_path(), ignored);
    {
        Opened opened = open(missing, configFor(missing));
        CHECK(opened.engine->size() == 0);
        CHECK(!opened.report.snapshotLoaded);
        CHECK(fs::is_directory(missing));
    }
    const fs::path directory = freshDirectory("empty");
    writeBytes(directory / "appendonly.1.aof", "");
    {
        Opened opened = open(directory, configFor(directory));
        CHECK(opened.engine->size() == 0);
        CHECK(opened.report.segmentsRead == 1);
    }
    // A header cut short (crash right after creating the segment).
    writeBytes(directory / "appendonly.1.aof", encodeAofHeader(1).substr(0, 10));
    Opened opened = open(directory, configFor(directory));
    CHECK(opened.engine->size() == 0);
    CHECK(opened.report.tailBytesDiscarded == 10);
}

void incompleteFinalRecordIsDiscarded()
{
    const fs::path directory = freshDirectory("torn");
    {
        Opened first = open(directory, configFor(directory));
        first.manager->start(*first.engine);
        first.engine->set("kept", "1");
        first.engine->set("torn", "2");
        first.manager->stop();
    }
    const fs::path segment = segments(directory).back();
    const std::string bytes = readBytes(segment);
    writeBytes(segment, bytes.substr(0, bytes.size() - 4));
    {
        Opened second = open(directory, configFor(directory));
        CHECK(contents(*second.engine) == (std::map<std::string, std::string>{{"kept", "1"}}));
        CHECK(second.report.tailBytesDiscarded > 0);
        CHECK(!second.report.warnings.empty());
    }
    // The damaged bytes were cut off: the next start is clean.
    Opened third = open(directory, configFor(directory));
    CHECK(third.report.tailBytesDiscarded == 0);
    CHECK(third.engine->size() == 1);
}

void corruptMiddleRecordStopsStartup()
{
    const fs::path directory = freshDirectory("corrupt");
    {
        Opened first = open(directory, configFor(directory));
        first.manager->start(*first.engine);
        first.engine->set("a", "1");
        first.engine->set("b", "2");
        first.engine->set("c", "3");
        first.manager->stop();
    }
    const fs::path segment = segments(directory).back();
    std::string bytes = readBytes(segment);
    // Damage the second record's payload.
    const std::size_t headerAndFirst = kAofHeaderBytes + (bytes.size() - kAofHeaderBytes) / 3;
    bytes[headerAndFirst + kRecordHeaderBytes + 2] ^= 0x40;
    writeBytes(segment, bytes);
    try {
        Opened refused = open(directory, configFor(directory));
        CHECK(false);
    } catch (const RecoveryError& error) {
        CHECK(std::string(error.what()).find("corrupt") != std::string::npos);
        CHECK(std::string(error.what()).find("MINIREDIS_AOF_TRUNCATE_CORRUPT") != std::string::npos);
    }
    CHECK(readBytes(segment) == bytes); // nothing was changed by the refusal
    PersistenceConfig truncate = configFor(directory);
    truncate.truncateCorrupt = true;
    Opened forced = open(directory, truncate);
    CHECK(contents(*forced.engine) == (std::map<std::string, std::string>{{"a", "1"}}));
    CHECK(forced.report.corruptBytesDiscarded > 0);
}

void invalidOrIncompatibleSnapshotStopsStartup()
{
    const fs::path directory = freshDirectory("bad_snapshot");
    {
        Opened first = open(directory, configFor(directory));
        first.manager->start(*first.engine);
        first.engine->set("a", "1");
        first.manager->snapshotNow();
        first.manager->stop();
    }
    const fs::path snapshot = directory / "dump.mrdb";
    const std::string good = readBytes(snapshot);
    std::string damaged = good;
    damaged[damaged.size() / 2] ^= 0x01;
    writeBytes(snapshot, damaged);
    CHECK_THROWS_AS(open(directory, configFor(directory)), RecoveryError);
    std::string newer = good;
    newer[8] = 2;
    writeBytes(snapshot, newer);
    try {
        Opened refused = open(directory, configFor(directory));
        CHECK(false);
    } catch (const RecoveryError& error) {
        CHECK(std::string(error.what()).find("incompatible") != std::string::npos);
    }
    writeBytes(snapshot, "not a snapshot");
    CHECK_THROWS_AS(open(directory, configFor(directory)), RecoveryError);
    writeBytes(snapshot, good);
    Opened restored = open(directory, configFor(directory));
    CHECK(restored.engine->get("a") == std::optional<std::string>("1"));
}

void incompatibleAofStopsStartup()
{
    const fs::path directory = freshDirectory("bad_aof_version");
    std::string header = encodeAofHeader(1).substr(0, kAofHeaderBytes - 4);
    header[8] = 3;
    const std::uint32_t crc = crc32(header);
    for (int i = 0; i < 4; ++i) {
        header += static_cast<char>((crc >> (8 * i)) & 0xFFU);
    }
    writeBytes(directory / "appendonly.1.aof", header);
    try {
        Opened refused = open(directory, configFor(directory));
        CHECK(false);
    } catch (const RecoveryError& error) {
        CHECK(std::string(error.what()).find("incompatible") != std::string::npos);
    }
}

void keysExpiredDuringDowntimeAreDropped()
{
    const fs::path directory = freshDirectory("downtime");
    {
        Opened first = open(directory, configFor(directory));
        first.manager->start(*first.engine);
        first.engine->set("short", "x", 150ms);
        first.engine->set("long", "y", 60s);
        first.engine->set("snap", "z", 150ms);
        first.manager->stop();
    }
    std::this_thread::sleep_for(300ms);
    Opened second = open(directory, configFor(directory));
    CHECK(contents(*second.engine) == (std::map<std::string, std::string>{{"long", "y"}}));
    CHECK(second.report.expiredDropped == 2);

    // The same through a snapshot.
    const fs::path other = freshDirectory("downtime_snapshot");
    {
        Opened first = open(other, configFor(other));
        first.manager->start(*first.engine);
        first.engine->set("short", "x", 150ms);
        first.engine->set("long", "y", 60s);
        first.manager->snapshotNow();
        first.manager->stop();
    }
    std::this_thread::sleep_for(300ms);
    Opened third = open(other, configFor(other));
    CHECK(contents(*third.engine) == (std::map<std::string, std::string>{{"long", "y"}}));
    CHECK(third.report.expiredDropped == 1);
}

void duplicateRecordsAreSkipped()
{
    const fs::path directory = freshDirectory("duplicates");
    {
        Opened first = open(directory, configFor(directory));
        first.manager->start(*first.engine);
        (void)first.engine->incrementBy("n", 1);
        (void)first.engine->incrementBy("n", 1);
        first.manager->stop();
    }
    const fs::path segment = segments(directory).back();
    const std::string bytes = readBytes(segment);
    // The same records again, as a repeated write would leave them.
    writeBytes(segment, bytes + bytes.substr(kAofHeaderBytes));
    Opened second = open(directory, configFor(directory));
    CHECK(second.engine->get("n") == std::optional<std::string>("2"));
    CHECK(second.report.duplicatesSkipped == 2);
}

void interruptedSnapshotLeavesConsistentFiles()
{
    const fs::path directory = freshDirectory("interrupted");
    {
        Opened first = open(directory, configFor(directory));
        first.manager->start(*first.engine);
        first.engine->set("a", "1");
        first.manager->snapshotNow();
        first.engine->set("b", "2");
        first.manager->stop();
    }
    // A crash during the next snapshot: the temporary file is half written
    // and an already covered segment was not deleted yet.
    writeBytes(directory / "dump.mrdb.tmp", "MRDBSNP1 half");
    writeBytes(directory / "appendonly.1.aof", encodeAofHeader(1));
    Opened second = open(directory, configFor(directory));
    CHECK(contents(*second.engine) == (std::map<std::string, std::string>{{"a", "1"}, {"b", "2"}}));
    CHECK(second.report.temporaryFilesRemoved == 1);
    CHECK(!fs::exists(directory / "dump.mrdb.tmp"));
    CHECK(!fs::exists(directory / "appendonly.1.aof"));
}

void recoveryRespectsTheMemoryLimit()
{
    const fs::path directory = freshDirectory("memory");
    {
        Opened first = open(directory, configFor(directory, FsyncPolicy::No));
        first.manager->start(*first.engine);
        for (int i = 0; i < 200; ++i) {
            first.engine->set("key" + std::to_string(i), std::string(100, 'v'));
        }
        first.manager->stop();
    }
    try {
        Opened refused = open(directory, configFor(directory), std::size_t{4096});
        CHECK(false);
    } catch (const RecoveryError& error) {
        CHECK(std::string(error.what()).find("MINIREDIS_MAX_MEMORY") != std::string::npos);
    }
    Opened fits = open(directory, configFor(directory), std::size_t{1} << 20);
    CHECK(fits.engine->size() == 200);
    CHECK(fits.engine->maxMemory() == std::optional<std::size_t>(std::size_t{1} << 20));
}

void evictionsAreRecorded()
{
    const fs::path directory = freshDirectory("evictions");
    std::map<std::string, std::string> live;
    {
        Opened first = open(directory, configFor(directory, FsyncPolicy::No), std::size_t{8192});
        first.manager->start(*first.engine);
        for (int i = 0; i < 300; ++i) {
            first.engine->set("key" + std::to_string(i), std::string(50, 'v'));
        }
        CHECK(first.engine->stats().evictedKeys > 0);
        live = contents(*first.engine);
        first.manager->stop();
    }
    Opened second = open(directory, configFor(directory), std::size_t{8192});
    CHECK(contents(*second.engine) == live);
}

void snapshotCompactsTheLogAndKeepsRecency()
{
    const fs::path directory = freshDirectory("compaction");
    {
        Opened first = open(directory, configFor(directory, FsyncPolicy::No));
        first.manager->start(*first.engine);
        for (int round = 0; round < 50; ++round) {
            for (int i = 0; i < 20; ++i) {
                first.engine->set("key" + std::to_string(i), std::to_string(round));
            }
        }
        (void)first.engine->get("key0"); // most recently used
        first.manager->snapshotNow();
        CHECK(segments(directory).size() == 1); // only the new, current segment
        CHECK(first.manager->status().snapshots == 1);
        first.manager->stop();
    }
    Opened second = open(directory, configFor(directory), std::size_t{1} << 20);
    CHECK(second.engine->size() == 20);
    CHECK(second.engine->get("key7") == std::optional<std::string>("49"));
    CHECK(second.report.snapshotEntries == 20);
    // The least recently used key is evicted first after recovery too.
    second.engine->setMaxMemory(second.engine->memoryUsage() - 1);
    CHECK(!second.engine->exists("key1"));
    CHECK(second.engine->exists("key0"));
}

void concurrentWritesDuringSnapshotsAreAllKept()
{
    const fs::path directory = freshDirectory("concurrent");
    std::map<std::string, std::string> expected;
    {
        Opened first = open(directory, configFor(directory, FsyncPolicy::EverySecond));
        first.manager->start(*first.engine);
        std::atomic<bool> done{false};
        std::vector<std::thread> writers;
        for (int t = 0; t < 6; ++t) {
            writers.emplace_back([&, t] {
                for (int i = 0; i < 2000; ++i) {
                    const std::string key = "t" + std::to_string(t) + "k" + std::to_string(i % 300);
                    if (i % 7 == 0) {
                        (void)first.engine->remove(key);
                    } else if (i % 5 == 0) {
                        (void)first.engine->incrementBy("counter", 1);
                    } else {
                        first.engine->set(key, std::to_string(i));
                    }
                }
            });
        }
        std::thread snapshotter([&] {
            while (!done.load()) {
                first.manager->snapshotNow();
                std::this_thread::sleep_for(5ms);
            }
        });
        for (auto& writer : writers) {
            writer.join();
        }
        done = true;
        snapshotter.join();
        expected = contents(*first.engine);
        CHECK(first.manager->status().healthy);
        first.manager->stop();
    }
    Opened second = open(directory, configFor(directory));
    CHECK(contents(*second.engine) == expected);
    CHECK(second.engine->get("counter").has_value());
}

void directoryIsLocked()
{
    const fs::path directory = freshDirectory("lock");
    PersistenceManager first(configFor(directory));
    try {
        PersistenceManager second(configFor(directory));
        CHECK(false);
    } catch (const IoError& error) {
        CHECK(std::string(error.what()).find("in use") != std::string::npos);
    }
}

// --- Write gate and failures ----------------------------------------------

void diskFullRefusesWritesButKeepsReads()
{
    const fs::path directory = freshDirectory("disk_full");
    StorageEngine engine;
    miniredis::processor::CommandProcessor processor(engine);
    PersistenceConfig config = configFor(directory, FsyncPolicy::Always);
    config.snapshotOnShutdown = false;
    auto owned = std::make_unique<PersistenceManager>(config);
    PersistenceManager& manager = *owned;
    (void)manager.recover(engine, std::nullopt);
    manager.start(engine);
    processor.setWriteGate(&manager);

    CHECK(run(processor, "SET a 1").status == miniredis::processor::CommandStatus::SUCCESS);
    injectWriteFailureAfter(0);
    const auto failed = run(processor, "SET b 2");
    CHECK(failed.status == miniredis::processor::CommandStatus::ERROR);
    CHECK(failed.message.find("could not be persisted") != std::string::npos);
    const auto refused = run(processor, "SET c 3");
    injectWriteFailureAfter(-1);
    CHECK(refused.status == miniredis::processor::CommandStatus::ERROR);
    CHECK(refused.message.find("refused") != std::string::npos);
    CHECK(!engine.exists("c")); // refused before it ran
    CHECK(run(processor, "GET a").message == "1");
    CHECK(!manager.status().healthy);
    CHECK(manager.status().failure.find("No space left") != std::string::npos);
    processor.setWriteGate(nullptr);
    owned.reset(); // releases the directory lock

    // Only the acknowledged write is on disk, as a whole record.
    Opened reopened = open(directory, configFor(directory));
    CHECK(contents(*reopened.engine) == (std::map<std::string, std::string>{{"a", "1"}}));
    CHECK(reopened.report.tailBytesDiscarded == 0);
}

void alwaysPolicyAcknowledgesOnlySyncedWrites()
{
    const fs::path directory = freshDirectory("always");
    StorageEngine engine;
    miniredis::processor::CommandProcessor processor(engine);
    PersistenceManager manager(configFor(directory, FsyncPolicy::Always));
    (void)manager.recover(engine, std::nullopt);
    manager.start(engine);
    processor.setWriteGate(&manager);
    for (int i = 0; i < 20; ++i) {
        CHECK(run(processor, "SET k" + std::to_string(i) + " v").status ==
              miniredis::processor::CommandStatus::SUCCESS);
        const PersistenceStatus status = manager.status();
        CHECK(status.syncedSequence == status.lastSequence);
    }
    CHECK(run(processor, "MSET x 1 y 2").status == miniredis::processor::CommandStatus::SUCCESS);
    // A read is not journaled and changes nothing on disk.
    const std::uint64_t before = manager.status().lastSequence;
    CHECK(run(processor, "GET x").message == "1");
    CHECK(run(processor, "DELETE missing").message == "0");
    CHECK(manager.status().lastSequence == before);
    manager.stop();
    CHECK(run(processor, "SET late 1").status == miniredis::processor::CommandStatus::ERROR);
}

// syncAll forces every journaled write to disk now, whatever the policy (a
// migration target calls it before it confirms imported keys), and reports
// a failed or closed persistence instead of pretending.
void syncAllMakesEverythingDurableNow()
{
    for (const FsyncPolicy policy : {FsyncPolicy::No, FsyncPolicy::EverySecond}) {
        const fs::path directory = freshDirectory("sync_all");
        StorageEngine engine;
        PersistenceConfig config = configFor(directory, policy);
        config.snapshotOnShutdown = false;
        auto manager = std::make_unique<PersistenceManager>(config);
        (void)manager->recover(engine, std::nullopt);
        CHECK(manager->syncAll().has_value()); // not started yet
        manager->start(engine);
        CHECK(!manager->syncAll()); // nothing to sync
        for (int i = 0; i < 50; ++i) {
            engine.set("k" + std::to_string(i), "v");
        }
        const std::uint64_t last = manager->status().lastSequence;
        CHECK(last == 50);
        CHECK(!manager->syncAll());
        CHECK(manager->status().syncedSequence >= last);
        injectWriteFailureAfter(0);
        engine.set("broken", "v");
        CHECK(manager->syncAll().has_value()); // the write failed: not durable
        injectWriteFailureAfter(-1);
        manager->stop();
        CHECK(manager->syncAll().has_value()); // closed
    }
}

void configurationFromEnvironment()
{
    const auto parse = [](std::map<std::string, std::string> values) {
        return persistenceConfigFromEnvironment([values](const std::string& name) -> std::optional<std::string> {
            const auto it = values.find(name);
            return it == values.end() ? std::nullopt : std::optional<std::string>(it->second);
        });
    };
    const auto defaults = parse({});
    CHECK(defaults.config && !defaults.config->enabled);
    CHECK(defaults.config && defaults.config->fsync == FsyncPolicy::EverySecond);
    const auto set = parse({{"MINIREDIS_PERSISTENCE", "on"},
                            {"MINIREDIS_DATA_DIR", "/var/lib/miniredis"},
                            {"MINIREDIS_AOF_FSYNC", "always"},
                            {"MINIREDIS_SNAPSHOT_INTERVAL", "60"},
                            {"MINIREDIS_AOF_REWRITE_SIZE", "16mb"},
                            {"MINIREDIS_AOF_TRUNCATE_CORRUPT", "yes"}});
    CHECK(set.config.has_value());
    if (set.config) {
        CHECK(set.config->enabled);
        CHECK(set.config->dataDirectory == fs::path("/var/lib/miniredis"));
        CHECK(set.config->fsync == FsyncPolicy::Always);
        CHECK(set.config->snapshotInterval == 60s);
        CHECK(set.config->rewriteBytes == 16ULL * 1024 * 1024);
        CHECK(set.config->truncateCorrupt);
    }
    CHECK(!parse({{"MINIREDIS_PERSISTENCE", "maybe"}}).config);
    CHECK(!parse({{"MINIREDIS_AOF_FSYNC", "sometimes"}}).config);
    CHECK(!parse({{"MINIREDIS_SNAPSHOT_INTERVAL", "-1"}}).config);
    CHECK(!parse({{"MINIREDIS_AOF_REWRITE_SIZE", "12"}}).config);
    CHECK(!parse({{"MINIREDIS_DATA_DIR", ""}}).config);
    CHECK(parse({{"MINIREDIS_AOF_FSYNC", "No"}}).config->fsync == FsyncPolicy::No);
}

// --- Crash and restart of the real executables ------------------------------

std::string scratch(const std::string& name)
{
    return (fs::temp_directory_path() / ("miniredis_persistence_" + name)).string();
}

miniredis::testing::ChildProcess::Environment serverEnvironment(const fs::path& directory)
{
    return {{"PORT", "0"},
            {"MINIREDIS_TCP_PORT", "0"},
            {"MINIREDIS_RESP_PORT", "0"},
            {"MINIREDIS_PERSISTENCE", "on"},
            {"MINIREDIS_AOF_FSYNC", "always"},
            {"MINIREDIS_DATA_DIR", directory.string()}};
}

std::uint16_t portOf(const std::string& output, const std::string& prefix)
{
    return static_cast<std::uint16_t>(miniredis::testing::portAfter(output, prefix));
}

miniredis::client::Client respClient(std::uint16_t port)
{
    miniredis::client::ClientOptions options;
    options.operationTimeout = 10s;
    return miniredis::client::Client("127.0.0.1", port, options);
}

void tcpServerWritesSurviveAKill()
{
    const fs::path directory = freshDirectory("crash_tcp");
    const std::string output = scratch("crash_tcp.log");
    {
        miniredis::testing::ChildProcess process(MINIREDIS_TCP_SERVER_EXE, {}, serverEnvironment(directory), output);
        const std::string started = miniredis::testing::waitForOutput(output, "Press Ctrl+C to stop.");
        CHECK(started.find("Persistence: on") != std::string::npos);
        const std::uint16_t port = portOf(started, "RESP on ");
        CHECK(port != 0);
        if (port == 0) {
            return;
        }
        auto client = respClient(port);
        client.set("crash", std::string("binary\0value", 12));
        client.set("ttl", "x");
        (void)client.execute({"EXPIRE", "ttl", "300"});
        for (int i = 0; i < 100; ++i) {
            (void)client.execute({"INCR", "counter"});
        }
        process.kill(); // no shutdown, no final snapshot
        CHECK(process.wait(10s).has_value());
    }
    miniredis::testing::ChildProcess process(MINIREDIS_TCP_SERVER_EXE, {}, serverEnvironment(directory), output);
    const std::string started = miniredis::testing::waitForOutput(output, "Press Ctrl+C to stop.");
    CHECK(started.find("Recovered 3 keys") != std::string::npos);
    const std::uint16_t port = portOf(started, "RESP on ");
    if (port == 0) {
        CHECK(false);
        return;
    }
    auto client = respClient(port);
    CHECK(client.get("crash") == std::optional<std::string>(std::string("binary\0value", 12)));
    CHECK(client.get("counter") == std::optional<std::string>("100"));
    const auto ttl = client.execute({"TTL", "ttl"});
    CHECK(ttl.integer > 290 && ttl.integer <= 300);
    process.kill();
}

void cliWritesSurviveARestart()
{
    const fs::path directory = freshDirectory("crash_cli");
    const std::string input = scratch("cli_input.txt");
    const std::string output = scratch("cli.log");
    const miniredis::testing::ChildProcess::Environment environment{{"MINIREDIS_PERSISTENCE", "on"},
                                                                    {"MINIREDIS_DATA_DIR", directory.string()}};
    writeBytes(input, "SET a hello\nMSET b 1 c 2\nINCR b\nEXIT\n");
    {
        miniredis::testing::ChildProcess cli(MINIREDIS_CLI_EXE, {}, environment, output, input);
        CHECK(cli.wait(20s) == std::optional<int>(0));
    }
    writeBytes(input, "GET a\nGET b\nGET c\nEXIT\n");
    {
        miniredis::testing::ChildProcess cli(MINIREDIS_CLI_EXE, {}, environment, output, input);
        CHECK(cli.wait(20s) == std::optional<int>(0));
    }
    const std::string printed = miniredis::testing::readFile(output);
    CHECK(printed.find("miniredis> hello") != std::string::npos);
    CHECK(printed.find("miniredis> 2") != std::string::npos);
}

#ifdef MINIREDIS_SERVER_EXE
// Sends one HTTP/1.1 request and returns the whole response.
std::string http(std::uint16_t port, const std::string& method, const std::string& path, const std::string& body)
{
    miniredis::net::NetworkSession session;
    miniredis::net::Socket socket = miniredis::net::Socket::connectTo("127.0.0.1", port);
    socket.setReceiveTimeout(10'000);
    std::string request = method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n";
    if (!body.empty()) {
        request += "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
    }
    request += "\r\n" + body;
    (void)socket.sendAll(request);
    std::string response;
    char buffer[4096];
    for (;;) {
        const auto result = socket.receive(buffer, sizeof buffer);
        if (result.status != miniredis::net::IoStatus::Ok || result.bytes == 0) {
            break;
        }
        response.append(buffer, result.bytes);
    }
    return response;
}

void httpAndTcpShareTheDurableData()
{
    const fs::path directory = freshDirectory("crash_http");
    const std::string output = scratch("crash_http.log");
    {
        miniredis::testing::ChildProcess process(MINIREDIS_SERVER_EXE, {}, serverEnvironment(directory), output);
        const std::string started = miniredis::testing::waitForOutput(output, "Press Ctrl+C to stop.");
        const std::uint16_t httpPort = portOf(started, "listening on http://");
        const std::uint16_t respPort = portOf(started, "RESP protocol on ");
        CHECK(httpPort != 0 && respPort != 0);
        if (httpPort == 0 || respPort == 0) {
            return;
        }
        const std::string reply = http(httpPort, "POST", "/api/command", R"({"command":"SET fromhttp 42"})");
        CHECK(reply.find("200 OK") != std::string::npos);
        auto client = respClient(respPort);
        client.set("fromtcp", "7");
        const std::string health = http(httpPort, "GET", "/api/health", "");
        CHECK(health.find("\"persistence\"") != std::string::npos);
        process.kill();
        CHECK(process.wait(10s).has_value());
    }
    miniredis::testing::ChildProcess process(MINIREDIS_SERVER_EXE, {}, serverEnvironment(directory), output);
    const std::string started = miniredis::testing::waitForOutput(output, "Press Ctrl+C to stop.");
    const std::uint16_t httpPort = portOf(started, "listening on http://");
    const std::uint16_t respPort = portOf(started, "RESP protocol on ");
    if (httpPort == 0 || respPort == 0) {
        CHECK(false);
        return;
    }
    // Written over HTTP, read over TCP; and the other way round.
    auto client = respClient(respPort);
    CHECK(client.get("fromhttp") == std::optional<std::string>("42"));
    const std::string reply = http(httpPort, "POST", "/api/command", R"({"command":"GET fromtcp"})");
    CHECK(reply.find("\"7\"") != std::string::npos);
    process.kill();
}
#endif

} // namespace

int main()
{
    miniredis::testing::TestList tests = {
        {"CRC-32 matches the standard", crc32MatchesTheStandard},
        {"AOF records round-trip, binary-safe", aofRecordsRoundTripBinarySafe},
        {"every truncation of the last record is a torn tail", everyTruncationOfTheLastRecordIsATornTail},
        {"damaged records are detected", damagedRecordsAreDetected},
        {"snapshot format detects damage", snapshotFormatDetectsDamage},
        {"writes survive a restart", writesSurviveARestart},
        {"missing and empty files start empty", missingAndEmptyFilesStartEmpty},
        {"incomplete final record is discarded", incompleteFinalRecordIsDiscarded},
        {"corrupt middle record stops start-up", corruptMiddleRecordStopsStartup},
        {"invalid or incompatible snapshot stops start-up", invalidOrIncompatibleSnapshotStopsStartup},
        {"incompatible AOF stops start-up", incompatibleAofStopsStartup},
        {"keys expired during downtime are dropped", keysExpiredDuringDowntimeAreDropped},
        {"duplicate records are skipped", duplicateRecordsAreSkipped},
        {"interrupted snapshot leaves consistent files", interruptedSnapshotLeavesConsistentFiles},
        {"recovery respects the memory limit", recoveryRespectsTheMemoryLimit},
        {"evictions are recorded", evictionsAreRecorded},
        {"snapshot compacts the log and keeps recency", snapshotCompactsTheLogAndKeepsRecency},
        {"concurrent writes during snapshots are all kept", concurrentWritesDuringSnapshotsAreAllKept},
        {"data directory is locked", directoryIsLocked},
        {"disk full refuses writes but keeps reads", diskFullRefusesWritesButKeepsReads},
        {"always policy acknowledges only synced writes", alwaysPolicyAcknowledgesOnlySyncedWrites},
        {"syncAll makes everything durable now", syncAllMakesEverythingDurableNow},
        {"configuration from the environment", configurationFromEnvironment},
        {"TCP server writes survive a kill", tcpServerWritesSurviveAKill},
        {"CLI writes survive a restart", cliWritesSurviveARestart},
    };
#ifdef MINIREDIS_SERVER_EXE
    tests.push_back({"HTTP and TCP share the durable data across a kill", httpAndTcpShareTheDurableData});
#endif
    return miniredis::testing::runTests(tests);
}
