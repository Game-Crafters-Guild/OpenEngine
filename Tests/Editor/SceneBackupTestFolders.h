#pragma once

#include "Editor/EditorPaths.h"
#include "Scene/SceneBackupRecovery.h"

#include "Types/PathUtils.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

namespace GameEngine::SceneBackupTests
{

// Removes the backup folders of the scenes in `scratch` that the registry has no GUID for: each folder in the
// Paths folder whose manifest records a path in `scratch`.
inline void RemoveBackupFoldersOfScratch(const std::filesystem::path& scratch)
{
    const std::string scratchName = PathToUtf8(scratch.filename());
    const std::filesystem::path paths = Editor::GetCurrentEditorProjectPaths().projectEditorRoot / "Backups" / "Paths";
    std::vector<std::filesystem::path> folders;
    std::error_code ec;
    for (auto it = std::filesystem::directory_iterator(paths, ec); !ec && it != std::filesystem::directory_iterator();
         it.increment(ec))
    {
        std::ifstream manifest(it->path() / "Manifest.json", std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(manifest)), std::istreambuf_iterator<char>());
        if (text.find(scratchName) != std::string::npos)
            folders.push_back(it->path());
    }
    for (const std::filesystem::path& folder : folders)
        std::filesystem::remove_all(folder, ec);
}

} // namespace GameEngine::SceneBackupTests
