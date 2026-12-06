#pragma once

#include "Assets/TextureCook.h"
#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "Engine/Build/AssetCollector.h"
#include "Types/FlatMap.h"

#include <optional>

namespace JobSystem
{
class WorkStealingThreadPool;
}

namespace GameEngine
{
class AssetRegistry;

// What the packaged materials need of one texture: the cook usage that serves every slot that
// binds it, and the lowest cutoff of the Mask materials that read it as opacity.
struct PackagedTextureBinding
{
    TextureCookUsage Usage = TextureCookUsage::Auto;
    std::optional<float> MaskCutoff;
};

// Read staged CPU material documents; resolve paths through the existing source-aware
// AssetManager resolver. All bindings participate: ambiguous/custom use stays Auto.
FlatMap<GUID, PackagedTextureBinding> CollectPackagedTextureBindings(
    const std::filesystem::path& contentRoot, const AssetManifest& manifest, const AssetManager& manager);

// Copy authored texture metadata, then fill the usage and color the slots need (WidenTextureCookUsage)
// and, where the source infers import settings as the editor does, the Mask coverage default.
// Never writes back into the authoring registry.
void StageTextureImportMetadata(const AssetRegistry& registry, const AssetManifestEntry& entry,
                                const PackagedTextureBinding& binding, AssetDatabase::AssetRecord& record);

struct TexturePackageCookStats
{
    size_t Textures = 0;
    size_t UnclassifiedTextures = 0;
    size_t SkippedTextures = 0;
    size_t Artifacts = 0;
    size_t ReusedArtifacts = 0;
    uint64 Bytes = 0;
};

// Bake the textures already copied to the staging tree, using that tree's
// authoritative .assetmanifest metadata: one payload per texture, named by the
// record's kTexturePackagedMetaKey. The staged source is deleted once its payload
// ships, except for an unclassified texture and a texture that a packaged scene or
// prefab names as a terrain heightmap (`sourceRegistry`'s dependency edges): those
// readers open the source by path. Original cache artifacts are reusable only
// under the exact shared source/settings key and after KTX2 validation, and a
// payload the bake encodes is also published into the source mount's derived
// cache, where the editor's next load adopts it.
// Failure/cancellation leaves the final export untouched (BuildPipeline publishes
// the staging tree only after success); no partial KTX2 file is published.
// `encodeWorkers` spreads each bake across a pool (CookTexture's `workers`); null
// bakes on the calling thread. `manifestParsePool` parses each staged
// `.assetmanifest` (AssetStore_TextJsonl's parse pool); null parses on the
// calling thread.
bool StagePackagedTextureCooks(const std::filesystem::path& contentRoot,
                              const AssetManifest& manifest,
                              const AssetRegistry& sourceRegistry,
                              TextureCookWorkers* encodeWorkers,
                              JobSystem::WorkStealingThreadPool* manifestParsePool,
                              const std::function<bool()>& cancelRequested,
                              TexturePackageCookStats& stats,
                              std::string& error);
} // namespace GameEngine
