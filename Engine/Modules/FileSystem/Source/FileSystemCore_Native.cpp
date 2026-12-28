#include "FileSystem/FileIdentity.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/NoFileIoScope.h"

#include "FailedSave.h"
#include "FileCopyInternal.h"
#include "FileRestoreInternal.h"
#include "FileSystem/RenameWithRetry.h"
#include "PublishFileInternal.h"

#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <cstddef>
#include <cstring>

#include "FileHolders_Win32.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <climits>
#include <sys/attr.h>
#endif

// Copying and publishing bytes, with no thread pool and no platform layer
// behind them. That is what lets a test executable for a module that publishes
// files link these objects on their own (FileSystemObjects in the module's
// CMakeLists); the rest of this module cannot be linked that cheaply.
namespace GameEngine::FileSystem
{
namespace
{
// True when `target` exists, is not a link, and the user may not write it. POSIX asks access(W_OK),
// which a rename ignores; Windows reads the read-only attribute, which a rename refuses. An access
// list is not read. A rename replaces a link itself, so a link is never refused.
bool UserCannotWrite(const std::filesystem::path& target)
{
    std::error_code ec;
    if (std::filesystem::is_symlink(target, ec))
        return false;
#ifdef _WIN32
    const DWORD attributes = ::GetFileAttributesW(target.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_READONLY) != 0;
#else
    return ::access(target.c_str(), W_OK) != 0 && errno == EACCES;
#endif
}

#ifdef _WIN32
// Makes the open file `file`, a handle with DELETE access, `target`, in place of a file there. Windows gives the file
// the letters of the name in the rename, so that name has the letters of the replaced file or link.
std::error_code RenameOpenFile(HANDLE file, const std::filesystem::path& target)
{
    std::filesystem::path named = target.parent_path() / EntryNameOnDisk(target);
    // A folder can hold `Paint` and `paint` as two files, so other letters count only for the same file.
    if (named != target && !IsSameItem(named, target))
        named = target;
    const std::wstring& name = named.native();
    const std::size_t nameBytes = name.size() * sizeof(wchar_t);
    // FILE_RENAME_INFO ends in the first character of the name, so the zeros after the name end it.
    std::vector<std::byte> storage(sizeof(FILE_RENAME_INFO) + nameBytes);
    FILE_RENAME_INFO& rename = *reinterpret_cast<FILE_RENAME_INFO*>(storage.data());
    rename.FileNameLength = static_cast<DWORD>(nameBytes);
    std::memcpy(rename.FileName, name.data(), nameBytes);

    // POSIX semantics: a program that has `target` open and shares delete keeps the old bytes and refuses nothing.
    rename.Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
    if (::SetFileInformationByHandle(file, FileRenameInfoEx, &rename, static_cast<DWORD>(storage.size())))
        return {};
    const std::error_code posixError(static_cast<int>(::GetLastError()), std::system_category());
    // A network share or a drive without POSIX renames refuses that form with an error of its own choice, so each
    // refusal is tried again as a plain rename.
    rename.Flags = 0;
    rename.ReplaceIfExists = TRUE;
    if (::SetFileInformationByHandle(file, FileRenameInfo, &rename, static_cast<DWORD>(storage.size())))
        return {};
    const std::error_code plainError(static_cast<int>(::GetLastError()), std::system_category());
    // The first error tells more about a program that holds a file. Any other first error can be about the form only.
    return CanClearByWaiting(posixError) ? posixError : plainError;
}
#endif

// One attempt to make `temp` the file `target`. `openTemp` is a handle on `temp` with DELETE access, or null, as it
// always is off Windows. On an error, `refused` is the file that the system refused.
std::error_code RenameOnce(const std::filesystem::path& temp, [[maybe_unused]] void* openTemp,
                           const std::filesystem::path& target, const std::filesystem::path*& refused)
{
    refused = &target;
#ifdef _WIN32
    if (openTemp)
        return RenameOpenFile(openTemp, target);
    const HANDLE file = ::CreateFileW(temp.c_str(), DELETE | SYNCHRONIZE,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE)
    {
        refused = &temp;
        return {static_cast<int>(::GetLastError()), std::system_category()};
    }
    const std::error_code error = RenameOpenFile(file, target);
    ::CloseHandle(file);
    return error;
#else
    std::error_code error;
    std::filesystem::rename(temp, target, error);
    return error;
#endif
}

#ifndef _WIN32
// The rename of the system that replaces nothing. Not each volume has it.
std::error_code RenameWithoutReplacing(const std::filesystem::path& from, const std::filesystem::path& to)
{
#ifdef __APPLE__
    const int result = ::renameatx_np(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_EXCL);
#else
    const int result = ::renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE);
#endif
    return result == 0 ? std::error_code{} : std::error_code(errno, std::generic_category());
}
#endif

#ifndef _WIN32
// Puts an empty item at `to`, which must be free: a folder when `from` is one, else a file. A rename of `from` can
// replace only an item of its own kind.
std::error_code MakeEmptyItem(const std::filesystem::path& from, const std::filesystem::path& to)
{
    std::error_code ignored;
    const std::filesystem::file_type type = std::filesystem::symlink_status(from, ignored).type();
    const bool isFolder = type == std::filesystem::file_type::directory;
    const int item = isFolder ? ::mkdir(to.c_str(), 0777)
                              : ::open(to.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (item < 0)
        return {errno, std::generic_category()};
    if (!isFolder)
        ::close(item);
    return {};
}

// Removes the empty item that MakeEmptyItem put at `to`. One that another program filled stays. False when an empty
// item stays.
bool RemoveEmptyItem(const std::filesystem::path& to)
{
    std::error_code error;
    if (std::filesystem::is_empty(to, error))
        std::filesystem::remove(to, error);
    return !std::filesystem::is_empty(to, error);
}
#endif

// One attempt to give the item `from` the name `to` on the same drive, only while nothing has that name.
// `ownsEmptyItem` is true when an empty item of this function stays at `to`, which the next attempt replaces.
std::error_code TryFreeName(const std::filesystem::path& from, const std::filesystem::path& to,
                            [[maybe_unused]] bool& ownsEmptyItem)
{
#ifdef _WIN32
    return RenameOnSameDrive(from, to);
#else
    std::error_code error;
    std::error_code removeError;
    if (!ownsEmptyItem)
    {
        error = RenameWithoutReplacing(from, to);
        if (error != std::errc::invalid_argument && error != std::errc::function_not_supported &&
            error != std::errc::not_supported && error != std::errc::operation_not_supported)
            return error;
        // A new hard link replaces nothing either. Not std::filesystem::create_hard_link, which on macOS links the
        // target of a link.
        if (::linkat(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), 0) == 0)
        {
            // Both names or none: a `from` that stays would be a second name of the same bytes.
            if (std::filesystem::remove(from, removeError); !removeError)
                return {};
            std::error_code ignored;
            std::filesystem::remove(to, ignored);
            return removeError;
        }
        if (errno == EEXIST)
            return std::make_error_code(std::errc::file_exists);
        // The volume has neither, or `from` is a folder. There an empty item takes the name first.
        if (error = MakeEmptyItem(from, to); error)
            return error;
    }
    std::filesystem::rename(from, to, error);
    ownsEmptyItem = error && !RemoveEmptyItem(to);
    // Another program put a file into the empty folder.
    if (error == std::errc::directory_not_empty)
        return std::make_error_code(std::errc::file_exists);
    return error;
#endif
}

// The words for a refused rename of `temp`: the cause of the system, then the temporary file when that is `refused`,
// then the programs that hold `refused`. Ask before `temp` is removed: that can end the hold of a program.
std::string CauseOfRefusal(const std::error_code& error, const std::filesystem::path& refused,
                           const std::filesystem::path& systemTemp, const std::filesystem::path& temp)
{
    std::string cause = SystemReason(error);
    if (&refused == &systemTemp)
        cause += ": '" + PathToUtf8(temp) + "'";
#ifdef _WIN32
    if (CanClearByWaiting(error))
        if (const std::string holders = DescribeFileHolders(refused, kMostHolderWait); !holders.empty())
            cause += "; " + holders;
#endif
    return cause;
}

// FindLinkCircle below `folder`. `open` holds the folders from the start of the walk down to the parent of `folder`.
std::optional<std::filesystem::path> FindLinkCircleBelow(const std::filesystem::path& folder,
                                                         std::vector<std::filesystem::path>& open)
{
    open.push_back(folder);
    std::error_code ec;
    for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
    {
        const std::filesystem::path& entry = it->path();
        const auto isSameFolder = [&entry](const std::filesystem::path& above) { return IsSameItem(entry, above); };
        std::error_code entryError;
        if (!std::filesystem::is_directory(entry, entryError))
            continue;
        if (IsLink(entry) && std::ranges::any_of(open, isSameFolder))
            return entry;
        if (std::optional<std::filesystem::path> circle = FindLinkCircleBelow(entry, open))
            return circle;
    }
    open.pop_back();
    return std::nullopt;
}

// PublishFile, by the handle `openTemp` when it is not null (see RenameOnce).
bool Publish(const std::filesystem::path& temp, void* openTemp, const std::filesystem::path& target,
             std::string* reason)
{
    assert(!NoFileIoScope::IsOn() && "PublishFile writes a file inside a NoFileIoScope mark");
    std::filesystem::path extendedTemp;
    std::filesystem::path extendedTarget;
    const std::filesystem::path& systemTemp = SystemPathOf(temp, extendedTemp);
    const std::filesystem::path& systemTarget = SystemPathOf(target, extendedTarget);
    std::error_code ec;
    // Refuse before the retries: waiting cannot make the file writable.
    if (UserCannotWrite(systemTarget))
    {
        if (IsSameItem(systemTemp, systemTarget))
            return true; // Publishing a file as itself changes nothing.
        std::filesystem::remove(systemTemp, ec);
        LOG_WARNING("FileSystem: '{}' is read-only, so it was not replaced. Make it writable, then try again.",
                    PathToUtf8(target));
        if (reason)
            *reason = FailedSaveReason("the file is read-only", target);
        return false;
    }
    const std::filesystem::path* refused = nullptr;
    if (AttemptRename([&] { return RenameOnce(systemTemp, openTemp, systemTarget, refused); }, {}, ec))
        return true;

    std::string cause = CauseOfRefusal(ec, *refused, systemTemp, temp);
    // Publication must preserve the previous complete destination if the
    // replacement fails. Copying over it in place would truncate it before a
    // later write error; these callers already stage beside the destination,
    // so no cross-volume fallback is needed.
    std::error_code removeEc;
    std::filesystem::remove(systemTemp, removeEc);
    LOG_WARNING("FileSystem: could not publish '{}' as '{}' ({})", PathToUtf8(temp), PathToUtf8(target), cause);
    if (reason)
        *reason = FailedSaveReason(std::move(cause), target);
    return false;
}
} // namespace

