#pragma once

#include "AssetCore/AssetTypes.h"
#include "Assets/AudioAsset.h"
#include "Assets/ParserRegistry.h"

namespace GameEngine
{

// Audio asset parser for the registered audio extensions.
class AudioAssetParser final : public AssetParser
{
  public:
    AssetType GetAssetType() const override { return AssetType::Audio; }

    std::vector<std::string> GetSupportedExtensions() const override
    {
        return GetDefaultExtensionsForAssetType(AssetType::Audio);
    }

    AssetParseResult Parse(const AssetMetadata& metadata, [[maybe_unused]] AssetManager& assetManager) override
    {
        try
        {
            auto asset = std::make_shared<AudioAsset>(metadata.Guid, metadata.Path);
            return AssetParseResult(asset);
        }
        catch (const std::exception& e)
        {
            return AssetParseResult(false, "Failed to create audio asset: " + std::string(e.what()));
        }
    }

    std::string GetName() const override { return "AudioAssetParser"; }

    int GetPriority() const override { return 100; }
};

} // namespace GameEngine
