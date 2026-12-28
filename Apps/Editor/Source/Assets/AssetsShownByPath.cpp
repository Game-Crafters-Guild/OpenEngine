#include "Assets/AssetsShownByPath.h"

#include "AssetCore/AssetTypes.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetPathKey.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ReferencesFoundByPath.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <filesystem>
#include <tuple>
#include <utility>

namespace GameEngine
{
namespace
{
std::string NameOfUser(const std::filesystem::path& file, AssetType type, const std::filesystem::path& assetRoot)
{
    if (IsUnderAssetDir(assetRoot, file))
        return AssetDisplayPath(file, assetRoot);
    if (type == AssetType::Material)
        return "A material without a file of its own";
    // The references of a restored backup and of a scene that has no file yet are under no file.
    return file.empty() ? "The open scene" : PathToNativeUtf8(file);
}
} // namespace

std::vector<AssetShownByPath> CollectAssetsShownByPath(AssetManager& assets)
{
    std::vector<AssetShownByPath> shown;
    AssetRegistry& registry = assets.GetRegistry();
    const std::filesystem::path assetRoot = registry.GetAssetRoot();
    for (const ReferenceFoundByPath& reference : assets.GetReferencesFoundByPath().GetAll())
    {
        AssetMetadata found;
        if (!registry.TryGetAssetMetadata(reference.Found, found) || !registry.HasAssetFile(reference.Found))
            continue;
        AssetMetadata user;
        if (!registry.TryGetAssetMetadata(reference.User, user)) // else the record knows a new name of the file
        {
            // A texture lookup knows only the GUID of its material.
            const bool isMaterial = !reference.User.IsNull() && reference.UserFile.empty();
            user.Type = isMaterial ? AssetType::Material
                                   : GetAssetTypeFromExtension(PathToUtf8(reference.UserFile.extension()));
            user.Path = reference.UserFile;
        }
        shown.push_back({.User = reference.User,
                         .Guid = reference.Guid,
                         .UserName = NameOfUser(user.Path, user.Type, assetRoot),
                         .ShownFile = AssetDisplayPath(found.Path, assetRoot),
                         .Advice = std::string(AdviceForReferenceFoundByPath(user.Type)),
                         .Places = reference.Places});
    }
    std::ranges::sort(shown, [](const AssetShownByPath& left, const AssetShownByPath& right)
                      { return std::tie(left.UserName, left.ShownFile, left.Guid) <
                               std::tie(right.UserName, right.ShownFile, right.Guid); });
    return shown;
}

std::string DescribeAssetShownByPath(const AssetShownByPath& shown)
{
    return DescribeReferenceFoundByPath(shown.UserName, shown.ShownFile, shown.Places, shown.Advice) +
           " The Missing Assets panel lists it.";
}

} // namespace GameEngine
