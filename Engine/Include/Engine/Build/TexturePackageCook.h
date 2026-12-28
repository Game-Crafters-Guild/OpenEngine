#pragma once

#include "Assets/TextureCook.h"
#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "Engine/Build/AssetCollector.h"
#include "Types/FlatMap.h"

#include <optional>
#include <vector>

namespace JobSystem
{
class WorkStealingThreadPool;
}

namespace GameEngine
{
class AssetRegistry;

// What the packaged materials need of one texture: the cook usage that serves every slot that
// binds it, the lowest cutoff of the Mask materials that read it as opacity, and whether the
// surface of a material that binds it declares that slot `linear`.
struct PackagedTextureBinding
{
    TextureCookUsage Usage = TextureCookUsage::Auto;
    std::optional<float> MaskCutoff;
    bool LinearData = false;
};

// Read staged CPU material documents and the `// @texture` declarations of their surfaces, and the
// asset textures of the FullscreenShader and TemporalFullscreenShader passes of staged render graphs
// (Color); resolve paths through the existing source-aware AssetManager resolver. Ambiguous/custom use stays Auto.
FlatMap<GUID, PackagedTextureBinding> CollectPackagedTextureBindings(
    const std::filesystem::path& contentRoot, const AssetManifest& manifest, const AssetManager& manager);

// Copy authored texture metadata, then fill the usage and color the slots need (WidenTextureCookUsage)
// and, where the source infers import settings as the editor does, the Mask coverage default. A
// declared-linear slot stages `linear` over an explicit value, as the editor's bind reads it.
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
// record's kTexturePackagedMetaKey; and one payload for each way that the materials of a model
// read one of its embedded images (EmbeddedTextureClass), named as the editor's cook names it, with
// the images' uses in the model's record (kModelEmbeddedTextureUsesMetaKey). A model that does not load ships
// none and logs a warning that names it. The staged source is deleted once its payload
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
// calling thread. `replacedSources` gets each staged source that a payload
// replaced and the bake deleted, lexically normal: the pack leaves those entries out.
bool StagePackagedTextureCooks(const std::filesystem::path& contentRoot,
                              const AssetManifest& manifest,
                              const AssetRegistry& sourceRegistry,
                              TextureCookWorkers* encodeWorkers,
                              JobSystem::WorkStealingThreadPool* manifestParsePool,
                              const std::function<bool()>& cancelRequested,
                              TexturePackageCookStats& stats,
                              std::vector<std::filesystem::path>& replacedSources,
                              std::string& error);
} // namespace GameEngine
