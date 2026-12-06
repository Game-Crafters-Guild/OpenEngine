#pragma once

#include "Assets/ParserRegistry.h"
#include "Animation/TimelineAsset.h"

namespace GameEngine
{

// Timeline Asset Parser — handles .timeline JSON documents (composite multi-track timelines).
// Mirrors MaterialAssetParser: the parser only constructs the asset; AssetManager calls
// Asset::Load() afterwards, which reads and compiles the file.
class TimelineAssetParser final : public AssetParser
{
public:
    AssetType GetAssetType() const override { return AssetType::Timeline; }

    std::vector<std::string> GetSupportedExtensions() const override { return {".timeline"}; }

    AssetParseResult Parse(const AssetMetadata& metadata, [[maybe_unused]] AssetManager& assetManager) override
    {
        try
        {
            auto asset = std::make_shared<Animation::TimelineAsset>(metadata.Guid, metadata.Path);
            return AssetParseResult(asset);
        }
        catch (const std::exception& e)
        {
            return AssetParseResult(false, std::string("Failed to create timeline asset: ") + e.what());
        }
    }

    std::string GetName() const override { return "TimelineAssetParser"; }
    int GetPriority() const override { return 110; }
};

} // namespace GameEngine
