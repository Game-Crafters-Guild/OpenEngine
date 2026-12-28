#pragma once

#include "AssetCore/GUID.h"
#include "Types/Types.h"

#include <string>
#include <vector>

namespace GameEngine
{
class AssetManager;

// An asset that is shown only because its file is at the path that a scene, a prefab, a material or an animation names.
// The project does not know the asset that the user of the reference asks for, so another one can be meant. The texts
// are for a person who does not know what a GUID is.
struct AssetShownByPath
{
    GUID User; // the scene, prefab, material or animation. Null for the open scene when it was not read from a file.
    GUID Guid; // the asset that the user asks for
    std::string UserName;  // the path of the user relative to the asset root, or what it is when it has no such path
    std::string ShownFile; // the path of the shown asset, relative to the asset root
    std::string Advice;    // what to do for each of the two cases: the shown asset is the right one, or a wrong one
    uint32 Places = 0;     // how often a scene names the asset, 0 when nobody counted

    bool operator==(const AssetShownByPath&) const = default;
};

// The references that the loads of this session found by their path (ReferencesFoundByPath) and whose shown file is
// still there, in the order of the user's name.
std::vector<AssetShownByPath> CollectAssetsShownByPath(AssetManager& assets);

// The line of the log for `shown`.
std::string DescribeAssetShownByPath(const AssetShownByPath& shown);

} // namespace GameEngine
