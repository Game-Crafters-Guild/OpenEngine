#pragma once

#include <string>
#include <string_view>

namespace GameEngine
{
class AssetManager;
class GUID;
struct AssetMetadata;
} // namespace GameEngine

namespace GameEngine::ParticleInspectors
{

/// What a Lit renderer's Particle Sheet reference resolves to, for the inspector to say.
enum class ParticleSheetReference
{
    /// No reference: the particle is lit the same from every side.
    None,
    /// The sheet is loaded.
    Ready,
    /// The asset exists and is not loaded yet.
    Loading,
    /// No asset carries the GUID, the asset is not a Particle Sheet, or its load failed.
    Unavailable,
};

/// Whether a texture that a loaded sheet names is a registered asset with its file on disk.
enum class ParticleSheetTexture
{
    /// The sheet names none.
    Absent,
    Present,
    /// The sheet names one that no registered asset carries, or whose file is gone.
    Missing,
};

/// One texture of a loaded sheet: its state and the name its record gives (empty when the registry has none).
struct ParticleSheetTextureStatus
{
    ParticleSheetTexture State = ParticleSheetTexture::Absent;
    std::string Name;

    bool operator==(const ParticleSheetTextureStatus&) const = default;
};

/// A Particle Sheet reference and, for a loaded sheet, its textures and whether its channel layout keeps the particle's
/// opacity in light map A.
struct ParticleSheetStatus
{
    ParticleSheetReference Reference = ParticleSheetReference::None;
    ParticleSheetTextureStatus ColorTexture;
    ParticleSheetTextureStatus LightMapA;
    ParticleSheetTextureStatus LightMapB;
    bool OpacityInLightMapA = false;

    bool LightMapsPresent() const
    {
        return LightMapA.State == ParticleSheetTexture::Present && LightMapB.State == ParticleSheetTexture::Present;
    }

    bool operator==(const ParticleSheetStatus&) const = default;
};

/// "Light Map B (Smoke_neg)" for `label` and `texture`, or `label` alone when the registry has no name for it.
std::string NameSheetTexture(std::string_view label, const ParticleSheetTextureStatus& texture);

/// Resolves `sheet` against `assets`.
ParticleSheetStatus ResolveParticleSheetStatus(AssetManager& assets, const GUID& sheet);

/// The registry record of `sheet`: its file, and its name as the file spells it. Empty when no asset carries the GUID.
AssetMetadata FindParticleSheetMetadata(const AssetManager& assets, const GUID& sheet);

} // namespace GameEngine::ParticleInspectors
