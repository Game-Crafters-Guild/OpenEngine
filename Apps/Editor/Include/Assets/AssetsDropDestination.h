#pragma once

#include "FileSystem/FileSystem.h"
#include "UI/Interaction/Types.h"

#include <filesystem>

namespace GameEngine::Editor
{

struct AssetPathsDragPayload;

/// The folder a drop on an Assets view lands in. Refusal is set, and Path empty, where the view takes no drop.
struct AssetsDropDestination
{
    std::filesystem::path Path;
    const char* Refusal = nullptr;
};

/// The kind of the Assets folder tree row under the pointer of a drop.
enum class AssetsTreeDropRow
{
    /// The space under the rows.
    None,
    Folder,
    SmartFolder,
    OnlineAssets,
};

/// The folder tree is in name order, so a place between two rows means nothing: a drop on a folder row lands in
/// that folder, `rowFolder`. Smart folders, Online Assets and the space under the rows take no drop.
AssetsDropDestination FolderTreeDropDestination(AssetsTreeDropRow row, const std::filesystem::path& rowFolder);

/// Whether the asset files of `payload` can move into the folder `dest` (copy into it when `copy`). A refusal
/// says what is wrong in a sentence; for a file that is in `dest` already it names `dest`.
UI::Interaction::DropFeedback CanPlaceAssetPathsIn(const AssetPathsDragPayload& payload,
                                                   const std::filesystem::path& dest, bool copy);

/// What a drop makes of a link. A copy is a file of its own, so an edit of the copy leaves the original as it is. A
/// move takes the link itself.
FileSystem::Links LinksInDrop(bool copy);

} // namespace GameEngine::Editor
