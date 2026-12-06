#pragma once

#include "AssetCore/GUID.h"

#include <filesystem>
#include <string>

namespace GameEngine
{
class AssetManager;
namespace Ocean { class OceanDepthCacheAsset; }
} // namespace GameEngine

namespace GameEngine::Editor
{

// The asset a depth cache bake saved: its id and its file. The id is null when nothing was saved.
struct OceanDepthCacheSaveResult
{
    GUID Asset{};
    std::filesystem::path Path;
};

// Saves a baked depth cache as a project asset. The file is the one `boundAsset` names when that is a depth
// cache in the project; else a new file in the project's Ocean folder. The write is announced to the asset
// manager and reported, so an ocean that uses the asset gets the new data through its reload. On failure the
// id is null and outError says why.
OceanDepthCacheSaveResult SaveOceanDepthCacheAsset(AssetManager& assets, const Ocean::OceanDepthCacheAsset& cache,
                                                   const GUID& boundAsset, std::string& outError);

} // namespace GameEngine::Editor