std::filesystem::path EntryNameOnDisk(const std::filesystem::path& path)
{
    assert(!NoFileIoScope::IsOn() && "EntryNameOnDisk reads the disk inside a NoFileIoScope mark");
    std::filesystem::path name = path.filename();
#if defined(_WIN32)
    // The search reads these as wildcards, and no name on disk holds one.
    if (name.empty() || name.native().find_first_of(L"*?<>\"") != std::wstring::npos)
        return name;
    std::filesystem::path extended;
    WIN32_FIND_DATAW entry{};
    // Each folder compares names by its own rule. With FIND_FIRST_EX_CASE_SENSITIVE, the search can miss `Paint` for
    // `paint` in an ordinary folder.
    const HANDLE search = ::FindFirstFileExW(SystemPathOf(path, extended).c_str(), FindExInfoBasic, &entry,
                                             FindExSearchNameMatch, nullptr, 0);
    if (search == INVALID_HANDLE_VALUE)
        return name;
    ::FindClose(search);
    return entry.cFileName;
#elif defined(__APPLE__)
    attrlist request{};
    request.bitmapcount = ATTR_BIT_MAP_COUNT;
    request.commonattr = ATTR_CMN_NAME;
    // A name of NAME_MAX characters has at most three bytes for each one.
    struct NameAnswer
    {
        u_int32_t Length;
        attrreference_t Name;
        char Text[NAME_MAX * 3 + 1];
    } answer{};
    if (name.empty() || ::getattrlist(path.c_str(), &request, &answer, sizeof(answer), FSOPT_NOFOLLOW) != 0)
        return name;
    return reinterpret_cast<const char*>(&answer.Name) + answer.Name.attr_dataoffset;
#else
    return name;
#endif
}

