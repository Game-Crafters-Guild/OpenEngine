#include "FileSystem/SharedFileRead.h"

#include "FileSystem/Content/ContentSources.h"
#include "FileSystem/FileReadQueue.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/NoFileIoScope.h"
#include "FailedSave.h"
#include "Logger/Logger.h"
#include "Platform/Thread.h"
#include "PublishFileInternal.h"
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

namespace
{
// The most bytes one system read call asks for: Windows takes a 32-bit count.
constexpr uint64 kMaxReadChunkBytes = 64ull * 1024ull * 1024ull;
} // namespace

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
#ifdef __EMSCRIPTEN__
        m_Path = std::move(other.m_Path);
        m_Inode = other.m_Inode;
#endif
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

bool SharedFileReader::Open(const std::filesystem::path& path, HeldFileWait wait)
{
    assert(!FileSystem::NoFileIoScope::IsOn() && "SharedFileReader::Open opens a file inside a NoFileIoScope mark");
    Close();
    std::filesystem::path extendedPath;
    const std::filesystem::path& systemPath = FileSystem::SystemPathOf(path, extendedPath);
    // The long wait comes after the short one, so a replace in progress costs no more than before.
    const int longWaits = wait == HeldFileWait::AsARename ? FileSystem::kAttemptsOnAHeldFile - 1 : 0;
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
        if (attempt >= kOpenAttempts + longWaits || !IsSharedOpenFailureTransient(systemPath, GetLastError()))
        {
            return false;
        }
        if (attempt < kOpenAttempts)
            Platform::SleepPrecise(kOpenRetryDelay);
        else
            FileSystem::WaitForAHeldFile();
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
            std::min<uint64>(bytes - total, kMaxReadChunkBytes));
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

