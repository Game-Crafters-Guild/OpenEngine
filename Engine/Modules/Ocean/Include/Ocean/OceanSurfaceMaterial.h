#pragma once

#include "AssetCore/GUID.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"

#include <bit>
#include <cstddef>
#include <cstdint>

namespace GameEngine::Ocean
{

/// The built-in ocean surface material, in one place for its two consumers:
/// OceanForwardContributor registers it at runtime, and MaterialVariantCook
/// cooks its variants offline so a compiler-less runtime (web) can still draw
/// the surface. Both must agree byte-for-byte on the document and keywords —
/// the shader cache is keyed on the composed source and the variant key.

/// The keywords of its pass that the surface compiles in; the other pass keywords leave its program
/// unchanged. HeightFog: the surface takes the view's height fog by its own distance.
/// SSSRNormalRoughness: the pass keeps writing the screen-space reflection slices, so the
/// reflections replace the water's own reflection. SkyLightSphere: the water takes a spherical planet's
/// sky light. SkyLightFlatHeight: the water takes a flat planet's sky light by height.
inline constexpr Rendering::MaterialKeyword kOceanSurfacePassKeywords =
    Rendering::MaterialKeyword::HeightFog | Rendering::MaterialKeyword::SSSRNormalRoughness |
    Rendering::MaterialKeyword::SkyLightSphere | Rendering::MaterialKeyword::SkyLightFlatHeight;

/// The number of subsets of kOceanSurfacePassKeywords: the surface registers once per subset that a pass
/// draws with, on first use. A pass never holds both sky light keywords.
inline constexpr std::size_t kOceanSurfacePassKeywordSetCount =
    std::size_t{1} << std::popcount(static_cast<std::uint64_t>(kOceanSurfacePassKeywords));

/// The subset of kOceanSurfacePassKeywords at `index` (below kOceanSurfacePassKeywordSetCount). Bit i
/// of `index` stands for the i-th lowest keyword of kOceanSurfacePassKeywords.
Rendering::MaterialKeyword OceanSurfacePassKeywordSet(std::size_t index);

/// The programs of the surface. A fragment kill costs every fragment its early depth test, also where the kill is
/// never taken, so only the program of a sea with holes holds one.
enum class OceanSurfaceProgram : std::uint8_t
{
    Open,    ///< No fragment kill: the sea has no hole.
    Clipped, ///< Kills the fragments in the holes that the clip state cuts.
};
inline constexpr std::size_t kOceanSurfaceProgramCount = 2u;
/// The count of surface registrations: one per subset of kOceanSurfacePassKeywords and program.
inline constexpr std::size_t kOceanSurfaceRegistrationCount =
    kOceanSurfacePassKeywordSetCount * kOceanSurfaceProgramCount;

/// Stable derived GUID for `program` of the surface registered with `passKeywords & kOceanSurfacePassKeywords`
/// (not a real asset GUID).
const GUID& OceanSurfaceMaterialGuid(Rendering::MaterialKeyword passKeywords, OceanSurfaceProgram program);

/// The material document that `program` of the surface registers: StandardPBR lighting with the
/// ocean surface shader and clipmap vertex modifier.
MaterialDocument BuildOceanSurfaceMaterialDocument(OceanSurfaceProgram program);

/// The pass keywords the surface registers with. IBL is included only when the
/// process is NOT on the compat shader profile — the compat fragment stage has
/// no sampler budget for the IBL trio (same budget that gates world materials).
Rendering::MaterialKeyword OceanSurfaceMaterialKeywords(bool compatProfile);

} // namespace GameEngine::Ocean
