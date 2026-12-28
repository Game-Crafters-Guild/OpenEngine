#include "Ocean/OceanSurfaceMaterial.h"
#include "OceanSurfaceMaterialInternal.h"

#include <array>
#include <string>

namespace GameEngine::Ocean
{
namespace
{
// The user keyword of the clipped program: ocean_surface.glsl reads it as GE_USER_OCEAN_CLIP.
constexpr const char* kClipKeyword = "OCEAN_CLIP";

std::array<GUID, kOceanSurfaceRegistrationCount> DeriveSurfaceGuids()
{
    std::array<GUID, kOceanSurfaceRegistrationCount> guids{};
    for (std::size_t set = 0u; set < kOceanSurfacePassKeywordSetCount; ++set)
    {
        const Rendering::MaterialKeyword passKeywords = OceanSurfacePassKeywordSet(set);
        const std::string name = "ocean/default_material/pass_keywords/" +
                                 std::to_string(static_cast<std::uint64_t>(passKeywords));
        guids[OceanSurfaceRegistrationIndex(passKeywords, OceanSurfaceProgram::Open)] = GUID::Derive(GUID{}, name);
        guids[OceanSurfaceRegistrationIndex(passKeywords, OceanSurfaceProgram::Clipped)] =
            GUID::Derive(GUID{}, name + "/clipped");
    }
    return guids;
}

// Bit i of a set's index stands for the i-th lowest keyword of kOceanSurfacePassKeywords.
std::size_t PassKeywordSetIndex(Rendering::MaterialKeyword passKeywords)
{
    const std::uint64_t keywords = static_cast<std::uint64_t>(passKeywords);
    std::uint64_t mask = static_cast<std::uint64_t>(kOceanSurfacePassKeywords);
    std::size_t index = 0u;
    for (std::size_t bit = 0u; mask != 0u; ++bit, mask &= mask - 1u)
        if ((keywords & mask & ~(mask - 1u)) != 0u)
            index |= std::size_t{1} << bit;
    return index;
}
} // namespace

std::size_t OceanSurfaceRegistrationIndex(Rendering::MaterialKeyword passKeywords, OceanSurfaceProgram program)
{
    return PassKeywordSetIndex(passKeywords) * kOceanSurfaceProgramCount + static_cast<std::size_t>(program);
}

Rendering::MaterialKeyword OceanSurfacePassKeywordSet(std::size_t index)
{
    std::uint64_t mask = static_cast<std::uint64_t>(kOceanSurfacePassKeywords);
    std::uint64_t keywords = 0u;
    for (std::size_t bit = 0u; mask != 0u; ++bit, mask &= mask - 1u)
        if (((index >> bit) & 1u) != 0u)
            keywords |= mask & ~(mask - 1u);
    return static_cast<Rendering::MaterialKeyword>(keywords);
}

const GUID& OceanSurfaceMaterialGuid(Rendering::MaterialKeyword passKeywords, OceanSurfaceProgram program)
{
    static const std::array<GUID, kOceanSurfaceRegistrationCount> guids = DeriveSurfaceGuids();
    return guids[OceanSurfaceRegistrationIndex(passKeywords, program)];
}

MaterialDocument BuildOceanSurfaceMaterialDocument(OceanSurfaceProgram program)
{
    MaterialDocument doc{};
    doc.materialName = program == OceanSurfaceProgram::Clipped ? "Ocean/Clipped" : "Ocean/Default";
    if (program == OceanSurfaceProgram::Clipped)
        doc.keywords = {kClipKeyword};
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Ocean/ocean_surface.glsl";
    doc.vertexModifier = "Ocean/ocean_vertex_modifier.glsl";
    doc.alphaMode = MaterialAlphaMode::Opaque;
    return doc;
}

Rendering::MaterialKeyword OceanSurfaceMaterialKeywords(bool compatProfile)
{
    using Rendering::MaterialKeyword;
    // HasVertexMod mirrors MaterialRegistry::Register, which stamps it for any
    // document with a vertexModifier (the build service later adds
    // HasVertexOutputMod from capability detection — the runtime key carries
    // BOTH). The offline cook keys with these exact keywords, so leaving it out
    // cooks a variant the runtime never addresses.
    MaterialKeyword keywords = MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows |
                               MaterialKeyword::Instanced |
                               MaterialKeyword::ProceduralVertexOutput |
                               MaterialKeyword::HasVertexMod;
    if (!compatProfile)
        keywords = keywords | MaterialKeyword::IBL;
    return keywords;
}

} // namespace GameEngine::Ocean
