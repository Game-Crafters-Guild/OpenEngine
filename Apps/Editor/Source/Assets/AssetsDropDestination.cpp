#include "Assets/AssetsDropDestination.h"

#include "Assets/AssetPathKey.h"
#include "Editor/DragDropPayloads.h"
#include "Types/PathUtils.h"

#include <string>

namespace GameEngine::Editor
{

namespace
{

// The name the folder tree shows for `folder`; a trailing separator does not name another folder.
std::string FolderName(const std::filesystem::path& folder)
{
    return PathToUtf8(folder.has_filename() ? folder.filename() : folder.parent_path().filename());
}

} // namespace

AssetsDropDestination FolderTreeDropDestination(AssetsTreeDropRow row, const std::filesystem::path& rowFolder)
{
    switch (row)
    {
    case AssetsTreeDropRow::Folder:
        return {rowFolder, nullptr};
    case AssetsTreeDropRow::SmartFolder:
        return {{}, "A smart folder takes no drop. Drop onto a folder."};
    case AssetsTreeDropRow::OnlineAssets:
        return {{}, "Online Assets is read-only."};
    case AssetsTreeDropRow::None:
        break;
    }
    return {{}, "Drop onto a folder."};
}

UI::Interaction::DropFeedback CanPlaceAssetPathsIn(const AssetPathsDragPayload& payload,
                                                   const std::filesystem::path& dest, bool copy)
{
    const std::string destKey = AssetPathKey(dest);
    for (const auto& src : payload.paths)
    {
        if (src.empty())
            continue;
        if (AssetPathKey(src) == destKey)
            return {false, "A folder cannot be dropped into itself."};
        const bool folder = std::filesystem::is_directory(src);
        if (folder)
        {
            if (copy)
                return {false, "A folder can be moved but not copied."};
            if (IsUnderAssetDir(src, dest))
                return {false, "A folder cannot be moved into its own subfolder."};
        }
        if (IsDirectChildOfAssetDir(dest, src))
            return {false, std::string(folder ? "This folder" : "This file") + " is already in " + FolderName(dest) + "."};
    }
    return {true, {}};
}

FileSystem::Links LinksInDrop(bool copy)
{
    return copy ? FileSystem::Links::Follow : FileSystem::Links::Keep;
}

} // namespace GameEngine::Editor
