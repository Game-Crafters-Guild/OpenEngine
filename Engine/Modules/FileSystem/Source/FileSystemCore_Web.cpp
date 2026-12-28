#include "FileSystem/FileSystem.h"
#include "FileSystem/NoFileIoScope.h"
#include "FileSystem/SharedFileRead.h"

#include "FailedSave.h"
#include "FileCopyInternal.h"
#include "FileRestoreInternal.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <fcntl.h>

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

// Copying and publishing bytes, with no thread pool and no platform layer
// behind them. That is what lets a test executable for a module that publishes
// files link these objects on their own (FileSystemObjects in the module's
// CMakeLists); the rest of this module cannot be linked that cheaply.
namespace GameEngine::FileSystem
{

namespace
{

constexpr std::size_t kCopyBlockBytes = std::size_t{64} * 1024;

// Firefox removes the old file before it moves the new one. After an error between the two steps no call can read
// `target`, whose name WASMFS still knows. Only a byte of it proves that it is whole: a removed file that a reader has
// open keeps its size, and an empty one reads as before, so an empty target counts as lost. A target that was never
// there does not.
bool IsLost(const std::filesystem::path& target)
{
    std::error_code error;
    const std::filesystem::file_type type = std::filesystem::status(target, error).type();
    if (type != std::filesystem::file_type::regular && type != std::filesystem::file_type::none)
        return false;
    return std::ifstream(target, std::ios::binary).get() == std::ifstream::traits_type::eof();
}

// A file that the browser lost, and the temporary file that has its newest contents.
struct LostFile
{
    std::filesystem::path Target;
    std::filesystem::path Contents;
};

// The files that saves of this page lost. A few at most, and none as a rule. A save holds the mutex alone while it
// moves its file, and LookAtWholeFile takes it, so nothing under it can use a SharedFileReader or ReadFileFacts.
struct LostFiles
{
    std::shared_mutex Mutex;
    std::vector<LostFile> Files;

