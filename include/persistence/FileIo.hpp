#pragma once

// Low-level file operations for persistence, with the guarantees the
// append-only file and snapshots need and that iostreams do not give:
//
//   - write() reports every failure (including a short write) as an
//     exception carrying the operating system's message, e.g. "No space
//     left on device";
//   - sync() forces data to stable storage (fsync / FlushFileBuffers);
//   - replaceFile() atomically replaces a file with another (rename /
//     MoveFileEx with MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
//   - syncDirectory() makes a rename or a new file durable (POSIX; a no-op
//     on Windows, where NTFS journals the directory change itself);
//   - DirectoryLock keeps a second process away from the same data.
//
// Also a CRC-32 (IEEE 802.3, as zlib) for record and snapshot checksums.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>

namespace miniredis::persistence {

// A file operation failed. what() names the operation and the file.
class IoError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

[[nodiscard]] std::uint32_t crc32(std::string_view data, std::uint32_t previous = 0) noexcept;

class File {
public:
    enum class Mode {
        Read,     // existing file, read only
        Append,   // create if missing; writes go to the end
        Truncate, // create or empty; write from the start
    };

    File() = default;
    File(const std::filesystem::path& path, Mode mode);
    ~File();

    File(File&& other) noexcept;
    File& operator=(File&& other) noexcept;
    File(const File&) = delete;
    File& operator=(const File&) = delete;

    [[nodiscard]] bool isOpen() const noexcept;
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

    // Writes every byte or throws IoError.
    void write(std::string_view data);
    // Reads the whole file from the start.
    [[nodiscard]] std::string readAll();
    void sync();
    void truncate(std::uint64_t size);
    [[nodiscard]] std::uint64_t size() const;
    void close() noexcept;

private:
#ifdef _WIN32
    void* handle_ = nullptr;
#else
    int fd_ = -1;
#endif
    std::filesystem::path path_;
};

// Atomically replaces `target` with `source` (both in the same directory).
void replaceFile(const std::filesystem::path& source, const std::filesystem::path& target);
void syncDirectory(const std::filesystem::path& directory);

// An exclusive lock on <directory>/LOCK, held until destruction. Throws
// IoError if another process (or another lock in this one) holds it.
class DirectoryLock {
public:
    explicit DirectoryLock(const std::filesystem::path& directory);
    ~DirectoryLock();
    DirectoryLock(const DirectoryLock&) = delete;
    DirectoryLock& operator=(const DirectoryLock&) = delete;

private:
#ifdef _WIN32
    void* handle_ = nullptr;
#else
    int fd_ = -1;
#endif
};

// Test support: after `bytes` more bytes have been written through File
// (process-wide), every write fails as if the disk were full. A negative
// value (the default) disables the injection.
void injectWriteFailureAfter(std::int64_t bytes) noexcept;

} // namespace miniredis::persistence