std::string FailedSaveReason(std::string cause, const std::filesystem::path& target)
{
    return KeptFileReason(std::move(cause), target);
}

bool CopyBytes(const std::filesystem::path& from, const std::filesystem::path& to, std::string& reason)
{
    std::error_code error;
    if (std::filesystem::copy_file(from, to, error))
        return true;
    reason = SystemReason(error);
    return false;
}

bool CopyLink(const std::filesystem::path& from, const std::filesystem::path& to, std::string& reason)
{
    std::error_code error;
    std::filesystem::copy(from, to, std::filesystem::copy_options::copy_symlinks, error);
    if (!error)
        return true;
#ifdef _WIN32
    if (error.value() == ERROR_PRIVILEGE_NOT_HELD && error.category() == std::system_category())
    {
        reason = "it holds a symbolic link, and Windows lets this user make none until Developer Mode is on in the "
                 "settings of Windows";
        return false;
    }
#endif
    reason = SystemReason(error);
    return false;
}

std::optional<std::filesystem::path> FindLinkCircle(const std::filesystem::path& folder)
{
    std::vector<std::filesystem::path> open;
    return FindLinkCircleBelow(folder, open);
}

bool PublishFile(const std::filesystem::path& temp, const std::filesystem::path& target, std::string* reason)
{
    return Publish(temp, nullptr, target, reason);
}

