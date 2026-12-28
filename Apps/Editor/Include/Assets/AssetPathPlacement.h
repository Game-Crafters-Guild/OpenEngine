#pragma once

#include "Assets/AssetManager.h"
#include "Assets/AssetRename.h"
#include "Assets/ExpectedAssetWrite.h"
#include "FileSystem/FileSystem.h"
#include "Types/FunctionRef.h"

#include <filesystem>
#include <functional>
#include <span>
#include <vector>

namespace GameEngine::Editor
{

class UndoRedoService;

/// Copies the files `paths` into `folder` and returns the paths of the copies. A name that is taken there gets a
/// number. One notice says why a file could not be copied, and the Log names each one.
std::vector<std::filesystem::path> CopyAssetPathsInto(std::span<const std::filesystem::path> paths,
                                                      const std::filesystem::path& folder, AssetManager* assets);

/// The new path of each of the files and folders `paths` in `folder`, for RunAssetMoves. A name that is taken there, or
/// by another one of `paths`, gets a number.
std::vector<AssetRenamePlan> PlanAssetMoves(std::span<const std::filesystem::path> paths,
                                            const std::filesystem::path& folder);

/// Moves the files and folders of `moves` as one step of `undo` (null records none), all or none. What the system does
/// not rename into its new folder, such as a folder that goes to another drive, is copied and then deleted, and that is
/// no undo step; when the copy is not whole or the system does not delete the original, the copy goes again. A name
/// that was taken after the plan, also during the copy, is not written over. One notice says why a path was not moved.
/// `onMoved` gets the new paths, and the paths after each undo and redo of the step.
void RunAssetMoves(std::vector<AssetRenamePlan> moves, AssetManager* assets, UndoRedoService* undo,
                   std::function<void(std::span<const std::filesystem::path>)> onMoved);

/// Runs `write`, which makes or changes the file or the folder `path`, as this process's own write: the watcher can
/// report such a file earlier than this thread, and that report would apply it a second time. What is at `path` then is
/// reported, also when `write` failed: the watcher's report of a file that another program put there meanwhile does not
/// count either. Gives the answer of `write`. `assets` can be null.
inline bool WriteAnnounced(AssetManager* assets, const std::filesystem::path& path, FunctionRef<bool()> write)
{
    if (!assets)
        return write();
    ExpectedAssetWrite expected = assets->ExpectWritesUnder(path);
    const bool isWritten = write();
    if (FileSystem::IsEntryOnDisk(path))
        expected.Report(path);
    return isWritten;
}

} // namespace GameEngine::Editor
