#include "FileSystem/FileSystem.h"
#include "FileSystem/NoFileIoScope.h"

#include "FileSystem/RenameWithRetry.h"

#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <cassert>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <unistd.h>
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
} // namespace

bool CopyFileContents(const std::filesystem::path& from, const std::filesystem::path& to)
{
    assert(!NoFileIoScope::IsOn() && "CopyFileContents copies a file inside a NoFileIoScope mark");
    if (from.empty() || to.empty())
        return false;
    std::error_code ec;
    const auto parent = to.parent_path();
    if (!parent.empty())
        std::filesystem::create_directories(ExtendedLengthPath(parent), ec);
    std::filesystem::path extendedFrom;
    std::filesystem::path extendedTo;
    if (!ec)
        std::filesystem::copy_file(SystemPathOf(from, extendedFrom), SystemPathOf(to, extendedTo),
                                   std::filesystem::copy_options::overwrite_existing, ec);
    if (ec)
        LOG_WARNING("FileSystem: copy '{}' -> '{}' failed ({})", PathToUtf8(from), PathToUtf8(to), ec.message());
    return !ec;
}

bool CopyTree(const std::filesystem::path& from, const std::filesystem::path& to)
{
    assert(!NoFileIoScope::IsOn() && "CopyTree copies a tree inside a NoFileIoScope mark");
    if (from.empty() || to.empty())
        return false;
    std::error_code ec;
    const auto parent = to.parent_path();
    if (!parent.empty())
        std::filesystem::create_directories(ExtendedLengthPath(parent), ec);
    if (!ec)
        std::filesystem::copy(ExtendedLengthPath(from), ExtendedLengthPath(to),
                              std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing,
                              ec);
    if (ec)
        LOG_WARNING("FileSystem: copy '{}' -> '{}' failed ({})", PathToUtf8(from), PathToUtf8(to), ec.message());
    return !ec;
}

bool PublishFile(const std::filesystem::path& temp, const std::filesystem::path& target)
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
        if (std::filesystem::equivalent(systemTemp, systemTarget, ec))
            return true; // Publishing a file as itself changes nothing.
        std::filesystem::remove(systemTemp, ec);
        LOG_WARNING("FileSystem: '{}' is read-only, so it was not replaced. Make it writable, then try again.",
                    PathToUtf8(target));
        return false;
    }
    if (RenameWithRetry(systemTemp, systemTarget, {}, ec))
        return true;

    // Publication must preserve the previous complete destination if the
    // replacement fails. Copying over it in place would truncate it before a
    // later write error; these callers already stage beside the destination,
    // so no cross-volume fallback is needed.
    std::error_code removeEc;
    std::filesystem::remove(systemTemp, removeEc);
    LOG_WARNING("FileSystem: could not publish '{}' as '{}' ({})", PathToUtf8(temp), PathToUtf8(target),
                ec.message());
    return false;
}

} // namespace GameEngine::FileSystem
