#include "FarFormMaterial.h"

#include "AssetCore/SubassetDeriveKeys.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/PipelineVariantCache.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/TextureService.h"
#include "FarMatchMeasures.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Utils/TextureUploadHelpers.h"

#include <array>
#include <bit>
#include <format>

namespace GameEngine::Engine::Renderer
{

namespace
{

using ::GameEngine::Rendering::TextureFormat;
using ::GameEngine::Rendering::TextureHandle;

constexpr const char* kImpostorSurface = "Surfaces/impostor.glsl";
constexpr const char* kStaleMapFix = "bake the impostor again";
// The quad is shaded, and writes its depth, where its view ray meets the stored depth (impostor.glsl).
constexpr Rendering::MaterialKeyword kFarMaterialKeywords = Rendering::MaterialKeyword::SurfaceShadesAlongRay;
// The number of maps that every far form has; map 3 is the transmission map of a form that lets light through.
constexpr uint32 kRequiredMapCount = 3u;

// The formats of maps 0 to 3.
constexpr std::array<TextureFormat, 4> kMapFormats = {TextureFormat::BC7_SRGB, TextureFormat::BC7_UNORM,
                                                      TextureFormat::BC5_UNORM, TextureFormat::BC4_UNORM};

// The levels of maps 0 to 3; map 3's is empty for a form that lets no light through.
std::array<const Vector<Vector<uint8>>*, 4> MapLevelsOf(const FarFormMaps& maps)
{
    return {&maps.Map0, &maps.Map1, &maps.Map2, &maps.Map3};
}

// One map's levels as a mip chain of `frameCount` x `frameCount` frames of `frameSize` texels: level `level` is
// (frameCount * frameSize) >> level texels on a side.
Vector<Rendering::TextureMipUploadEntry> MapLevels(uint32 frameCount, uint32 frameSize,
                                                   const Vector<Vector<uint8>>& levels)
{
    Vector<Rendering::TextureMipUploadEntry> entries;
    entries.reserve(levels.size());
    for (uint32 level = 0; level < levels.size(); ++level)
    {
        const uint32 side = (frameCount * frameSize) >> level;
        entries.push_back({levels[level].data(), levels[level].size(), side, side});
    }
    return entries;
}

// The frame side of map `map` of `maps`. Map 0 holds the layout's chain, or one level more above it: an upload keeps
// map 0 one level finer than maps 1 to 3 (FarFormMap0FrameSize).
uint32 MapFrameSize(const FarFormLayout& layout, const FarFormMaps& maps, uint32 map)
{
    return map == 0u && maps.Map0.size() == layout.MipCount + 1u ? 2u * layout.FrameSize : layout.FrameSize;
}

// The bind-time validation of 4e: a layout the impostor surface can read, and maps whose levels are the mip
// chain of the layout in their format, map 0 one level finer or not. Empty when the maps match the layout.
std::string ValidateMaps(const FarFormLayout& layout, const FarFormMaps& maps)
{
    if (layout.FrameCount < 2u || layout.FrameCount > kFarFormFrameCount)
        return std::format("its layout has {} frames per side, and a far form has 2 to {}", layout.FrameCount,
                           kFarFormFrameCount);
    if (!std::has_single_bit(layout.FrameSize) || layout.FrameSize < kFarFormSmallestFrameSize ||
        layout.FrameSize > kFarFormLargestFrameSize)
        return std::format("its frames are {} texels, and a frame is a power of two from {} to {}", layout.FrameSize,
                           kFarFormSmallestFrameSize, kFarFormLargestFrameSize);
    if (layout.MipCount != FarFormMipCount(layout.FrameSize))
        return std::format("its layout has {} levels, and {}-texel frames have {}", layout.MipCount,
                           layout.FrameSize, FarFormMipCount(layout.FrameSize));
    if (!(layout.SphereRadius > 0.0f))
        return std::format("its sphere has radius {}", layout.SphereRadius);
    const std::array<const Vector<Vector<uint8>>*, 4> levels = MapLevelsOf(maps);
    for (uint32 map = 0; map < levels.size(); ++map)
    {
        if (map >= kRequiredMapCount && levels[map]->empty())
            continue;
        const uint32 frameSize = MapFrameSize(layout, maps, map);
        if (frameSize > kFarFormLargestFrameSize)
            return std::format("map {} has frames of {} texels, and a frame is at most {}", map, frameSize,
                               kFarFormLargestFrameSize);
        if (levels[map]->size() != FarFormMipCount(frameSize))
            return map == 0u ? std::format("map 0 holds {} levels, and the layout has {}, or {} for a map 0 one level "
                                           "finer",
                                           levels[map]->size(), layout.MipCount, layout.MipCount + 1u)
                             : std::format("map {} holds {} levels, and the layout has {}", map, levels[map]->size(),
                                           layout.MipCount);
        const Rendering::MipChainRefusal refusal = Rendering::RefuseMipChain(
            kMapFormats[map], MapLevels(layout.FrameCount, frameSize, *levels[map]));
        if (!refusal.Cause.empty())
            return std::format("in map {}, {}", map, refusal.Cause);
    }
    return {};
}

// Map `map` of `maps` as a texture of the texture service, every level it holds.
TextureHandle CreateMapTexture(TextureService& textures, const FarFormLayout& layout, const FarFormMaps& maps,
                               uint32 map, const std::string& debugName, std::string& refusal)
{
    return textures.CreateTextureFromMips(
        kMapFormats[map], MapLevels(layout.FrameCount, MapFrameSize(layout, maps, map), *MapLevelsOf(maps)[map]),
        debugName.c_str(), refusal);
}

// The far material's document: the impostor surface, masked at the coverage the bake preserves, read through
// trilinear filtering with no anisotropy (3c steps 3 and 6), with the layout as declared properties.
MaterialDocument FarMaterialDocument(const GUID& model, const FarFormLayout& layout, bool transmission)
{
    MaterialDocument doc{};
    doc.materialName = std::format("Far:{}", model.ToString());
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = kImpostorSurface;
    doc.vertexModifier = kImpostorSurface;
    doc.alphaMode = MaterialAlphaMode::Mask;
    doc.textureFilter = MaterialTextureFilter::TrilinearIsotropic;
    doc.properties["alphaCutoff"] = kFarCoverageCutoff;
    doc.properties["farFrameCount"] = static_cast<int32_t>(layout.FrameCount);
    doc.properties["farFrameSize"] = static_cast<int32_t>(layout.FrameSize);
    doc.properties["farMipCount"] = static_cast<int32_t>(layout.MipCount);
    doc.properties["farSphere"] = std::vector<float>{layout.SphereCenter.x, layout.SphereCenter.y,
                                                     layout.SphereCenter.z, layout.SphereRadius};
    doc.properties["farTransmission"] = static_cast<int32_t>(transmission ? 1 : 0);
    return doc;
}

} // namespace

GUID FarFormMaterial::DeriveGuid(const GUID& model, uint64 identity, FarFormMaterialUse use)
{
    return GUID::Derive(model, use == FarFormMaterialUse::Draw ? FarFormDrawMaterialDeriveKey(identity)
                                                               : FarFormCheckMaterialDeriveKey(identity));
}

std::unique_ptr<FarFormMaterial> FarFormMaterial::Create(RenderServices& services, const GUID& model, uint64 identity,
                                                         FarFormMaterialUse use, const FarFormLayout& layout,
                                                         const FarFormMaps& maps, std::string& error)
{
    if (const std::string invalid = ValidateMaps(layout, maps); !invalid.empty())
    {
        error = std::format("the maps do not match the layout: {}; {}", invalid, kStaleMapFix);
        return nullptr;
    }
    Rendering::IDevice* device = services.GetDevice();
    if (!device || !device->GetCapabilities().supportsTextureCompressionBC)
    {
        error = "the device has no block-compressed (BC) texture support";
        return nullptr;
    }
    const GUID guid = DeriveGuid(model, identity, use);
    if (services.Materials().Registry().Find(guid))
    {
        error = "a far material for this impostor is registered already";
        return nullptr;
    }

    TextureService& textures = services.Textures();
    const std::string stem = std::format("Far:{}:", model.ToString());
    std::string refusal;
    const std::array<const Vector<Vector<uint8>>*, 4> levels = MapLevelsOf(maps);
    const bool transmission = !maps.Map3.empty();
    std::array<TextureHandle, kMapCount> created{};
    for (uint32 map = 0; map < created.size(); ++map)
    {
        if (map >= kRequiredMapCount && levels[map]->empty())
            continue;
        created[map] = CreateMapTexture(textures, layout, maps, map, stem + std::format("Map{}", map), refusal);
        if (created[map].IsValid())
            continue;
        for (uint32 made = 0; made < map; ++made)
            textures.DiscardTextureDeferred(created[made]);
        error = std::format("the texture service refused map {}: {}", map, refusal);
        return nullptr;
    }
    const auto [map0, map1, map2, map3] = created;

    // A draw far material compiles its base pipeline on a worker and warms its draw variants before a view draws it.
    // Only the draw material of a form with map 3 compiles Subsurface; the check material keeps the program of
    // ComputeCaptureProgramKey.
    const MaterialDocument document = FarMaterialDocument(model, layout, transmission);
    Material* material =
        use == FarFormMaterialUse::Draw
            ? services.RegisterAndPrewarmMaterial(
                  guid, document,
                  transmission ? kFarMaterialKeywords | Rendering::MaterialKeyword::Subsurface : kFarMaterialKeywords)
            : services.Materials().RegisterMaterialFromDocument(guid, document, kFarMaterialKeywords);
    const StringId map0Slot = HashStringId(kMap0Slot);
    const StringId map1Slot = HashStringId(kMap1Slot);
    const StringId map2Slot = HashStringId(kMap2Slot);
    const StringId map3Slot = HashStringId(kMap3Slot);
    if (material)
    {
        textures.BindMaterialTexture(material, map0Slot, map0);
        textures.BindMaterialTexture(material, map1Slot, map1);
        textures.BindMaterialTexture(material, map2Slot, map2);
        if (transmission)
            textures.BindMaterialTexture(material, map3Slot, map3);
    }
    if (!material || material->GetTexture(map0Slot) != map0 || material->GetTexture(map1Slot) != map1 ||
        material->GetTexture(map2Slot) != map2 || (transmission && material->GetTexture(map3Slot) != map3))
    {
        if (material)
            services.Materials().Registry().Unregister(guid);
        for (const TextureHandle map : created)
            if (map.IsValid())
                textures.DiscardTextureDeferred(map);
        error = std::format("the material did not register on {} with its map slots", kImpostorSurface);
        return nullptr;
    }
    return std::make_unique<FarFormMaterial>(CreateKey{}, services, guid, created);
}

bool FarFormMaterial::ComputeCaptureProgramKey(RenderServices& services, const GUID& model, uint64 identity,
                                               FarFormMaterialUse use, const Rendering::MeshGPUEntry& card,
                                               const Rendering::MeshGPUEntryBindings& bindings, std::string& key,
                                               std::string& error)
{
    MaterialSystem& materials = services.Materials();
    const GUID guid = DeriveGuid(model, identity, use);
    const Material* registered = materials.Registry().Find(guid);
    // The program reads the layout only as parameters, so any valid layout composes the same program.
    FarFormLayout layout;
    layout.MipCount = FarFormMipCount(layout.FrameSize);
    layout.SphereRadius = 1.0f;
    const Material* material =
        registered ? registered
                   : materials.RegisterMaterialFromDocument(guid, FarMaterialDocument(model, layout, false),
                                                            kFarMaterialKeywords);
    std::vector<std::string> errors;
    const bool composed =
        material &&
        materials.Variants().ComputeCaptureProgramKey(
            *material, Rendering::BoundStreamVertexFlags(card, bindings, material->IgnoresVertexColor()), key, errors);
    if (material && !registered)
        materials.Registry().Unregister(guid);
    if (!composed)
        error = std::format("the impostor surface's capture program does not compose ({})",
                            errors.empty() ? std::string("no reason given") : errors.front());
    return composed;
}

FarFormMaterial::FarFormMaterial(CreateKey, RenderServices& services, const GUID& guid,
                                 const std::array<TextureHandle, kMapCount>& maps)
    : m_Services(services), m_ServicesAlive(services.LifetimeToken()), m_Guid(guid), m_Maps(maps)
{
}

FarFormMaterial::~FarFormMaterial()
{
    if (!RenderServices::IsAlive(m_ServicesAlive) || !m_Services.GetDevice())
        return;
    m_Services.Materials().Registry().Unregister(m_Guid);
    for (const TextureHandle map : m_Maps)
        if (map.IsValid())
            m_Services.Textures().DiscardTextureDeferred(map);
}

void FarFormMaterial::ForgetMapsAfterDeviceRebuild()
{
    m_Maps = {};
}

} // namespace GameEngine::Engine::Renderer
