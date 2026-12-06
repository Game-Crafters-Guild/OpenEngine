#include "Ocean/OceanDepthCacheSave.h"

#include "Assets/AssetCreation.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Ocean/OceanDepthCacheAsset.h"
#include "Types/PathUtils.h"

#include <string_view>
#include <system_error>

namespace GameEngine::Editor
{
namespace
{
constexpr std::string_view kProjectOceanFolder = "Ocean";
constexpr std::string_view kDepthCacheStem = "Depth Cache";
constexpr std::string_view kDepthCacheExtension = ".oceandepth";

// The file of `boundAsset` when it is a depth cache in the project; else a new file in the project's Ocean
// folder. Empty, with the reason in outError, when no project is open or no file name is free.
std::filesystem::path DepthCacheTarget(AssetManager& assets, const GUID& boundAsset, std::string& outError)
{
    AssetRegistry& registry = assets.GetRegistry();
    AssetMetadata metadata{};
    if (!boundAsset.IsNull() && registry.TryGetAssetMetadata(boundAsset, metadata) &&
        metadata.Type == AssetType::OceanDepthCache &&
        registry.GetImportSettingsOrigin(metadata.Path).SourceAlias == kAssetSourceAliasProject)
        return metadata.Path;

    const std::filesystem::path projectRoot = registry.GetSourceRoot(kAssetSourceAliasProject);
    if (projectRoot.empty())
    {
        outError = "No project is open; open a project to save the depth cache into it.";
        return {};
    }
    const std::filesystem::path folder = projectRoot / kProjectOceanFolder;
    const std::filesystem::path path =
        MakeUniqueFilePath(folder, std::string(kDepthCacheStem), std::string(kDepthCacheExtension));
    if (path.empty())
        outError = "No free file name for the depth cache in " + PathToUtf8(folder) + ".";
    return path;
}
} // namespace

OceanDepthCacheSaveResult SaveOceanDepthCacheAsset(AssetManager& assets, const Ocean::OceanDepthCacheAsset& cache,
                                                   const GUID& boundAsset, std::string& outError)
{
    const std::filesystem::path path = DepthCacheTarget(assets, boundAsset, outError);
    if (path.empty())
        return {};
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    ExpectedAssetWrite write = assets.ExpectWrite(path);
    if (!cache.SaveBinary(path, &outError))
        return {};
    write.Report(path);

    const auto registered = assets.GetRegistry().RegisterAssetByPath(path);
    if (!registered.IsOk())
    {
        outError = "Saved " + PathToUtf8(path) + ", but the asset system did not register it.";
        return {};
    }
    return {registered.Value(), path};
}

} // namespace GameEngine::Editor
