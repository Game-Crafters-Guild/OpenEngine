#include "Particles/Rendering/ParticleMaterials.h"

#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Components/Rendering/ParticleRenderer.h"
#include "Engine/Rendering/PackageShaderDirs.h"
#include "GPUFogParticles/GPUFogParticlesMaterial.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetDocument.h"
#include "Rendering/Materials/MaterialBlend/MaterialBlendComposite.h"
#include "Rendering/Materials/Shader/ShaderComposer.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace GameEngine::Particles
{
namespace
{
// The procedural smoke particles draw without a material asset: the GPU fog layers, denser and
// softer-edged than the fog material's own defaults.
MaterialDocument ProceduralSmokeMaterial()
{
    constexpr float kSimpleNoiseScale = 24.0f;
    constexpr float kVoronoiScale = 6.0f;
    constexpr float kSimpleNoiseAmount = 0.75f;
    constexpr float kSimplexNoiseAmount = 0.15f;
    constexpr float kVoronoiNoiseAmount = 0.55f;
    constexpr float kRadialMaskPower = 1.35f;
    constexpr float kEdgeSoftness = 0.22f;
    MaterialDocument doc = GPUFogParticles::CreateDefaultMaterial("Particle Material");
    doc.properties[std::string(GPUFogParticles::kSimpleNoiseScale)] = kSimpleNoiseScale;
    doc.properties[std::string(GPUFogParticles::kVoronoiScale)] = kVoronoiScale;
    doc.properties[std::string(GPUFogParticles::kSimpleNoiseAmount)] = kSimpleNoiseAmount;
    doc.properties[std::string(GPUFogParticles::kSimplexNoiseAmount)] = kSimplexNoiseAmount;
    doc.properties[std::string(GPUFogParticles::kVoronoiNoiseAmount)] = kVoronoiNoiseAmount;
    doc.properties[std::string(GPUFogParticles::kRadialMaskPower)] = kRadialMaskPower;
    doc.properties[std::string(GPUFogParticles::kEdgeSoftness)] = kEdgeSoftness;
    return doc;
}

// Whether an unlit particle takes the exposure weight of `source`. Only an Unlit material's weight counts: the load
// fills 1 into every StandardPBR material, so there the value does not show that an author chose it.
bool AuthorsUnlitExposureWeight(const MaterialDocument* source)
{
    return source && source->lightingModel == Rendering::LightingModel::kUnlitName &&
           source->properties.contains("emissiveExposureWeight");
}

// Whether the blend scales a particle's color by its alpha: source factor SrcAlpha, as in straight alpha and in
// SrcAlpha / One. Min and Max take no factor.
bool BlendScalesColorByAlpha(const std::optional<MaterialBlendState>& authored)
{
    const MaterialBlendState blend = authored.value_or(MaterialBlendState{});
    return blend.SrcColorFactor == MaterialBlendFactor::SrcAlpha && blend.ColorOp != MaterialBlendOp::Min &&
           blend.ColorOp != MaterialBlendOp::Max;
}

// The power of the near fade a particle's colour and emission take beyond what the alpha already gives
// them (GE_ParticleNearFadeColorScale). The alpha always carries the fade once.
// - Add, destination OneMinusSrcAlpha: the sprite hides what is behind it by its faded alpha, so its
//   colour fades exactly as much. Source SrcAlpha (straight alpha) gets that from the alpha: 0. Source
//   One (premultiplied, the hybrid blend) does not: 1.
// - Add, destination One (additive): nothing hides behind the sprite and the colour fades as the square
//   of the fade, which spreads the dimming of a bright glow over a bright scene across the band. Source
//   SrcAlpha takes one fade from the alpha: 1. Source One takes both here: 2.
// - Every other blend (multiply DstColor / Zero and Zero / SrcColor, replace with destination Zero, a
//   destination of SrcAlpha, Min, Max, the subtractions): 0. Fading such a colour toward 0 does not
//   fade the sprite, it darkens or blackens what is behind it; left alone, a multiply sprite's tint
//   still collapses with the sprite at the end of the fade.
float NearFadeColorExponent(const std::optional<MaterialBlendState>& authored)
{
    switch (ClassifyBlendComposite(authored))
    {
    case BlendComposite::PremultipliedOver:
    case BlendComposite::AdditiveStraight:
        return 1.0f;
    case BlendComposite::AdditivePremultiplied:
        return 2.0f;
    case BlendComposite::Over:
    case BlendComposite::AdditiveOther:
    case BlendComposite::Multiply:
    case BlendComposite::Other:
        break;
    }
    return 0.0f;
}

// How the vertex stage keeps the light of a sprite it draws one pixel wide (GE_ParticleHeldSize): 1 where the alpha
// carries the light (straight alpha, SrcAlpha / One), 2 where the colour also does (premultiplied, One / One), 0 for
// every other blend: a multiply or a min darkens what is behind it by its colour, not by its area.
float SubpixelHold(const std::optional<MaterialBlendState>& authored)
{
    switch (ClassifyBlendComposite(authored))
    {
    case BlendComposite::Over:
    case BlendComposite::AdditiveStraight:
        return 1.0f;
    case BlendComposite::PremultipliedOver:
    case BlendComposite::AdditivePremultiplied:
        return 2.0f;
    case BlendComposite::AdditiveOther:
    case BlendComposite::Multiply:
    case BlendComposite::Other:
        break;
    }
    return 0.0f;
}
} // namespace

std::vector<std::string> ParticleSurfaceTextureKeys(const AssetManager& assets)
{
    struct SurfaceKeys
    {
        const AssetManager* Manager = nullptr;
        uint64_t SourceSetVersion = 0;
        std::filesystem::path AssetRoot;
        std::vector<std::string> Keys;
    };
    // The shader roots are read again only when the manager, its asset root or its mount set changes. The asset
    // root separates two managers that one address held in turn.
    thread_local SurfaceKeys cached;
    const uint64_t version = assets.GetSourceSetVersion();
    std::filesystem::path assetRoot = assets.GetAssetRoot();
    if (cached.Manager == &assets && cached.SourceSetVersion == version && cached.AssetRoot == assetRoot)
        return cached.Keys;
    Rendering::MaterialBuildContext context;
    FillMaterialSourceRoots(assets, context);
    const std::optional<Rendering::TextureSlotResolution> slots =
        Rendering::ShaderComposer::ResolveTextureSlotsOfSurface(std::string(kParticleSurfaceShader), {}, context);
    cached.Manager = &assets;
    cached.SourceSetVersion = version;
    cached.AssetRoot = std::move(assetRoot);
    cached.Keys.clear();
    if (slots)
        for (const auto& [name, ordinal] : slots->DeclaredSlots)
            cached.Keys.push_back(name);
    return cached.Keys;
}

Components::ParticleRenderer WithParticleSheetCells(const Components::ParticleRenderer& renderer,
                                                    const ParticleSheet* sheet)
{
    Components::ParticleRenderer cells = renderer;
    if (!sheet || renderer.Lighting != Components::ParticleLightingMode::Lit)
        return cells;
    cells.Texture.Set(sheet->Color);
    cells.Columns = sheet->Columns;
    cells.Rows = sheet->Rows;
    cells.FrameCount = sheet->FrameCount;
    return cells;
}

MaterialDocument BuildParticleRenderMaterialDocument(const Components::ParticleRenderer& authored,
                                                     const ParticleSheet* sheet, const MaterialDocument* source,
                                                     std::span<const std::string> surfaceTextureKeys)
{
    using Components::ParticleLightingMode;
    const Components::ParticleRenderer renderer = WithParticleSheetCells(authored, sheet);
    MaterialDocument doc = source ? *source : ProceduralSmokeMaterial();
    doc.surfaceShaderGuid.clear();
    doc.vertexModifierGuid.clear();
    doc.surfaceGraphGuid.clear();
    doc.surfaceGraph.clear();
    doc.customVertexShader = false;
    doc.zWrite = false;
    doc.vertexModifier = "Particles/particle_vertex.glsl";
    doc.surfaceShader = std::string(kParticleSurfaceShader);
    if (!surfaceTextureKeys.empty())
        std::erase_if(doc.textures, [surfaceTextureKeys](const auto& texture)
                      { return std::ranges::find(surfaceTextureKeys, texture.first) == surfaceTextureKeys.end(); });
    const bool lit = renderer.Lighting != ParticleLightingMode::Unlit;
    doc.lightingModel = lit ? "StandardPBR" : "Unlit";
    if (!lit && !AuthorsUnlitExposureWeight(source))
        doc.properties["emissiveExposureWeight"] = kDefaultUnlitParticleExposureWeight;
    doc.alphaMode = MaterialAlphaMode::Blend;
    doc.doubleSided = true;
    doc.keywords = {"PARTICLE_BUFFER"};
    if (!renderer.Texture.IsNull())
        doc.textures["albedoMap"] = renderer.Texture.ToGuid().ToString();
    // An empty albedoMap names no texture: as a sheet it would sample the slot's default white over the whole quad.
    const auto albedo = doc.textures.find("albedoMap");
    if (albedo != doc.textures.end() && !albedo->second.empty())
        doc.keywords.push_back("PARTICLE_TEXTURE");
    if (lit)
        doc.keywords.push_back("PARTICLE_LIT");
    // The sheet's light maps light the particle from each side; without both it is lit the same from every side.
    const bool lightMaps = lit && sheet && sheet->HasLightMaps();
    if (lightMaps)
    {
        doc.keywords.push_back("SIX_WAY");
        if (sheet->Packing == ParticleSheetPacking::RightTopBackRgba)
            doc.keywords.push_back("SIX_WAY_RGBA");
        else if (sheet->Packing == ParticleSheetPacking::TopLeftRightBottomBackFront)
            doc.keywords.push_back("SIX_WAY_TOP_LEFT_RIGHT_BOTTOM_BACK_FRONT");
        doc.textures["positiveAxesMap"] = sheet->LightMapA.ToString();
        doc.textures["negativeAxesMap"] = sheet->LightMapB.ToString();
    }
    if (!renderer.EmissionTexture.IsNull())
    {
        doc.keywords.push_back("PARTICLE_EMISSION_TEXTURE");
        doc.textures["emissionMap"] = renderer.EmissionTexture.ToGuid().ToString();
    }
    doc.properties["emissionColor"] = std::vector<float>{renderer.EmissionColor.r, renderer.EmissionColor.g,
                                                         renderer.EmissionColor.b, renderer.EmissionColor.a};
    doc.properties["emissionIntensity"] = std::max(renderer.EmissionIntensity, 0.0f);
    doc.properties["trailTextureTile"] = renderer.TrailTextureTile ? 1.0f : 0.0f;
    doc.properties["sixWayStrength"] = lightMaps ? sheet->Contrast : 1.0f;
    const uint32 columns = std::clamp(renderer.Columns, 1u, kMaxParticleSheetGridCells);
    const uint32 rows = std::clamp(renderer.Rows, 1u, kMaxParticleSheetGridCells);
    const uint32 cells = columns * rows;
    const uint32 frames = renderer.FrameCount ? std::min(cells, renderer.FrameCount) : cells;
    doc.properties["sheetColumns"] = static_cast<float>(columns);
    doc.properties["sheetRows"] = static_cast<float>(rows);
    doc.properties["sheetFrames"] = static_cast<float>(frames);
    // The surface takes its second, frame-blending fetch only when this is 1: a sheet of one frame has
    // nothing to blend.
    doc.properties["sheetBlend"] = renderer.BlendFrames && frames > 1 ? 1.0f : 0.0f;
    doc.properties["sheetLoop"] = renderer.Loop && renderer.FrameRate > 0 ? 1.0f : 0.0f;
    // Under the default straight-alpha blend a fragment of opacity 0 changes nothing, so the surface
    // discards it unshaded; an authored blend (additive, premultiplied) can draw at opacity 0.
    doc.properties["straightAlphaBlend"] = !doc.blend || *doc.blend == MaterialBlendState{} ? 1.0f : 0.0f;
    doc.properties["alphaScalesColor"] = BlendScalesColorByAlpha(doc.blend) ? 1.0f : 0.0f;
    doc.properties["nearFadeColorExponent"] = NearFadeColorExponent(doc.blend);
    doc.properties["subpixelHold"] = SubpixelHold(doc.blend);
    return doc;
}

std::vector<MaterialDocument> ParticleRenderMaterialShapes()
{
    using Components::ParticleLightingMode;
    // A program depends on which maps are assigned, never on which asset they name.
    const GUID placeholder = GUID::Derive(GUID::Null(), "engine/particles/material-shape-placeholder");
    // Unlit, Lit, and Lit with a sheet's light maps in each packing.
    struct Lighting
    {
        ParticleLightingMode Mode;
        std::optional<ParticleSheetPacking> LightMaps;
    };
    constexpr std::array<Lighting, 5> kLightings = {{
        {ParticleLightingMode::Unlit, std::nullopt},
        {ParticleLightingMode::Lit, std::nullopt},
        {ParticleLightingMode::Lit, ParticleSheetPacking::SignedAxes},
        {ParticleLightingMode::Lit, ParticleSheetPacking::RightTopBackRgba},
        {ParticleLightingMode::Lit, ParticleSheetPacking::TopLeftRightBottomBackFront},
    }};
    std::vector<MaterialDocument> shapes;
    for (const Lighting& lighting : kLightings)
        for (const bool texture : {false, true})
            for (const bool emission : {false, true})
            {
                Components::ParticleRenderer renderer;
                renderer.Lighting = lighting.Mode;
                ParticleSheet sheet;
                if (lighting.LightMaps)
                {
                    sheet.Packing = *lighting.LightMaps;
                    sheet.LightMapA = placeholder;
                    sheet.LightMapB = placeholder;
                }
                if (texture)
                {
                    renderer.Texture.Set(placeholder);
                    sheet.Color = placeholder;
                }
                if (emission)
                    renderer.EmissionTexture.Set(placeholder);
                shapes.push_back(
                    BuildParticleRenderMaterialDocument(renderer, lighting.LightMaps ? &sheet : nullptr, nullptr));
            }
    return shapes;
}

std::span<const ParticleRenderVariant> ParticleRenderVariants()
{
    using Rendering::MaterialKeyword;
    using Rendering::VertexAttributeFlags;
    constexpr MaterialKeyword kForward = kParticleDrawKeywords | MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows;
    constexpr MaterialKeyword kForwardIbl = kForward | MaterialKeyword::IBL;
    // The fog by the sprite's own distance (the late transparent pass of the shipped ForwardPlus graph,
    // after the volumetric fog composite): the height fog, the volumetric fog, and both.
    constexpr MaterialKeyword kForwardIblFog = kForwardIbl | MaterialKeyword::HeightFog;
    constexpr MaterialKeyword kForwardIblVolumetric = kForwardIbl | MaterialKeyword::VolumetricFog;
    constexpr MaterialKeyword kForwardIblBothFogs = kForwardIblFog | MaterialKeyword::VolumetricFog;
    // Each of those, and none, with the volumetric clouds in front of a sprite beyond them.
    constexpr MaterialKeyword kClouds = MaterialKeyword::VolumetricClouds;
    // Each forward row again with the reactive mask, which the pass writes in a view that resolves with TAA.
    constexpr MaterialKeyword kReactive = MaterialKeyword::ReactiveMask;
    static constexpr std::array<ParticleRenderVariant, 37> kVariants = {{
        {"base", MaterialKeyword::None, VertexAttributeFlags::StandardMesh},
        {"forward-color", kForward, VertexAttributeFlags::StandardMesh},
        {"forward-color+tangent", kForward, VertexAttributeFlags::StandardMeshWithTangent},
        {"forward-color-ibl", kForwardIbl, VertexAttributeFlags::StandardMesh},
        {"forward-color-ibl+tangent", kForwardIbl, VertexAttributeFlags::StandardMeshWithTangent},
        {"forward-color-ibl-fog", kForwardIblFog, VertexAttributeFlags::StandardMesh},
        {"forward-color-ibl-fog+tangent", kForwardIblFog, VertexAttributeFlags::StandardMeshWithTangent},
        {"forward-color-ibl-vfog", kForwardIblVolumetric, VertexAttributeFlags::StandardMesh},
        {"forward-color-ibl-vfog+tangent", kForwardIblVolumetric, VertexAttributeFlags::StandardMeshWithTangent},
        {"forward-color-ibl-fog-vfog", kForwardIblBothFogs, VertexAttributeFlags::StandardMesh},
        {"forward-color-ibl-fog-vfog+tangent", kForwardIblBothFogs, VertexAttributeFlags::StandardMeshWithTangent},
        {"forward-color-ibl-clouds", kForwardIbl | kClouds, VertexAttributeFlags::StandardMesh},
        {"forward-color-ibl-clouds+tangent", kForwardIbl | kClouds, VertexAttributeFlags::StandardMeshWithTangent},
        {"forward-color-ibl-fog-clouds", kForwardIblFog | kClouds, VertexAttributeFlags::StandardMesh},
        {"forward-color-ibl-fog-clouds+tangent", kForwardIblFog | kClouds, VertexAttributeFlags::StandardMeshWithTangent},
        {"forward-color-ibl-vfog-clouds", kForwardIblVolumetric | kClouds, VertexAttributeFlags::StandardMesh},
        {"forward-color-ibl-vfog-clouds+tangent", kForwardIblVolumetric | kClouds,
         VertexAttributeFlags::StandardMeshWithTangent},
        {"forward-color-ibl-fog-vfog-clouds", kForwardIblBothFogs | kClouds, VertexAttributeFlags::StandardMesh},
        {"forward-color-ibl-fog-vfog-clouds+tangent", kForwardIblBothFogs | kClouds,
         VertexAttributeFlags::StandardMeshWithTangent},
        {"forward-color-reactive", kForward | kReactive, VertexAttributeFlags::StandardMesh},
        {"forward-color-reactive+tangent", kForward | kReactive, VertexAttributeFlags::StandardMeshWithTangent},
        {"forward-color-ibl-reactive", kForwardIbl | kReactive, VertexAttributeFlags::StandardMesh},
        {"forward-color-ibl-reactive+tangent", kForwardIbl | kReactive, VertexAttributeFlags::StandardMeshWithTangent},
        {"forward-color-ibl-fog-reactive", kForwardIblFog | kReactive, VertexAttributeFlags::StandardMesh},
        {"forward-color-ibl-fog-reactive+tangent", kForwardIblFog | kReactive,
         VertexAttributeFlags::StandardMeshWithTangent},
        {"forward-color-ibl-vfog-reactive", kForwardIblVolumetric | kReactive, VertexAttributeFlags::StandardMesh},
        {"forward-color-ibl-vfog-reactive+tangent", kForwardIblVolumetric | kReactive,
         VertexAttributeFlags::StandardMeshWithTangent},
        {"forward-color-ibl-fog-vfog-reactive", kForwardIblBothFogs | kReactive, VertexAttributeFlags::StandardMesh},
        {"forward-color-ibl-fog-vfog-reactive+tangent", kForwardIblBothFogs | kReactive,
         VertexAttributeFlags::StandardMeshWithTangent},
        {"forward-color-ibl-clouds-reactive", kForwardIbl | kClouds | kReactive, VertexAttributeFlags::StandardMesh},
        {"forward-color-ibl-clouds-reactive+tangent", kForwardIbl | kClouds | kReactive,
         VertexAttributeFlags::StandardMeshWithTangent},
        {"forward-color-ibl-fog-clouds-reactive", kForwardIblFog | kClouds | kReactive,
         VertexAttributeFlags::StandardMesh},
        {"forward-color-ibl-fog-clouds-reactive+tangent", kForwardIblFog | kClouds | kReactive,
         VertexAttributeFlags::StandardMeshWithTangent},
        {"forward-color-ibl-vfog-clouds-reactive", kForwardIblVolumetric | kClouds | kReactive,
         VertexAttributeFlags::StandardMesh},
        {"forward-color-ibl-vfog-clouds-reactive+tangent", kForwardIblVolumetric | kClouds | kReactive,
         VertexAttributeFlags::StandardMeshWithTangent},
        {"forward-color-ibl-fog-vfog-clouds-reactive", kForwardIblBothFogs | kClouds | kReactive,
         VertexAttributeFlags::StandardMesh},
        {"forward-color-ibl-fog-vfog-clouds-reactive+tangent", kForwardIblBothFogs | kClouds | kReactive,
         VertexAttributeFlags::StandardMeshWithTangent},
    }};
    return kVariants;
}

} // namespace GameEngine::Particles
