#include "UndoRedo/UndoTrash/UndoTrash.h"

#include "AssetCore/GUID.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#if defined(__EMSCRIPTEN__)
#include "FileSystem/AsyncFileLock.h"
#else
#include "FileSystem/ScopedFileLock.h"
#endif

#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::Editor::UndoTrash
{
namespace
{

#if defined(__EMSCRIPTEN__)
using SessionLock = FileSystem::AsyncFileLock;

// The name alone, because a Web Lock knows no file: two spellings of a path would be two locks.
std::filesystem::path LockOf(const std::filesystem::path& sessionFolder)
{
    return sessionFolder.filename() += kLockExtension;
}
#else
using SessionLock = FileSystem::ScopedFileLock;

std::filesystem::path LockOf(std::filesystem::path sessionFolder)
{
    return sessionFolder += kLockExtension;
}
#endif

struct Session
{
    std::string Name = GUID::Generate().ToString();
    // By the name of the lock. One, unless two parts of the editor spell the path of the project in two ways.
    std::vector<std::pair<std::filesystem::path, std::unique_ptr<SessionLock>>> Locks;
};

Session& CurrentSession()
{
    static Session s_Session;
    return s_Session;
}

const SessionLock& SessionLockOf(const std::filesystem::path& sessionFolder)
{
    auto& locks = CurrentSession().Locks;
    std::filesystem::path name = LockOf(sessionFolder);
    for (const auto& [heldName, lock] : locks)
        if (heldName == name)
            return *lock;
    auto lock = std::make_unique<SessionLock>(name);
    if (const std::string reason = lock->FailureReason(); !reason.empty())
        Logger::Log::Warning("Undo: this session has no lock for its copies in '{}' ({}). When the editor ends before "
                             "the steps leave the history, the copies stay there.",
                             PathToNativeUtf8(sessionFolder), reason);
    return *locks.emplace_back(std::move(name), std::move(lock)).second;
}

// A sweep looks only into the folders of sessions.
bool IsOfThisSession(const std::filesystem::path& stepFolder)
{
    return stepFolder.parent_path().filename() == CurrentSession().Name;
}

} // namespace

std::filesystem::path FolderIn(const std::filesystem::path& projectRoot)
{
    return projectRoot / ".Editor" / "UndoTrash";
}

void StartSession([[maybe_unused]] const std::filesystem::path& projectRoot)
{
    // A new name, so a sweep of the folder before it never meets a lock that this session takes.
    CurrentSession() = Session();
#if defined(__EMSCRIPTEN__)
    // Now, because the browser answers later, and until then no step is left for the sweep.
    (void)SessionLockOf(FolderIn(projectRoot) / CurrentSession().Name);
#endif
}

std::filesystem::path NewStepFolder(const std::filesystem::path& assetsRoot)
{
    const std::string step = GUID::Generate().ToString();
    return assetsRoot.empty() ? std::filesystem::temp_directory_path() / "GameEngineUndoTrash" / step
                              : FolderIn(assetsRoot.parent_path()) / CurrentSession().Name / step;
}

std::error_code MakeStepFolder(const std::filesystem::path& stepFolder)
{
    std::error_code ec;
    if (IsOfThisSession(stepFolder))
    {
        const std::filesystem::path sessionFolder = stepFolder.parent_path();
        std::filesystem::create_directories(FileSystem::ExtendedLengthPath(sessionFolder.parent_path()), ec);
        if (ec)
            return ec;
        // Before the folder is there, so a sweep never sees the folder of a session that lives without its lock.
        (void)SessionLockOf(sessionFolder);
    }
    std::filesystem::create_directories(FileSystem::ExtendedLengthPath(stepFolder), ec);
    return ec ? ec : KeepFromSweep(SweepMarkOf(stepFolder));
}

std::filesystem::path SweepMarkOf(const std::filesystem::path& stepFolder)
{
    return FileSystem::ExtendedLengthPath(stepFolder / kLeftForSweepFile);
}

void LeaveForSweep(const std::filesystem::path& stepFolder)
{
    if (!IsOfThisSession(stepFolder) || !SessionLockOf(stepFolder.parent_path()).IsLocked())
        return;
    std::error_code ec;
    std::filesystem::remove(FileSystem::ExtendedLengthPath(stepFolder / kNeededFile), ec);
    if (ec || !std::ofstream(SweepMarkOf(stepFolder), std::ios::binary))
        Logger::Log::Warning("Undo: the copies in '{}' could not be marked. When the editor ends before the step "
                             "leaves the history, they stay there. Make sure that the drive has free space.",
                             PathToNativeUtf8(stepFolder));
}

std::error_code KeepFromSweep(const std::filesystem::path& sweepMark) noexcept
{
    std::error_code ec;
    std::filesystem::remove(sweepMark, ec);
    if (!ec)
        return {};
    try
    {
        // Another program can have the file open, which stops no new file beside it.
        if (std::ofstream(sweepMark.parent_path() / kNeededFile, std::ios::binary))
            return {};
    }
    catch (...)
    {
        // Without memory the answer is the error of the removal.
    }
    return ec;
}

bool IsLeftForSweep(const std::filesystem::path& stepFolder)
{
    std::error_code ec;
    const bool isLeft = std::filesystem::exists(SweepMarkOf(stepFolder), ec);
    // Without an answer of the system the folder counts as needed.
    const bool isNeeded = std::filesystem::exists(FileSystem::ExtendedLengthPath(stepFolder / kNeededFile), ec) || ec;
    return isLeft && !isNeeded;
}

} // namespace GameEngine::Editor::UndoTrash
