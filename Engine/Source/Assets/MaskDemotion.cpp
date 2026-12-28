#include "Assets/MaskDemotion.h"

#include <algorithm>
#include <vector>

namespace GameEngine
{
std::optional<float> DocumentEffectiveBaseAlpha(const MaterialDocument& doc)
{
    float baseAlpha = 1.0f;
    if (auto it = doc.properties.find("baseColor"); it != doc.properties.end())
    {
        const auto* v = std::get_if<std::vector<float>>(&it->second);
        if (!v || v->size() < 4)
            return std::nullopt;
        baseAlpha = (*v)[3];
    }
    if (auto it = doc.properties.find("opacity"); it != doc.properties.end())
    {
        if (const float* o = std::get_if<float>(&it->second))
            baseAlpha = std::max(0.0f, *o);
        else if (const int32_t* oi = std::get_if<int32_t>(&it->second))
            baseAlpha = std::max(0.0f, static_cast<float>(*oi));
        else
            return std::nullopt;
    }
    return baseAlpha;
}

bool MaskDocumentMayDemote(const MaterialDocument& doc)
{
    constexpr float kOpaqueBaseAlphaMin = 0.999f;
    constexpr float kMaxDemotableAlphaCutoff = 0.99f;

    if (doc.alphaMode != MaterialAlphaMode::Mask)
        return false;
    // A surface graph compiles as THE surface regardless of what surfaceShader currently says
    // (ResolveSurfaceShaderFromGraph overwrites it downstream), and graph opacity can be procedural.
    if (!doc.surfaceGraph.empty() || !doc.surfaceGraphGuid.empty())
        return false;
    // Only surfaces whose opacity is provably albedo.a * uBaseColor.a * vertexColor.a: custom surface shaders may
    // derive opacity elsewhere.
    const bool analyzableSurface =
        doc.surfaceShader == "Surfaces/standard_pbr.glsl" || doc.surfaceShader == "Surfaces/standard_pbr_extended.glsl";
    if (!analyzableSurface || !doc.surfaceShaderGuid.empty())
        return false;
    // Without ignoreVertexColor the variant samples vertex alpha, which can attenuate opacity below the cutoff on
    // meshes with COLOR_0.
    if (!doc.ignoreVertexColor)
        return false;
    const std::optional<float> baseAlpha = DocumentEffectiveBaseAlpha(doc);
    if (!baseAlpha || *baseAlpha < kOpaqueBaseAlphaMin)
        return false;
    const std::optional<float> cutoff = doc.AuthoredAlphaCutoff();
    return cutoff && *cutoff <= kMaxDemotableAlphaCutoff;
}

bool MaskDocumentNamesAlbedo(const MaterialDocument& doc)
{
    const auto texIt = doc.textures.find("albedoMap");
    return texIt != doc.textures.end() && !texIt->second.empty();
}

MaskDemotion MaskDemotionOf(const MaterialDocument& doc, FunctionRef<std::optional<TextureAlphaFacts>()> albedoFacts)
{
    if (!MaskDocumentMayDemote(doc))
        return MaskDemotion::Kept;
    if (!MaskDocumentNamesAlbedo(doc))
        return MaskDemotion::NoAlbedo;
    const std::optional<TextureAlphaFacts> facts = albedoFacts();
    if (!facts || !TextureAlphaCannotDiscard(*facts, *doc.AuthoredAlphaCutoff()))
        return MaskDemotion::Kept;
    return facts->NoAlphaSource ? MaskDemotion::NoAlphaChannel : MaskDemotion::LowestAlpha;
}
} // namespace GameEngine
