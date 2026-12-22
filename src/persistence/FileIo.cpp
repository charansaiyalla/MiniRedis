#include "persistence/FileIo.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <system_error>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace miniredis::persistence {

namespace {

std::atomic<std::int64_t> g_writeBudget{-1};

std::string systemMessage(int code)
{
    return std::system_category().message(code);
}

[[noreturn]] void fail(const std::string& operation, const std::filesystem::path& path, int code)
{
    throw IoError(operation + " " + path.string() + ": " + systemMessage(code));
}

#ifdef _WIN32
int lastError()
{
    return static_cast<int>(GetLastError());
}
HANDLE asHandle(void* handle)
{
    return static_cast<HANDLE>(handle);
}
#else
int lastError()
{
    return errno;
}
#endif

// Consumes the injected write budget; true if this write must fail.
bool injectedFailure(std::size_t size)
{
    std::int64_t budget = g_writeBudget.load();
    while (budget >= 0) {
        const auto wanted = static_cast<std::int64_t>(size);
        if (budget < wanted) {
            return true;
        }
        if (g_writeBudget.compare_exchange_weak(budget, budget - wanted)) {
            return false;
        }
    }
    return false;
}

const std::array<std::uint32_t, 256>& crcTable()
{
    static const std::array<std::uint32_t, 256> table = [] {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int bit = 0; bit < 8; ++bit) {
                c = (c & 1U) != 0 ? 0xEDB88320U ^ (c >> 1) : c >> 1;
            }
            t[i] = c;
        }
        return t;
    }();
    return table;
}

} // namespace

std::uint32_t crc32(std::string_view data, std::uint32_t previous) noexcept
{
    const auto& table = crcTable();
    std::uint32_t c = previous ^ 0xFFFFFFFFU;
    for (const char ch : data) {
        c = table[(c ^ static_cast<unsigned char>(ch)) & 0xFFU] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFU;
}

void injectWriteFailureAfter(std::int64_t bytes) noexcept
{
    g_writeBudget.store(bytes);
}

File::File(const std::filesystem::path& path, Mode mode) : path_(path)
{
#ifdef _WIN32
    const DWORD access = mode == Mode::Read ? GENERIC_READ : (GENERIC_READ | GENERIC_WRITE);
    const DWORD disposition = mode == Mode::Read ? OPEN_EXISTING : (mode == Mode::Append ? OPEN_ALWAYS : CREATE_ALWAYS);
    HANDLE handle = CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, disposition,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        fail("cannot open", path, lastError());
    }
    if (mode == Mode::Append) {
        LARGE_INTEGER zero{};
        SetFilePointerEx(handle, zero, nullptr, FILE_END);
    }
    handle_ = handle;
#else
    const int flags = mode == Mode::Read ? O_RDONLY
                                         : (O_RDWR | O_CREAT | (mode == Mode::Append ? O_APPEND : O_TRUNC));
    fd_ = ::open(path.c_str(), flags | O_CLOEXEC, 0600);
    if (fd_ < 0) {
        fail("cannot open", path, lastError());
    }
#endif
}

File::~File()
{
    close();
}

File::File(File&& other) noexcept : path_(std::move(other.path_))
{
#ifdef _WIN32
    handle_ = std::exchange(other.handle_, nullptr);
#else
    fd_ = std::exchange(other.fd_, -1);
#endif
}

File& File::operator=(File&& other) noexcept
{
    if (this != &other) {
        close();
        path_ = std::move(other.path_);
#ifdef _WIN32
        handle_ = std::exchange(other.handle_, nullptr);
#else
        fd_ = std::exchange(other.fd_, -1);
#endif
    }
    return *this;
}

bool File::isOpen() const noexcept
{
#ifdef _WIN32
    return handle_ != nullptr;
#else
    return fd_ >= 0;
#endif
}

void File::write(std::string_view data)
{
    if (injectedFailure(data.size())) {
        throw IoError("cannot write " + path_.string() + ": No space left on device (injected for testing)");
    }
    while (!data.empty()) {
#ifdef _WIN32
        const DWORD chunk = data.size() > 0x40000000U ? 0x40000000U : static_cast<DWORD>(data.size());
        DWORD written = 0;
        if (WriteFile(asHandle(handle_), data.data(), chunk, &written, nullptr) == 0) {
            fail("cannot write", path_, lastError());
        }
#else
        const ssize_t result = ::write(fd_, data.data(), data.size());
        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }
            fail("cannot write", path_, lastError());
        }
        const auto written = static_cast<std::size_t>(result);
