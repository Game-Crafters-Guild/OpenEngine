#include "FileSystem/FileIdentity.h"

#include "FileSystem/FileSystem.h"
#include "FileSystem/NoFileIoScope.h"
#include "FailedSave.h"
#include "SharedFileReadInternal.h"

#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdio>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/stat.h>
#endif

namespace GameEngine
{

std::string FileIdentity::ToString() const
{
    if (!Valid)
        return {};
#ifdef _WIN32
    char buf[64]{};
    std::snprintf(buf, sizeof(buf), "%08X-%016llX", static_cast<unsigned>(Volume),
                  static_cast<unsigned long long>(Index));
    return std::string(buf);
#else
    return std::to_string(Volume) + "-" + std::to_string(Index);
#endif
}

namespace
{

#ifdef _WIN32
FileIdentity IdentityOf(const BY_HANDLE_FILE_INFORMATION& info)
{
    FileIdentity identity;
    identity.Volume = info.dwVolumeSerialNumber;
    identity.Index = (static_cast<uint64>(info.nFileIndexHigh) << 32) | static_cast<uint64>(info.nFileIndexLow);
    identity.Valid = true;
    return identity;
}
#else
FileIdentity IdentityOf(const struct stat& status)
{
    FileIdentity identity;
    identity.Volume = static_cast<uint64>(status.st_dev);
    identity.Index = static_cast<uint64>(status.st_ino);
    identity.Valid = true;
    return identity;
}

// The write time as std::filesystem::last_write_time gives it: its clock can have another epoch than the system clock.
std::filesystem::file_time_type WriteTimeOf(const struct stat& status)
{
#ifdef __APPLE__
    const timespec& written = status.st_mtimespec;
#else
    const timespec& written = status.st_mtim;
#endif
    const std::chrono::sys_time<std::chrono::nanoseconds> writtenAt{std::chrono::seconds(written.tv_sec) +
                                                                    std::chrono::nanoseconds(written.tv_nsec)};
    return std::chrono::time_point_cast<std::filesystem::file_time_type::duration>(
        std::chrono::file_clock::from_sys(writtenAt));
}
#endif

} // namespace

FileIdentity ReadFileIdentity(const std::filesystem::path& path)
{
    assert(!FileSystem::NoFileIoScope::IsOn() && "ReadFileIdentity opens a file inside a NoFileIoScope mark");
#ifdef _WIN32
    std::filesystem::path extendedPath;
    HANDLE h = CreateFileW(
        FileSystem::SystemPathOf(path, extendedPath).c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return {};

    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok = GetFileInformationByHandle(h, &info) != 0;
    CloseHandle(h);
    if (!ok)
        return {};
    return IdentityOf(info);
#else
    struct stat st;
    if (stat(path.c_str(), &st) != 0)
        return {};
    return IdentityOf(st);
#endif
}

#ifdef _WIN32

namespace
{

std::optional<FileSystem::FileFacts> FileFactsOf(const BY_HANDLE_FILE_INFORMATION& info)
{
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        return std::nullopt;
    FileSystem::FileFacts facts;
    facts.Size = static_cast<int64_t>((static_cast<uint64>(info.nFileSizeHigh) << 32) |
                                      static_cast<uint64>(info.nFileSizeLow));
    // The ticks of std::filesystem::last_write_time: on Windows its clock counts FILETIME ticks.
    facts.WriteTime = static_cast<int64_t>((static_cast<uint64>(info.ftLastWriteTime.dwHighDateTime) << 32) |
                                           static_cast<uint64>(info.ftLastWriteTime.dwLowDateTime));
    facts.Id = IdentityOf(info).ToString();
    return facts;
}

} // namespace

std::optional<FileSystem::FileFacts> FileFactsOfHandle(void* handle)
{
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileInformationByHandle(static_cast<HANDLE>(handle), &info) == 0)
        return std::nullopt;
    return FileFactsOf(info);
}

#else

std::optional<FileSystem::FileFacts> FileFactsOf(const struct stat& status)
{
    if (!S_ISREG(status.st_mode))
        return std::nullopt;
    FileSystem::FileFacts facts;
    facts.Size = static_cast<int64_t>(status.st_size);
    facts.WriteTime = static_cast<int64_t>(WriteTimeOf(status).time_since_epoch().count());
    facts.Id = IdentityOf(status).ToString();
    return facts;
}

#endif

} // namespace GameEngine

