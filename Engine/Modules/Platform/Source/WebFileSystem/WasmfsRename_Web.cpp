// The rename of WASMFS, in place of its own (`--wrap` in the target WebFileSystem). WASMFS's own holds a folder and
// then locks those above it, while a path look-up locks from the top down, so two threads can wait for each other for
// good. This one walks up with one lock at a time and holds the two folders from the top down.

#include <emscripten/version.h>

#if __EMSCRIPTEN_MAJOR__ != 6 || __EMSCRIPTEN_MINOR__ != 0 || __EMSCRIPTEN_TINY__ != 5
#error "This file replaces __syscall_renameat of Emscripten 6.0.5. Read that function in system/lib/wasmfs/syscalls.cpp \
of this version. If it holds no folder while it locks one above it, delete this file and the --wrap option of the \
target WebFileSystem. If not, take over its other changes and set the version here. From 7.0.0 the browser's storage \
refuses to rename over a file that is open for reading: give PublishFile on the web the retries of the native one."
#endif

// The private headers of WASMFS (system/lib/wasmfs).
#include "file.h"
#include "paths.h"
#include "wasmfs.h"

#include <algorithm>
#include <cerrno>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace
{

using File = std::shared_ptr<wasmfs::File>;
using Folder = std::shared_ptr<wasmfs::Directory>;

// The limits of WASMFS's other calls (syscalls.cpp).
constexpr size_t kMaxNameBytes = 255;
constexpr mode_t kAnyWrite = 0222;

// `folder` and each folder above it, the root last. Only a rename moves a folder, and one rename runs at a time, so the
// list stays true with no lock held. A removed folder has none above it.
std::vector<Folder> FolderAndThoseAbove(Folder folder)
{
    std::vector<Folder> chain;
    // The root is its own parent.
    while (folder && (chain.empty() || folder != chain.back()))
    {
        Folder above = folder->locked().getParent();
        chain.push_back(std::move(folder));
        folder = std::move(above);
    }
    return chain;
}

bool Holds(const std::vector<Folder>& folders, const File& file)
{
    return std::ranges::any_of(folders, [&file](const Folder& folder) { return folder == file; });
}

} // namespace

// The results of renameat(2): 0 or a negative errno, with the checks of WASMFS's own rename.
extern "C" int __wrap___syscall_renameat(int fromBase, const char* fromPath, int toBase, const char* toPath)
{
    static std::mutex oneAtATime;
    const std::lock_guard<std::mutex> thisRename(oneAtATime);

    auto parsedFrom = wasmfs::path::parseParent(fromPath, fromBase);
    if (const long error = parsedFrom.getError())
        return static_cast<int>(error);
    auto parsedTo = wasmfs::path::parseParent(toPath, toBase);
    if (const long error = parsedTo.getError())
        return static_cast<int>(error);
    const Folder from = parsedFrom.getParentChild().first;
    const Folder to = parsedTo.getParentChild().first;
    const std::string fromName(parsedFrom.getParentChild().second);
    const std::string toName(parsedTo.getParentChild().second);
    if (toName.size() > kMaxNameBytes)
        return -ENAMETOOLONG;

    const std::vector<Folder> aboveFrom = FolderAndThoseAbove(from);
    const std::vector<Folder> aboveTo = FolderAndThoseAbove(to);
    std::optional<wasmfs::Directory::Handle> heldFrom;
    std::optional<wasmfs::Directory::Handle> heldTo;
    File moved;
    File replaced;
    // Each entry is read before the next folder is held: the look-up of an entry can lock it.
    const auto holdFrom = [&] {
        heldFrom.emplace(from);
        moved = heldFrom->getChild(fromName);
    };
    const auto holdTo = [&] {
        heldTo.emplace(to);
        replaced = heldTo->getChild(toName);
    };
    if (Holds(aboveFrom, to))
    {
        holdTo();
        holdFrom();
    }
    else
    {
        holdFrom();
        holdTo();
    }

    if (!moved)
        return -ENOENT;
    if (moved == replaced)
        return 0;
    const Folder root = wasmfs::wasmFS.getRootDirectory();
    if (moved == root || replaced == root)
        return -EBUSY;
    if (!(heldFrom->getMode() & kAnyWrite) || !(heldTo->getMode() & kAnyWrite))
        return -EACCES;
    if (from->getBackend() != to->getBackend())
        return -EXDEV;
    if (Holds(aboveTo, moved))
        return -EINVAL;
    const bool movesFolder = moved->is<wasmfs::Directory>();
    if (replaced && !replaced->is<wasmfs::Directory>() && movesFolder)
        return -ENOTDIR;
    if (const Folder folder = replaced ? replaced->dynCast<wasmfs::Directory>() : nullptr)
    {
        if (!movesFolder)
            return -EISDIR;
        // A folder above the moved one holds it. It takes no lock here: the folder below it is held already.
        if (Holds(aboveFrom, replaced) || folder->locked().getNumEntries() > 0)
            return -ENOTEMPTY;
    }
    return heldTo->insertMove(toName, moved);
}
