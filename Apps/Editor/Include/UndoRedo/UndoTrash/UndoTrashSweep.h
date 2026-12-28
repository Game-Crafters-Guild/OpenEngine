#pragma once

#include <filesystem>
#include <memory>

namespace JobSystem
{
class JobChannel;
class WorkStealingThreadPool;
} // namespace JobSystem

namespace GameEngine::Editor
{

/// Removes the copies that the undo steps of ended sessions left in a project (UndoTrash.h). A session has ended when
/// its lock is free. A step that did not leave its folder for this keeps it, because the copies in it can be the only
/// ones, and the Log says so. One per editor, made after the job system and destroyed before it.
class UndoTrashSweep
{
  public:
    explicit UndoTrashSweep(::JobSystem::WorkStealingThreadPool& jobSystem);
    ~UndoTrashSweep();
    UndoTrashSweep(const UndoTrashSweep&) = delete;
    UndoTrashSweep& operator=(const UndoTrashSweep&) = delete;

    /// Starts the session of the project that opens (UndoTrash::StartSession), then removes what ended sessions left in
    /// it, off the calling thread, or in the browser on the web.
    void OpenProject(const std::filesystem::path& projectRoot);

  private:
    std::unique_ptr<::JobSystem::JobChannel> m_Channel; // null on the web
};

} // namespace GameEngine::Editor