bool PublishNewFile(const std::filesystem::path& temp, const std::filesystem::path& target, std::string& reason)
{
    std::filesystem::path extendedTemp;
    std::filesystem::path extendedTarget;
    const std::filesystem::path& systemTemp = SystemPathOf(temp, extendedTemp);
    const std::filesystem::path& systemTarget = SystemPathOf(target, extendedTarget);
    std::error_code error;
    bool ownsEmptyItem = false;
    if (AttemptRename([&] { return TryFreeName(systemTemp, systemTarget, ownsEmptyItem); }, {}, error))
        return true;
#ifdef _WIN32
    // The name is free, so a program that refuses the rename holds the temporary file.
    const std::filesystem::path& refused = CanClearByWaiting(error) ? systemTemp : systemTarget;
#else
    const std::filesystem::path& refused = systemTarget;
#endif
    std::string cause = error == std::errc::file_exists ? NameTakenCause(target)
                                                        : CauseOfRefusal(error, refused, systemTemp, temp);
    std::error_code ignored;
    std::filesystem::remove(systemTemp, ignored);
    reason = ownsEmptyItem ? std::move(cause) + "; an empty file stays at '" + PathToUtf8(target) + "', delete it"
                           : FailedSaveReason(std::move(cause), target);
    LOG_WARNING("FileSystem: could not publish '{}' as the new file '{}' ({})", PathToUtf8(temp), PathToUtf8(target),
                reason);
    return false;
}

