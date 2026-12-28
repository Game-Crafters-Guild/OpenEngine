#include "Rendering/Materials/MaterialKeywordDerivation.h"

#include "Rendering/Materials/MaterialBlend/MaterialBlendComposite.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/Shader/ShaderCapabilityDetector.h"
#include "Rendering/Materials/Shader/ShaderComposer.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"
#include "Rendering/ShaderGraph/SgGraphCompiler.h"
#include "Rendering/ShaderGraph/SgTagParser.h"

#include <algorithm>
#include <variant>

namespace GameEngine::Rendering
{

namespace
{
// Hex tiling as the standard surface reads it: on when the hexTiling lane is at least 0.5.
// Documents author it as a float; the registry lands a bool or an int as 1 or 0.
bool IsHexTilingOn(const MaterialDocument& doc)
{
    const auto it = doc.properties.find("hexTiling");
    if (it == doc.properties.end())
        return false;
    if (const float* value = std::get_if<float>(&it->second))
        return *value >= 0.5f;
    if (const int32_t* value = std::get_if<int32_t>(&it->second))
        return *value >= 1;
    if (const bool* value = std::get_if<bool>(&it->second))
        return *value;
    return false;
}

bool DeclaresHeightMap(const std::vector<std::pair<std::string, uint8_t>>& slots)
{
    return std::any_of(slots.begin(), slots.end(),
                       [](const auto& slot) { return slot.first == kParallaxHeightMapSlot; });
}

// True when the authored surface is a shader graph that emits ModifyVertex. The read goes through the
// shader source cache, as the compose does, so the key follows the same bytes as the program.
bool SurfaceIsGraphVertexModifier(const std::string& surfaceShader, const std::filesystem::path& materialDir,
                                  const MaterialBuildContext& context)
{
    if (surfaceShader.empty())
        return false;
    std::string source;
    if (!ShaderComposer::ReadSourceFileText(ShaderComposer::ResolveSurfaceShaderPath(surfaceShader, materialDir, context),
                                            source))
        return false;
    if (!ShaderGraph::IsShaderGraphSource(source))
        return false;
    return ShaderGraph::SgGraphCompiler::EmitsVertexModifier(
        ShaderGraph::ParseGraphDocumentFromTags(ShaderGraph::ParseShaderGraphSource(source).TagBlock));
}
} // namespace

void ApplyVertexModifierKeyword(ShaderVariantKey& key,
                                const MaterialDocument& doc,
                                const std::filesystem::path& materialDir,
                                const MaterialBuildContext& context)
{
    key.materialKeywords =
        key.materialKeywords & ~(MaterialKeyword::HasVertexMod | MaterialKeyword::HasVertexOutputMod);

    if (doc.vertexModifier.empty())
    {
        if (SurfaceIsGraphVertexModifier(doc.surfaceShader, materialDir, context))
            key.materialKeywords |= MaterialKeyword::HasVertexMod;
        return;
    }

    const std::filesystem::path modifierPath =
        ShaderComposer::ResolveShaderReference(doc.vertexModifier, materialDir, context);
    // The modifier's form is read through the shader source cache, as the compose reads the modifier.
    std::string modifierSource;
    const ShaderCapability caps = ShaderComposer::ReadSourceFileText(modifierPath, modifierSource)
                                      ? ShaderCapabilityDetector::Detect(modifierSource)
                                      : ShaderCapability::None;

    key.materialKeywords |= HasCapability(caps, ShaderCapability::VertexOutputModifier)
                                ? MaterialKeyword::HasVertexOutputMod
                                : MaterialKeyword::HasVertexMod;
}

void ApplyAlphaModeKeywords(ShaderVariantKey& key, MaterialAlphaMode alphaMode,
                            const std::optional<MaterialBlendState>& blend)
{
    if (alphaMode == MaterialAlphaMode::Mask)
        key.materialKeywords |= MaterialKeyword::AlphaTest;
    if (alphaMode != MaterialAlphaMode::Blend)
        return;
    key.materialKeywords |= MaterialKeyword::AlphaBlend;
    switch (ClassifyBlendComposite(blend))
    {
    case BlendComposite::Over:
        break;
    case BlendComposite::PremultipliedOver:
        key.materialKeywords |= MaterialKeyword::PremultipliedBlend;
        break;
    case BlendComposite::AdditiveStraight:
    case BlendComposite::AdditivePremultiplied:
    case BlendComposite::AdditiveOther:
        key.materialKeywords |= MaterialKeyword::AdditiveBlend;
        break;
    case BlendComposite::Multiply:
        key.materialKeywords |= MaterialKeyword::MultiplyBlend;
        break;
    case BlendComposite::Other:
        key.materialKeywords |= MaterialKeyword::UnfoggedBlend;
        break;
    }
}

ParallaxRefusal ApplyParallaxKeyword(ShaderVariantKey& key,
                                     const MaterialDocument& doc,
                                     const std::vector<std::pair<std::string, uint8_t>>* surfaceSlots)
{
    key.materialKeywords = key.materialKeywords & ~MaterialKeyword::Parallax;

    const auto binding = doc.textures.find(kParallaxHeightMapSlot);
    if (binding == doc.textures.end() || binding->second.empty() || !surfaceSlots)
        return ParallaxRefusal::None;
    if (!DeclaresHeightMap(*surfaceSlots))
        return ParallaxRefusal::SurfaceHasNoHeightMap;
    if (IsHexTilingOn(doc))
        return ParallaxRefusal::HexTiling;

    key.materialKeywords |= MaterialKeyword::Parallax;
    return ParallaxRefusal::None;
}

std::string DescribeParallaxRefusal(ParallaxRefusal refusal, const std::string& surfaceName)
{
    switch (refusal)
    {
    case ParallaxRefusal::SurfaceHasNoHeightMap:
        return surfaceName + " does not use a Height map; bind it on a Standard PBR material";
    case ParallaxRefusal::HexTiling:
        return "Parallax cannot combine with hex tiling: turn Hex Tiling off, or remove the Height map";
    case ParallaxRefusal::None:
        break;
    }
    return {};
}

MaterialKeyword NarrowColorPassKeywords(MaterialKeyword materialKeywords, MaterialKeyword passKeywords)
{
    constexpr MaterialKeyword parallaxDepth = MaterialKeyword::ParallaxDepthOffset |
                                              MaterialKeyword::ParallaxDepthFromPrepass |
                                              MaterialKeyword::ParallaxPrepassDepthMultisample |
                                              MaterialKeyword::ParallaxDepthTolerance;
    // A surface shaded along the view ray writes its depth or tests at it, and never reads the prepass's.
    constexpr MaterialKeyword depthAlongRay =
        MaterialKeyword::ParallaxDepthOffset | MaterialKeyword::ParallaxDepthTolerance;
    if (!HasKeyword(materialKeywords, MaterialKeyword::Parallax))
    {
        const MaterialKeyword kept = HasKeyword(materialKeywords, MaterialKeyword::SurfaceShadesAlongRay)
                                         ? depthAlongRay
                                         : MaterialKeyword::None;
        passKeywords = passKeywords & ~(MaterialKeyword::ParallaxStepsView | (parallaxDepth & ~kept));
    }
    if (IsCompatShaderProfile())
        passKeywords = passKeywords & ~parallaxDepth;
    if (!HasKeyword(materialKeywords, MaterialKeyword::AlphaBlend) &&
        !HasKeyword(materialKeywords, MaterialKeyword::Transmission))
        passKeywords = passKeywords & ~MaterialKeyword::VolumetricFog;
    if (!HasKeyword(materialKeywords, MaterialKeyword::AlphaBlend) &&
        !HasKeyword(materialKeywords, MaterialKeyword::Transmission))
        passKeywords = passKeywords & ~MaterialKeyword::VolumetricClouds;
    return passKeywords;
}

} // namespace GameEngine::Rendering