int64 SharedFileReader::ReadAt(uint64 offset, void* dst, uint64 bytes) const
{
    assert(!FileSystem::NoFileIoScope::IsOn() && "SharedFileReader::ReadAt reads a file inside a NoFileIoScope mark");
    if (!m_Handle)
    {
        return -1;
    }
    uint8* out = static_cast<uint8*>(dst);
    uint64 total = 0;
    while (total < bytes)
    {
        const DWORD chunk = static_cast<DWORD>(
            std::min<uint64>(bytes - total, kMaxReadChunkBytes));
        // The handle is synchronous (no FILE_FLAG_OVERLAPPED): the read starts at the OVERLAPPED offset, not at the
        // file position.
        OVERLAPPED at{};
        at.Offset = static_cast<DWORD>(offset + total);
        at.OffsetHigh = static_cast<DWORD>((offset + total) >> 32);
        DWORD got = 0;
        if (!::ReadFile(static_cast<HANDLE>(m_Handle), out + total, chunk, &got, &at))
        {
            if (GetLastError() == ERROR_HANDLE_EOF)
            {
                break;
            }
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

bool SharedFileReader::Open(const std::filesystem::path& path, HeldFileWait)
{
    assert(!FileSystem::NoFileIoScope::IsOn() && "SharedFileReader::Open opens a file inside a NoFileIoScope mark");
    Close();
#ifdef __EMSCRIPTEN__
    const int fd = FileSystem::OpenWholeFile(path);
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
#endif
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
#ifdef __EMSCRIPTEN__
    m_Path = path;
    m_Inode = st.st_ino;
#endif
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

#ifdef __EMSCRIPTEN__
bool SharedFileReader::IsReplaced() const
{
    // A name that is gone is no replacement: the storage itself refuses or gives the bytes of a removed file.
    struct stat named{};
    return ::stat(m_Path.c_str(), &named) == 0 && static_cast<uint64>(named.st_ino) != m_Inode;
}
#endif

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
            std::min<uint64>(bytes - total, kMaxReadChunkBytes));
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
#ifdef __EMSCRIPTEN__
    if (IsReplaced())
        return -1;
#endif
    if (m_RecordId != 0)
    {
        RecordFileBytes(m_RecordId, total);
    }
    return static_cast<int64>(total);
}

int64 SharedFileReader::ReadAt(uint64 offset, void* dst, uint64 bytes) const
{
    assert(!FileSystem::NoFileIoScope::IsOn() && "SharedFileReader::ReadAt reads a file inside a NoFileIoScope mark");
    if (m_Fd < 0)
    {
        return -1;
    }
    uint8* out = static_cast<uint8*>(dst);
    uint64 total = 0;
    while (total < bytes)
    {
        const size_t chunk = static_cast<size_t>(
            std::min<uint64>(bytes - total, kMaxReadChunkBytes));
        const ssize_t got = ::pread(m_Fd, out + total, chunk, static_cast<off_t>(offset + total));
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
#ifdef __EMSCRIPTEN__
    if (IsReplaced())
        return -1;
#endif
    if (m_RecordId != 0)
    {
        RecordFileBytes(m_RecordId, total);
    }
    return static_cast<int64>(total);
}

#endif

namespace
{
using FileSystem::ContentSources;

// The whole file at `path` from the game's mounted content (FileSystem::MountedContent) into `outBytes`. Outside
// and Missing leave the read to the disk, and a miss there logs nothing (callers probe with these readers); a read
// that Failed logs its error and leaves `outBytes` empty.
ContentSources::Read ReadMountedFile(const std::filesystem::path& path, ByteBuffer& outBytes)
{
    FileSystem::FileFacts facts;
    std::string error;
    const ContentSources::Read read =
        FileSystem::MountedContent().ReadRange(path, 0, FileSystem::FileRead::kToEnd, outBytes, facts, error);
    if (read == ContentSources::Read::Failed)
    {
        Logger::Log::Error("Game content: {}", error);
        outBytes = ByteBuffer();
    }
    return read;
}

// Size is a snapshot; the read is authoritative: an in-place writer can still shrink or grow the file. Where a replaced
// file refuses the read (the web, see the header), the next open gets the new one.
bool ReadDiskBytes(const std::filesystem::path& path, ByteBuffer& outBytes)
{
    for (int opens = 0; opens < kOpensOfARead; ++opens)
    {
        SharedFileReader reader(path);
        const int64 size = reader.IsOpen() ? reader.Size() : -1;
        if (size <= 0)
            return size == 0;

        ByteBuffer bytes(static_cast<size_t>(size));
        const int64 got = reader.Read(bytes.Data(), static_cast<uint64>(size));
        if (got < 0)
            continue;
        bytes.Truncate(static_cast<size_t>(got));
        outBytes = std::move(bytes);
        return true;
    }
    return false;
}

bool ReadDiskText(const std::filesystem::path& path, String& outText, HeldFileWait wait)
{
    for (int opens = 0; opens < kOpensOfARead; ++opens)
    {
        outText.clear();
        SharedFileReader reader;
        const int64 size = reader.Open(path, wait) ? reader.Size() : -1;
        if (size <= 0)
            return size == 0;

        outText.resize(static_cast<size_t>(size));
        const int64 got = reader.Read(outText.data(), static_cast<uint64>(size));
        if (got < 0)
            continue;
        outText.resize(static_cast<size_t>(got));
        return true;
    }
    outText.clear();
    return false;
}

bool ReadText(const std::filesystem::path& path, String& outText, HeldFileWait wait)
{
    outText.clear();
    ByteBuffer bytes;
    const ContentSources::Read mounted = ReadMountedFile(path, bytes);
    if (mounted == ContentSources::Read::Done)
        outText.assign(reinterpret_cast<const char*>(bytes.Data()), bytes.Size());
    if (mounted == ContentSources::Read::Done || mounted == ContentSources::Read::Failed)
        return mounted == ContentSources::Read::Done;
    return ReadDiskText(path, outText, wait);
}
} // namespace

bool ReadFileBytesShared(const std::filesystem::path& path, ByteBuffer& outBytes)
{
    outBytes = ByteBuffer();
    const ContentSources::Read mounted = ReadMountedFile(path, outBytes);
    if (mounted == ContentSources::Read::Done || mounted == ContentSources::Read::Failed)
        return mounted == ContentSources::Read::Done;
    return ReadDiskBytes(path, outBytes);
}

bool ReadFileTextShared(const std::filesystem::path& path, String& outText)
{
    return ReadText(path, outText, HeldFileWait::Moment);
}

OptionalFileRead ReadOptionalFileText(const std::filesystem::path& path, String& outText, HeldFileWait wait)
{
    if (ReadText(path, outText, wait))
        return OptionalFileRead::Whole;
    // The read comes first, so a file that comes back in it, or that appears after it, is never told as absent.
    const bool isThere = FileSystem::MountedContent().Find(path) == ContentSources::Found::Archive ||
                         FileSystem::IsNameTaken(path);
    return isThere ? OptionalFileRead::Unreadable : OptionalFileRead::Absent;
}

} // namespace GameEngine
