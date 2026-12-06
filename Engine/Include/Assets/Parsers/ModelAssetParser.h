#pragma once

#include "Assets/ParserRegistry.h"
#include "Assets/ModelAsset.h"

namespace GameEngine
{

// Model Asset Parser - handles .obj, .gltf, .glb, .fbx (via vendored ufbx),
// and .blend (via vendored fbtBlend).
class ModelAssetParser final : public AssetParser
{
  public:
    AssetType GetAssetType() const override { return AssetType::Model; }

    std::vector<std::string> GetSupportedExtensions() const override
    {
        return {
            ".obj",
            ".gltf",
            ".glb",
            ".fbx",
            ".blend",
        };
    }

    AssetParseResult Parse(const AssetMetadata& metadata, [[maybe_unused]] AssetManager& assetManager) override
    {
        try
        {
            auto asset = std::make_shared<ModelAsset>(metadata.Guid, metadata.Path);
            return AssetParseResult(asset);
        }
        catch (const std::exception& e)
        {
            return AssetParseResult(false, "Failed to create model asset: " + std::string(e.what()));
        }
    }

    std::string GetName() const override { return "ModelAssetParser"; }

    int GetPriority() const override { return 100; }

    // Emit an edge for each file a model's load reads: the external images and buffer files of a glTF or .glb, and
    // one edge per material map of an .fbx that names a texture file. Data URIs are skipped. Other formats (.obj,
    // .blend) return true with no edges, because the syntactic fallback cannot run on binary content.
    bool ExtractDependencies(const GUID& referrer,
                             const AssetMetadata& metadata,
                             DepEdgeSink& sink) const override;

    // The payload, then a glTF's external buffers and the external images it copies (ModelAsset::NextLoadStep).
    AssetLoadStep NextLoadStep(const AssetMetadata& metadata, AssetLoadState& state,
                               const AssetRegistry& registry) const override;
};

} // namespace GameEngine
