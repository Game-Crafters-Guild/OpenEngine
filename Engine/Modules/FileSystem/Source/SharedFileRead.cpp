#include "FileSystem/SharedFileRead.h"

#include "FileSystem/FileSystem.h"
#include "FileSystem/NoFileIoScope.h"
#include "Platform/Thread.h"
#include "SharedFileReadInternal.h"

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
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#endif

#include <algorithm>
#include <cassert>
#include <chrono>
#include <utility>

namespace GameEngine
{

#ifdef _WIN32
namespace
{
constexpr int kOpenAttempts = 5;
constexpr std::chrono::milliseconds kOpenRetryDelay{2};
} // namespace
#endif

SharedFileReader::SharedFileReader(const std::filesystem::path& path)
{
    Open(path);
}

SharedFileReader::~SharedFileReader()
{
    Close();
}

SharedFileReader::SharedFileReader(SharedFileReader&& other) noexcept
{
    *this = std::move(other);
}

SharedFileReader& SharedFileReader::operator=(SharedFileReader&& other) noexcept
{
    if (this != &other)
    {
        Close();
#ifdef _WIN32
        m_Handle = other.m_Handle;
        other.m_Handle = nullptr;
#else
        m_Fd = other.m_Fd;
        other.m_Fd = -1;
#endif
        m_RecordId = std::exchange(other.m_RecordId, 0);
    }
    return *this;
}

#ifdef _WIN32

bool IsSharedOpenFailureTransient(const std::filesystem::path& path, uint32 error)
{
    // A replace in progress holds the file without read sharing or leaves it
    // pending delete for a moment; a missing file cannot clear by waiting.
    if (error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED)
    {
        return false;
    }
    // A directory also reports access denied, and waiting cannot change it.
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool SharedFileReader::Open(const std::filesystem::path& path)
{
    assert(!FileSystem::NoFileIoScope::IsOn() && "SharedFileReader::Open opens a file inside a NoFileIoScope mark");
    Close();
    std::filesystem::path extendedPath;
    const std::filesystem::path& systemPath = FileSystem::SystemPathOf(path, extendedPath);
    for (int attempt = 1;; ++attempt)
    {
        HANDLE h = CreateFileW(
            systemPath.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (h != INVALID_HANDLE_VALUE)
        {
            m_Handle = h;
            m_RecordId = RecordFileOpen(path);
            return true;
        }
        if (attempt >= kOpenAttempts || !IsSharedOpenFailureTransient(systemPath, GetLastError()))
        {
            return false;
        }
        Platform::SleepPrecise(kOpenRetryDelay);
    }
}

void SharedFileReader::Close()
{
    if (m_Handle)
    {
        CloseHandle(static_cast<HANDLE>(m_Handle));
        m_Handle = nullptr;
    }
    m_RecordId = 0;
}

bool SharedFileReader::IsOpen() const
{
    return m_Handle != nullptr;
}

int64 SharedFileReader::Size() const
{
    if (!m_Handle)
    {
        return -1;
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(static_cast<HANDLE>(m_Handle), &size))
    {
        return -1;
    }
    return static_cast<int64>(size.QuadPart);
}

std::optional<FileSystem::FileFacts> SharedFileReader::Facts() const
{
    if (!m_Handle)
    {
        return std::nullopt;
    }
    return FileFactsOfHandle(m_Handle);
}

bool SharedFileReader::SeekTo(uint64 offset)
{
    if (!m_Handle)
    {
        return false;
    }
    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(offset);
    return SetFilePointerEx(static_cast<HANDLE>(m_Handle), pos, nullptr, FILE_BEGIN) != 0;
}

int64 SharedFileReader::Read(void* dst, uint64 bytes)
{
    if (!m_Handle)
    {
        return -1;
    }
    uint8* out = static_cast<uint8*>(dst);
    uint64 total = 0;
    while (total < bytes)
    {
        const DWORD chunk = static_cast<DWORD>(
            std::min<uint64>(bytes - total, 64ull * 1024ull * 1024ull));
        DWORD got = 0;
        if (!::ReadFile(static_cast<HANDLE>(m_Handle), out + total, chunk, &got, nullptr))
        {
            return -1;
        }
        if (got == 0)
        {
            break; // EOF
        }
        total += got;
    }
    if (m_RecordId != 0)
    {
        RecordFileBytes(m_RecordId, total);
    }
    return static_cast<int64>(total);
}

#else // POSIX

bool SharedFileReader::Open(const std::filesystem::path& path)
{
    assert(!FileSystem::NoFileIoScope::IsOn() && "SharedFileReader::Open opens a file inside a NoFileIoScope mark");
    Close();
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
    {
        return false;
    }
    struct stat st{};
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
    {
        ::close(fd);
        return false;
    }
    m_Fd = fd;
    m_RecordId = RecordFileOpen(path);
    return true;
}

void SharedFileReader::Close()
{
    if (m_Fd >= 0)
    {
        ::close(m_Fd);
        m_Fd = -1;
    }
    m_RecordId = 0;
}

bool SharedFileReader::IsOpen() const
{
    return m_Fd >= 0;
}

int64 SharedFileReader::Size() const
{
    if (m_Fd < 0)
    {
        return -1;
    }
    struct stat st{};
    if (fstat(m_Fd, &st) != 0)
    {
        return -1;
    }
    return static_cast<int64>(st.st_size);
}

std::optional<FileSystem::FileFacts> SharedFileReader::Facts() const
{
    struct stat status{};
    if (m_Fd < 0 || fstat(m_Fd, &status) != 0)
    {
        return std::nullopt;
    }
    return FileFactsOf(status);
}

bool SharedFileReader::SeekTo(uint64 offset)
{
    if (m_Fd < 0)
    {
        return false;
    }
    return ::lseek(m_Fd, static_cast<off_t>(offset), SEEK_SET) >= 0;
}

int64 SharedFileReader::Read(void* dst, uint64 bytes)
{
    if (m_Fd < 0)
    {
        return -1;
    }
    uint8* out = static_cast<uint8*>(dst);
    uint64 total = 0;
    while (total < bytes)
    {
        const size_t chunk = static_cast<size_t>(
            std::min<uint64>(bytes - total, 64ull * 1024ull * 1024ull));
        const ssize_t got = ::read(m_Fd, out + total, chunk);
        if (got < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return -1;
        }
        if (got == 0)
        {
            break; // EOF
        }
        total += static_cast<uint64>(got);
    }
    if (m_RecordId != 0)
    {
        RecordFileBytes(m_RecordId, total);
    }
    return static_cast<int64>(total);
}

#endif

// Size is a snapshot; the read is authoritative. A file replaced while we
// hold the handle keeps serving the displaced bytes (see header contract),
// but an in-place writer can still shrink or grow it under us.
bool ReadFileBytesShared(const std::filesystem::path& path, ByteBuffer& outBytes)
{
    outBytes = ByteBuffer();

    SharedFileReader reader(path);
    const int64 size = reader.IsOpen() ? reader.Size() : -1;
    if (size <= 0)
    {
        return size == 0;
    }

    ByteBuffer bytes(static_cast<size_t>(size));
    const int64 got = reader.Read(bytes.Data(), static_cast<uint64>(size));
    if (got < 0)
    {
        return false;
    }
    bytes.Truncate(static_cast<size_t>(got));
    outBytes = std::move(bytes);
    return true;
}

bool ReadFileTextShared(const std::filesystem::path& path, String& outText)
{
    outText.clear();

    SharedFileReader reader(path);
    const int64 size = reader.IsOpen() ? reader.Size() : -1;
    if (size <= 0)
    {
        return size == 0;
    }

    outText.resize(static_cast<size_t>(size));
    const int64 got = reader.Read(outText.data(), static_cast<uint64>(size));
    if (got < 0)
    {
        outText.clear();
        return false;
    }
    outText.resize(static_cast<size_t>(got));
    return true;
}

} // namespace GameEngine
