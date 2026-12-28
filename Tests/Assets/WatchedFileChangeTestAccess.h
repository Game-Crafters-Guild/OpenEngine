#pragma once

#include "Assets/AssetManager.h"

namespace GameEngine
{

// Gives an event of the file watcher to a manager that watches no folder.
struct WatchedFileChangeTestAccess
{
    static void Report(AssetManager& manager, const FileChangeEvent& event)
    {
        manager.OnWatchedFileChanged(event, kAssetSourceAliasProject);
    }
};

} // namespace GameEngine
