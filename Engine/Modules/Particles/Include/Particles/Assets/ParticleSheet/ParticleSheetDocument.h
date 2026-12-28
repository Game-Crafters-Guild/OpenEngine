#pragma once

#include "AssetCore/GUID.h"
#include "Types/Types.h"

#include <string>
#include <string_view>

namespace GameEngine::Particles
{

/// The name a user reads for the asset: in the Editor, in the docs and in every refusal.
inline constexpr std::string_view kParticleSheetName = "Particle Sheet";
/// The file extension of a Particle Sheet.
inline constexpr std::string_view kParticleSheetExtension = ".particlesheet";

/// How a pair of light maps packs the six directions of the sprite.
enum class ParticleSheetPacking : uint32
{
    /// Map A holds +X/+Y/+Z, map B -X/-Y/-Z.
    SignedAxes = 0,
    /// Map A holds right/top/back/opacity, map B left/bottom/front/emission.
    RightTopBackRgba = 1,
    /// Map A holds top/left/right, map B bottom/back/front.
    TopLeftRightBottomBackFront = 2,
};

/// The most cells a Particle Sheet's grid has along one side.
inline constexpr uint32 kMaxParticleSheetGridCells = 256u;

/// The Imported source: the textures named by GUID or by an asset path, and how the light maps pack.
struct ParticleSheetImported
{
    /// The optional color texture; empty keeps the material's texture or the procedural shape.
    std::string Color;
    std::string LightMapA;
    std::string LightMapB;
    ParticleSheetPacking Packing = ParticleSheetPacking::SignedAxes;
    /// The grid every texture of the sheet plays on.
    uint32 Columns = 1u;
    uint32 Rows = 1u;
    /// Cells the sheet plays; 0 plays every cell.
    uint32 FrameCount = 0u;

    bool operator==(const ParticleSheetImported&) const = default;
};

/// A Particle Sheet (.particlesheet) as authored: the Imported source's inputs and the values every source shares.
struct ParticleSheetDocument
{
    /// The engine version that wrote the file; a newer source names it in the refusal of an older engine.
    std::string EngineVersion;
    /// Power on the directional response; 1 keeps the light maps as made.
    float32 Contrast = 1.0f;
    ParticleSheetImported Imported;

    bool operator==(const ParticleSheetDocument&) const = default;
};

/// What a Particle Sheet gives a renderer, whatever its source: the textures by GUID, the packing, the
/// grid and the contrast. A null GUID names no texture.
struct ParticleSheet
{
    GUID Color{};
    GUID LightMapA{};
    GUID LightMapB{};
    ParticleSheetPacking Packing = ParticleSheetPacking::SignedAxes;
    uint32 Columns = 1u;
    uint32 Rows = 1u;
    uint32 FrameCount = 0u;
    float32 Contrast = 1.0f;

    /// Both light maps resolve: the sheet gives the particle a directional response.
    bool HasLightMaps() const { return !LightMapA.IsNull() && !LightMapB.IsNull(); }

    bool operator==(const ParticleSheet&) const = default;
};

} // namespace GameEngine::Particles
