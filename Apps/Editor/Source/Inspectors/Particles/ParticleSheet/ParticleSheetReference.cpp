#include "Inspectors/Particles/ParticleSheet/ParticleSheetReference.h"

#include "Assets/AssetManager.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetAsset.h"

#include <filesystem>
#include <format>
#include <memory>
#include <system_error>

namespace GameEngine::ParticleInspectors
{
namespace
{
// Present when the registry knows the texture and its file is on disk: a deleted file keeps its record until the
// next start.
ParticleSheetTextureStatus TextureStatus(const AssetManager& assets, const GUID& texture)
{
    if (texture.IsNull())
        return {};
    AssetMetadata metadata;
    std::error_code error;
    const bool known = assets.GetRegistry().TryGetAssetMetadata(texture, metadata) && !metadata.Path.empty();
    const bool present = known && std::filesystem::exists(metadata.Path, error);
    return {present ? ParticleSheetTexture::Present : ParticleSheetTexture::Missing, known ? metadata.Name : ""};
}
} // namespace

std::string NameSheetTexture(std::string_view label, const ParticleSheetTextureStatus& texture)
{
    return texture.Name.empty() ? std::string(label) : std::format("{} ({})", label, texture.Name);
}

ParticleSheetStatus ResolveParticleSheetStatus(AssetManager& assets, const GUID& sheet)
{
    if (sheet.IsNull())
        return {};
    if (const auto loaded = assets.GetAsset(sheet))
    {
        const auto asset = std::dynamic_pointer_cast<Particles::ParticleSheetAsset>(loaded);
        if (!asset || !asset->Document())
            return {ParticleSheetReference::Unavailable};
        const Particles::ParticleSheet resolved = asset->Resolve(assets);
        return {ParticleSheetReference::Ready, TextureStatus(assets, resolved.Color),
                TextureStatus(assets, resolved.LightMapA), TextureStatus(assets, resolved.LightMapB),
                resolved.Packing == Particles::ParticleSheetPacking::RightTopBackRgba};
    }
    if (!assets.GetRegistry().IsAssetRegistered(sheet) || assets.IsLoadSuppressed(sheet))
        return {ParticleSheetReference::Unavailable};
    return {ParticleSheetReference::Loading};
}

AssetMetadata FindParticleSheetMetadata(const AssetManager& assets, const GUID& sheet)
{
    AssetMetadata metadata;
    if (sheet.IsNull() || !assets.GetRegistry().TryGetAssetMetadata(sheet, metadata))
        return {};
    return metadata;
}

} // namespace GameEngine::ParticleInspectors