#ifdef _WIN32
bool PublishOpenFile(const std::filesystem::path& temp, void* handle, const std::filesystem::path& target,
                     std::string* reason)
{
    return Publish(temp, handle, target, reason);
}
#endif

#ifdef _WIN32
// Without MOVEFILE_REPLACE_EXISTING in `flags`, the system refuses a name that another item has.
static std::error_code MoveItem(const std::filesystem::path& from, const std::filesystem::path& to, DWORD flags)
{
    std::filesystem::path extendedFrom;
    std::filesystem::path extendedTo;
    if (::MoveFileExW(SystemPathOf(from, extendedFrom).c_str(), SystemPathOf(to, extendedTo).c_str(), flags))
        return {};
    return {static_cast<int>(::GetLastError()), std::system_category()};
}

std::error_code RenameToFreeName(const std::filesystem::path& from, const std::filesystem::path& to)
{
    assert(!NoFileIoScope::IsOn() && "RenameToFreeName renames an item inside a NoFileIoScope mark");
    return MoveItem(from, to, MOVEFILE_COPY_ALLOWED);
}

std::error_code RenameOnSameDrive(const std::filesystem::path& from, const std::filesystem::path& to)
{
    return MoveItem(from, to, 0);
}
#else
std::error_code RenameToFreeName(const std::filesystem::path& from, const std::filesystem::path& to)
{
    assert(!NoFileIoScope::IsOn() && "RenameToFreeName renames an item inside a NoFileIoScope mark");
    bool ownsEmptyItem = false;
    std::error_code error = TryFreeName(from, to, ownsEmptyItem);
    // Where the letter case does not count, `from` itself has the name.
    if (error == std::errc::file_exists && IsNameTaken(to) && !RenameWouldReplace(from, to))
        std::filesystem::rename(from, to, error);
    if (ownsEmptyItem)
        LOG_WARNING("FileSystem: an empty item stays at '{}' after a rename that failed, delete it", PathToUtf8(to));
    return error;
}

std::error_code RenameOnSameDrive(const std::filesystem::path& from, const std::filesystem::path& to)
{
    return RenameToFreeName(from, to);
}
#endif

bool KeepFileAs(const std::filesystem::path& from, const std::filesystem::path& to, std::error_code& error)
{
    std::filesystem::create_hard_link(from, to, error);
    // Not each volume has hard links, and a system can refuse one of a file that another user owns.
    return !error || std::filesystem::copy_file(from, to, error);
}

bool MoveFileOver(const std::filesystem::path& from, const std::filesystem::path& to, std::error_code& error)
{
    return RenameWithRetry(from, to, {}, error);
}

bool CreateNewFile(const std::filesystem::path& path, std::error_code& error)
{
    assert(!NoFileIoScope::IsOn() && "CreateNewFile writes a file inside a NoFileIoScope mark");
    error.clear();
    std::filesystem::path extended;
    const std::filesystem::path& systemPath = SystemPathOf(path, extended);
#ifdef _WIN32
    // Without FILE_FLAG_OPEN_REPARSE_POINT, a link to nothing is followed, and its target is made.
    const HANDLE file = ::CreateFileW(systemPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE)
    {
        DWORD failure = ::GetLastError();
        // The system refuses the name of a folder with an access error.
        if (failure == ERROR_ACCESS_DENIED && ::GetFileAttributesW(systemPath.c_str()) != INVALID_FILE_ATTRIBUTES)
            failure = ERROR_FILE_EXISTS;
        error.assign(static_cast<int>(failure), std::system_category());
        return false;
    }
    ::CloseHandle(file);
#else
    std::FILE* const file = std::fopen(systemPath.c_str(), "wbx"); // x: fails when the name is taken
    if (!file)
    {
        error.assign(errno, std::generic_category());
        return false;
    }
    std::fclose(file);
#endif
    return true;
}

} // namespace GameEngine::FileSystem