namespace GameEngine::FileSystem
{

std::optional<FileFacts> ReadFileFacts(const std::filesystem::path& path)
{
    assert(!NoFileIoScope::IsOn() && "ReadFileFacts reads a file's facts inside a NoFileIoScope mark");
#ifdef _WIN32
    std::filesystem::path extendedPath;
    HANDLE handle = CreateFileW(SystemPathOf(path, extendedPath).c_str(), FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return std::nullopt;
    // The handle closes before the conversion, because the conversion allocates and can throw.
    BY_HANDLE_FILE_INFORMATION info{};
    const bool read = GetFileInformationByHandle(handle, &info) != 0;
    CloseHandle(handle);
    if (!read)
        return std::nullopt;
    return FileFactsOf(info);
#else
    struct stat status{};
#ifdef __EMSCRIPTEN__
    const int failed = StatWholeFile(path, status);
#else
    const int failed = ::stat(path.c_str(), &status);
#endif
    if (failed != 0)
        return std::nullopt;
    return FileFactsOf(status);
#endif
}

namespace
{
// The identity of the item at `path`; a link gives its own, not the one of its target. Invalid when no item opens, and
// when the file system has no index for the item: it gives 0 or FILE_INVALID_FILE_ID (all ones) for every one then.
FileIdentity IdentityOfEntry(const std::filesystem::path& path)
{
    const auto withIndex = [](FileIdentity identity)
    {
        identity.Valid = identity.Index != 0 && identity.Index != ~uint64{0};
        return identity;
    };
#ifdef _WIN32
    std::filesystem::path extendedPath;
    const HANDLE handle = CreateFileW(SystemPathOf(path, extendedPath).c_str(), FILE_READ_ATTRIBUTES,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return {};
    BY_HANDLE_FILE_INFORMATION info{};
    const bool read = GetFileInformationByHandle(handle, &info) != 0;
    CloseHandle(handle);
    return read ? withIndex(IdentityOf(info)) : FileIdentity{};
#else
    struct stat status{};
    return ::lstat(path.c_str(), &status) == 0 ? withIndex(IdentityOf(status)) : FileIdentity{};
#endif
}
} // namespace

bool IsSameItem(const std::filesystem::path& first, const std::filesystem::path& second)
{
    assert(!NoFileIoScope::IsOn() && "IsSameItem reads the disk inside a NoFileIoScope mark");
#ifdef _WIN32
    std::filesystem::path extendedFirst;
    std::filesystem::path extendedSecond;
    std::error_code error;
    return std::filesystem::equivalent(SystemPathOf(first, extendedFirst), SystemPathOf(second, extendedSecond), error);
#else
    // Not std::filesystem::equivalent: on macOS it is noexcept and allocates, so without memory it ends the program.
    const FileIdentity item = ReadFileIdentity(first);
    return item.Valid && item == ReadFileIdentity(second);
#endif
}

bool RenameWouldReplace(const std::filesystem::path& from, const std::filesystem::path& to)
{
    assert(!NoFileIoScope::IsOn() && "RenameWouldReplace reads the disk inside a NoFileIoScope mark");
    if (from == to || !IsNameTaken(to))
        return false;
    const FileIdentity item = IdentityOfEntry(from);
    return !item.Valid || item != IdentityOfEntry(to);
}

#ifndef _WIN32
std::optional<std::filesystem::file_time_type> ReadRegularFileWriteTime(const char* path, std::error_code& error)
{
    assert(!NoFileIoScope::IsOn() && "ReadRegularFileWriteTime reads a file's facts inside a NoFileIoScope mark");
    error.clear();
    struct stat status{};
    if (::stat(path, &status) != 0)
    {
        error.assign(errno, std::generic_category());
        return std::nullopt;
    }
    if (!S_ISREG(status.st_mode))
        return std::nullopt;
    return WriteTimeOf(status);
}
#endif

} // namespace GameEngine::FileSystem
