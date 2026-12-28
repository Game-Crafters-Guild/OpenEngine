#include "Engine/Rendering/DDGIUberMaterialBake.h"

#include "Engine/Rendering/DDGIEmissive.h"
#include "Engine/Rendering/DDGIMaterialMapAtlas.h"
#include "Engine/Rendering/Material.h"
#include "Mathematics/Vector4.h"
#include "Rendering/Materials/LegacyMaterialLanes.h"
#include "Rendering/Materials/MaterialParamsLayout.h"
#include "Rendering/Materials/Shader/ShaderPropertyTable.h"
#include "Types/Color.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace GameEngine::Engine::Renderer
{
namespace
{

const float* BlockAt(const MaterialGpuParams& params, uint32_t byteOffset)
{
    return reinterpret_cast<const float*>(reinterpret_cast<const uint8_t*>(&params) + byteOffset);
}

// `count` floats of `name` as the surface sees them, found by NAME: a surface
// that declares its properties packs them in declaration order, so nothing sits
// at a fixed lane — the shipped waterfall_fx puts panSpeed on lane 0 and
// waterColor on lane 1, exactly where a fixed reader would look for base colour
// and metallic. A declared surface answers from its own table: the block where
// the name has a lane, the declaration's default where the compiler folded it
// to a constant (an adapter read no surface redeclares). Every other surface
// answers from the shared legacy map. A name the material does not author at
// all reads `fallback` in every component.
void ReadParam(const Material& material, const MaterialGpuParams& params, std::string_view name,
               float* out, uint32_t count, float fallback)
{
    std::fill_n(out, count, fallback);
    const float* source = nullptr;
    uint32_t components = 0;
    if (const Rendering::ShaderPropertyTable* declared = material.GetDeclaredProperties();
        declared && declared->HasSurfaceDeclarations)
    {
        const Rendering::ShaderProperty* prop = declared->Find(name);
        if (!prop)
            return;
        source = prop->HasLane ? BlockAt(params, prop->ByteOffset) : prop->Default.data();
        components = prop->ComponentCount();
    }
    else if (const Rendering::LegacyMaterialLane* lane = Rendering::FindLegacyMaterialLane(name))
    {
        source = BlockAt(params, Rendering::LegacyLaneByteOffset(*lane));
        components = lane->Components;
    }
    else
    {
        return;
    }
    std::copy_n(source, std::min(count, components), out);
}

// The first `count` lanes of a color property as a scene-linear color; the
// lanes past `count` read 0.
ColorLinear ReadColorParam(const Material& material, const MaterialGpuParams& params, std::string_view name,
                           uint32_t count, float fallback)
{
    Mathematics::Vector4 lanes(0.0f, 0.0f, 0.0f, 0.0f);
    ReadParam(material, params, name, lanes.v, count, fallback);
    return ColorLinear(lanes.x, lanes.y, lanes.z, lanes.w);
}

} // namespace

// The material record the software kernel shades with. Reads the same PARAMETERS
// ddgi_trace_hw.comp reads out of the MaterialParams SSBO (base colour,
// metallic/roughness, emission) so the two lanes light a surface identically on
// every surface that addresses the block by lane name. On a surface that
// declares its properties the two disagree: this side follows the declaration,
// the hardware kernel still indexes fixed lanes because the GLSL has no
// per-material lane map to follow (design doc §10 owns closing that);
// the emission luminance is folded into EmissiveR/G/B here because
// the reference's record has no separate intensity field; a bound emissive map
// multiplies that colour, as on the raster surface. It is scene-linear: the
// authored nits are divided by the reference-white anchor (ComputeDDGIEmissive),
// matching the raster surface and the hardware lane.
// The map slots (12 albedo, 15 encoded diffuse mean, 16 emissive) come from the
// shared DDGIMaterialMapAtlas, which the hardware lane reads through its own
// table. The uv transform (18..21, 26, 27) is the albedo slot's rows, which the
// hardware lane reads from the material row, so textured surfaces agree too.
SceneBvh::UberMaterial BakeUberMaterial(const Material* material,
                                        const DDGIMaterialMapAtlas* atlas)
{
    SceneBvh::UberMaterial baked{};
    if (!material)
        return baked;  // white, non-metal, non-emissive — never fail the sweep over a material

    const std::array<float, 8> uvRows = material->GetTextureTransformRows(TextureSlot::kAlbedo);
    baked.UvRow0X = uvRows[0];
    baked.UvRow0Y = uvRows[1];
    baked.UvRow0Z = uvRows[2];
    baked.UvRow1X = uvRows[4];
    baked.UvRow1Y = uvRows[5];
    baked.UvRow1Z = uvRows[6];

    const DDGIMaterialMapAtlas::MaterialRecord* maps = nullptr;
    if (atlas)
    {
        maps = &atlas->GetRecordForMaterialSlot(material->GetGpuSceneMaterialIndex());
        baked.AlbedoMapLayer     = maps->AlbedoLayer;
        baked.EncodedDiffuseMean = DDGIMaterialMapAtlas::EncodeMeanDiffuseLayerZ(maps->MeanDiffusePacked);
        baked.EmissiveMapLayer   = maps->EmissiveLayer;
    }
    // Glass passes the emitter-proxy shadow walk of the software kernel, as the
    // hardware lane's TLAS mask passes kInstanceFlagTransmissive.
    baked.Transmission = IsTransmissiveMaterial(*material) ? 1.0f : 0.0f;

    MaterialGpuParams params{};
    const uint32_t copyBytes = std::min<uint32_t>(material->GetCacheSize(), sizeof(params));
    if (copyBytes == 0)
        return baked;
    std::memcpy(&params, material->GetCacheData(), copyBytes);

    // Defaults are the raster surface's own: an opaque white non-metal at the
    // mid roughness the standard adapter assumes, so a material that authors
    // none of these bounces neutral light rather than black.
    const ColorLinear baseColor = ReadColorParam(*material, params, "baseColor", 4, 1.0f);
    float metallic = 0.0f;
    ReadParam(*material, params, "metallic", &metallic, 1, 0.0f);
    float roughness = 0.5f;
    ReadParam(*material, params, "roughness", &roughness, 1, 0.5f);
    const ColorLinear emissiveTint = ReadColorParam(*material, params, "emissive", 3, 0.0f);
    float emissionLuminance = 0.0f;
    ReadParam(*material, params, "emissionLuminance", &emissionLuminance, 1, 0.0f);

    baked.BaseColorR        = baseColor.r;
    baked.BaseColorG        = baseColor.g;
    baked.BaseColorB        = baseColor.b;
    baked.Opacity           = baseColor.a;
    baked.Metalness         = metallic;
    baked.Roughness         = roughness;
    // Overflow materials unpack the linear diffuse mean into BaseColor and zero Metalness.
    // Starts from the CPU seed on frame 0 and refines from GPU readback once complete.
    if (maps && maps->AlbedoLayer <= DDGIMaterialMapAtlas::kOverflowLayer + 0.5f)
    {
        const ColorLinear meanRgb = DDGIMaterialMapAtlas::UnpackMeanDiffuseRgb(maps->MeanDiffusePacked);
        baked.BaseColorR         = meanRgb.r;
        baked.BaseColorG         = meanRgb.g;
        baked.BaseColorB         = meanRgb.b;
        baked.Metalness          = 0.0f;
        baked.AlbedoMapLayer     = DDGIMaterialMapAtlas::kNoLayer;
        baked.EncodedDiffuseMean = DDGIMaterialMapAtlas::kNoLayer;
    }
    // Authored emission (tint x nits) folded to scene-linear by the reference-
    // white anchor, so the software lane emits exactly what the raster surface
    // shows rather than 203x hotter.
    const DDGIEmissive emissive = ComputeDDGIEmissive(emissiveTint, emissionLuminance);
    baked.EmissiveR         = emissive.Color.r;
    baked.EmissiveG         = emissive.Color.g;
    baked.EmissiveB         = emissive.Color.b;
    return baked;
}

} // namespace GameEngine::Engine::Renderer
