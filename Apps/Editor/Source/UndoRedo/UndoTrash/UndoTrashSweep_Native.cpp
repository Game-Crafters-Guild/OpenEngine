#include "UndoRedo/UndoTrash/UndoTrashSweep.h"

#include "FileSystem/FileSystem.h"
#include "FileSystem/ScopedFileLock.h"
#include "JobSystem/JobChannel.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"
#include "UndoRedo/UndoTrash/UndoTrash.h"

#include <cstddef>
#include <system_error>

namespace GameEngine::Editor
{
namespace
{

bool IsThere(const std::filesystem::path& path)
{
    std::error_code ec;
    return std::filesystem::exists(FileSystem::ExtendedLengthPath(path), ec) || ec;
}

// Removes the folders of steps that are left for the sweep, and the folder of the session when it is empty then. Gives
// the number of steps that keep their folder.
std::size_t SweepSession(const std::filesystem::path& sessionFolder)
{
    std::size_t kept = 0;
    const std::filesystem::path extended = FileSystem::ExtendedLengthPath(sessionFolder);
    for (const std::filesystem::path& found : FileSystem::ListDirectories(extended))
    {
        const std::filesystem::path step = sessionFolder / found.filename();
        if (!UndoTrash::IsLeftForSweep(step))
            ++kept;
        else if (const auto stopped = FileSystem::RemoveTree(step))
            Logger::Log::Warning("Undo: the old copy '{}' was not removed ({}). The next open of the project tries "
                                 "again.",
                                 PathToNativeUtf8(stopped->At), FileSystem::SystemReason(stopped->Reason));
    }
    std::error_code ec;
    std::filesystem::remove(extended, ec); // fails while something is in it
    return kept;
}

void SweepEndedSessions(const std::filesystem::path& undoTrash)
{
    if (!IsThere(undoTrash)) // no step of this project kept a copy yet
        return;
    std::size_t kept = 0;
    for (const std::filesystem::path& found : FileSystem::ListDirectories(FileSystem::ExtendedLengthPath(undoTrash)))
    {
        const std::filesystem::path sessionFolder = undoTrash / found.filename();
        std::filesystem::path lockFile = sessionFolder;
        lockFile += UndoTrash::kLockExtension;
        {
            const FileSystem::ScopedFileLock lock(lockFile, FileSystem::ScopedFileLock::Mode::Exclusive,
                                                  /*wait=*/false);
            if (!lock.IsLocked()) // the session lives, or the system does not say
                continue;
            kept += SweepSession(sessionFolder);
        }
        std::error_code ec;
        if (!IsThere(sessionFolder))
            std::filesystem::remove(FileSystem::ExtendedLengthPath(lockFile), ec);
    }
    if (kept > 0)
        Logger::Log::Warning("Undo: '{}' has {} {} of copies that an earlier session needed when it ended. They can be "
                             "the only copies of those files, so the editor keeps them. Take out what you need, then "
                             "delete the folders.",
                             PathToNativeUtf8(undoTrash), kept, kept == 1 ? "folder" : "folders");
}

} // namespace

UndoTrashSweep::UndoTrashSweep(::JobSystem::WorkStealingThreadPool& jobSystem)
    : m_Channel(std::make_unique<::JobSystem::JobChannel>(
          jobSystem, ::JobSystem::JobChannelDesc{.Name = "Undo trash", .MaxRunning = 1}))
{
}

UndoTrashSweep::~UndoTrashSweep() = default;

void UndoTrashSweep::OpenProject(const std::filesystem::path& projectRoot)
{
    UndoTrash::StartSession(projectRoot);
    // A quit can drop a sweep that has not started. The next open does it.
    (void)m_Channel->Submit([undoTrash = UndoTrash::FolderIn(projectRoot)] { SweepEndedSessions(undoTrash); });
}

} // namespace GameEngine::Editor
