#pragma once

#include "Types/FunctionRef.h"

#include <filesystem>
#include <system_error>
#include <vector>

namespace GameEngine
{

struct AssetIgnoreRules;

/// What a walk does after an entry.
enum class AssetWalkStep
{
    Continue,
    SkipFolder, ///< Does not read the folder that the entry is.
    Stop,
};

/// Gets a file or a folder with its path, spelled under the root of the walk. It can move the path of a file away. The
/// entry comes from the listing: on Windows it has the write time and the size of the file, with no question more.
using AssetEntryVisitor = FunctionRef<AssetWalkStep(std::filesystem::path& path,
                                                    const std::filesystem::directory_entry& entry, bool isFolder)>;

/// Gives `visit` each file and each folder of `folder` that `rules` leave, with `root` as the asset root. A link to a
/// file is a file. A link to a folder is none, so a walk goes round no loop.
/// Returns why an entry is missing in what `visit` got, or no error.
std::error_code ReadAssetFolder(const std::filesystem::path& root, const std::filesystem::path& folder,
                                const AssetIgnoreRules& rules, AssetEntryVisitor visit);

/// ReadAssetFolder for `root` and for each folder that `visit` continues with. It opens each one on its own, so a
/// folder that gives no list, or a list with an entry of no kind, hides no other one. The log names it with the reason.
/// Returns these folders. One that went away during the walk is not among them: its parent has a new write time.
std::vector<std::filesystem::path> WalkAssetTree(const std::filesystem::path& root, const AssetIgnoreRules& rules,
                                                 AssetEntryVisitor visit);

/// Each file of the tree that WalkAssetTree finds.
std::vector<std::filesystem::path> ListAssetFiles(const std::filesystem::path& root, const AssetIgnoreRules& rules);

} // namespace GameEngine
