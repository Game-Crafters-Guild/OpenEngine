#pragma once

#include "Assets/ParserRegistry.h"

namespace GameEngine::Particles
{

/// Parser for Particle Sheets (.particlesheet). Creates the asset, which reads the file itself.
class ParticleSheetParser final : public AssetParser
{
  public:
    AssetType GetAssetType() const override { return AssetType::ParticleSheet; }
    std::vector<std::string> GetSupportedExtensions() const override;
    AssetParseResult Parse(const AssetMetadata& metadata, AssetManager& assetManager) override;
    std::string GetName() const override { return "ParticleSheetParser"; }
    int GetPriority() const override { return 100; }
    /// A sheet references its color sheet and its two light maps.
    bool ExtractDependencies(const GUID& referrer, const AssetMetadata& metadata, DepEdgeSink& sink) const override;
};

} // namespace GameEngine::Particles