    auto Find(const std::filesystem::path& target)
    {
        return Files.empty() ? Files.end() : std::ranges::find(Files, target.lexically_normal(), &LostFile::Target);
    }
};

LostFiles& LostFilesOfThePage()
{
    static LostFiles s_Files;
    return s_Files;
}

enum class FileMove
{
    Moved,
    Refused, // the target holds what it held
    Lost     // the target is on the list of lost files
};

// Puts `from` in place of `to`: one move, and one more when the browser lost `to` between its two steps. When that fails
// too, the list gets `to` with `from`.
FileMove MoveInStorage(const std::filesystem::path& from, const std::filesystem::path& to, std::error_code& error)
{
    LostFiles& lost = LostFilesOfThePage();
    // Held until the list is right again, so that LookAtWholeFile does not find `to` between two steps of the browser.
    const std::lock_guard lock(lost.Mutex);
    // The entry has its memory before the move: a page that has none ends here, while the old file is whole.
    LostFile entry{to.lexically_normal(), from};
    lost.Files.reserve(lost.Files.size() + 1);
    std::filesystem::rename(from, to, error);
    if (error && IsLost(to))
        std::filesystem::rename(from, to, error);
    if (const auto older = lost.Find(to); older != lost.Files.end())
    {
        std::error_code ignored;
        if (older->Contents != from)
            std::filesystem::remove(older->Contents, ignored);
        lost.Files.erase(older);
    }
    if (!error)
        return FileMove::Moved;
    if (!IsLost(to))
        return FileMove::Refused;
    lost.Files.push_back(std::move(entry));
    return FileMove::Lost;
}

// PutBackLostFile while the caller holds the mutex alone.
void PutBack(LostFiles& lost, const std::filesystem::path& target)
{
    const auto file = lost.Find(target);
    if (file == lost.Files.end())
        return;
    std::error_code error;
    if (IsLost(target))
        std::filesystem::rename(file->Contents, target, error);
    else if (IsNameTaken(target))
        std::filesystem::remove(file->Contents, error); // another writer made the file whole
    else
        return; // the file was deleted: a new one of its name decides
    if (error)
        return;
    LOG_INFO("FileSystem: '{}' is whole again after a save that the browser left half done", PathToUtf8(target));
    lost.Files.erase(file);
}

// What `look`, a system call on `path`, gives after PutBackLostFile. No save of this page moves a file between the two.
template <typename Look>
int LookAtWholeFile(const std::filesystem::path& path, const Look& look)
{
    LostFiles& lost = LostFilesOfThePage();
    {
        const std::shared_lock lock(lost.Mutex);
        if (lost.Find(path) == lost.Files.end())
            return look();
    }
    const std::lock_guard lock(lost.Mutex);
    PutBack(lost, path);
    return look();
}

// The reason of a save that failed because of `cause` and left the newest contents of its file only in `contents`.
std::string LostFileReason(std::string cause, const std::filesystem::path& contents)
{
    return std::move(cause) + "; the file is empty or can no longer be read, and its newest contents are whole in '" +
           PathToUtf8(contents) + "' until it is read or saved again";
}

} // namespace

std::filesystem::path EntryNameOnDisk(const std::filesystem::path& path)
{
    return path.filename();
}

std::string FailedSaveReason(std::string cause, const std::filesystem::path& target)
{
    LostFiles& lost = LostFilesOfThePage();
    const std::shared_lock lock(lost.Mutex);
    if (const auto file = lost.Find(target); file != lost.Files.end())
        return LostFileReason(std::move(cause), file->Contents);
    return KeptFileReason(std::move(cause), target);
}

void PutBackLostFile(const std::filesystem::path& target)
{
    LostFiles& lost = LostFilesOfThePage();
    const std::lock_guard lock(lost.Mutex);
    PutBack(lost, target);
}

std::filesystem::path PutBackLostFilesIn(const std::filesystem::path& folder)
{
    const std::filesystem::path inFolder = (folder / "").lexically_normal();
    LostFiles& lost = LostFilesOfThePage();
    const std::lock_guard lock(lost.Mutex);
    std::filesystem::path stillLost;
    // From the end, because PutBack takes the file off the list.
    for (std::size_t index = lost.Files.size(); index-- > 0;)
    {
        const std::filesystem::path target = lost.Files[index].Target;
        if (target.parent_path() / "" != inFolder)
            continue;
        PutBack(lost, target);
        // IsLost also says yes for an empty file, and the list keeps a file that was deleted. Only both mean a loss.
        if (lost.Find(target) != lost.Files.end() && IsLost(target))
            stillLost = target;
    }
    return stillLost;
}

int OpenWholeFile(const std::filesystem::path& path)
{
    return LookAtWholeFile(path, [&path] { return ::open(path.c_str(), O_RDONLY | O_CLOEXEC); });
}

int StatWholeFile(const std::filesystem::path& path, struct stat& status)
{
    return LookAtWholeFile(path, [&] { return ::stat(path.c_str(), &status); });
}

// The browser's storage refuses std::filesystem::copy_file, because it has no permission bits.
bool CopyBytes(const std::filesystem::path& from, const std::filesystem::path& to, std::string& reason)
{
    errno = 0;
    SharedFileReader in(from);
    std::ofstream out;
    const int64 size = in.Size();
    if (size >= 0)
        out.open(to, std::ios::binary | std::ios::trunc);
    if (size < 0 || !out)
    {
        reason = StreamFailureReason(size < 0 ? "the source could not be opened" : "the copy could not be opened");
        return false;
    }
    std::vector<char> block(kCopyBlockBytes);
    int64 copied = 0;
    int64 got = 0;
    do
    {
        got = in.Read(block.data(), block.size());
        out.write(block.data(), std::max<int64>(got, 0));
        copied += std::max<int64>(got, 0);
    } while (got > 0 && out);
    // The close writes the last bytes.
    out.close();
    if (out.fail())
        reason = StreamFailureReason("the write failed");
    else if (got < 0)
        reason = "another file took the place of the source during the copy, or the storage refused a read";
    else if (copied < size)
        reason = "the source got shorter during the copy";
    else
        return true;
    return false;
}

// The browser's storage has no links, so CopyTree meets none.
bool CopyLink(const std::filesystem::path&, const std::filesystem::path&, std::string& reason)
{
    reason = "the storage of the browser has no links";
    return false;
}

std::optional<std::filesystem::path> FindLinkCircle(const std::filesystem::path&)
{
    return std::nullopt;
}

bool PublishFile(const std::filesystem::path& temp, const std::filesystem::path& target, std::string* reason)
{
    assert(!NoFileIoScope::IsOn() && "PublishFile writes a file inside a NoFileIoScope mark");
    std::error_code error;
    const FileMove move = MoveInStorage(temp, target, error);
    if (move == FileMove::Moved)
        return true;
    std::error_code ignored;
    if (move == FileMove::Refused)
        std::filesystem::remove(temp, ignored);
    std::string why = move == FileMove::Lost ? LostFileReason(SystemReason(error), temp)
                                             : KeptFileReason(SystemReason(error), target);
    LOG_WARNING("FileSystem: could not publish '{}' as '{}' ({})", PathToUtf8(temp), PathToUtf8(target), why);
    if (reason)
        *reason = std::move(why);
    return false;
}

// The storage of the browser has no move that keeps a file that is there, so the look comes just before the move.
bool PublishNewFile(const std::filesystem::path& temp, const std::filesystem::path& target, std::string& reason)
{
    if (!IsNameTaken(target))
        return PublishFile(temp, target, &reason);
    std::error_code ignored;
    std::filesystem::remove(temp, ignored);
    reason = FailedSaveReason(NameTakenCause(target), target);
    LOG_WARNING("FileSystem: could not publish '{}' as the new file '{}' ({})", PathToUtf8(temp), PathToUtf8(target),
                reason);
    return false;
}

// The look comes just before the move here too.
std::error_code RenameToFreeName(const std::filesystem::path& from, const std::filesystem::path& to)
{
    assert(!NoFileIoScope::IsOn() && "RenameToFreeName renames an item inside a NoFileIoScope mark");
    if (IsNameTaken(to))
        return std::make_error_code(std::errc::file_exists);
    std::error_code error;
    (void)MoveInStorage(from, to, error);
    return error;
}

// The storage of the browser renames no folder, so the caller copies.
std::error_code RenameOnSameDrive(const std::filesystem::path&, const std::filesystem::path&)
{
    return std::make_error_code(std::errc::cross_device_link);
}

// The browser's storage has no links.
bool KeepFileAs(const std::filesystem::path& from, const std::filesystem::path& to, std::error_code& error)
{
    std::string reason;
    if (CopyBytes(from, to, reason))
        return true;
    LOG_WARNING("FileSystem: '{}' was not copied to '{}' ({})", PathToUtf8(from), PathToUtf8(to), reason);
    error = std::make_error_code(std::errc::io_error);
    return false;
}

// When the browser loses `to`, the next read of it gets the contents of `from` (PutBackLostFile).
bool MoveFileOver(const std::filesystem::path& from, const std::filesystem::path& to, std::error_code& error)
{
    return MoveInStorage(from, to, error) == FileMove::Moved;
}

bool CreateNewFile(const std::filesystem::path& path, std::error_code& error)
{
    assert(!NoFileIoScope::IsOn() && "CreateNewFile writes a file inside a NoFileIoScope mark");
    error.clear();
    std::FILE* const file = std::fopen(path.c_str(), "wbx"); // x: fails when the name is taken
    if (!file)
    {
        error.assign(errno, std::generic_category());
        return false;
    }
    std::fclose(file);
    return true;
}

} // namespace GameEngine::FileSystem
