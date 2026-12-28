#include "FileSystem/FileSystem.h"
#include "FileSystem/FileIdentity.h"
#include "FileSystem/NoFileIoScope.h"

#include "FailedSave.h"
#include "FileCopyInternal.h"
#include "FileRestoreInternal.h"
#include "FolderEntries.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include "ReplacementFile.h"

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ostream>
#include <system_error>
#include <utility>
#include <vector>

namespace GameEngine::FileSystem
{
namespace
{
// No system opens a path through a longer chain of links (Windows stops at 63, Linux at 40), so a longer chain is a
// loop.
constexpr int kMostLinksInAChain = 63;
} // namespace

std::filesystem::path FileBehindLinks(const std::filesystem::path& path, std::string* reason)
{
    std::filesystem::path file = path;
    for (int links = 0;; ++links)
    {
        std::filesystem::path extended;
        const std::filesystem::path& systemFile = SystemPathOf(file, extended);
        std::error_code error;
        if (!std::filesystem::is_symlink(systemFile, error))
            return file;
        if (links == kMostLinksInAChain)
        {
            LOG_WARNING("FileSystem: could not write '{}': it is a symbolic link whose chain of links does not end in "
                        "a file. Point the link at a file, then try again.",
                        PathToUtf8(path));
            if (reason)
                *reason = FailedSaveReason("the chain of symbolic links does not end in a file", path);
            return {};
        }
        std::filesystem::path linked = std::filesystem::read_symlink(systemFile, error);
        if (error)
        {
            LOG_WARNING("FileSystem: could not write '{}': the symbolic link '{}' cannot be read ({}). Point the link "
                        "at a file, then try again.",
                        PathToUtf8(path), PathToUtf8(file), SystemReason(error));
            if (reason)
                *reason = FailedSaveReason("the symbolic link cannot be read: " + SystemReason(error), path);
            return {};
        }
        file = linked.is_relative() ? file.parent_path() / linked : std::move(linked);
    }
}

namespace
{
// How CopyTree copies each item, and the cause of its first failure.
struct TreeCopy
{
    ExistingFiles Existing;
    Links LinksOfTheTree;
    std::string Reason;
    std::vector<std::filesystem::path> Made; // only for ExistingFiles::Refuse; a folder is before what is in it
};

// One line in the Log for an item that was not copied. The first one is the cause of the whole copy. Gives false.
bool NoteNotCopied(const std::filesystem::path& from, const std::filesystem::path& to, std::string cause,
                   TreeCopy& copy)
{
    LOG_WARNING("FileSystem: '{}' was not copied to '{}' ({})", PathToUtf8(from), PathToUtf8(to), cause);
    if (copy.Reason.empty())
        copy.Reason = std::move(cause);
    return false;
}

void NoteMade(const std::filesystem::path& item, TreeCopy& copy)
{
    if (copy.Existing == ExistingFiles::Refuse)
        copy.Made.push_back(item);
}

// True for a symbolic link, and on Windows for a junction.
bool IsLinkType(std::filesystem::file_type type)
{
#ifdef _WIN32
    if (type == std::filesystem::file_type::junction)
        return true;
#endif
    return type == std::filesystem::file_type::symlink;
}

constexpr const char* kNameIsTaken = "an item has that name";

// The type of the item that a copy of `path` makes: a link only for Links::Keep.
std::filesystem::file_type TypeToCopy(const std::filesystem::path& path, Links links, std::error_code& error)
{
    const std::filesystem::file_type type = std::filesystem::symlink_status(path, error).type();
    return links == Links::Follow && IsLinkType(type) ? std::filesystem::status(path, error).type() : type;
}

// Puts a copy of the file `from` in the place of `to`, whose folder exists. Without ExistingFiles::Replace `to` was
// free, and what another program puts there during the copy stays.
bool PublishCopy(const std::filesystem::path& from, const std::filesystem::path& to, TreeCopy& copy)
{
    // The calls that take `failed` write their own line in the Log.
    std::string failed;
    const bool isNew = copy.Existing != ExistingFiles::Replace;
    const std::filesystem::path file = isNew ? to : FileBehindLinks(to, &failed);
    if (!file.empty())
    {
        const std::filesystem::path temporary = MakeTemporarySiblingPath(file);
        std::filesystem::path extendedFrom;
        std::filesystem::path extendedTemporary;
        const std::filesystem::path& systemTemporary = SystemPathOf(temporary, extendedTemporary);
        std::string cause;
        if (!CopyBytes(SystemPathOf(from, extendedFrom), systemTemporary, cause))
        {
            std::error_code ignored;
            std::filesystem::remove(systemTemporary, ignored);
            std::string tooLong = LengthPastTheSystemLimit(temporary);
            return NoteNotCopied(from, to, tooLong.empty() ? std::move(cause) : std::move(tooLong), copy);
        }
        if (isNew ? PublishNewFile(temporary, file, failed) : PublishFile(temporary, file, &failed))
        {
            NoteMade(file, copy);
            return true;
        }
    }
    if (copy.Reason.empty())
        copy.Reason = std::move(failed);
    return false;
}

bool CopyItem(const std::filesystem::path& from, const std::filesystem::path& to, TreeCopy& copy);

// Copies what is in the folder `from` to the folder `to`, and makes `to` when it is absent.
bool CopyFolder(const std::filesystem::path& from, const std::filesystem::path& to, TreeCopy& copy)
{
#ifdef __EMSCRIPTEN__
    if (const std::filesystem::path lostFile = PutBackLostFilesIn(from); !lostFile.empty())
        return NoteNotCopied(from, to,
                             "a failed save left '" + PathToUtf8(lostFile) + "' only in its temporary file", copy);
#endif
    std::error_code error;
    bool isWhole = true;
    if (std::filesystem::create_directory(to, from, error))
        NoteMade(to, copy);
    else if (copy.Existing == ExistingFiles::Refuse && (!error || IsEntryOnDisk(to)))
        return NoteNotCopied(from, to, NameTakenCause(to), copy);
    if (!error)
        for (const auto& entry : FolderEntries(from, error))
        {
            if (CopyItem(entry.path(), to / entry.path().filename(), copy))
                continue;
            if (copy.Existing != ExistingFiles::Keep)
                return false;
            isWhole = false;
        }
    return error ? NoteNotCopied(from, to, SystemReason(error), copy) : isWhole;
}

// Copies the file, the folder or the link `from` to `to`, whose folder exists. Both paths are in the form of
// ExtendedLengthPath.
bool CopyItem(const std::filesystem::path& from, const std::filesystem::path& to, TreeCopy& copy)
{
    using std::filesystem::file_type;
    std::error_code error;
    const file_type type = TypeToCopy(from, copy.LinksOfTheTree, error);
    if (type == file_type::none || type == file_type::not_found)
        return NoteNotCopied(
            from, to, type == file_type::none ? SystemReason(error) : std::string("the original is not there"), copy);
    if (copy.Existing == ExistingFiles::Keep)
    {
        std::error_code thereError;
        const file_type there = std::filesystem::symlink_status(to, thereError).type();
        if (there != file_type::not_found && there != type)
            // Without a type, a file can be there, such as one that a save of a web page lost.
            return NoteNotCopied(from, to,
                                 there == file_type::none ? SystemReason(thereError)
                                                          : std::string("an item of another kind has that name"),
                                 copy);
        if (there == type && type != file_type::directory)
            return true;
    }
    if (type == file_type::directory)
        return CopyFolder(from, to, copy);
    if (!IsLinkType(type))
        return PublishCopy(from, to, copy);
    // Windows copies no junction onto a folder, and reports no error.
    if (IsNameTaken(to))
        return NoteNotCopied(from, to, kNameIsTaken, copy);
    std::string cause;
    if (!CopyLink(from, to, cause))
        return NoteNotCopied(from, to, std::move(cause), copy);
    NoteMade(to, copy);
    return true;
}

// True when `path` is the folder `folder` or is inside it. `path` does not have to exist. The system compares the
// folders, so a link, a different letter case and a second name of a drive do not hide it.
bool IsAtOrInside(const std::filesystem::path& path, const std::filesystem::path& folder)
{
    std::error_code error;
    // Without the prefix of the extended form: the parent of its "Z:\new" is "Z:", which is not the folder "Z:\".
    std::filesystem::path existing = std::filesystem::absolute(path, error);
    std::filesystem::path rest;
    while (existing.has_relative_path() && !std::filesystem::exists(ExtendedLengthPath(existing), error))
    {
        rest = existing.filename() / rest;
        existing = existing.parent_path();
    }
    // The folders above a link are those above the folder that it names. Only the part that exists has a real path.
    if (std::filesystem::path resolved = std::filesystem::canonical(ExtendedLengthPath(existing), error); !error)
        existing = std::move(resolved);
    for (std::filesystem::path above = (existing / rest).lexically_normal();; above = above.parent_path())
    {
        if (IsSameItem(above, folder))
            return true;
        if (!above.has_relative_path())
            return false;
    }
}

// Makes the folder of `to`. False when the system refuses it.
bool MakeFolderOfCopy(const std::filesystem::path& from, const std::filesystem::path& to, TreeCopy& copy)
{
    const std::filesystem::path parent = to.parent_path();
    std::error_code error;
    if (!parent.empty())
        std::filesystem::create_directories(ExtendedLengthPath(parent), error);
    return !error || NoteNotCopied(from, to,
                                   "the folder '" + PathToUtf8(parent) + "' could not be made: " + SystemReason(error),
                                   copy);
}

// CopyFileContents for `from` that is no link to keep.
bool CopyOneFile(const std::filesystem::path& from, const std::filesystem::path& to, TreeCopy& copy)
{
    // A caller that moves a file by a copy removes `from` after it, which would be the only file.
    if (IsSameItem(from, to))
        return NoteNotCopied(from, to, "both names are the same file", copy);
    return MakeFolderOfCopy(from, to, copy) && PublishCopy(from, to, copy);
}

// CopyTree, with the cause of a failure in `copy`.
bool CopyTreeItem(const std::filesystem::path& from, const std::filesystem::path& to, TreeCopy& copy)
{
    // Before the copy of a large file, and with its own cause: this item was there first.
    if (copy.Existing == ExistingFiles::Refuse && IsNameTaken(to))
        return NoteNotCopied(from, to, kNameIsTaken, copy);
    const std::filesystem::path source = ExtendedLengthPath(from);
    const std::filesystem::path target = ExtendedLengthPath(to);
    std::error_code error;
    const std::filesystem::file_type type = TypeToCopy(source, copy.LinksOfTheTree, error);
    if (type != std::filesystem::file_type::directory)
        return copy.Existing == ExistingFiles::Replace && !IsLinkType(type)
                   ? CopyOneFile(from, to, copy)
                   : MakeFolderOfCopy(from, to, copy) && CopyItem(source, target, copy);
    // Such a copy would copy its own files, and a caller that then removes `from` would remove the copy too.
    if (IsAtOrInside(to, source))
        return NoteNotCopied(from, to, "a folder cannot be copied into itself; choose a folder outside it", copy);
    if (copy.LinksOfTheTree == Links::Follow)
        if (const std::optional<std::filesystem::path> circle = FindLinkCircle(source))
            return NoteNotCopied(from, to,
                                 "the link '" + PathToUtf8(circle->filename()) +
                                     "' in it leads back to a folder that holds it, so the copy has no end",
                                 copy);
    const bool isNew = !IsNameTaken(to);
    if (!MakeFolderOfCopy(from, to, copy))
        return false;
    if (CopyItem(source, target, copy))
        return true;
    if (isNew && copy.Existing == ExistingFiles::Replace)
        if (const std::optional<StoppedRemoval> stopped = RemoveTree(to))
            LOG_WARNING("FileSystem: a part of '{}' stays at '{}' ({})", PathToUtf8(from), PathToUtf8(stopped->At),
                        SystemReason(stopped->Reason));
    return false;
}
} // namespace

bool CopyFileContents(const std::filesystem::path& from, const std::filesystem::path& to)
{
    assert(!NoFileIoScope::IsOn() && "CopyFileContents copies a file inside a NoFileIoScope mark");
    TreeCopy copy{ExistingFiles::Replace, Links::Follow, {}, {}};
    return !from.empty() && !to.empty() && CopyOneFile(from, to, copy);
}

bool CopyTree(const std::filesystem::path& from, const std::filesystem::path& to, ExistingFiles existing, Links links,
              std::string* reason, std::vector<std::filesystem::path>* made)
{
    assert(!NoFileIoScope::IsOn() && "CopyTree copies a tree inside a NoFileIoScope mark");
    if (from.empty() || to.empty())
        return false;
    TreeCopy copy{existing, links, {}, {}};
    if (CopyTreeItem(from, to, copy))
    {
        if (made)
            *made = std::move(copy.Made);
        return true;
    }
    RemoveCopied(copy.Made);
    if (reason)
        *reason = std::move(copy.Reason);
    return false;
}

void RemoveCopied(std::span<const std::filesystem::path> made)
{
    assert(!NoFileIoScope::IsOn() && "RemoveCopied removes a copy inside a NoFileIoScope mark");
    // A folder is before what is in it.
    for (std::size_t index = made.size(); index-- > 0;)
    {
        std::error_code error;
        std::filesystem::remove(made[index], error);
        if (error)
            LOG_WARNING("FileSystem: '{}' stays, but its copy was given up ({})", PathToUtf8(made[index]),
                        SystemReason(error));
    }
}

bool ReplaceFileContents(const std::filesystem::path& target, std::string_view bytes, std::string* reason)
{
    return ReplaceFileContents(
        target, [bytes](std::ostream& out) { out.write(bytes.data(), static_cast<std::streamsize>(bytes.size())); },
        reason);
}

bool ReplaceFileContents(const std::filesystem::path& target, FunctionRef<void(std::ostream&)> write,
                         std::string* reason, const std::function<bool()>& stillCurrent)
{
    assert(!NoFileIoScope::IsOn() && "ReplaceFileContents writes a file inside a NoFileIoScope mark");
    // A rename replaces a link itself, so the new file goes in place of the file behind the links and each link stays.
    const std::filesystem::path file = FileBehindLinks(target, reason);
    if (file.empty())
        return false;
#ifdef __EMSCRIPTEN__
    PutBackLostFile(file);
#endif
    const std::filesystem::path temporary = MakeTemporarySiblingPath(file);
    ReplacementFile replacement(temporary);
    const std::error_code createError = replacement.Create();
    errno = 0;
    if (!createError)
        write(replacement.Stream());
    if (createError || !replacement.EndWrite())
    {
        // The stream's reason is in errno: read it before another call sets errno.
        const std::string systemCause =
            createError ? SystemReason(createError) : StreamFailureReason("the write failed");
        std::string cause = LengthPastTheSystemLimit(temporary);
        if (cause.empty())
            cause = systemCause;
        cause = FailedSaveReason(std::move(cause), file);
        LOG_WARNING("FileSystem: could not write '{}' ({}). Make sure that its folder exists and is writable and "
                    "that the disk has free space, then try again.",
                    PathToUtf8(file), cause);
        if (reason)
            *reason = std::move(cause);
        return false;
    }
    if (stillCurrent && !stillCurrent())
        return false;
    return replacement.Publish(file, reason);
}

bool IsNameTaken(const std::filesystem::path& path)
{
    assert(!NoFileIoScope::IsOn() && "IsNameTaken stats a path inside a NoFileIoScope mark");
    std::filesystem::path extended;
    std::error_code error;
    const std::filesystem::file_type type = std::filesystem::symlink_status(SystemPathOf(path, extended), error).type();
    return type != std::filesystem::file_type::not_found && error != std::errc::filename_too_long;
}

std::string NameTakenCause(const std::filesystem::path& target)
{
    return "another program made '" + PathToUtf8(target.filename()) + "' during the copy";
}

std::string KeptFileReason(std::string cause, const std::filesystem::path& target)
{
    return std::move(cause) + (IsNameTaken(target) ? "; the file is as it was" : "; no file was written");
}

void RemoveSupersededSiblings(std::span<const std::filesystem::path> kept, std::string_view prefix,
                              std::string_view suffix, const std::function<bool()>& stillCurrent)
{
    if (kept.empty())
        return;
    // A tree call: the walk takes its root in the extended form, so each entry that it gives opens past the 260
    // characters of a plain Windows path.
    const std::filesystem::path folder = kept.front().parent_path();
    std::error_code listError;
    std::error_code firstRemoveError;
    std::size_t staying = 0;
    for (const auto& entry : FolderEntries(ExtendedLengthPath(folder), listError))
    {
        const std::filesystem::path name = entry.path().filename();
        const std::string text = PathToUtf8(name);
        if (!text.starts_with(prefix) || !text.ends_with(suffix) ||
            std::any_of(kept.begin(), kept.end(), [&name](const std::filesystem::path& file)
                        { return file.filename() == name; }))
            continue;
        if (stillCurrent && !stillCurrent())
            break;
        std::error_code removeError;
        if (!std::filesystem::remove(entry.path(), removeError) && removeError && staying++ == 0)
            firstRemoveError = removeError;
    }
    // Only the next sweep of the same entry tries again, so a failure is logged.
    if (listError)
        LOG_WARNING("FileSystem: listing '{}' for superseded files failed ({}); they stay: the next sweep removes them "
                    "when the cause is gone, or delete them by hand",
                    PathToUtf8(folder), SystemReason(listError));
    if (staying > 0)
        LOG_WARNING("FileSystem: {} superseded file(s) in '{}' stay ({}); the next sweep removes them when the cause "
                    "is gone, or delete them by hand",
                    staying, PathToUtf8(folder), SystemReason(firstRemoveError));
}

namespace
{

// How often RemoveTree starts again after the path that stopped it went away alone, such as a file that another program
// had open for a moment.
constexpr int kMostRemovals = 10;

// Removes the first path at or below `root` that has nothing in it. Gives that path, with a reason when it stays.
StoppedRemoval RemoveFirstPathOf(const std::filesystem::path& root)
{
    StoppedRemoval first{root, {}};
    while (std::filesystem::symlink_status(first.At, first.Reason).type() == std::filesystem::file_type::directory)
    {
        const std::filesystem::directory_iterator entry(first.At, first.Reason);
        if (first.Reason)
            return first;
        if (entry == std::filesystem::directory_iterator())
            break;
        first.At = entry->path();
    }
    std::filesystem::remove(first.At, first.Reason);
    return first;
}

} // namespace

std::optional<StoppedRemoval> RemoveTree(const std::filesystem::path& root)
{
    assert(!NoFileIoScope::IsOn() && "RemoveTree removes a tree inside a NoFileIoScope mark");
    const std::filesystem::path extendedRoot = ExtendedLengthPath(root);
    std::error_code ec;
    for (int removals = 0; removals < kMostRemovals; ++removals)
    {
        std::filesystem::remove_all(extendedRoot, ec);
        if (!ec)
            return std::nullopt;
        StoppedRemoval stopped = RemoveFirstPathOf(extendedRoot);
        if (!stopped.Reason)
            continue;
        stopped.At = stopped.At == extendedRoot ? root : SpelledUnderRoot(root, extendedRoot, stopped.At);
        return stopped;
    }
    return StoppedRemoval{root, ec};
}

std::vector<std::filesystem::path> ListDirectories(const std::filesystem::path& root)
{
    assert(!NoFileIoScope::IsOn() && "ListDirectories lists a folder inside a NoFileIoScope mark");
    std::vector<std::filesystem::path> directories;
    std::error_code ec;
    for (const auto& entry : FolderEntries(root, ec))
    {
        std::error_code typeEc;
        if (entry.is_directory(typeEc))
            directories.push_back(entry.path());
    }
    if (ec)
        LOG_WARNING("FileSystem: listing '{}' failed ({})", PathToUtf8(root), ec.message());
    return directories;
}

std::vector<std::filesystem::path> ListFilesUnder(const std::filesystem::path& root)
{
    assert(!NoFileIoScope::IsOn() && "ListFilesUnder walks a folder inside a NoFileIoScope mark");
    std::vector<std::filesystem::path> files;
    std::error_code ec;
    for (std::filesystem::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
    {
        std::error_code typeEc;
        if (it->is_regular_file(typeEc))
            files.push_back(it->path());
    }
    if (ec)
        LOG_WARNING("FileSystem: walking '{}' failed ({})", PathToUtf8(root), ec.message());
    return files;
}

std::filesystem::path PathAsOnDisk(const std::filesystem::path& path)
{
    assert(!NoFileIoScope::IsOn() && "PathAsOnDisk walks the disk inside a NoFileIoScope mark");
    std::error_code error;
    std::filesystem::path resolved = std::filesystem::weakly_canonical(ExtendedLengthPath(path), error);
    return error ? path : resolved;
}

namespace
{
// The status of the item at `path`; a link gives its own.
std::filesystem::file_status StatusOfEntry(const std::filesystem::path& path)
{
    std::filesystem::path extended;
    std::error_code error;
    return std::filesystem::symlink_status(SystemPathOf(path, extended), error);
}

// True when `copy` is of the kind of the item `original` and, for a file, has its length. Both in the extended form.
bool HasKindAndLengthOf(const std::filesystem::path& original, const std::filesystem::path& copy)
{
    using std::filesystem::file_type;
    const file_type type = StatusOfEntry(original).type();
    const file_type copied = StatusOfEntry(copy).type();
    if (IsLinkType(type))
        return IsLinkType(copied);
    if (type != copied || type == file_type::none)
        return false;
    if (type != file_type::regular)
        return true;
    std::error_code error;
    std::error_code copyError;
    const std::uintmax_t length = std::filesystem::file_size(original, error);
    return std::filesystem::file_size(copy, copyError) == length && !error && !copyError;
}

// FindNotCopied for paths in the extended form, which keeps a name that ends in a dot or a space.
std::optional<std::filesystem::path> FindNotCopiedIn(const std::filesystem::path& from, const std::filesystem::path& to)
{
    if (!IsNameTaken(from))
        return std::nullopt;
    if (!HasKindAndLengthOf(from, to))
        return from;
    if (StatusOfEntry(from).type() != std::filesystem::file_type::directory)
        return std::nullopt;
    std::error_code error;
    for (const auto& entry : FolderEntries(from, error))
        if (std::optional<std::filesystem::path> notCopied =
                FindNotCopiedIn(entry.path(), to / entry.path().filename()))
            return notCopied;
    return error ? std::optional(from) : std::nullopt;
}
} // namespace

std::optional<std::filesystem::path> FindNotCopied(const std::filesystem::path& from, const std::filesystem::path& to)
{
    assert(!NoFileIoScope::IsOn() && "FindNotCopied walks a tree inside a NoFileIoScope mark");
    const std::filesystem::path root = ExtendedLengthPath(from);
    std::optional<std::filesystem::path> item = FindNotCopiedIn(root, ExtendedLengthPath(to));
    if (item)
        item = *item == root ? from : SpelledUnderRoot(from, root, *item);
    return item;
}

bool IsLink(const std::filesystem::path& path)
{
    assert(!NoFileIoScope::IsOn() && "IsLink reads the disk inside a NoFileIoScope mark");
    return IsLinkType(StatusOfEntry(path).type());
}

bool IsEntryOnDisk(const std::filesystem::path& path)
{
    assert(!NoFileIoScope::IsOn() && "IsEntryOnDisk reads the disk inside a NoFileIoScope mark");
    return std::filesystem::exists(StatusOfEntry(path));
}

std::filesystem::path EntryAsOnDisk(const std::filesystem::path& path)
{
    assert(!NoFileIoScope::IsOn() && "EntryAsOnDisk walks the disk inside a NoFileIoScope mark");
    // A separator at the end would open the target of a link.
    std::error_code error;
    const std::filesystem::path entry =
        ExtendedLengthPath(std::filesystem::absolute(path.has_filename() ? path : path.parent_path(), error));
    return IsLink(entry) ? PathAsOnDisk(entry.parent_path()) / entry.filename() : PathAsOnDisk(path);
}

std::filesystem::path ExtendedLengthPath(const std::filesystem::path& path)
{
#ifdef _WIN32
    constexpr std::wstring_view kExtendedPrefix = LR"(\\?\)";
    constexpr std::wstring_view kDevicePrefix = LR"(\\.\)";
    const std::wstring& native = path.native();
    if (native.empty() || native.starts_with(kExtendedPrefix) || native.starts_with(kDevicePrefix))
        return path;
    // GetFullPathNameW, the step that the system applies to every plain path: an extended-length path skips it, so
    // the result names the same file. A device name comes back in the `\\.\` form and stays a device.
    std::error_code error;
    const std::filesystem::path absolute = std::filesystem::absolute(path, error);
    if (error)
        return path;
    const std::wstring& full = absolute.native();
    if (full.starts_with(kExtendedPrefix) || full.starts_with(kDevicePrefix))
        return absolute;
    if (full.starts_with(LR"(\\)"))
        return std::filesystem::path(std::wstring(LR"(\\?\UNC\)") + full.substr(2));
    return std::filesystem::path(std::wstring(kExtendedPrefix) + full);
#else
    return path;
#endif
}

std::filesystem::path SpelledUnderRoot(const std::filesystem::path& root, const std::filesystem::path& extendedRoot,
                                       const std::filesystem::path& entry)
{
    const std::filesystem::path::string_type& prefix = extendedRoot.native();
    const std::filesystem::path::string_type& text = entry.native();
    const auto isSeparator = [](std::filesystem::path::value_type c)
    { return c == '/' || c == std::filesystem::path::preferred_separator; };
    if (prefix == root.native() || prefix.empty() || text.size() <= prefix.size() ||
        !text.starts_with(prefix) ||
        !(isSeparator(prefix.back()) || isSeparator(text[prefix.size()])))
        return entry;
    std::size_t below = prefix.size();
    while (below < text.size() && isSeparator(text[below]))
        ++below;
    return root / std::filesystem::path(text.substr(below));
}

std::string WithoutExtendedPrefix(std::string text)
{
#ifdef _WIN32
    constexpr std::string_view kUnc = "//?/UNC/";
    constexpr std::string_view kExtended = "//?/";
    if (text.starts_with(kUnc))
        text.erase(2, kUnc.size() - 2);
    else if (text.starts_with(kExtended))
        text.erase(0, kExtended.size());
#endif
    return text;
}

const std::filesystem::path& SystemPathOf(const std::filesystem::path& path,
                                          [[maybe_unused]] std::filesystem::path& extended)
{
#ifdef _WIN32
    // CreateDirectoryW refuses a path of MAX_PATH - 12 characters, the file calls one of MAX_PATH.
    constexpr std::size_t kShortestRefusedLength = 248;
    if (path.native().size() < kShortestRefusedLength && path.is_absolute())
        return path;
    extended = ExtendedLengthPath(path);
    return extended;
#else
    return path;
#endif
}

std::string SystemReason(const std::error_code& failure)
{
#ifdef __EMSCRIPTEN__
    // The browser's storage has its own causes for these two codes, and the C library's messages name neither.
    if (failure == std::errc::no_space_on_device)
        return "the browser's storage for this site is full";
    if (failure == std::errc::permission_denied)
        return "the browser refuses to change the file while it is open for writing, for example in another tab";
#endif
    std::string reason = failure.message();
    if (reason.ends_with('.'))
        reason.pop_back();
    return reason;
}

std::string LengthPastTheSystemLimit(const std::filesystem::path& path)
{
#ifdef _WIN32
    // In UTF-16 code units: CreateFileW and CreateDirectoryW open a `\\?\` path of 32766 and refuse one of 32767.
    constexpr std::size_t kLongestOpenedPath = 32766;
#else
    constexpr std::size_t kLongestOpenedPath = PATH_MAX - 1;
#endif
    const std::size_t length = ExtendedLengthPath(path).native().size();
    if (length <= kLongestOpenedPath)
        return {};
    return std::to_string(length) + " characters, more than the " + std::to_string(kLongestOpenedPath) +
           " characters that the file system opens";
}

std::string StreamFailureReason(std::string_view fallback)
{
    const int error = errno;
    return error != 0 ? SystemReason({error, std::generic_category()}) : std::string(fallback);
}

} // namespace GameEngine::FileSystem