#endif
        if (written == 0) {
            throw IoError("cannot write " + path_.string() + ": no progress (disk full?)");
        }
        data.remove_prefix(written);
    }
}

std::string File::readAll()
{
    std::string content;
#ifdef _WIN32
    LARGE_INTEGER zero{};
    SetFilePointerEx(asHandle(handle_), zero, nullptr, FILE_BEGIN);
#else
    ::lseek(fd_, 0, SEEK_SET);
#endif
    std::array<char, 64 * 1024> buffer{};
    for (;;) {
#ifdef _WIN32
        DWORD got = 0;
        if (ReadFile(asHandle(handle_), buffer.data(), static_cast<DWORD>(buffer.size()), &got, nullptr) == 0) {
            fail("cannot read", path_, lastError());
        }
        const std::size_t count = got;
#else
        const ssize_t got = ::read(fd_, buffer.data(), buffer.size());
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            fail("cannot read", path_, lastError());
        }
        const auto count = static_cast<std::size_t>(got);
#endif
        if (count == 0) {
            break;
        }
        content.append(buffer.data(), count);
    }
    return content;
}

void File::sync()
{
#ifdef _WIN32
    if (FlushFileBuffers(asHandle(handle_)) == 0) {
        fail("cannot sync", path_, lastError());
    }
#else
    if (::fsync(fd_) != 0) {
        fail("cannot sync", path_, lastError());
    }
#endif
}

void File::truncate(std::uint64_t size)
{
#ifdef _WIN32
    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(size);
    if (SetFilePointerEx(asHandle(handle_), position, nullptr, FILE_BEGIN) == 0 ||
        SetEndOfFile(asHandle(handle_)) == 0) {
        fail("cannot truncate", path_, lastError());
    }
    LARGE_INTEGER zero{};
    SetFilePointerEx(asHandle(handle_), zero, nullptr, FILE_END);
#else
    if (::ftruncate(fd_, static_cast<off_t>(size)) != 0) {
        fail("cannot truncate", path_, lastError());
    }
#endif
}

std::uint64_t File::size() const
{
#ifdef _WIN32
    LARGE_INTEGER size{};
    if (GetFileSizeEx(asHandle(handle_), &size) == 0) {
        fail("cannot stat", path_, lastError());
    }
    return static_cast<std::uint64_t>(size.QuadPart);
#else
    struct stat info{};
    if (::fstat(fd_, &info) != 0) {
        fail("cannot stat", path_, lastError());
    }
    return static_cast<std::uint64_t>(info.st_size);
#endif
}

void File::close() noexcept
{
#ifdef _WIN32
    if (handle_ != nullptr) {
        CloseHandle(asHandle(handle_));
        handle_ = nullptr;
    }
#else
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
#endif
}

void replaceFile(const std::filesystem::path& source, const std::filesystem::path& target)
{
#ifdef _WIN32
    if (MoveFileExW(source.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
        fail("cannot rename " + source.string() + " to", target, lastError());
    }
#else
    if (::rename(source.c_str(), target.c_str()) != 0) {
        fail("cannot rename " + source.string() + " to", target, lastError());
    }
#endif
}

void syncDirectory([[maybe_unused]] const std::filesystem::path& directory)
{
#ifndef _WIN32
    const int fd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        fail("cannot open directory", directory, lastError());
    }
    const int result = ::fsync(fd);
    const int code = errno;
    ::close(fd);
    if (result != 0) {
        fail("cannot sync directory", directory, code);
    }
#endif
}

DirectoryLock::DirectoryLock(const std::filesystem::path& directory)
{
    const std::filesystem::path path = directory / "LOCK";
#ifdef _WIN32
    // No sharing: a second open, from any process, fails until this closes.
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const int code = lastError();
        if (code == ERROR_SHARING_VIOLATION) {
            throw IoError("data directory " + directory.string() + " is in use by another MiniRedis process");
        }
        fail("cannot lock", path, code);
    }
    handle_ = handle;
#else
    fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd_ < 0) {
        fail("cannot open", path, lastError());
    }
    if (::flock(fd_, LOCK_EX | LOCK_NB) != 0) {
        const int code = errno;
        ::close(fd_);
        fd_ = -1;
        if (code == EWOULDBLOCK) {
            throw IoError("data directory " + directory.string() + " is in use by another MiniRedis process");
        }
        fail("cannot lock", path, code);
    }
#endif
}

DirectoryLock::~DirectoryLock()
{
#ifdef _WIN32
    if (handle_ != nullptr) {
        CloseHandle(asHandle(handle_));
    }
#else
    if (fd_ >= 0) {
        ::close(fd_); // releases the flock
    }
#endif
}

} // namespace miniredis::persistence
