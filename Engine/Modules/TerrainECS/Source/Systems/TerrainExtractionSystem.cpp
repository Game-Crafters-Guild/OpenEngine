#include "TerrainECS/Systems/TerrainExtractionSystem.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/WorldPosition.h"
#include "TerrainECS/TerrainEntityProvisioning.h"
#include "TerrainECS/TerrainHandleHygiene.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainHeightFunction/TerrainHeightFunctionInstances.h"
#include "AtlasTileNormal.h"
#include "CameraTeleportWindow.h"
#include "CoarseTileStandInSplat.h"
#include "TerrainFieldUploader.h"
#include "TerrainSkyline.h"
#include "TerrainRowBands.h"
#include "Ground/GroundPoints.h"
#include "TileStreamDebug.h"
#include "TerrainECS/TerrainGrass/TerrainGrassAlpha.h"
#include "TerrainECS/TerrainGrass/TerrainGrassAuthoredBits.h"
#include "TerrainECS/TerrainRenderFeature.h"
#include "TerrainECS/TerrainRenderPublication.h"
#include "TerrainECS/TerrainRenderedViews.h"
#include "TerrainECS/TileStreamingManager.h"
#include "TerrainECS/AtlasResidencyController.h"
#include "TerrainECS/TerrainSizingPlan.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainHeightPageDriver.h"
#include "TerrainECS/TerrainHeightSource.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainPageFeature.h"
#include "TerrainECS/PageLevelRule.h"
#include "AssetCore/GUID.h"
#include "Assets/TerrainMaterialLibraryAsset.h"
#include "TerrainECS/TerrainMaterialAuthoring.h"
#include "TerrainECS/TerrainMaterialLibraryCache.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainPlanetRelief.h"
#include "Components/Terrain/TerrainGrass.h"
#include "Components/Transform.h"
#include "Components/Name.h"
#include "ECS/Components.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "Engine/Rendering/SunGlareRenderFeature.h"
#include "Core/Engine.h"
#include "ECS/ECS.h"
#include "ECS/WorldTemplateImplementations.inl"
#include "ECS/ECSTemplates.h"
#include "Rendering/Core/Device.h"
#include "Terrain/CDLODSelection.h"
#include "Logger/Logger.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Sky/SkySettings.h"
#include "Types/ParseNumber.h"
#include "Core/CpuProfiler.h"
#include "Engine/Rendering/WindField.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>

// Explicit cross-DLL instantiation for the Terrain component handlers.
// See ECS/ECSTemplates.h for the rationale (GE_INSTANTIATE_ENGINE_COMPONENT).
// TerrainPlanetRelief is the planet's base-noise companion, split out of Terrain.
namespace GameEngine::ECS
{
    GE_INSTANTIATE_ENGINE_COMPONENT(Components::Terrain);
    GE_INSTANTIATE_ENGINE_COMPONENT(Components::TerrainPlanetRelief);
} // namespace GameEngine::ECS

namespace GameEngine::TerrainECS
{
namespace
{

uint32 ResolveTerrainTextureBindless(Engine::Renderer::RenderServices* renderServices,
                                          const GUID& guid)
{
    if (!renderServices)
        return 0u;
    if (guid.IsNull())
        return 0u;
    const auto texture = renderServices->Textures().GetOrUpload(guid);
    if (!texture.IsValid())
        return 0u;
    return renderServices->Textures().GetBindlessIndex(texture);
}

// Carries each terrain texture kind's classification to the texture system, once per library parse
// so a map is classified before anything uploads it. ClassifyTerrainTexture holds the mapping and
// the reasoning behind it.
TerrainTextureDeclarer MakeTerrainTextureDeclarer(Engine::Renderer::RenderServices* renderServices)
{
    return [renderServices](const GUID& guid, TerrainTextureKind kind)
    {
        if (!renderServices)
            return;
        const TerrainTextureClassification classification = ClassifyTerrainTexture(kind);
        renderServices->Textures().DeclareTextureClassification(
            guid, classification.ColorSpace, classification.Usage);
    };
}

// The rate cbt_surface.glsl falls back to when a terrain reports no global tiling, mirrored here
// so the CPU's UV phase is computed against the same divisor the fragment tiles with.
constexpr double kFallbackMaterialTiling = 10.0;

// Append the terrain's four role materials to this frame's table and store their absolute indices in
// `params`, so a dropped terrain strands only its own records. A role with no library entry for its slot
// takes the built-in material. Both terrain domains and the grass read this one record.
void AppendTerrainMaterials(Terrain::TerrainGPUParams& params,
                            std::vector<Terrain::TerrainMaterialRecord>& table,
                            const Components::Terrain& terrain,
                            const std::vector<TerrainMaterialEntry>* library,
                            Engine::Renderer::RenderServices* renderServices,
                            const Mathematics::Vector3Int& renderOriginSector)
{
    GE_CPU_PROFILE_SCOPE("Terrain.Materials");
    const TerrainTextureResolver resolveTexture = [renderServices](const GUID& guid) -> uint32
    { return ResolveTerrainTextureBindless(renderServices, guid); };

    // The compat profile has no binding arrays and cannot reach a texture through an index, so
    // the first two role slots' textures are captured as handles on the way past. Two because
    // cbt_surface's compat arm binds two layers and wraps the rest onto the last; role slot ->
    // material is fixed per terrain (params.LayerRole below), so a fixed binding is the right
    // shape. The profile that indexes a bindless array needs none of this and does not pay for it.
    const bool compat = renderServices != nullptr && renderServices->GetProfile().IsCompat();
    const TerrainTextureAccess access =
        compat ? TerrainTextureAccess::NamedBinding : TerrainTextureAccess::BindlessIndex;
    const auto resolveHandle = [renderServices](const GUID& guid) -> Rendering::TextureHandle {
        if (!renderServices || guid.IsNull())
            return {};
        return renderServices->Textures().GetOrUpload(guid);
    };
    TerrainRenderFeature::CompatLayerTextures compatLayers{};

    const double materialTiling = params.MaterialTiling > 0.0f
                                      ? static_cast<double>(params.MaterialTiling)
                                      : kFallbackMaterialTiling;
    const uint32 base = static_cast<uint32>(table.size());
    for (uint32 role = 0; role < Terrain::kTerrainLayerRoleCount; ++role)
    {
        const TerrainMaterialEntry* entry = FindTerrainRoleMaterial(terrain, library, role);
        Terrain::TerrainMaterialRecord record =
            entry ? AuthorTerrainMaterialRecord(*entry, resolveTexture, access)
                  : (library ? Terrain::kDefaultTerrainMaterials[role]
                             : AuthorLegacyTerrainMaterialRecord(terrain, role, resolveTexture,
                                                                 access));

        // The UV phase per world axis, fract(originWorld * tiling), in double: it keeps the texture
        // fixed to the world across a sector rebase. A hex-tiled material is not fixed by it.
        // Zero while the render origin is inactive.
        const double effTiling = static_cast<double>(record.Tiling) / materialTiling;
        const auto wrapPhase = [&](int32 sector) -> float32 {
            const double p = static_cast<double>(sector) * Mathematics::kWorldSectorSize * effTiling;
            return static_cast<float32>(p - std::floor(p));
        };
        record.UVPhaseX = wrapPhase(renderOriginSector.x);
        record.UVPhaseY = wrapPhase(renderOriginSector.y);
        record.UVPhaseZ = wrapPhase(renderOriginSector.z);
        // params carries the extent the terrain's textures cover (the tile grid's, for a tiled
        // terrain); a Planar material spans the authored size inside it.
        SetPlanarFootprintScale(record, params.WorldSizeX, params.WorldSizeZ, terrain.SizeX,
                                terrain.SizeZ);

        if (compat && role < 2u)
        {
            const GUID albedo = entry ? entry->AlbedoTexture
                                      : terrain.LayerAlbedoTexture[role].ToGuid();
            compatLayers.Albedo[role] = resolveHandle(albedo);
            compatLayers.Normal[role] = resolveHandle(entry ? entry->NormalTexture : GUID{});
            compatLayers.Orm[role] = resolveHandle(entry ? entry->OrmTexture : GUID{});
        }

        table.push_back(record);
        params.LayerRole[role] = base + role;
    }

    if (auto* feature = compat ? renderServices->GetFeature<TerrainRenderFeature>() : nullptr)
        feature->SetCompatLayerTextures(compatLayers);
}

void ApplyGrassTextureParams(Terrain::TerrainGPUParams& params,
                             const Components::TerrainGrass* grass,
                             Engine::Renderer::RenderServices* renderServices)
{
    if (!grass)
        return;

    if (grass->TextureGrass)
    {
        params.GrassAlbedoBindless = ResolveTerrainTextureBindless(renderServices, grass->AlbedoTextureAssetGuid.ToGuid());
        params.GrassAlphaBindless = ResolveTerrainTextureBindless(renderServices, grass->AlphaTextureAssetGuid.ToGuid());
        params.GrassNormalBindless = ResolveTerrainTextureBindless(renderServices, grass->NormalTextureAssetGuid.ToGuid());
        // Carried as handles too on the compat profile, which has no binding array to index (the
        // grass surface reads these as named bindings there).
        const bool compat = renderServices != nullptr && renderServices->GetProfile().IsCompat();
        if (auto* feature = compat ? renderServices->GetFeature<TerrainRenderFeature>() : nullptr)
        {
            const auto handleOf = [renderServices](const GUID& guid) -> Rendering::TextureHandle {
                if (guid.IsNull())
                    return {};
                return renderServices->Textures().GetOrUpload(guid);
            };
            feature->SetCompatGrassTextures(handleOf(grass->AlbedoTextureAssetGuid.ToGuid()),
                                            handleOf(grass->AlphaTextureAssetGuid.ToGuid()),
                                            handleOf(grass->NormalTextureAssetGuid.ToGuid()));
        }

        // ORed rather than assigned: this runs after GrassEnabled is composed, and is the one
        // place both extraction paths share, so the bit is set once instead of at each packing.
        //
        // With no services nothing bound a texture either, so the blade is alpha 1.0 outright.
        if (TerrainGrassNeedsAlpha(renderServices, *grass, /*answerWithoutServices=*/false))
            params.GrassEnabled |= Terrain::kTerrainGrassBitAlphaNeeded;
    }
    params.GrassAtlasColumns = std::max(1u, grass->AtlasColumns);
    params.GrassAtlasRows = std::max(1u, grass->AtlasRows);
    params.GrassAtlasTileCount = std::clamp(
        std::max(1u, grass->AtlasTileCount),
        1u,
        std::max(1u, params.GrassAtlasColumns * params.GrassAtlasRows));
    params.GrassAlphaCutoff = Math::Clamp01(grass->AlphaCutoff);
    params.GrassNormalStrength = std::max(0.0f, grass->NormalStrength);
    params.GrassTextureCardsPerSquareMeter = std::max(0.0f, grass->TextureCardsPerSquareMeter);
    params.GrassTextureSize = std::max(0.0f, grass->TextureSize);
}

// A row that places nothing must not leave the enabled bit set: the GPU classify admits a cell on
// that bit alone, while the CPU budget summary reduces only over rows that place. Identical sets
// are what makes the plan kernel's slot bound cover every cell the emit kernel is handed, so the
// emit can spend its range without a runtime clamp. Runs after ApplyGrassTextureParams, which
// resolves the mode's density.
void ClearGrassEnabledIfNothingToPlace(Terrain::TerrainGPUParams& params)
{
    if (!Terrain::TerrainGrassRowPlaces(params))
        params.GrassEnabled &= ~Terrain::kTerrainGrassBitEnabled;
}

// What the colour map publishes to the params row and the surface params this tick.
struct TerrainColorMapBinding
{
    bool Unified = false;         // kTerrainFlagHasColorMap: the unified map is uploaded and sampleable
    uint32 UnifiedBindless = 0;   // TerrainGPUParams::ColorMapBindless (0 on the compat profile)
    uint32 AtlasBindless = 0;     // CBTSurfaceParams::AtlasColorBindless
    uint32 AtlasCoarseBindless = 0;
};

// Uploads a terrain's unified colour map and says whether the surface may read it. Until the
// texture is uploaded and published the terrain reads no map, which is identity.
TerrainColorMapBinding PublishUnifiedColorMap(TerrainFieldUploader& uploader, TerrainRenderFeature& feature,
                                              Engine::Renderer::RenderServices& rs, TerrainHandle handle,
                                              TerrainColorMap& map)
{
    TerrainColorMapBinding binding;
    const bool ready = uploader.UpdateUnified(feature, handle, map);
    feature.RegisterFieldsBindless(handle, rs);
    if (!ready || !feature.FieldCanBeSampled(TerrainField::Color, handle, TerrainFieldMap::Unified))
        return binding;
    binding.UnifiedBindless = feature.GetFieldBindlessIndex(TerrainField::Color, handle, TerrainFieldMap::Unified);
    binding.Unified = rs.GetProfile().IsCompat() || binding.UnifiedBindless != 0;
    if (!binding.Unified)
        binding.UnifiedBindless = 0;
    return binding;
}

// The atlas-backed terrain's colour map: the resident slots and the coarse map. A slot not yet
// uploaded reads its zero clear, which is identity, so the pair publishes once both textures can
// be sampled.
TerrainColorMapBinding PublishAtlasColorMap(TerrainFieldUploader& uploader, TerrainRenderFeature& feature,
                                            Engine::Renderer::RenderServices& rs, TerrainHandle handle,
                                            TiledTerrainData& tiled, const AtlasGeometry& geometry,
                                            std::span<const TileAtlasSlot> rows,
                                            JobSystem::WorkStealingThreadPool* pool)
{
    TerrainColorMapBinding binding;
    uploader.UpdateAtlas(feature, handle, tiled, geometry, rows, pool);
    feature.RegisterFieldsBindless(handle, rs);
    if (!feature.FieldCanBeSampled(TerrainField::Color, handle, TerrainFieldMap::Atlas)
        || !feature.FieldCanBeSampled(TerrainField::Color, handle, TerrainFieldMap::Coarse))
        return binding;
    binding.AtlasBindless = feature.GetFieldBindlessIndex(TerrainField::Color, handle, TerrainFieldMap::Atlas);
    binding.AtlasCoarseBindless = feature.GetFieldBindlessIndex(TerrainField::Color, handle, TerrainFieldMap::Coarse);
    return binding;
}

// Both terrain paths share this row. Resolve the authored canopy before scaling the draw density,
// but publish no shade when grass is off, empty or waiting for its control field.
void WriteGrassParams(Terrain::TerrainGPUParams& params,
                      const Components::TerrainGrass* grass,
                      bool placementWaitsForField,
                      float32 densityScale,
                      Engine::Renderer::RenderServices* renderServices)
{
    GE_CPU_PROFILE_SCOPE("Terrain.GrassParams");
    params.GrassEnabled = TerrainGrassAuthoredBits(grass);
    params.GrassDensity = grass ? std::max(0.0f, grass->BladesPerSquareMeter) : 0.0f;
    params.GrassBladeHeight = grass ? std::max(0.0f, grass->BladeHeight) : 0.0f;
    params.GrassBladeWidth = grass ? std::max(0.0f, grass->BladeWidth) : 0.0f;
    params.GrassBladeTilt = grass ? std::clamp(grass->BladeTilt, 0.0f, Components::kMaxTerrainGrassBladeTilt) : 0.0f;
    params.GrassBladeBend = grass ? std::clamp(grass->BladeBend, 0.0f, Components::kMaxTerrainGrassBladeBend) : 0.0f;
    params.GrassBladeTwist = grass ? std::clamp(grass->BladeTwist, 0.0f, Components::kMaxTerrainGrassBladeTwist) : 0.0f;
    params.GrassBladeTaperStart = grass ? std::clamp(grass->BladeTaperStart, 0.0f, Components::kMaxTerrainGrassBladeTaperStart) : 0.0f;
    params.GrassTuftFan = grass ? std::clamp(grass->TuftFan, 0.0f, Components::kMaxTerrainGrassTuftFan) : 0.0f;
    params.GrassBladeSegments = grass ? std::clamp(grass->BladeSegments,
        Components::kMinTerrainGrassBladeSegments,
        Components::kMaxTerrainGrassBladeSegments) : 5u;
    params.GrassMaskThreshold = grass ? Math::Clamp01(grass->MaskThreshold) : 1.0f;
    params.GrassDensityFalloff = grass ? std::max(0.0f, grass->DensityFalloff) : 0.0f;
    params.GrassRange = grass ? std::max(0.0f, grass->Range) : 0.0f;
    params.GrassPlacementSeed = grass ? grass->PlacementSeed : 0.0f;
    params.GrassWindStrength = grass ? std::max(0.0f, grass->WindStrength) : 0.0f;
    params.GrassLayerIndex = grass ? std::min(grass->LayerIndex, Terrain::kMaxTerrainMaterialLayers - 1u) : 0u;
    params.GrassBrightness = grass ? std::max(0.0f, grass->Brightness) : 1.0f;
    params.GrassGroundingStrength = grass ? Math::Clamp01(grass->GroundingStrength) : 0.0f;
    params.GrassGroundTintHeight =
        grass ? std::clamp(grass->GroundTintHeight, Components::kMinTerrainGrassGroundTintHeight, 1.0f) : 1.0f;
    params.GrassInvLightBlendHeight =
        grass ? 1.0f / Components::ClampTerrainGrassLightBlendHeight(grass->LightBlendHeight) : 1.0f;
    params.GrassRandomScale = grass ? std::max(0.0f, grass->RandomScale) : 0.0f;
    params.GrassRandomBrightness = grass ? std::max(0.0f, grass->RandomBrightness) : 0.0f;
    params.GrassTranslucency = grass ? std::max(0.0f, grass->Translucency) : 0.0f;
    params.GrassRootColor = grass ? Components::TerrainGrassResolvedRootColor(*grass) : 0xFF4E6130u;
    params.GrassTipColor = grass ? grass->TipColor : 0xFF79954Du;
    params.GrassBacklightColor = grass ? grass->BacklightColor : 0xFFBCCE61u;
    params.GrassWindRestingLean = grass ? grass->WindRestingLean : 0.12f;
    params.GrassWindFlutterAmount = grass ? grass->WindFlutterAmount : 0.16f;
    params.GrassWindFlutterSpeed = grass ? grass->WindFlutterSpeed : 2.2f;
    params.GrassClumpSize = grass ? std::max(0.0f, grass->ClumpSize) : 0.0f;
    params.GrassClumpHeightVariance = grass ? Math::Clamp01(grass->ClumpHeightVariance) : 0.0f;
    params.GrassClumpAlignment = grass ? Math::Clamp01(grass->ClumpAlignment) : 0.0f;
    params.GrassClumpTaper = grass ? Math::Clamp01(grass->ClumpTaper) : 0.0f;
    params.GrassHueVariation = grass ? Math::Clamp01(grass->HueVariation) : 0.0f;
    params.GrassRootFadeStart = grass ? std::clamp(grass->RootFadeStart, Components::kMinTerrainGrassRootFadeStart, 1.0f - Components::kMinTerrainGrassRootFadeSpan) : 0.0f;
    params.GrassRootFadeEnd = grass ? std::clamp(grass->RootFadeEnd, params.GrassRootFadeStart + Components::kMinTerrainGrassRootFadeSpan, 1.0f) : 1.0f;
    ApplyGrassTextureParams(params, grass, renderServices);
    if (placementWaitsForField)
        params.GrassEnabled &= ~Terrain::kTerrainGrassBitEnabled;
    // A lower draw density represents the same field. Keep the shade of the
    // authored canopy unless the scaled row places nothing.
    const float32 canopy = Terrain::TerrainGrassCanopyOcclusionDepth(params, grass ? grass->CanopyShade : 0.0f);
    params.GrassDensity *= densityScale;
    params.GrassTextureCardsPerSquareMeter *= densityScale;
    ClearGrassEnabledIfNothingToPlace(params);
    params.GrassCanopyOcclusion = (params.GrassEnabled & Terrain::kTerrainGrassBitEnabled) != 0u ? canopy : 0.0f;
}

// The quarantine depth is at least the frames in flight, so a freed slot never goes to a new tile while a
// frame still samples it. DeriveAtlasSlotCount sizes the resident window to the tile grid (VRAM-capped);
// GE_TERRAIN_ATLAS_SLOTS overrides it.

// Out-of-window fallback height (normalized [0,1], before HeightScale) for a tile with no
// resident slot (design §8 Risk 3). A flat representative plane — never a hole, continuous,
// TDR-safe. The accurate coarse-FIELD fallback (tight horizon-seam continuity) is a
// documented follow-up; this mid-height plane is the sound first cut for the dark-ship slice.
constexpr float32 kAtlasCoarseFallbackNormalized = 0.5f;

// Mirror the streaming manager's resident tile set into the atlas residency model,
// driving slot assignment/eviction and emitting the Terrain.Atlas* signals. Phase E:
// the resulting slot assignments + upload requests + indirection table drive the GPU
// atlas source (the texture patch + FrameParams binding happen in the caller / render
// thread). framesInFlight sets the Risk-2 quarantine depth.
void DriveAtlasResidency(AtlasResidencyController& ctrl, const TiledTerrainData& tiled,
                         const TiledRenderExtent& extent,
                         std::span<const Mathematics::WorldPosition> eyes,
                         uint32 slotOverride, uint32 framesInFlight, uint64 frame,
                         float32 deltaSeconds, float32 fadeSeconds)
{
    const uint32 tileRes = tiled.Config.TileConfig.HeightmapWidth;
    const uint32 tilesX = extent.TilesPerAxisX;
    const uint32 tilesZ = extent.TilesPerAxisZ;
    const uint32 totalTiles = std::max(1u, tilesX * tilesZ);
    uint32 slots = slotOverride != 0u
                       ? slotOverride
                       : DeriveAtlasSlotCount(tilesX, tilesZ, tileRes, kAtlasVramBudgetBytes,
                                              kAtlasSlotBytesPerTexel + (tiled.GrassRegionsActive ? 2u : 0u)
                                                  + (tiled.ColorMapActive ? kTerrainColorMapChannels : 0u));
    slots = std::clamp(slots, 1u, totalTiles);
    ctrl.Configure(tileRes, slots, framesInFlight, tilesX, tilesZ, /*logSignals*/ true, fadeSeconds);

    const float32 tileSize = tiled.Config.TileWorldSize;
    // The tile centers are measured from the 32-bit corner, where the tiles draw; the eyes are exact.
    const float32 cornerX = tiled.Corner().Float32X();
    const float32 cornerZ = tiled.Corner().Float32Z();
    std::vector<AtlasResidentTile> resident;
    resident.reserve(tiled.Tiles.size());
    for (const auto& [coord, tilePtr] : tiled.Tiles)
    {
        if (!tilePtr || tilePtr->LodState == TileLodState::Empty)
            continue;
        if (coord.X < 0 || coord.Z < 0 ||
            coord.X >= static_cast<int32>(tilesX) || coord.Z >= static_cast<int32>(tilesZ))
            continue;
        const float32 cx = cornerX + (static_cast<float32>(coord.X) + 0.5f) * tileSize;
        const float32 cz = cornerZ + (static_cast<float32>(coord.Z) + 0.5f) * tileSize;
        float32 bestSq = 0.0f;
        bool haveCam = false;
        for (const Mathematics::WorldPosition& eye : eyes)
        {
            const float32 dx = static_cast<float32>(cx - eye.X);
            const float32 dz = static_cast<float32>(cz - eye.Z);
            const float32 d = dx * dx + dz * dz;
            bestSq = haveCam ? std::min(bestSq, d) : d;
            haveCam = true;
        }
        resident.push_back({coord, bestSq, tilePtr->LodState == TileLodState::Full});
    }
    // Bound the per-frame slot-upload spike (the large-terrain movement hiccup): fill at most
    // kAtlasMaxAssignsPerFrame new slots per frame; deferred tiles stay in the coarse base relief.
    ctrl.Update(frame, deltaSeconds, resident, kAtlasMaxAssignsPerFrame);
}

// The render handle index the CBT draws spherical terrain `terrain` with, as of its last extraction:
// its terrain data's, or its tiled terrain's global handle; kNoRenderTerrain before it has one.
uint32 PlanetRenderTerrain(TerrainService& service, const Components::Terrain& terrain)
{
    if (terrain.TerrainDataHandle != 0 || terrain.TerrainDataGeneration != 0)
        return terrain.TerrainDataHandle;
    const TiledTerrainData* tiled =
        service.GetTiledTerrainData(TiledTerrainHandle{terrain.TiledTerrainHandle, terrain.TiledTerrainGeneration});
    if (tiled && (tiled->GlobalGpuHandleIndex != 0 || tiled->GlobalGpuHandleGeneration != 0))
        return tiled->GlobalGpuHandleIndex;
    return kNoRenderTerrain;
}

// The samples a height edit's upload adds around the changed heights: the normal's central difference reaches 1
// sample and the region splat bake 2.
constexpr int32 kEditRegionPad = 2;

// Uploads copy into staging immediately. Whole rows are contiguous even when a Full neighbor
// owns the first or last row. Only a cut down the side needs a packed copy.
template<typename T, typename Texel>
const T* CoarsePatchRows(const T* source, uint32 side, const CoarsePatchRect& patch, std::vector<Texel>& scratch)
{
    // Heights use one float per texel. Splat and normal maps use four bytes per texel.
    constexpr size_t kElements = sizeof(Texel) / sizeof(T);
    const size_t stride = side * kElements;
    const T* first = source + patch.Z0 * stride + patch.X0 * kElements;
    if (patch.Width == side || patch.Height == 1u)
        return first;

    scratch.resize(static_cast<size_t>(patch.Width) * patch.Height);
    for (size_t row = 0; row < patch.Height; ++row)
        std::memcpy(scratch.data() + row * patch.Width, first + row * stride, patch.Width * sizeof(Texel));
    return reinterpret_cast<const T*>(scratch.data());
}

// A Full diagonal owns a single corner when neither adjoining edge was cut.
// Split off only the affected rows. The common case stays one upload.
void ForEachCoarseSplatPatch(TileCoord coord, const CoarsePatchNeighbors& edges, CoarsePatchRect rect,
                             const auto& neighborFull, const auto& upload)
{
    const auto trimRow = [&](int32 neighborZ, uint32 row) {
        const uint32 left = !edges.LeftFull && neighborFull(coord.X - 1, neighborZ) ? 1u : 0u;
        const uint32 right = !edges.RightFull && neighborFull(coord.X + 1, neighborZ) ? 1u : 0u;
        if (left + right == 0)
            return false;
        if (rect.Width > left + right)
            upload(CoarsePatchRect{rect.X0 + left, row, rect.Width - left - right, 1u});
        return true;
    };
    if (!edges.TopFull && trimRow(coord.Z - 1, rect.Z0))
    {
        ++rect.Z0;
        --rect.Height;
    }
    if (!edges.BottomFull && rect.Height != 0 && trimRow(coord.Z + 1, rect.Z0 + rect.Height - 1))
        --rect.Height;
    if (rect.Height != 0)
        upload(rect);
}

// True when the tile owes the upload of its whole splat.
bool OwesWholeSplat(const TerrainTileData& tile)
{
    return tile.SplatmapDirty && tile.SplatUploadRegion.IsEmpty();
}

// The tile texels (exclusive max) that the upload of the height edit `heightDirty` covers: the edit padded by
// kEditRegionPad, and the splat rect the tile owes. At a spacing finer than 1 m the splat bake pads wider than
// kEditRegionPad.
DirtyRegionLog::Region EditUploadRect(const TerrainTileData& tile, const DirtyRegionLog::Region& heightDirty)
{
    DirtyRegionLog::Region rect{heightDirty.MinX - kEditRegionPad, heightDirty.MinZ - kEditRegionPad,
                                heightDirty.MaxX + kEditRegionPad, heightDirty.MaxZ + kEditRegionPad};
    if (tile.SplatmapDirty)
        rect.Union(tile.SplatUploadRegion);
    return rect;
}

} // namespace

TerrainExtractionSystem::TerrainExtractionSystem(Engine::Renderer::RenderServices* renderServices,
                                                 const StreamingConfig& streamingConfig)
    : m_RenderServices(renderServices),
      m_StreamingConfig(streamingConfig),
      m_GrassFieldUploader(std::make_unique<TerrainFieldUploader>(GrassFieldUploadDesc())),
      m_ColorMapUploader(std::make_unique<TerrainFieldUploader>(ColorMapUploadDesc())),
      m_GroundPoints(std::make_unique<GroundPoints>()),
      m_CameraTeleport(std::make_unique<CameraTeleportWindow>(m_StreamingConfig.TeleportThreshold,
                                                              m_StreamingConfig.TeleportFullDetailWait))
{
    if (const char* value = std::getenv("GE_TERRAIN_GRASS_DENSITY_SCALE"))
    {
        // Zero disables grass. A negative sign or a tiny value that rounds to zero must not do so.
        double scale = 1.0;
        if (ParseStrictDecimal(value, scale) && !std::signbit(scale) && scale <= 1.0 &&
            (scale == 0.0 || static_cast<float32>(scale) > 0.0f))
        {
            m_GrassDensityScale = static_cast<float32>(scale);
        }
        else
        {
            Logger::Log::Warning("GE_TERRAIN_GRASS_DENSITY_SCALE '{}' is invalid. Expected a number from 0 to 1, using 1.",
                                 value);
        }
    }
    // GE_TERRAIN_ATLAS_SLOTS overrides the derived resident-slot budget — the soak lever that
    // forces eviction churn by shrinking the window below the tile count.
    if (const char* slots = std::getenv("GE_TERRAIN_ATLAS_SLOTS"))
        m_AtlasSlotOverride = static_cast<uint32>(std::strtoul(slots, nullptr, 10));
    // GE_TERRAIN_ATLAS_FADE overrides the coarse->slot crossfade window (seconds); 0 disables it
    // (instant swap = the pre-fade behavior, for the before/after capture and as a runtime kill switch).
    if (const char* fade = std::getenv("GE_TERRAIN_ATLAS_FADE"))
        m_AtlasFadeSeconds = std::max(0.0f, static_cast<float32>(std::strtod(fade, nullptr)));
}

TerrainExtractionSystem::~TerrainExtractionSystem() = default;

bool TerrainExtractionSystem::TryGetAtlasResidency(uint32 tiledTerrainIndex,
                                                   AtlasResidencySnapshot& outSnapshot) const
{
    const auto it = m_AtlasByTiled.find(tiledTerrainIndex);
    if (it == m_AtlasByTiled.end() || !it->second || !it->second->IsConfigured())
        return false;

    const AtlasResidencyController& atlas = *it->second;
    outSnapshot.SlotCount = atlas.Geometry().SlotCount;
    outSnapshot.ResidentCount = atlas.ResidentCount();
    outSnapshot.TileRes = atlas.Geometry().TileRes;
    outSnapshot.TableVersion = atlas.TableVersion();
    outSnapshot.AssignsThisFrame = atlas.AssignsThisFrame();
    outSnapshot.EvictionsThisFrame = atlas.EvictionsThisFrame();
    outSnapshot.UploadsThisFrame = atlas.UploadsThisFrame();
    outSnapshot.FallbacksThisFrame = atlas.FallbacksThisFrame();
    outSnapshot.ActiveFadesThisFrame = atlas.ActiveFadesThisFrame();
    return true;
}

void TerrainExtractionSystem::ForgetTiledTerrain(uint32 tiledIndex)
{
    if (m_StreamingManager)
        m_StreamingManager->Forget(tiledIndex);
    m_AtlasByTiled.erase(tiledIndex);
    m_AtlasCoarseBuilt.erase(tiledIndex);
    m_ReprovisionDebounce.erase(tiledIndex);
    m_TiledSlotGeneration.erase(tiledIndex);
}

const CoarseTileStandIn& TerrainExtractionSystem::ResolveCoarseStandIn(const TerrainTileData& tile, uint32 tileRes,
                                                                     float32 tileWorldSize, float32 heightScale)
{
    if (tile.CoarseStandIn &&
        tile.CoarseStandIn->Matches(tileRes, tileWorldSize, heightScale, tile.HeightfieldVersion))
        return *tile.CoarseStandIn;
    BuildCoarseTileStandIn(tile.Heightfield(), tileRes, tileWorldSize, heightScale, m_CoarseStandInScratch);
    return m_CoarseStandInScratch;
}

void TerrainExtractionSystem::UploadAtlasNormalEdgeStrips(TerrainRenderFeature& feature, TerrainHandle handle,
                                                          const AtlasGeometry& geometry,
                                                          std::span<const AtlasNormalEdgeStrip> strips,
                                                          TileCoord arrival, bool logStrips)
{
    for (const AtlasNormalEdgeStrip& strip : strips)
    {
        const AtlasSlotUploadRect rect =
            PackTileEditRegionIntoSlot(m_AtlasEditScratch, strip.Tile->Normalmap.data(), 4u, geometry, strip.Slot,
                                       strip.MinX, strip.MinZ, strip.MaxX, strip.MaxZ);
        if (rect.Width > 0)
            feature.UploadAtlasNormalSlotRegion(handle, m_AtlasEditScratch.data(), rect.Width, rect.Height,
                                                rect.DstTexelX, rect.DstTexelY);
        if (logStrips)
            Logger::Log::Info("Terrain.AtlasSurface tile=({},{}) slot={} src=edge-normal rect=({},{},{},{}) "
                              "after=({},{})",
                              strip.Coord.X, strip.Coord.Z, strip.Slot, strip.MinX, strip.MinZ, strip.MaxX,
                              strip.MaxZ, arrival.X, arrival.Z);
    }
}

void TerrainExtractionSystem::ForgetDestroyedSizeRefusals(const ECS::World& world)
{
    // A world clear (a scene open) can restart entity versions, so a kept handle can name the new entity.
    if (world.GetEntityHandleEpoch() != m_SizeRefusalHandleEpoch)
    {
        m_SizeRefusedEntities.Clear();
        m_SizeRefusalHandleEpoch = world.GetEntityHandleEpoch();
    }
    std::vector<ECS::EntityHandle> destroyed;
    for (const ECS::EntityHandle entity : m_SizeRefusedEntities)
        if (!world.IsValid(entity))
            destroyed.push_back(entity);
    for (const ECS::EntityHandle entity : destroyed)
        m_SizeRefusedEntities.Erase(entity);
}

void TerrainExtractionSystem::ForgetRetiredTiledTerrains(TerrainService& service)
{
    std::vector<uint32> retired;
    for (const auto& [index, generation] : m_TiledSlotGeneration)
    {
        if (!service.GetTiledTerrainData(TiledTerrainHandle{index, generation}))
            retired.push_back(index);
    }

    if (retired.empty())
        return;

    // In-flight tile jobs write only into their own TileGenerationResult, so cancelling
    // here (rather than at the teardown itself) risks nothing beyond the work already
    // done — but their results must never integrate into the terrain that reuses the
    // slot, and this runs before any integration for the frame. Every other tiled
    // terrain keeps streaming.
    for (uint32 index : retired)
        ForgetTiledTerrain(index);
}

// How far the skyline march looks and how far apart its stations are. 8 km is past the visible
// horizon for any eye a scene puts a camera at, and the step is floored to the terrain's own
// lattice inside the march -- finer would interpolate between the same two corners twice.
static constexpr float32 kSkylineMarchDistance = 8000.0f;
static constexpr float32 kSkylineMarchStep = 4.0f;
// How far, as an angle seen from the eye, a kept skyline station may sit from the march's line:
// the sun's angular radius, the width the glare fades the skyline over, so every kept station lies
// inside the disc's own span of azimuth.
static constexpr float32 kSkylineAngularTolerance = Rendering::kSunAngularRadiusRad;

// The terrain skyline along the sun's azimuth, per view, handed to the sun glare.
//
// This lives on the TERRAIN side because it is the only side that can see both halves: the
// renderer cannot include TerrainECS (TerrainECS owns a render feature, so the dependency runs
// the other way), and the glare's render node has a camera but no ECS world. Here there is a
// world, a RenderServices, and the heightfield.
//
// Why the glare needs it at all: its screen-space depth probe is gated on the sun projecting
// inside the viewport, so a sun one degree outside the frame edge cannot be occluded by
// anything, and the halo switched off the frame its centre crossed in. A skyline is a property
// of the terrain and the eye, so it holds on- and off-frame and past any cascade distance.
//
// Each view keeps its skyline across frames (TerrainSkyline): a frame where its eye, the sun and
// the terrain under its stations stayed put samples nothing.
void TerrainExtractionSystem::PublishSunGlareSkyline(ECS::World& world)
{
    GE_CPU_PROFILE_SCOPE("Terrain.SunGlareSkyline");

    auto* glare = m_RenderServices->GetFeature<Engine::Renderer::SunGlareRenderFeature>();
    if (!glare)
        return;

    const auto* sky = m_RenderServices->GetFeature<Engine::Renderer::SkyRenderFeature>();
    if (!sky || !sky->HasActiveSettings())
        return;
    const Rendering::SkySettings& settings = sky->GetSettings();
    if (!settings.showSunDisk)
        return;

    // The WHOLE set, replaced each frame. Scratch reused so the refill does not allocate.
    ++m_SkylinePublish;
    m_SkylineScratch.clear();
    for (const Rendering::ViewDesc& view : m_RenderServices->Views().GetViews())
    {
        float32 tangent = Engine::Renderer::SunGlareRenderFeature::kNoSkyline;
        const Rendering::CameraData* camera = m_RenderServices->Views().FindCameraData(view.cameraId);
        const Mathematics::WorldPosition eyePosition =
            camera ? Engine::Renderer::CameraEye(*camera) : Mathematics::WorldPosition{};
        // The terrain under the eye, resolved every frame rather than cached: the query is a view of
        // the height pages, valid until their next Update. The skyline takes coarse answers
        // (AcceptCoarse), so a far ridge reads the pinned level the GPU draws there.
        const SurfaceHeightQuery ground = camera ? ResolveSurfaceHeightQuery(world, eyePosition) : SurfaceHeightQuery{};
        if (ground.IsValid())
        {
            ViewSkylineState& state = m_ViewSkylines.GetOrInsert(view.id);
            state.LastPublish = m_SkylinePublish;
            if (!state.Skyline)
                state.Skyline = std::make_unique<TerrainSkyline>();
            const float32 answered = state.Skyline->Tangent(
                ground, eyePosition,
                settings.scatteringSunDir[0], settings.scatteringSunDir[2], kSkylineMarchDistance, kSkylineMarchStep,
                kSkylineAngularTolerance);
            if (answered != TerrainSkyline::kNoSkyline)
                tangent = answered;
        }
        m_SkylineScratch.push_back({view.id, tangent});
    }
    glare->SetSkylines(m_SkylineScratch.data(), m_SkylineScratch.size());

    // A view this publish did not answer drops its kept stations.
    m_RetiredSkylineViews.clear();
    for (const auto& [viewId, state] : m_ViewSkylines)
        if (state.LastPublish != m_SkylinePublish)
            m_RetiredSkylineViews.push_back(viewId);
    for (uint32 viewId : m_RetiredSkylineViews)
        m_ViewSkylines.Erase(viewId);
}

namespace
{

// The Terrain of `entity` for a write: marks its Terrain column changed. Called only where a value changes.
Components::Terrain& TerrainForWrite(ECS::World& world, ECS::EntityHandle entity)
{
    return *world.GetComponentForWrite<Components::Terrain>(entity);
}

// Stamps the first extraction frame that visits the terrain (Terrain::DrawOrderFrame).
void StampDrawOrder(ECS::World& world, ECS::EntityHandle entity, const Components::Terrain& terrain,
                    uint64 extractionFrame)
{
    if (terrain.DrawOrderFrame == 0)
        TerrainForWrite(world, entity).DrawOrderFrame = static_cast<uint32>(extractionFrame);
}

// The heights the terrain's samples span, so a box over the terrain covers ground lowered below the
// transform or raised above the height scale. The nominal band while the terrain has no height data.
void SetWorldHeightExtent(TerrainService& service, const Components::Terrain& terrain,
                          const Components::WorldTransform& transform, TerrainInstanceInfo& info)
{
    const float32 originY = (transform.GetPosition() - Mathematics::WorldPosition{}).y;
    info.WorldMinY = std::min(originY, originY + terrain.HeightScale);
    info.WorldMaxY = std::max(originY, originY + terrain.HeightScale);
    const SurfaceHeightQuery query = service.SurfaceQuery(terrain, transform);
    if (query.IsValid())
        query.HeightRange(info.WorldMinY, info.WorldMaxY);
}

} // namespace

void TerrainExtractionSystem::PublishInDrawnTerrainOrder(const ECS::World& world)
{
    DrawOrderScratch& scratch = m_DrawOrderScratch;
    auto& order = scratch.Order;
    assert(order.size() == scratch.Infos.size() && order.size() == scratch.Params.size());
    // DrawOrderKey includes the entity index, so two live terrains never tie.
    if (!std::ranges::is_sorted(order, {}, &DrawOrderEntry::Key))
    {
        std::ranges::sort(order, {}, &DrawOrderEntry::Key);
        scratch.OrderedInfos.clear();
        scratch.OrderedParams.clear();
        for (const DrawOrderEntry& entry : order)
        {
            scratch.OrderedInfos.push_back(std::move(scratch.Infos[entry.Row]));
            scratch.OrderedParams.push_back(scratch.Params[entry.Row]);
        }
        scratch.Infos.swap(scratch.OrderedInfos);
        scratch.Params.swap(scratch.OrderedParams);
    }

    const ECS::EntityHandle drawn = order.empty() ? ECS::EntityHandle{} : order.front().Entity;
    const bool changed = drawn != m_LoggedDrawnTerrain || order.size() != m_LoggedActiveTerrainCount;
    m_LoggedDrawnTerrain = drawn;
    m_LoggedActiveTerrainCount = order.size();
    if (!changed || order.size() < 2)
        return;
    const auto* name = world.GetComponent<Components::Name>(drawn);
    Logger::Log::Info("Terrain: {} active terrains; only one draws: '{}' (entity {}). The others are not drawn",
                      order.size(), name ? name->View() : std::string_view{}, drawn.ToString());
}

void TerrainExtractionSystem::Update(ECS::World& world, float32 deltaTime)
{
    GE_CPU_PROFILE_SCOPE("Terrain.Extraction");

    // Non-headless partial schedules may register TerrainExtractionSystem with nullptr RenderServices
    // alongside pre-streamed synthetic terrains; run headless CPU provisioning only on headless worlds.
    if (m_RenderServices == nullptr && !world.IsHeadless())
        return;

    auto* terrainService = TerrainService::TryGet();
    if (!terrainService)
    {
        m_GiTerrainBlas.Clear();
        return;
    }
    const TerrainService::CallerScope caller(terrainService, "TerrainExtraction");

    // Before anything reads or integrates into a tiled slot: a teardown outside this
    // system (scene close, entity delete, component remove) recycles the slot index
    // its per-terrain trackers key on.
    ForgetRetiredTiledTerrains(*terrainService);
    ForgetDestroyedSizeRefusals(world);
    // The height functions no terrain asked for since the last frame and no base holds.
    terrainService->GetHeightFunctionInstances().ReleaseUnused();

    // The untouched default rows follow the planar terrains' composed height range: a new base, a Height Scale
    // change or a height modifier edit moves it when the modifier system's evaluation of it lands.
    {
        GE_CPU_PROFILE_SCOPE("Terrain.SurfaceRules");
        PlaceProvisionedSurfaceRules(world);
    }

    // Skyline publishing needs only RenderServices views + CPU SurfaceHeightQuery (no GPU device).
    if (m_RenderServices != nullptr)
        PublishSunGlareSkyline(world);

    auto* feature = m_RenderServices ? m_RenderServices->GetFeature<TerrainRenderFeature>() : nullptr;
    auto* device = m_RenderServices ? m_RenderServices->GetDevice() : nullptr;
    const bool hasGpu = m_RenderServices != nullptr && feature != nullptr && feature->IsInitialized() && device != nullptr;
    if (m_RenderServices != nullptr && !hasGpu)
    {
        m_GiTerrainBlas.Publish(world, m_RenderServices);
        return;
    }

    bool reuploadAll = false;
    uint32 deviceFrameIndex = 0u;
    if (hasGpu)
    {
        // A device rebuild left the feature with no GPU resources (TerrainRenderFeature::
        // OnDeviceRebuilt). Every terrain uploads again this tick from the terrain service's CPU
        // data: single terrains their heightfield, splat and normal maps; tiled terrains every
        // resident tile, through a fresh atlas residency; and every grass field.
        const uint64 deviceResourceEpoch = feature->GetDeviceResourceEpoch();
        reuploadAll = deviceResourceEpoch != m_UploadedDeviceResourceEpoch;
        if (reuploadAll)
        {
            m_UploadedDeviceResourceEpoch = deviceResourceEpoch;
            m_GrassFieldUploader = std::make_unique<TerrainFieldUploader>(GrassFieldUploadDesc());
            m_ColorMapUploader = std::make_unique<TerrainFieldUploader>(ColorMapUploadDesc());
            m_AtlasByTiled.clear();
            m_AtlasCoarseBuilt.clear();
        }

        // A CHANGE TOKEN for the params ring, not an element index — UploadTerrainParamsArray
        // unwraps it so all kParamsRingSlots elements rotate (see its declaration).
        deviceFrameIndex = device->GetFrameIndex();
    }

    // One monotonic atlas / height-page clock per REAL frame, shared by every tiled terrain's
    // controller. Incremented once here (not per terrain) so the Risk 2 quarantine
    // spans framesInFlight REAL frames regardless of how many tiled terrains exist
    // — a per-terrain increment would shrink it to ceil(framesInFlight / N).
    // Real-frame clock for the slot quarantine (Risk 2). Free to advance unconditionally, and
    // advancing it always keeps the quarantine depth meaningful for a terrain that engages the
    // atlas mid-session (a resize past the unified ceiling).
    const uint64 atlasFrame = ++m_AtlasFrameCounter;

    // Tiles stream and pages are requested for the views the pipeline renders that draw this world's terrain.
    // The material table is shared by every view, so it takes the render-origin sector of the first such view.
    // On a headless host (`!hasGpu`), no camera view exists and CPU pages stream around m_GroundPoints only.
    if (hasGpu)
        m_RenderedViews.Collect(m_RenderServices->Views(), world.GetWorldId());
    else
        m_RenderedViews = TerrainRenderedViews{};
    const TerrainRenderedViews& renderedViews = m_RenderedViews;
    const std::vector<PageRequestCamera>& pageViews = renderedViews.PageCameras;
    const Mathematics::Vector3 viewDirection = renderedViews.Direction;
    const float32 pageFocalScale = renderedViews.PageFocalScale;
    const bool cameraTeleport = hasGpu
        ? m_CameraTeleport->Update(renderedViews.ViewIds, renderedViews.CameraEyes,
                                   &m_RenderServices->Views(), deltaTime)
        : false;

    // The ground points' CPU height windows, before the terrains' page requests read them.
    {
        GE_CPU_PROFILE_SCOPE("Terrain.GroundPoints");
        m_GroundPoints->Gather(world);
        terrainService->GetTerrainPages().SetGroundPoints(m_GroundPoints->List());
    }

    auto& activeInfos = m_DrawOrderScratch.Infos;
    auto& activeDrawOrder = m_DrawOrderScratch.Order;
    auto& paramsArray = m_DrawOrderScratch.Params;
    activeInfos.clear();
    activeDrawOrder.clear();
    paramsArray.clear();
    // Every terrain's four channel-role materials, concatenated. Params entries name records in
    // here by absolute index, so the two are built and published as one unit.
    std::vector<Terrain::TerrainMaterialRecord>& materialTable = m_MaterialTable;
    materialTable.clear();
    // The relief of every Flat planar terrain this tick (one walk over the Global volumes).
    const std::optional<GeneratedNoiseRelief> generatedNoise = ResolveGeneratedNoiseRelief(world);

    bool hasWorldTerrains = false;
    // The Terrain is read; each change goes through TerrainForWrite, so a frame that changes no terrain marks none.
    world.Query<ECS::Read<Components::Terrain>, ECS::Read<Components::WorldTransform>>()
        .Each([&](ECS::EntityHandle entity,
                  const Components::Terrain& terrain,
                  const Components::WorldTransform& worldXf)
        {
            hasWorldTerrains = true;
            StampDrawOrder(world, entity, terrain, atlasFrame);
            if (terrain.Domain == Components::TerrainDomain::Spherical)
            {
                GE_CPU_PROFILE_SCOPE("Terrain.PlanetHeightPages");
                const auto* name = world.GetComponent<Components::Name>(entity);
                const auto* relief = world.GetComponent<Components::TerrainPlanetRelief>(entity);
                RequestPlanetHeightPages(*terrainService, hasGpu ? device : nullptr, entity,
                                         worldXf.GetPosition(), PlanetRenderTerrain(*terrainService, terrain),
                                         name ? name->View() : std::string_view{}, terrain,
                                         relief ? *relief : Components::TerrainPlanetRelief{},
                                         renderedViews.CameraEyes, pageViews, pageFocalScale);
            }

            // Grass placement is planar-only (TerrainGrassSupportsDomain): the compute roots blades
            // on a flat XZ grid, which floats off a cube-sphere planet's curved surface. Source no
            // grass for a spherical terrain until radial placement lands, nor for grass that is
            // switched off — both params blocks below emit the disabled/zeroed grass state when
            // this is null.
            const auto* grassComp = world.GetComponent<Components::TerrainGrass>(entity);
            const bool grassOn = m_GrassDensityScale > 0.0f && grassComp
                && ECS::Entity(&world, entity).IsEnabled<Components::TerrainGrass>();
            const auto* grass =
                grassOn && Components::TerrainGrassSupportsDomain(terrain.Domain) ? grassComp : nullptr;

            // Entity position is the center of the terrain. The GPU params and the patch selection take
            // the 32-bit corner, the one the tiled data stores (TiledTerrainData::SetCorner).
            const Mathematics::Vector3 center = worldXf.GetPosition() - Mathematics::WorldPosition{};
            const TerrainCorner corner(worldXf.GetPosition(), terrain.SizeX, terrain.SizeZ);
            const float32 worldX = corner.Float32X();
            const float32 worldZ = corner.Float32Z();

            // Derive config from user-facing parameters.
            const auto desired = Terrain::TerrainConfig::FromSamplesPerMeter(
                terrain.SizeX, terrain.SizeZ, terrain.HeightScale,
                terrain.SamplesPerMeter, Terrain::kDefaultGridSize, Terrain::kDefaultLODRangeScale);

            // A planar terrain is always tiled, with one tile when it fits the per-tile cap. A
            // planet tiles only past the cap.
            const bool needsTiling = terrain.Domain == Components::TerrainDomain::Planar ||
                                     Terrain::TerrainNeedsTiling(terrain.SizeX, terrain.SizeZ, terrain.SamplesPerMeter);

            // ---- Tiled terrain path ----
            if (needsTiling)
            {
                // Clean up non-tiled TerrainData when transitioning to tiled.
                if (terrain.TerrainDataHandle != 0 || terrain.TerrainDataGeneration != 0)
                {
                    TerrainHandle oldH{terrain.TerrainDataHandle, terrain.TerrainDataGeneration};
                    if (hasGpu)
                        feature->ReleaseTerrainResources(oldH);
                    terrainService->DestroyTerrain(oldH);
                    Components::Terrain& written = TerrainForWrite(world, entity);
                    written.TerrainDataHandle = 0;
                    written.TerrainDataGeneration = 0;
                }

                TiledTerrainHandle tiledHandle{terrain.TiledTerrainHandle, terrain.TiledTerrainGeneration};
                auto* tiled = terrainService->GetTiledTerrainData(tiledHandle);

                // A set whose config differs from its component (a size, density or relief edit that waits to settle)
                // streams with its old config, and its streaming jobs compose nothing.
                bool tiledConfigMatches = true;

                // Detect config changes and handle them with minimal disruption.
                // Patch grid size is a service-internal constant now, so only a
                // resolution, size or base change forces a rebuild.
                if (tiled)
                {
                    // A base change other than a relief edit is a new base source, heightmap asset or
                    // heightmap content (every eviction of the heightmap bumps its content version: a
                    // hot reload, and any other content event for that asset). Every resident and
                    // streaming tile was filled from the old base, and a coarse tile is never re-baked
                    // in place, so the tile set is rebuilt from the new one. A discrete edit: no
                    // settle debounce.
                    //
                    // A resolution, size or Generated noise relief edit is coalesced instead (an
                    // inspector SamplesPerMeter, size or Weight drag emits a distinct value almost
                    // every frame) into ONE re-provision once the value settles. Until then keep
                    // rendering the existing terrain untouched — a per-tick destroy+recreate rebuilds
                    // the whole tile set + unified/atlas textures and restarts streaming, thrashing
                    // VRAM and (with the bindless teardown) faulting the device. The debounce key is the
                    // live TiledTerrainHandle index, stable because we do not destroy while settling; it
                    // is cleared in ForgetTiledTerrain on teardown.
                    // StepTiledReprovision is the rule (tested in TerrainRegionBakeTests).
                    const TiledTerrainEdit edit = terrainService->CompareTiledTerrainConfig(tiled->Config, terrain,
                                                                                           generatedNoise);
                    const bool baseChanged = edit.BaseChanged;
                    tiledConfigMatches = !edit.BaseChanged && !edit.Structural();
                    if (StepTiledReprovision(m_ReprovisionDebounce, tiledHandle.Index, edit,
                                             Terrain::ClampSamplesPerMeter(terrain.SamplesPerMeter),
                                             terrain.SizeX, terrain.SizeZ, generatedNoise,
                                             kReprovisionSettleFrames))
                    {
                        // Full recreation needed — resolution changes require new
                        // heightfields, size changes alter the tile grid layout, base
                        // changes alter every tile's starting ground. Cancel
                        // in-flight CPU streaming jobs (they only produce host data now)
                        // and release the unified GPU textures for the old grid before
                        // recreating; the deferred-destroy keeps them alive until the GPU
                        // drains the frames that still reference the retired size.
                        //
                        // Grep-able transition marker: a re-provision reallocates the whole unified
                        // texture set at the new density while the old set is still quarantined, and
                        // re-streams/re-bakes every resident tile — the dominant frame-cost of an
                        // SPM/size edit and the correlation point for a transition-window device-lost.
                        LOG_INFO("TiledTerrain: re-provision (edit-driven) old grid {}x{} -> new spm={} "
                                 "size=({},{}) baseChanged={} - retiring unified set, rebuilding",
                                 tiled->Config.TilesPerAxisX, tiled->Config.TilesPerAxisZ,
                                 terrain.SamplesPerMeter, terrain.SizeX, terrain.SizeZ, baseChanged);

                        if (hasGpu)
                            feature->ReleaseTerrainResources(
                                TerrainHandle{tiled->GlobalGpuHandleIndex, tiled->GlobalGpuHandleGeneration});

                        // Drop the atlas trackers for the retired handle so a new terrain
                        // reusing this slot index starts with a fresh pool + diff state (a stale
                        // controller would suppress the new terrain's assign/upload signals — the
                        // m_AtlasByTiled bug; a stale coarse-built flag would skip its first build).
                        ForgetTiledTerrain(tiledHandle.Index);

                        terrainService->DestroyTiledTerrain(tiledHandle);
                        Components::Terrain& written = TerrainForWrite(world, entity);
                        written.TiledTerrainHandle = 0;
                        written.TiledTerrainGeneration = 0;
                        tiled = nullptr;
                        tiledHandle = {};
                    }
                    else
                    {
                        // Live StreamingRadius edits apply in place without rebuilding the tile set.
                        tiled->Config.StreamingRadius = ResolveTiledStreamingRadius(
                            tiled->Config.WorldSizeX, tiled->Config.WorldSizeZ, tiled->Config.HeightScale,
                            tiled->Config.PatchGridSize, tiled->Config.LODRangeScale, terrain.StreamingRadius);
                    }
                }

                // A scene file or a component write reaches here without ProvisionTerrainEntity, so
                // the same size rule refuses an oversized planar terrain: logged once, nothing built.
                if (!tiled && terrain.Domain == Components::TerrainDomain::Planar)
                {
                    const std::string sizeError =
                        PlanarTerrainSizeError(terrain.SizeX, terrain.SizeZ, terrain.SamplesPerMeter);
                    if (!sizeError.empty())
                    {
                        if (m_SizeRefusedEntities.Insert(entity))
                        {
                            const auto* refusedName = world.GetComponent<Components::Name>(entity);
                            LOG_ERROR("Terrain '{}' is not created. {}",
                                      refusedName ? refusedName->View() : std::string_view{}, sizeError);
                        }
                        return;
                    }
                    m_SizeRefusedEntities.Erase(entity);
                }

                // A Function terrain is provisioned once its height function is built, and a heightmap
                // terrain once its heightmap is decoded: until then it has no tiles, pages or colliders.
                if (!tiled && !terrainService->IsTiledTerrainBaseReady(terrain))
                    return;

                // Create tiled terrain if it doesn't exist.
                if (!tiled)
                {
                    // Same stale-handle rule as the single-terrain path: the handle
                    // named nothing, so provision fresh instead of stranding the entity.
                    Components::Terrain& written = TerrainForWrite(world, entity);
                    ClearUnresolvedTerrainHandles(written);

                    // The component's size, density and base (BuildTiledTerrainConfig, tested in
                    // TerrainRegionBakeTests).
                    const auto* entityName = world.GetComponent<Components::Name>(entity);
                    const auto newHandle = terrainService->CreateTiledTerrain(terrainService->BuildTiledTerrainConfig(
                        terrain, entityName ? entityName->View() : std::string_view{}, generatedNoise));
                    written.TiledTerrainHandle = newHandle.Index;
                    written.TiledTerrainGeneration = newHandle.Generation;

                    tiled = terrainService->GetTiledTerrainData(newHandle);
                    if (!tiled)
                        return;

                    tiled->SetCorner(terrain, worldXf);
                    tiledHandle = newHandle;

                    LOG_INFO("TiledTerrain: origin=({},{}) tileSize={} tiles={}x{} res={} lod={} streamR={}",
                             worldX, worldZ, tiled->Config.TileWorldSize,
                             tiled->Config.TilesPerAxisX, tiled->Config.TilesPerAxisZ,
                             tiled->Config.TileConfig.HeightmapWidth,
                             tiled->Config.TileConfig.LODLevels,
                             tiled->Config.StreamingRadius);
                }

                // Record the live generation of this slot index so a teardown that does
                // not run through this system is still detected on a later tick.
                m_TiledSlotGeneration[tiledHandle.Index] = tiledHandle.Generation;

                if (reuploadAll)
                    for (auto& [coord, tile] : tiled->Tiles)
                        if (tile)
                        {
                            tile->HeightfieldDirty = true;
                            tile->MarkSplatChanged();
                        }

                // ---- Async tile streaming via TileStreamingManager ----

                const float32 tileSize = tiled->Config.TileWorldSize;

                // Unified render resolution (option a): tilesPerAxis * tileInterior + 1, the same
                // grid an untiled terrain of equal content uses. The unified source is
                // full-terrain resolution, so it is the measure of when one texture stops being
                // able to carry the world — which is what the engagement rule below tests.
                const TiledRenderExtent extent = ComputeTiledRenderExtent(tiled->Config);
                const uint32 tilesX = extent.TilesPerAxisX;
                const uint32 tilesZ = extent.TilesPerAxisZ;
                const uint32 tileInteriorX = extent.TileInteriorX;
                const uint32 tileInteriorZ = extent.TileInteriorZ;
                const uint32 unifiedW = extent.UnifiedWidth;
                const uint32 unifiedH = extent.UnifiedHeight;
                // Height-source engagement rule. The unified texture IS the whole terrain, so it
                // stops being viable exactly at the point where the world outgrows one texture
                // (a 50000^2 source is ~30 GB). The resident-window atlas is sized to the
                // streaming window instead — fixed VRAM regardless of world size — so it takes
                // over from precisely that threshold upward, and there is no size an author can
                // dial in that renders nothing.
                const bool useAtlas = TiledRenderExtentUsesAtlas(extent);

                // With no rendered view the terrain streams its tiles and pages around its own center.
                const Mathematics::WorldPosition terrainCenter{worldXf.GetPosition().X, 0.0, worldXf.GetPosition().Z};
                const bool noView = renderedViews.CameraEyes.empty();
                const std::span<const Mathematics::WorldPosition> streamCenters =
                    noView ? std::span(&terrainCenter, 1) : std::span(renderedViews.CameraEyes);

                const std::vector<TileCoord>* integratedTilesThisFrame = nullptr;
                if (hasGpu)
                {
                    // A terrain whose pages publish GPU tables streams its CPU tiles within its streaming radius;
                    // one drawn from its textures streams them out to the views' far clip (TileStreamingRadius).
                    const bool publishesGpuPages = TerrainPublishesGpuPages(
                        terrainService->GetTerrainPages(),
                        {tiled->GlobalGpuHandleIndex, tiled->GlobalGpuHandleGeneration});
                    const float32 streamR =
                        renderedViews.TileStreamingRadius(tiled->Config.StreamingRadius, tileSize, publishesGpuPages);

                    // Create streaming manager lazily on first tiled terrain use. It loads
                    // CPU tile data only (heightfield/splat/normal); the unified GPU textures
                    // are owned by the feature and patched here on the graphics queue. One
                    // manager streams every tiled terrain, each through its own state.
                    if (!m_StreamingManager)
                    {
                        auto* jobSystem = EngineCore::GetInstance().FindJobSystem();
                        m_StreamingManager = std::make_unique<TileStreamingManager>(jobSystem, m_StreamingConfig);
                    }

                    // The Full and Coarse jobs read the component's values; they compose only while the set matches it.
                    const TileComposeTerrainValues composeValues{.HeightScale = terrain.HeightScale,
                                                                 .WorldOriginY = center.y};

                    {
                        GE_CPU_PROFILE_SCOPE("Terrain.Streaming");
                        integratedTilesThisFrame = &m_StreamingManager->Update(
                            tiledHandle, *tiled, *terrainService, streamCenters, viewDirection,
                            streamR, deltaTime, composeValues, tiledConfigMatches, cameraTeleport);
                    }

                    // ---- Resident-window atlas residency model ----
                    // Mirrors the streamed resident set into the atlas slot pool + indirection table
                    // (assign/evict + upload requests), emits the Terrain.Atlas* signals, and DRIVES
                    // the GPU source — the slot texture patches happen in the atlas branch below and
                    // the indirection table rides TerrainInstanceInfo to CBT.
                    if (useAtlas)
                    {
                        GE_CPU_PROFILE_SCOPE("Terrain.AtlasResidency");
                        auto& ctrl = m_AtlasByTiled[tiledHandle.Index];
                        if (!ctrl)
                            ctrl = std::make_unique<AtlasResidencyController>();
                        // Quarantine depth = the renderer's real frames-in-flight (Risk 2): an
                        // evicted texture slot must not be reused while an in-flight frame still
                        // samples it. Floored at 2 and naturally capped at the ring depth (4), so
                        // it never exceeds the indirection SSBO's double-buffering window.
                        const uint32 framesInFlight = std::max(2u, device->GetFramesInFlight());
                        DriveAtlasResidency(*ctrl, *tiled, extent, streamCenters,
                                            m_AtlasSlotOverride, framesInFlight, atlasFrame,
                                            deltaTime, m_AtlasFadeSeconds);
                    }
                }

                // ---- Global GPU TerrainData ----
                // The whole-terrain handle the render feature and the height pages address.

                TerrainHandle globalGpuHandle{tiled->GlobalGpuHandleIndex, tiled->GlobalGpuHandleGeneration};
                auto* globalData = terrainService->GetTerrainData(globalGpuHandle);
                if (!globalData)
                {
                    if (tiled->GlobalGpuHandleIndex != 0 || tiled->GlobalGpuHandleGeneration != 0)
                        return; // Stale handle

                    // A placeholder TerrainData: a minimal 3x3 heightfield and one LOD level. The
                    // handle keys the terrain in the render feature and the height pages; the
                    // single-terrain path never reads it, so it carries no LOD structure.
                    Terrain::TerrainConfig globalConfig{};
                    globalConfig.HeightmapWidth = 3;
                    globalConfig.HeightmapHeight = 3;
                    globalConfig.WorldSizeX = terrain.SizeX;
                    globalConfig.WorldSizeZ = terrain.SizeZ;
                    globalConfig.HeightScale = terrain.HeightScale;
                    globalConfig.LODLevels = 1;
                    globalConfig.LODRangeScale = Terrain::kDefaultLODRangeScale;
                    globalConfig.PatchGridSize = Terrain::kDefaultGridSize;

                    const auto h = terrainService->CreateTerrain(globalConfig);
                    tiled->GlobalGpuHandleIndex = h.Index;
                    tiled->GlobalGpuHandleGeneration = h.Generation;
                    globalGpuHandle = h;

                    globalData = terrainService->GetTerrainData(globalGpuHandle);
                    if (!globalData)
                        return;
                }

                // The height pages of this terrain, when its height source is its pages.
                {
                    GE_CPU_PROFILE_SCOPE("Terrain.HeightPages");
                    const auto* name = world.GetComponent<Components::Name>(entity);
                    RequestTiledTerrainPages(*terrainService, hasGpu ? device : nullptr, *tiled, extent, globalGpuHandle,
                                             name ? name->View() : std::string_view{},
                                             (worldXf.GetPosition() - Mathematics::WorldPosition{}).y,
                                             terrain.HeightScale, terrain.TargetPixelError,
                                             hasGpu ? streamCenters
                                                    : std::span<const Mathematics::WorldPosition>{},
                                             pageViews, pageFocalScale);
                }

                globalData->Config.WorldSizeX = terrain.SizeX;
                globalData->Config.WorldSizeZ = terrain.SizeZ;
                globalData->Config.HeightScale = terrain.HeightScale;
                globalData->Config.LODRangeScale = Terrain::kDefaultLODRangeScale;
                globalData->Config.PatchGridSize = Terrain::kDefaultGridSize;

                if (!hasGpu)
                    return;

                const std::vector<TileCoord>& integratedTiles = *integratedTilesThisFrame;

                // Grid mesh is now updated on the render thread (BuildForView)
                // to avoid races between extraction and rendering.

                // Shared GPU-source results the params/info build below reads. The unified
                // (default) and resident-window-atlas (Phase E) paths fill them differently:
                // the unified path registers bindless indices for one terrain-sized texture
                // set; the atlas path leaves them 0 (CBT binds the atlas directly, not
                // bindless) and fills the atlas geometry + indirection snapshot instead.
                uint32 splatmapBindless = 0, heightmapBindless = 0, normalmapBindless = 0;
                Rendering::TextureHandle infoHeightTex{}, infoSplatTex{};
                bool atlasBacked = false;
                AtlasGeometry atlasGeo{};
                Rendering::TextureHandle atlasHeightTex{};
                Rendering::TextureHandle atlasCoarseTex{};
                uint32 atlasCoarseDim = 0;
                uint32 atlasSplatBindless = 0, atlasNormalBindless = 0;
                uint32 atlasSplatCoarseBindless = 0, atlasNormalCoarseBindless = 0;
                uint32 atlasHeightBindless = 0, atlasCoarseBindless = 0;
                uint64 atlasTableVersion = 0;
                std::vector<TileAtlasSlot> atlasRows;

                TerrainAtlasPatchCounts& patchCounts = tiled->AtlasPatchCounts;
                patchCounts = {};

                if (!useAtlas)
                {
                    // ---- Unified GPU heightmap/splatmap/normalmap for the tiled terrain (C8) ----
                    //
                    // A tiled terrain renders through ONE unified texture set sized to the
                    // full terrain (dims computed + cap-gated above, before streaming): each
                    // resident Full tile patches its own sub-rect via the graphics-queue band
                    // path (content-preserving), so CBT + the surface sample it exactly like a
                    // single (untiled) terrain and stay tile-unaware. Adjacent tiles share their
                    // boundary sample (the base resolves per world position), so tile (tx,tz)
                    // lands at texel origin (tx*interior, tz*interior).
                    const bool unifiedTexturesRecreated =
                        feature->EnsureUnifiedTiledTextures(globalGpuHandle, unifiedW, unifiedH);

                    // A re-provision retires the old unified set and, under the VRAM staging barrier,
                    // withholds the new one for several frames. A tile that integrates during that
                    // withhold reaches the upload loop below, has its Upload*Region silently dropped
                    // (the valid-texture guard), yet is still ClearDirty'd — so it never re-uploads
                    // once the set allocates, freezing its patch at the fresh texture's zero-cleared
                    // content (the re-provision "stuck tile" artifact; a disable/enable healed it only
                    // because a from-scratch create allocates the set immediately, so its tiles upload
                    // as they integrate). The frame the set is (re)created, re-mark every resident tile
                    // for a full height+splat+normal re-upload so the loop below refills the whole
                    // texture this same frame — converging the re-provision path onto the exact tile
                    // content a from-scratch create produces (the recreate/re-provision unification).
                    if (unifiedTexturesRecreated)
                    {
                        for (auto& tileEntry : tiled->Tiles)
                        {
                            auto& tilePtr = tileEntry.second;
                            if (!tilePtr || tilePtr->LodState == TileLodState::Empty)
                                continue;
                            tilePtr->MarkForWholeUpload();
                        }
                    }

                    // GE_TERRAIN_TILE_DEBUG: one Terrain.TileUpload line per tile patched
                    // into the unified source this frame; silent on idle (no dirty tiles).
                    static const bool kTileUploadDebug = IsTileStreamDebugEnabled();

                    // Iterate tiles in deterministic (coord-sorted) order for stable logs.
                    auto& sortedCoords = m_SortedCoords;
                    sortedCoords.clear();
                    sortedCoords.reserve(tiled->Tiles.size());
                    for (auto& [coord, tilePtr] : tiled->Tiles)
                        sortedCoords.push_back(coord);
                    std::sort(sortedCoords.begin(), sortedCoords.end());

                    // The unified texel span one tile occupies (shared-edge inclusive).
                    // A Full tile's own heightfield is exactly this wide; a Coarse tile's
                    // is smaller and gets bilinear-upsampled into it (below).
                    const uint32 tileRegionDim = tileInteriorX + 1;
                    // Is the tile at (nx,nz) resident AND at Full LOD? A coarse patch must
                    // not overwrite an edge texel shared with a Full neighbor (the Full side
                    // owns the exact + modifier-applied edge — a coarse write is a seam).
                    auto neighborFull = [&](int32 nx, int32 nz) -> bool {
                        if (nx < 0 || nz < 0 ||
                            nx >= static_cast<int32>(tilesX) || nz >= static_cast<int32>(tilesZ))
                            return false;
                        auto it = tiled->Tiles.find(TileCoord{nx, nz});
                        return it != tiled->Tiles.end() && it->second &&
                               it->second->LodState == TileLodState::Full;
                    };
                    // Every dirty tile is patched in this frame, so a tile with new data never waits next to one that
                    // shows it. The streaming bounds the tiles it brings (StreamingConfig::TilesIntegratedPerFrame).
                    GE_CPU_PROFILE_SCOPE("Terrain.TileUpload");
                    for (const auto& coord : sortedCoords)
                    {
                        auto* tile = tiled->Tiles[coord].get();
                        // Empty tiles have no data yet; Coarse and Full both patch (Coarse
                        // as a smooth low-frequency approximation, upgraded in place when
                        // Full arrives — the streamed tile re-flags HeightfieldDirty).
                        if (!tile || tile->LodState == TileLodState::Empty)
                            continue;
                        if (coord.X < 0 || coord.Z < 0 ||
                            coord.X >= static_cast<int32>(tilesX) || coord.Z >= static_cast<int32>(tilesZ))
                            continue;

                        const uint32 dstX = static_cast<uint32>(coord.X) * tileInteriorX;
                        const uint32 dstY = static_cast<uint32>(coord.Z) * tileInteriorZ;
                        const bool coarse = tile->LodState != TileLodState::Full;

                        // Region fast-path (sculpt real-time on the default unified tiled
                        // terrain): a dab into an already-resident Full tile touched only a
                        // small rect. The persistent normal is seeded and the tile's dirty-
                        // region journal says exactly which texels changed since the normal
                        // was generated — regenerate + re-upload only that rect (+ the
                        // central-difference / region-splat footprint) instead of the whole
                        // tile's ~1M-texel normal regen + ~12 MB height/normal/splat upload
                        // (the ~50 ms/dab sculpt hitch). Byte-identical to the whole-tile
                        // path below: the region normal generator matches the whole-tile
                        // generator (both read the Full neighbours at the edges) and the
                        // untouched texels are unchanged since the last upload. First upload / stream-in /
                        // coarse / range-shift (whole-tile MarkFullDirty, or a rect spanning
                        // the whole tile) fall through to the whole-tile path. Mirrors the
                        // atlas patchSlotRegion fast-path (#528).
                        if (!coarse && tile->HeightfieldDirty &&
                            tile->HeightfieldVersion > tile->NormalmapVersion && tile->ArrivalSplatStandIn.empty())
                        {
                            const uint32 res = tile->Heightfield().GetWidth();
                            const bool nativeSquare = res >= 2 && tile->Heightfield().GetHeight() == res;
                            const bool normalSeeded = tile->Normalmap.size() ==
                                                          static_cast<size_t>(res) * res * 4u &&
                                                      tile->NormalmapWidth == res &&
                                                      tile->NormalmapHeight == res;
                            const bool splatNative = tile->Splatmap.size() ==
                                                         static_cast<size_t>(res) * res * 4u &&
                                                     tile->SplatmapWidth == res &&
                                                     tile->SplatmapHeight == res;
                            DirtyRegionLog::Region dirty;
                            if (nativeSquare && normalSeeded && splatNative && !OwesWholeSplat(*tile) &&
                                tile->HeightfieldDirtyLog.CollectSince(tile->NormalmapVersion, dirty) &&
                                !dirty.IsEmpty())
                            {
                                const int32 last = static_cast<int32>(res) - 1;
                                const DirtyRegionLog::Region rect = EditUploadRect(*tile, dirty);
                                const int32 x0 = std::max(rect.MinX, 0);
                                const int32 z0 = std::max(rect.MinZ, 0);
                                const int32 x1 = std::min(rect.MaxX - 1, last);
                                const int32 z1 = std::min(rect.MaxZ - 1, last);
                                const bool wholeTile = x0 == 0 && z0 == 0 && x1 == last && z1 == last;
                                if (!wholeTile)
                                {
                                    const TileNormalNeighbors neighbors = FindTileNormalNeighbors(*tiled, coord, res);
                                    GenerateNormalmapRegionFromHeightfield(
                                        tile->Heightfield(), tileSize, tileSize, terrain.HeightScale,
                                        tile->Normalmap, x0, z0, x1, z1, neighbors.Left, neighbors.Right,
                                        neighbors.Up, neighbors.Down);
                                    tile->NormalmapVersion = tile->HeightfieldVersion;
                                    const uint32 ux0 = static_cast<uint32>(x0);
                                    const uint32 uz0 = static_cast<uint32>(z0);
                                    const uint32 rw = static_cast<uint32>(x1 - x0 + 1);
                                    const uint32 rh = static_cast<uint32>(z1 - z0 + 1);
                                    ExtractSubBlock(tile->Heightfield().GetRawSamples(), res,
                                                    ux0, uz0, rw, rh, m_UnifiedHeightRegionScratch);
                                    feature->UploadHeightmapRegion(globalGpuHandle,
                                                                   m_UnifiedHeightRegionScratch.data(),
                                                                   rw, rh, dstX + ux0, dstY + uz0);
                                    ExtractSubBlock(reinterpret_cast<const uint32*>(tile->Normalmap.data()),
                                                    res, ux0, uz0, rw, rh, m_UnifiedSurfaceRegionScratch);
                                    feature->UploadNormalmapRegion(globalGpuHandle,
                                        reinterpret_cast<const uint8*>(m_UnifiedSurfaceRegionScratch.data()),
                                        rw, rh, dstX + ux0, dstY + uz0);
                                    ExtractSubBlock(reinterpret_cast<const uint32*>(tile->Splatmap.data()),
                                                    res, ux0, uz0, rw, rh, m_UnifiedSurfaceRegionScratch);
                                    feature->UploadSplatmapRegion(globalGpuHandle,
                                        reinterpret_cast<const uint8*>(m_UnifiedSurfaceRegionScratch.data()),
                                        rw, rh, dstX + ux0, dstY + uz0);
                                    tile->ClearDirty();
                                    tile->SplatmapDirty = false;
                                    if (kTileUploadDebug)
                                        Logger::Log::Info(
                                            "Terrain.TileUpload frame={} tile=({},{}) rect=({},{},{},{}) lod=full "
                                            "src=region",
                                            TileDebugFrameIndex(), coord.X, coord.Z, dstX + ux0, dstY + uz0,
                                            dstX + static_cast<uint32>(x1) + 1,
                                            dstY + static_cast<uint32>(z1) + 1);
                                    continue;
                                }
                            }
                        }

                        // A paint changed only a rect of the splat: the heights and the normal on the GPU are
                        // current, so the upload is that rect of the splat.
                        const uint32 splatRes = tile->SplatmapWidth;
                        if (!coarse && !tile->HeightfieldDirty && tile->SplatmapDirty &&
                            !OwesWholeSplat(*tile) && tile->ArrivalSplatStandIn.empty() &&
                            tile->HeightfieldVersion == tile->NormalmapVersion && splatRes >= 2 &&
                            tile->SplatmapHeight == splatRes &&
                            tile->Splatmap.size() == static_cast<size_t>(splatRes) * splatRes * 4u)
                        {
                            const int32 last = static_cast<int32>(splatRes) - 1;
                            const DirtyRegionLog::Region& owed = tile->SplatUploadRegion;
                            const uint32 x0 = static_cast<uint32>(std::clamp(owed.MinX, 0, last));
                            const uint32 z0 = static_cast<uint32>(std::clamp(owed.MinZ, 0, last));
                            const uint32 x1 = static_cast<uint32>(std::clamp(owed.MaxX - 1, 0, last));
                            const uint32 z1 = static_cast<uint32>(std::clamp(owed.MaxZ - 1, 0, last));
                            ExtractSubBlock(reinterpret_cast<const uint32*>(tile->Splatmap.data()), splatRes, x0, z0,
                                            x1 - x0 + 1, z1 - z0 + 1, m_UnifiedSurfaceRegionScratch);
                            feature->UploadSplatmapRegion(globalGpuHandle,
                                reinterpret_cast<const uint8*>(m_UnifiedSurfaceRegionScratch.data()), x1 - x0 + 1,
                                z1 - z0 + 1, dstX + x0, dstY + z0);
                            tile->SplatmapDirty = false;
                            if (kTileUploadDebug)
                                Logger::Log::Info("Terrain.TileUpload frame={} tile=({},{}) rect=({},{},{},{}) lod=full "
                                                  "src=splat-region",
                                                  TileDebugFrameIndex(), coord.X, coord.Z, dstX + x0, dstY + z0,
                                                  dstX + x1 + 1, dstY + z1 + 1);
                            continue;
                        }

                        bool patched = false;
                        // The material rules can finish after the coarse heights reach the GPU.
                        if (tile->HeightfieldDirty || (coarse && tile->SplatmapDirty))
                        {
                            if (coarse)
                            {
                                // A Full neighbor owns the shared edge of all three maps.
                                CoarsePatchNeighbors nb;
                                nb.LeftFull = neighborFull(coord.X - 1, coord.Z);
                                nb.RightFull = neighborFull(coord.X + 1, coord.Z);
                                nb.TopFull = neighborFull(coord.X, coord.Z - 1);
                                nb.BottomFull = neighborFull(coord.X, coord.Z + 1);
                                const CoarsePatchRect pr = ComputeCoarsePatchRect(tileRegionDim, nb);
                                const CoarseTileStandIn* standIn = tile->HeightfieldDirty
                                    ? &ResolveCoarseStandIn(*tile, tileRegionDim, tileSize, terrain.HeightScale)
                                    : nullptr;
                                if (pr.Width > 0 && pr.Height > 0 && (!standIn || standIn->Heights.GetWidth() == tileRegionDim))
                                {
                                    // An applied normal keeps the heights already on the GPU.
                                    if (standIn && !tile->UploadKeepsHeights)
                                    {
                                        const auto* heights = CoarsePatchRows(standIn->Heights.GetRawSamples(), tileRegionDim,
                                                                              pr, m_CoarseHeightPatch);
                                        feature->UploadHeightmapRegion(globalGpuHandle, heights, pr.Width, pr.Height,
                                                                       dstX + pr.X0, dstY + pr.Z0);
                                    }
                                    if (!tile->Splatmap.empty())
                                    {
                                        const uint8* splat = CoarseSplatAtTileRes(
                                            tile->CoarseStandIn.get(), tile->Splatmap, tile->SplatmapWidth,
                                            tileRegionDim, m_CoarseSplatScratch);
                                        ForEachCoarseSplatPatch(coord, nb, pr, neighborFull, [&](const CoarsePatchRect& part) {
                                            const auto* weights = CoarsePatchRows(splat, tileRegionDim, part,
                                                                                  m_CoarseSplatPatch);
                                            feature->UploadSplatmapRegion(globalGpuHandle, weights, part.Width, part.Height,
                                                                          dstX + part.X0, dstY + part.Z0);
                                        });
                                    }
                                    if (standIn)
                                    {
                                        const auto* normals = CoarsePatchRows(standIn->Normalmap.data(),
                                                                              tileRegionDim, pr, m_CoarseNormalPatch);
                                        feature->UploadNormalmapRegion(globalGpuHandle, normals,
                                                                       pr.Width, pr.Height, dstX + pr.X0, dstY + pr.Z0);
                                    }
                                }
                                patched = tile->HeightfieldDirty;
                                tile->CoarseStandIn.reset();
                                tile->ClearDirty();
                                tile->SplatmapDirty = false;
                            }
                            else
                            {
                                if (!tile->UploadKeepsHeights)
                                    feature->UploadHeightmapRegion(globalGpuHandle,
                                                                   tile->Heightfield().GetRawSamples(),
                                                                   tile->Heightfield().GetWidth(),
                                                                   tile->Heightfield().GetHeight(),
                                                                   dstX, dstY);
                                tile->ClearDirty();
                                patched = true;
                            }
                        }
                        // While the tile's arrival splat bake runs, the region keeps the coarse
                        // splat and normal it shows; SplatmapDirty stays set for the bake's end.
                        if (!coarse && tile->SplatmapDirty && !tile->Splatmap.empty() &&
                            tile->ArrivalSplatStandIn.empty())
                        {
                            feature->UploadSplatmapRegion(globalGpuHandle,
                                                          tile->Splatmap.data(),
                                                          tile->SplatmapWidth, tile->SplatmapHeight,
                                                          dstX, dstY);
                            // The tile's normal reads its Full neighbors at the shared edges, so the edge texel the
                            // two tiles share holds the slope across both. A normal not current for the heights and
                            // the height scale (TerrainTileData::NormalmapVersion) is made again whole; a streamed
                            // Full tile whose job made it current takes its border ring only.
                            {
                                GE_CPU_PROFILE_SCOPE("Terrain.NormalRegen");
                                RegenerateTileNormal(*tile, tileSize, terrain.HeightScale,
                                                     FindTileNormalNeighbors(*tiled, coord,
                                                                             tile->Heightfield().GetWidth()));
                                tile->NormalmapVersion = tile->HeightfieldVersion;
                            }
                            if (!tile->Normalmap.empty())
                                feature->UploadNormalmapRegion(globalGpuHandle,
                                                               tile->Normalmap.data(),
                                                               tile->NormalmapWidth, tile->NormalmapHeight,
                                                               dstX, dstY);
                            tile->SplatmapDirty = false;
                            patched = true;
                        }

                        if (patched && kTileUploadDebug)
                        {
                            const uint32 uploadedDim = coarse ? tileRegionDim : tile->Heightfield().GetWidth();
                            const uint64 frame = TileDebugFrameIndex();
                            Logger::Log::Info("Terrain.TileUpload frame={} tile=({},{}) rect=({},{},{},{}) lod={}",
                                              frame, coord.X, coord.Z, dstX, dstY,
                                              dstX + uploadedDim, dstY + uploadedDim,
                                              coarse ? "coarse" : "full");
                            // The coarse patch is the tile's first on-screen appearance while
                            // streaming; the modifier bake emits the matching bake=region line.
                            if (coarse)
                                Logger::Log::Info("Terrain.TileStream in frame={} tile=({},{}) bake=coarse",
                                                  frame, coord.X, coord.Z);
                        }
                    }

                    // Register the unified textures with the global bindless set once.
                    feature->RegisterHeightmapBindless(globalGpuHandle, *m_RenderServices);
                    feature->RegisterSplatmapBindless(globalGpuHandle, *m_RenderServices);
                    feature->RegisterNormalmapBindless(globalGpuHandle, *m_RenderServices);

                    splatmapBindless = feature->GetSplatmapBindlessIndex(globalGpuHandle);
                    heightmapBindless = feature->GetHeightmapBindlessIndex(globalGpuHandle);
                    normalmapBindless = feature->GetNormalmapBindlessIndex(globalGpuHandle);
                    infoHeightTex = feature->GetInitializedCbtHeightTexture(globalGpuHandle, TerrainCbtHeightTexture::Heightmap);
                    infoSplatTex = feature->GetSplatmapTexture(globalGpuHandle);
                } // end unified-texture path
                else
                {
                    // ---- Phase E resident-window atlas patch ----
                    // The atlas replaces the unified textures for this terrain: the height
                    // source is sized to the streaming window (AtlasDim^2), not the world.
                    // Each slot that was (re)assigned or whose tile content changed is packed
                    // (apron + self-edges; PackTileHeightIntoSlot, the oracle-locked pack) into
                    // a single-slot scratch and uploaded to its atlas rect on the graphics queue
                    // (no transfer queue — C8). The indirection snapshot + geometry ride the
                    // TerrainInstanceInfo to the render thread, which binds them into CBT.
                    AtlasResidencyController* ctrl = m_AtlasByTiled[tiledHandle.Index].get();
                    if (ctrl && ctrl->IsConfigured())
                    {
                        const TerrainRenderFeature::StagingTotals stagingBefore = feature->GetStagingTotals();
                        const AtlasGeometry& geo = ctrl->Geometry();
                        feature->EnsureAtlasHeightTexture(globalGpuHandle, geo.AtlasDim);
                        // Splat (RGBA8) + normal (R16G16F) surface atlases share the height slot geometry.
                        feature->EnsureAtlasSplatTexture(globalGpuHandle, geo.AtlasDim);
                        feature->EnsureAtlasNormalTexture(globalGpuHandle, geo.AtlasDim);

                        // Single-slot pack geometry: AtlasDim == SlotStride, so packing tile
                        // into slot 0 yields exactly the slotStride^2 block to upload.
                        const AtlasGeometry slotGeo = MakeAtlasGeometry(geo.TileRes, 1u, 1u, 1u);
                        const size_t slotTexels = static_cast<size_t>(slotGeo.AtlasDim) * slotGeo.AtlasDim;
                        if (m_AtlasSlotScratch.size() != slotTexels)
                            m_AtlasSlotScratch.assign(slotTexels, 0.0f);
                        // RGBA8 splat + R16G16F normal are both 4 bytes/texel.
                        if (m_AtlasSplatSlotScratch.size() != slotTexels * 4u)
                            m_AtlasSplatSlotScratch.assign(slotTexels * 4u, 0);
                        if (m_AtlasNormalSlotScratch.size() != slotTexels * 4u)
                            m_AtlasNormalSlotScratch.assign(slotTexels * 4u, 0);

                        const float32 invTilesX = 1.0f / static_cast<float32>(std::max(1u, geo.TilesPerAxisX));
                        const float32 invTilesZ = 1.0f / static_cast<float32>(std::max(1u, geo.TilesPerAxisZ));
                        const float32 padU = geo.TileRes > 1u ? invTilesX / static_cast<float32>(geo.TileRes - 1u) : 0.0f;
                        const float32 padV = geo.TileRes > 1u ? invTilesZ / static_cast<float32>(geo.TileRes - 1u) : 0.0f;

                        // Set when a slot upload this frame changed samples that the coarse field reads: a whole
                        // slot (assign, LOD flip, streamed detail), or a region patch over a sample the coarse field
                        // reads (CoarseFieldReadsTileRect). The coarse field is rebuilt below when it is set (D3).
                        bool anySlotPatched = false;

                        // The atlas path's one height-change publish (MarkHeightChangeUV, a one-texel apron). Every
                        // change to the height a bisector samples routes through it: a slot upload, a residency row
                        // change, a coarse-field change. A path that skips it leaves stale corners.
                        auto publishHeightSourceChanged = [&](const TileCoord& coord) {
                            const float32 minU = static_cast<float32>(coord.X) * invTilesX - padU;
                            const float32 maxU = static_cast<float32>(coord.X + 1) * invTilesX + padU;
                            const float32 minV = static_cast<float32>(coord.Z) * invTilesZ - padV;
                            const float32 maxV = static_cast<float32>(coord.Z + 1) * invTilesZ + padV;
                            feature->MarkHeightChangeUV(globalGpuHandle, minU, minV, maxU, maxV);
                        };

                        static const bool kAtlasSurfDebug = std::getenv("GE_TERRAIN_ATLAS_DEBUG") != nullptr;

                        // Pack + upload this tile's RGBA8 splat into its slot (upsampled if coarse). A tile
                        // with NO splatmap (shouldn't happen for a cooked tile, but defensive) gets an
                        // EXPLICIT neutral all-layer-0 (grass) slot rather than relying on the create-time
                        // zero-clear — a Resident slot never samples uninitialised VRAM (R5).
                        auto uploadSplatSlot = [&](auto* tp, uint32 slot) {
                            const uint8* splatSrc = nullptr;
                            if (!tp->ArrivalSplatStandIn.empty())
                            {
                                // Its arrival splat bake runs: the coarse splat it showed before.
                                GE_CPU_PROFILE_SCOPE("Terrain.Atlas.SplatUpsample");
                                UpsampleSplatmapBilinear(tp->ArrivalSplatStandIn.data(), tp->ArrivalSplatStandInDim,
                                                         m_AtlasSplatTileScratch, geo.TileRes);
                                splatSrc = m_AtlasSplatTileScratch.data();
                            }
                            else if (!tp->Splatmap.empty())
                            {
                                if (tp->SplatmapWidth == geo.TileRes && tp->SplatmapHeight == geo.TileRes)
                                    splatSrc = tp->Splatmap.data();
                                else
                                {
                                    splatSrc = CoarseSplatAtTileRes(tp->CoarseStandIn.get(), tp->Splatmap,
                                                                    tp->SplatmapWidth, geo.TileRes,
                                                                    m_AtlasSplatTileScratch);
                                    if (tp->CoarseStandIn && splatSrc == tp->CoarseStandIn->Splatmap.data())
                                        ++patchCounts.CoarseSplatsFromStandIn;
                                }
                            }
                            if (splatSrc)
                            {
                                GE_CPU_PROFILE_SCOPE("Terrain.Atlas.PackSplat");
                                PackTileBytesIntoSlot(m_AtlasSplatSlotScratch.data(), slotGeo, 0u, splatSrc, 4u);
                            }
                            else
                            {
                                // Neutral all-grass fill (layer 0 = 255), uniform so the apron is grass too.
                                GE_CPU_PROFILE_SCOPE("Terrain.Atlas.PackSplat");
                                for (size_t i = 0; i + 3 < m_AtlasSplatSlotScratch.size(); i += 4)
                                {
                                    m_AtlasSplatSlotScratch[i] = 255u;
                                    m_AtlasSplatSlotScratch[i + 1] = 0u;
                                    m_AtlasSplatSlotScratch[i + 2] = 0u;
                                    m_AtlasSplatSlotScratch[i + 3] = 0u;
                                }
                            }
                            feature->UploadAtlasSplatSlot(globalGpuHandle, m_AtlasSplatSlotScratch.data(),
                                                          geo.SlotStride, geo.SlotOriginTexelX(slot),
                                                          geo.SlotOriginTexelY(slot));
                        };

                        // Region (sub-rect) patch of a resident Full slot: a sculpt dab changed only
                        // [x0,x1]x[z0,z1] (tile-local, inclusive, already padded by the filter footprint).
                        // Regenerates the tile's persistent normal over the dirty rect and uploads only that
                        // rect of height, normal and splat (RegionPatchSettlesToWholeSlotBitEqual). It does
                        // not regenerate a neighbor's edge normal that reads the changed heights.
                        auto patchSlotRegion = [&](const TileCoord& coord, TerrainTileData& tp, uint32 slot,
                                                   int32 x0, int32 z0, int32 x1, int32 z1) {
                            const float32 tileWorld = tiled->Config.TileWorldSize;
                            const TileNormalNeighbors neighbors =
                                FindTileNormalNeighbors(*tiled, coord, geo.TileRes);
                            {
                                GE_CPU_PROFILE_SCOPE("Terrain.NormalRegen.Region");
                                GenerateNormalmapRegionFromHeightfield(
                                    tp.Heightfield(), tileWorld, tileWorld, terrain.HeightScale, tp.Normalmap, x0, z0,
                                    x1, z1, neighbors.Left, neighbors.Right, neighbors.Up, neighbors.Down);
                            }

                            // Height (R32F), normal (R16G16F), splat (RGBA8) are all 4 B/texel; pack each
                            // map's sub-rect (apron-extended at tile edges) and region-upload it. The scratch
                            // is reused between the three — each upload copies into its own staging buffer.
                            const auto* heightBytes =
                                reinterpret_cast<const uint8*>(tp.Heightfield().GetRawSamples());
                            const AtlasSlotUploadRect hRect = PackTileEditRegionIntoSlot(
                                m_AtlasEditScratch, heightBytes, sizeof(float32), geo, slot, x0, z0, x1, z1);
                            if (hRect.Width > 0)
                                feature->UploadAtlasHeightSlotRegion(globalGpuHandle, m_AtlasEditScratch.data(),
                                                                     hRect.Width, hRect.Height,
                                                                     hRect.DstTexelX, hRect.DstTexelY);
                            const AtlasSlotUploadRect nRect = PackTileEditRegionIntoSlot(
                                m_AtlasEditScratch, tp.Normalmap.data(), 4u, geo, slot, x0, z0, x1, z1);
                            if (nRect.Width > 0)
                                feature->UploadAtlasNormalSlotRegion(globalGpuHandle, m_AtlasEditScratch.data(),
                                                                     nRect.Width, nRect.Height,
                                                                     nRect.DstTexelX, nRect.DstTexelY);
                            const AtlasSlotUploadRect sRect = PackTileEditRegionIntoSlot(
                                m_AtlasEditScratch, tp.Splatmap.data(), 4u, geo, slot, x0, z0, x1, z1);
                            if (sRect.Width > 0)
                                feature->UploadAtlasSplatSlotRegion(globalGpuHandle, m_AtlasEditScratch.data(),
                                                                    sRect.Width, sRect.Height,
                                                                    sRect.DstTexelX, sRect.DstTexelY);

                            publishHeightSourceChanged(coord);
                            anySlotPatched = anySlotPatched ||
                                CoarseFieldReadsTileRect(kAtlasCoarseFieldDim, tilesX, tilesZ, geo.TileRes, coord, x0,
                                                         z0, x1, z1);
                            tp.NormalmapVersion = tp.HeightfieldVersion;
                            tp.ClearDirty();
                            tp.SplatmapDirty = false;
                            if (kAtlasSurfDebug)
                                Logger::Log::Info("Terrain.AtlasSurface tile=({},{}) slot={} src=region "
                                                  "rect=({},{},{},{})",
                                                  coord.X, coord.Z, slot, x0, z0, x1, z1);
                        };

                        // Full slot patch: height (displaces geometry -> publish for CBT re-eval) +
                        // neighbour-aware normal (from POST-modifier heights) + splat. Clears BOTH dirty
                        // flags (all three sources re-uploaded). wholeSlot forces the whole path (a fresh
                        // slot assign / LOD flip whose entire content is stale); a content edit into an
                        // already-resident Full slot takes the region fast-path above when the dab is a
                        // strict sub-rect.
                        auto patchSlot = [&](const TileCoord& coord, uint32 slot, bool isFull, bool wholeSlot) {
                            auto tileIt = tiled->Tiles.find(coord);
                            if (tileIt == tiled->Tiles.end() || !tileIt->second)
                                return;
                            auto* tp = tileIt->second.get();
                            if (tp->LodState == TileLodState::Empty)
                                return;
                            const uint32 res = geo.TileRes;
                            const bool fullNative = isFull && tp->Heightfield().GetWidth() == res;

                            // Region fast-path: a sculpt dab into an already-resident Full slot only touched
                            // a small rect. Its persistent normal is already seeded (a prior whole patch /
                            // the cook), and the tile's dirty-region journal (the #505 dirty-rect the physics
                            // collider also reads) says exactly which texels changed since the normal was last
                            // generated — regenerate + re-upload only that rect (+ the central-difference /
                            // region-splat footprint). Assign / LOD-flip / non-Full / first-patch tiles fall
                            // through to the whole path, which re-seeds the persistent normal.
                            const bool normalSeeded = tp->Normalmap.size() ==
                                                          static_cast<size_t>(res) * res * 4u &&
                                                      tp->NormalmapWidth == res && tp->NormalmapHeight == res;
                            const bool splatNative = tp->Splatmap.size() ==
                                                         static_cast<size_t>(res) * res * 4u &&
                                                     tp->SplatmapWidth == res && tp->SplatmapHeight == res;
                            if (!wholeSlot && fullNative && normalSeeded &&
                                splatNative && tp->HeightfieldVersion > tp->NormalmapVersion &&
                                tp->ArrivalSplatStandIn.empty() && !OwesWholeSplat(*tp))
                            {
                                DirtyRegionLog::Region dirty;
                                if (tp->HeightfieldDirtyLog.CollectSince(tp->NormalmapVersion, dirty) &&
                                    !dirty.IsEmpty())
                                {
                                    // The changed-height rect padded by the filter footprint (#505), with the splat
                                    // rect the tile owes.
                                    const int32 last = static_cast<int32>(res) - 1;
                                    const DirtyRegionLog::Region rect = EditUploadRect(*tp, dirty);
                                    const int32 x0 = std::max(rect.MinX, 0);
                                    const int32 z0 = std::max(rect.MinZ, 0);
                                    const int32 x1 = std::min(rect.MaxX - 1, last);
                                    const int32 z1 = std::min(rect.MaxZ - 1, last);
                                    const bool wholeTile = x0 == 0 && z0 == 0 && x1 == last && z1 == last;
                                    if (!wholeTile)
                                    {
                                        patchSlotRegion(coord, *tp, slot, x0, z0, x1, z1);
                                        return;
                                    }
                                }
                            }

                            const float32 tileWorld = tiled->Config.TileWorldSize;
                            // Coarse (or mismatched-res) tile: its stand-in, the heights upsampled to
                            // tileRes^2 and their normal.
                            const CoarseTileStandIn* standIn = nullptr;
                            if (!fullNative)
                            {
                                GE_CPU_PROFILE_SCOPE("Terrain.Atlas.CoarseStandIn");
                                standIn = &ResolveCoarseStandIn(*tp, geo.TileRes, tileWorld, terrain.HeightScale);
                            }
                            if (standIn && standIn->Heights.GetWidth() != geo.TileRes)
                                return;
                            if (fullNative)
                                ++patchCounts.FullPacks;
                            else
                                ++patchCounts.CoarsePacks;
                            const float32* heights =
                                fullNative ? tp->Heightfield().GetRawSamples() : standIn->Heights.GetRawSamples();
                            {
                                GE_CPU_PROFILE_SCOPE("Terrain.Atlas.PackHeight");
                                PackTileHeightIntoSlot(m_AtlasSlotScratch.data(), slotGeo, 0u, heights,
                                                       isFull, AtlasTileNeighbors{}, AtlasNeighborEdges{});
                            }
                            feature->UploadAtlasHeightSlot(globalGpuHandle, m_AtlasSlotScratch.data(),
                                                           geo.SlotStride, geo.SlotOriginTexelX(slot),
                                                           geo.SlotOriginTexelY(slot));

                            // A Full tile's persistent normal reads its Full axis neighbors at its edges. Each
                            // Full resident neighbor then gets its shared edge strip again, so both copies agree
                            // in either arrival order. A coarse tile uses its stand-in's normal, never persisted.
                            if (fullNative)
                            {
                                GE_CPU_PROFILE_SCOPE("Terrain.Atlas.NormalRebuild");
                                RegenerateTileNormal(*tp, tileWorld, terrain.HeightScale,
                                                     FindTileNormalNeighbors(*tiled, coord, geo.TileRes));
                                const InlineVector<AtlasNormalEdgeStrip, 4> strips =
                                    RegenerateAtlasNeighborEdgeNormals(*tiled, ctrl->Pool(), coord, geo.TileRes,
                                                                       tileWorld, terrain.HeightScale);
                                UploadAtlasNormalEdgeStrips(*feature, globalGpuHandle, geo, strips, coord,
                                                            kAtlasSurfDebug);
                            }
                            const std::vector<uint8>& normalOut = fullNative ? tp->Normalmap : standIn->Normalmap;
                            if (normalOut.size() ==
                                static_cast<size_t>(geo.TileRes) * geo.TileRes * 4u)
                            {
                                {
                                    GE_CPU_PROFILE_SCOPE("Terrain.Atlas.PackNormal");
                                    PackTileBytesIntoSlot(m_AtlasNormalSlotScratch.data(), slotGeo, 0u,
                                                          normalOut.data(), 4u);
                                }
                                feature->UploadAtlasNormalSlot(globalGpuHandle, m_AtlasNormalSlotScratch.data(),
                                                               geo.SlotStride, geo.SlotOriginTexelX(slot),
                                                               geo.SlotOriginTexelY(slot));
                            }

                            uploadSplatSlot(tp, slot);

                            if (kAtlasSurfDebug)
                                Logger::Log::Info("Terrain.AtlasSurface tile=({},{}) slot={} "
                                                  "src=height+splat+normal lod={}",
                                                  coord.X, coord.Z, slot, isFull ? "full" : "coarse");

                            // An applied normal packs the heights the slot holds: its corners move with the neighbors'.
                            if (wholeSlot || !tp->UploadKeepsHeights)
                                publishHeightSourceChanged(coord);
                            anySlotPatched = true;
                            // A stand-in serves one pack: a later re-pack of a still-coarse tile rebuilds it.
                            if (!fullNative)
                                tp->CoarseStandIn.reset();
                            // Only a fullNative pack WROTE the persistent normal (tp->Normalmap); a coarse
                            // pack used its stand-in's transient normal and left the
                            // persistent store untouched. Advancing NormalmapVersion on the coarse branch
                            // would falsely mark that store current — so a later coarse->Full transition
                            // that reaches this tile via the height-dirty route (not the residency LOD-flip
                            // UploadRequest) could take the region fast-path against a persistent normal that
                            // is still coarse. Advance the version only when the store was actually written,
                            // so the invariant "a tile at Full carries a full-res normal in its slot" holds
                            // regardless of which path drives the upgrade (the flat-slot-normal class the
                            // AtlasFullTileNormalIsDetailedWhileCoarseFallbackIsFlat oracle guards). A
                            // fullNative pack makes the region collect (CollectSince) see only the next dab's rect.
                            if (fullNative)
                                tp->NormalmapVersion = tp->HeightfieldVersion;
                            tp->ClearDirty();
                            tp->SplatmapDirty = false; // the full patch re-uploaded splat too
                        };

                        // Splat-only slot patch (R1): an interactive paint edit changed ONLY the splatmap.
                        // Re-upload the slot's splat and nothing else — NO height/normal, and NO
                        // publishHeightSourceChanged (splat is sampled per-pixel fresh; no CBT bisector
                        // cache to invalidate, and no VertexEval re-evaluation). Clears SplatmapDirty.
                        auto patchSlotSplatOnly = [&](const TileCoord& coord, uint32 slot) {
                            auto tileIt = tiled->Tiles.find(coord);
                            if (tileIt == tiled->Tiles.end() || !tileIt->second)
                                return;
                            auto* tp = tileIt->second.get();
                            if (tp->LodState == TileLodState::Empty)
                                return;
                            ++patchCounts.SplatOnlyPacks;
                            uploadSplatSlot(tp, slot);
                            if (kAtlasSurfDebug)
                                Logger::Log::Info("Terrain.AtlasSurface tile=({},{}) slot={} src=splat",
                                                  coord.X, coord.Z, slot);
                            tp->SplatmapDirty = false;
                        };

                        // Newly assigned + in-place LOD changes (slot content stale).
                        std::vector<uint64> patched;
                        auto key = [](const TileCoord& c) {
                            return (static_cast<uint64>(static_cast<uint32>(c.X)) << 32) |
                                   static_cast<uint32>(c.Z);
                        };
                        for (const AtlasUploadRequest& req : ctrl->UploadRequestsThisFrame())
                        {
                            // Assign / LOD flip: the whole slot content is stale (fresh atlas location or
                            // a resolution change), so upload the whole slot and re-seed the persistent normal.
                            patchSlot(req.Coord, req.Slot, req.IsFull, /*wholeSlot*/ true);
                            patched.push_back(key(req.Coord));
                        }
                        // Sorted and unique from here, for the binary searches below.
                        std::sort(patched.begin(), patched.end());
                        patched.erase(std::unique(patched.begin(), patched.end()), patched.end());
                        // Content-dirty tiles the residency diff did not already cover: streamed
                        // detail / an edit into a resident slot, OR (R3) an edit or integration into a
                        // CPU-loaded tile that has NO atlas slot and renders through the coarse field.
                        // The modifier bake writes every loaded tile's heightfield immediately
                        // regardless of atlas residency, and the coarse rebuild below folds those
                        // heightfields in — so a non-resident dirty tile's fallback bisectors must be
                        // re-published or they keep pre-edit heights while the resident side drops:
                        // a seam at the residency boundary inside the edit footprint.
                        // Two independent dirty channels: HEIGHT (re-patch height+normal+splat, publish for
                        // CBT re-eval, rebuild coarse height/normal) and SPLAT-only (R1: an interactive
                        // paint bake sets ONLY SplatmapDirty — locked by TiledPaintOnlyEditDoesNotBumpHeight;
                        // it must re-upload the slot's splat + refresh the coarse splat, WITHOUT touching
                        // height/normal or re-evaluating any bisector). Without the splat channel a paint is
                        // invisible on atlas terrains until unrelated churn re-patches the slot.
                        bool coarseContentEdited = false; // a non-resident tile's HEIGHT changed
                        bool splatCoarseEdited = false;   // any tile's SPLAT changed -> coarse splat rebuild
                        for (const auto& [coord, tilePtr] : tiled->Tiles)
                        {
                            if (!tilePtr || tilePtr->LodState == TileLodState::Empty)
                                continue;
                            const bool heightDirty = tilePtr->HeightfieldDirty;
                            const bool splatDirty = tilePtr->SplatmapDirty;
                            if (!heightDirty && !splatDirty)
                                continue;
                            const DirtyRegionLog::Region& owedSplat = tilePtr->SplatUploadRegion;
                            const bool coarseReadsSplat = OwesWholeSplat(*tilePtr) ||
                                CoarseFieldReadsTileRect(kAtlasCoarseFieldDim, tilesX, tilesZ, geo.TileRes, coord,
                                                         owedSplat.MinX, owedSplat.MinZ, owedSplat.MaxX - 1,
                                                         owedSplat.MaxZ - 1);
                            if (std::binary_search(patched.begin(), patched.end(), key(coord)))
                                continue; // the request loop already did a full re-patch (both flags cleared)
                            const AtlasSlotRef ref = ctrl->Pool().Find(coord);
                            switch (ResolveAtlasTileDirtyRoute(heightDirty, splatDirty, ref.IsResident()))
                            {
                            case AtlasTileDirtyRoute::ResidentFull:
                                // Content edit into a resident slot: the region fast-path inside patchSlot
                                // takes over when the dab is a strict sub-rect (the real-time sculpt case).
                                patchSlot(coord, ref.Slot, tilePtr->LodState == TileLodState::Full,
                                          /*wholeSlot*/ false);
                                break;
                            case AtlasTileDirtyRoute::NonResidentHeight:
                                // No slot -> renders through the coarse field. Publish its rect so the
                                // fallback bisectors re-evaluate against the rebuilt coarse, flag both coarse
                                // rebuilds (a height edit re-bakes the procedural splat too), and clear both
                                // flags — this atlas frame consumed the edit. A later assign re-uploads the
                                // current heightfield, so nothing is lost.
                                if (!tilePtr->UploadKeepsHeights)
                                    publishHeightSourceChanged(coord);
                                coarseContentEdited = true;
                                splatCoarseEdited = true;
                                tilePtr->ClearDirty();
                                tilePtr->SplatmapDirty = false;
                                break;
                            case AtlasTileDirtyRoute::ResidentSplatOnly:
                                patchSlotSplatOnly(coord, ref.Slot);
                                splatCoarseEdited = splatCoarseEdited || coarseReadsSplat;
                                break;
                            case AtlasTileDirtyRoute::NonResidentSplatOnly:
                                tilePtr->SplatmapDirty = false; // folded into the coarse splat rebuild
                                splatCoarseEdited = splatCoarseEdited || coarseReadsSplat;
                                break;
                            case AtlasTileDirtyRoute::None:
                                break;
                            }
                        }

                        // Residency transitions flip a tile's effective height source (slot <->
                        // coarse field). The patch loops above only cover tiles that GAINED or
                        // re-uploaded a slot; a tile that LOST its slot (evict-to-fallback / moved
                        // out of window) keeps its bisector corners cached under the OLD slot until
                        // an unrelated split/merge re-flags them — the #505 dirty-rect law lifted to
                        // indirection-row changes. Publish each transitioned tile's UV rect so those
                        // bisectors re-evaluate against the now-current source (the coarse field),
                        // killing the frontier sky-slivers. Edge-triggered in the controller, so a
                        // parked stable window publishes nothing (union is idempotent for the
                        // assign/upgrade tiles the patch loops already flagged).
                        for (const TileCoord& coord : ctrl->RowTransitionsThisFrame())
                            publishHeightSourceChanged(coord);

                        // ---- GPU height bake dispatch ----
                        // Mark this terrain GPU-bake-eligible next frame only when the whole terrain
                        // fits the resident window (every tile always resident -> no slot-eviction race
                        // between the modifier system's skip decision and this dispatch). Then drain any
                        // batch the modifier system recorded this frame: resolve each baked tile's atlas
                        // slot and dispatch the SAME height evaluation through the indirection, so the
                        // sampled atlas height is GPU-produced. The CPU bake already wrote the
                        // authoritative heightfield (physics / normal / splat). Publish is already done
                        // by the CPU patch loops above for the same tiles.
                        {
                            const uint32 tilesTotal = geo.TilesPerAxisX * geo.TilesPerAxisZ;
                            tiled->AtlasGpuBakeEligible = tilesTotal <= geo.SlotCount;

                            auto& batch = tiled->GpuBakeBatch;
                            if (batch.Pending && !batch.Tiles.empty())
                            {
                                std::vector<GpuHeightBakeDispatch> dispatches;
                                dispatches.reserve(batch.Tiles.size());
                                // Shared by every tile in the bake: the authored row count the
                                // kernel loops over, from the same function that sizes the row
                                // binding in TerrainRenderFeature (see ModifierBindingSizes).
                                const ModifierBindingSizes modSizes =
                                    ComputeModifierBindingSizes(batch.Modifiers.size());
                                for (const auto& rq : batch.Tiles)
                                {
                                    const TileCoord coord{rq.TileX, rq.TileZ};
                                    const AtlasSlotRef ref = ctrl->Pool().Find(coord);
                                    if (!ref.IsResident())
                                        continue; // not resident this frame -> CPU upload covered it
                                    GpuHeightBakeDispatch d{};
                                    TerrainHeightBakePush& p = d.Push;
                                    p.RectMinX = rq.RectMinX;
                                    p.RectMinZ = rq.RectMinZ;
                                    p.RectW = static_cast<uint32>(rq.RectMaxX - rq.RectMinX + 1);
                                    p.RectH = static_cast<uint32>(rq.RectMaxZ - rq.RectMinZ + 1);
                                    p.TileSize = rq.TileSize;
                                    p.HeightScale = batch.HeightScale;
                                    p.TerrainOriginY = batch.TerrainOriginY;
                                    p.BaseFreq = batch.BaseFreq;
                                    p.BaseGain = batch.BaseGain;
                                    p.BaseOctaves = batch.BaseOctaves;
                                    p.BaseSeed = batch.BaseSeed;
                                    p.BaseAmplitude = batch.BaseAmplitude;
                                    p.Slot = ref.Slot;
                                    p.ModifierCount = modSizes.KernelModifierCount;
                                    p.TileRes = geo.TileRes;
                                    p.SlotsPerRow = geo.SlotsPerRow;
                                    p.TileX = rq.TileX;
                                    p.TileZ = rq.TileZ;
                                    p.TilesX = geo.TilesPerAxisX;
                                    p.TilesZ = geo.TilesPerAxisZ;
                                    p.TerrainOriginX = tiled->BakeFrame().CornerX();
                                    p.TerrainOriginZ = tiled->BakeFrame().CornerZ();
                                    p.NoiseAnchorX = tiled->BakeFrame().AnchorX();
                                    p.NoiseAnchorZ = tiled->BakeFrame().AnchorZ();
                                    SetGpuBakeTileSplits(p, rq.ExactOrigin, rq.ExactEnd);
                                    d.TileX = rq.TileX;
                                    d.TileZ = rq.TileZ;
                                    dispatches.push_back(d);
                                }
                                if (!dispatches.empty())
                                {
                                    static const bool kGpuBakeDebug =
                                        std::getenv("GE_TERRAIN_GPU_BAKE_DEBUG") != nullptr;
                                    if (kGpuBakeDebug)
                                        Logger::Log::Info(
                                            "Terrain.GpuBake tiles={} mods={} rules={} slot0={}",
                                            dispatches.size(), batch.Modifiers.size(),
                                            batch.SurfaceRules.size(),
                                            dispatches.front().Push.Slot);
                                    feature->QueueGpuHeightBake(globalGpuHandle, batch.Modifiers,
                                                                std::move(dispatches), batch.Settle,
                                                                batch.SplatEligible,
                                                                batch.SurfaceRules,
                                                                batch.SurfaceRuleConditions);
                                }
                            }
                            batch.Pending = false;

                            // Copy each completed GPU height readback into the CPU heightfield, so
                            // physics and normals use the heights the GPU rendered. Record the
                            // ReadbackSplatRegion: the modifier system splats it on its next update.
                            feature->DrainReadyHeightReadbacks(globalGpuHandle,
                                [&](int32 tileX, int32 tileZ, const float32* samples, uint32 rectW,
                                    uint32 rectH, int32 rectMinX, int32 rectMinZ)
                                {
                                    auto it = tiled->Tiles.find(TileCoord{tileX, tileZ});
                                    if (it == tiled->Tiles.end() || !it->second)
                                        return;
                                    TerrainTileData& tp = *it->second;
                                    const uint32 w = tp.Heightfield().GetWidth();
                                    const uint32 h = tp.Heightfield().GetHeight();
                                    if (w < 2 || h < 2)
                                        return;
                                    Terrain::HeightfieldData& heights = tp.WritableHeightfield();
                                    for (uint32 j = 0; j < rectH; ++j)
                                    {
                                        const uint32 z = static_cast<uint32>(rectMinZ) + j;
                                        if (z >= h) break;
                                        for (uint32 i = 0; i < rectW; ++i)
                                        {
                                            const uint32 x = static_cast<uint32>(rectMinX) + i;
                                            if (x >= w) break;
                                            heights.SetSample(x, z, samples[j * rectW + i]);
                                        }
                                    }
                                    // Refresh the tile's cached height range (matches the modifier
                                    // system's RefreshTileHeightRange: a plain min/max scan).
                                    float32 lo = 1e30f, hi = -1e30f;
                                    const float32* s = tp.Heightfield().GetRawSamples();
                                    const size_t count = tp.Heightfield().GetSampleCount();
                                    for (size_t i = 0; i < count; ++i)
                                    {
                                        lo = std::min(lo, s[i]);
                                        hi = std::max(hi, s[i]);
                                    }
                                    tp.CachedMinH = lo;
                                    tp.CachedMaxH = hi;
                                    // GPU readback replaced heights outside the modifier
                                    // system's block-grid bookkeeping; invalidate the grid so
                                    // the next region range refresh rebuilds from these heights.
                                    tp.HeightBlockDim = 0;
                                    tp.MarkRegionDirty(rectMinX, rectMinZ,
                                                       rectMinX + static_cast<int32>(rectW),
                                                       rectMinZ + static_cast<int32>(rectH));
                                    tp.ReadbackSplatRegion.Union(
                                        {rectMinX, rectMinZ, rectMinX + static_cast<int32>(rectW),
                                         rectMinZ + static_cast<int32>(rectH)});
                                    ++tiled->Revision;
                                    terrainService->MarkGpuReadbackSplatPending();
                                    static const bool kGpuBakeDebug =
                                        std::getenv("GE_TERRAIN_GPU_BAKE_DEBUG") != nullptr;
                                    if (kGpuBakeDebug)
                                        Logger::Log::Info("Terrain.GpuReadbackAdopt tile=({},{}) "
                                                          "rect=({},{},{},{}) minH={:.4f} maxH={:.4f}",
                                                          tileX, tileZ, rectMinX, rectMinZ, rectW, rectH,
                                                          lo, hi);
                                });
                        }

                        // ---- Out-of-window coarse height field (design §8 Risk 3) ----
                        // The small always-resident downsample an out-of-window tile resolves
                        // through, so the fallback tracks resident relief at the streaming-window
                        // edge (a bounded low-frequency skirt, not a flat cliff / sky-gap; this also
                        // relaxes — not eliminates — the frontier tessellation pressure a flat cliff
                        // drove to max depth). Built by
                        // the shared BuildCoarseHeightField — the SAME terrain-UV -> tile mapping the
                        // atlas resolve uses, so it is continuous with resident tiles by construction
                        // and the frontier oracle runs the exact math. Rebuilt only on the first atlas
                        // frame, a frame that integrated new tile detail, a frame that patched a
                        // resident slot (D3), or a frame that edited a NON-resident tile (R3:
                        // coarseContentEdited — else the fallback renders pre-edit relief). A parked,
                        // unedited camera rebuilds nothing; un-streamed texels keep the whole-terrain
                        // base relief (below), continuous with resident tiles rather than a flat sheet.
                        const uint32 cd = kAtlasCoarseFieldDim;
                        feature->EnsureAtlasCoarseTexture(globalGpuHandle, cd);
                        feature->EnsureAtlasSplatCoarseTexture(globalGpuHandle, cd);
                        feature->EnsureAtlasNormalCoarseTexture(globalGpuHandle, cd);
                        const bool coarseFirst = m_AtlasCoarseBuilt.insert(tiledHandle.Index).second;
                        if (coarseFirst || !integratedTiles.empty() || anySlotPatched ||
                            coarseContentEdited || splatCoarseEdited)
                        {
                            GE_CPU_PROFILE_SCOPE("Terrain.Atlas.CoarseField");
                            ++patchCounts.CoarseFieldRebuilds;
                            // The out-of-window relief: the terrain's base over the tile grid's extent, a noise
                            // or function base drops relief finer than two texels (FillAtlasCoarseBaseField).
                            // Streamed tiles overlay their exact heights in BuildCoarseHeightField.
                            if (m_AtlasCoarseBaseHf.GetWidth() != cd || m_AtlasCoarseBaseHf.GetHeight() != cd)
                                m_AtlasCoarseBaseHf.Resize(cd, cd, kAtlasCoarseFallbackNormalized);
                            FillAtlasCoarseBaseField(m_AtlasCoarseBaseHf, *tiled);
                            BuildCoarseHeightField(
                                cd, tilesX, tilesZ, kAtlasCoarseFallbackNormalized,
                                [tiled](int32 tx, int32 tz) -> CoarseTileSource {
                                    auto it = tiled->Tiles.find(TileCoord{tx, tz});
                                    if (it == tiled->Tiles.end() || !it->second ||
                                        it->second->LodState == TileLodState::Empty)
                                        return {};
                                    const auto& hf = it->second->Heightfield();
                                    return {hf.GetRawSamples(), hf.GetWidth(), hf.GetHeight()};
                                },
                                m_AtlasCoarseScratch, m_AtlasCoarseBaseHf.GetRawSamples());
                            if (!m_AtlasCoarseScratch.empty())
                                feature->UploadAtlasCoarse(globalGpuHandle, m_AtlasCoarseScratch.data(), cd);

                            // Coarse SPLAT: downsample the streamed tile splatmaps via the SAME UV->tile
                            // mapping the atlas resolve uses, so the out-of-window fallback is continuous
                            // with resident splat at the frontier. Un-streamed texels take layer-0 (grass).
                            const uint8 kCoarseSplatFallback[4] = {255u, 0u, 0u, 0u};
                            BuildCoarseFieldU8(
                                cd, tilesX, tilesZ, 4u, kCoarseSplatFallback,
                                [tiled](int32 tx, int32 tz) -> CoarseTileSourceU8 {
                                    auto it = tiled->Tiles.find(TileCoord{tx, tz});
                                    if (it == tiled->Tiles.end() || !it->second ||
                                        it->second->LodState == TileLodState::Empty ||
                                        it->second->Splatmap.empty())
                                        return {};
                                    return {it->second->Splatmap.data(), it->second->SplatmapWidth,
                                            it->second->SplatmapHeight, 4u};
                                },
                                m_AtlasCoarseSplatScratch);
                            if (!m_AtlasCoarseSplatScratch.empty())
                                feature->UploadAtlasSplatCoarse(globalGpuHandle, m_AtlasCoarseSplatScratch.data(), cd);

                            // Coarse NORMAL: derive from the coarse HEIGHT field so distant shading matches
                            // the coarse geometry an out-of-window tile displaces to (no lit bumps on smooth
                            // terrain). worldSize = the whole terrain (extent), heightScale = the terrain's.
                            if (!m_AtlasCoarseScratch.empty())
                            {
                                if (m_AtlasCoarseNormalHf.GetWidth() != cd || m_AtlasCoarseNormalHf.GetHeight() != cd)
                                    m_AtlasCoarseNormalHf.Resize(cd, cd, 0.0f);
                                std::memcpy(m_AtlasCoarseNormalHf.GetMutableSamples(), m_AtlasCoarseScratch.data(),
                                            static_cast<size_t>(cd) * cd * sizeof(float32));
                                uint32 cnW = 0, cnH = 0;
                                GenerateNormalmapFromHeightfield(m_AtlasCoarseNormalHf, extent.WorldSizeX,
                                                                 extent.WorldSizeZ, terrain.HeightScale,
                                                                 m_AtlasCoarseNormalScratch, cnW, cnH);
                                if (!m_AtlasCoarseNormalScratch.empty())
                                    feature->UploadAtlasNormalCoarse(globalGpuHandle,
                                                                     m_AtlasCoarseNormalScratch.data(), cd);
                            }
                        }

                        const TerrainRenderFeature::StagingTotals stagingAfter = feature->GetStagingTotals();
                        patchCounts.UploadBuffersCreated =
                            static_cast<uint32>(stagingAfter.BuffersCreated - stagingBefore.BuffersCreated);
                        patchCounts.BytesStaged = stagingAfter.BytesStaged - stagingBefore.BytesStaged;

                        // Register the four surface atlas textures with the global bindless set (once
                        // per (re)creation) and capture their GE_BTEX indices for the surface params.
                        feature->RegisterAtlasSurfaceBindless(globalGpuHandle, *m_RenderServices);
                        atlasSplatBindless = feature->GetAtlasSplatBindlessIndex(globalGpuHandle);
                        atlasNormalBindless = feature->GetAtlasNormalBindlessIndex(globalGpuHandle);
                        atlasSplatCoarseBindless = feature->GetAtlasSplatCoarseBindlessIndex(globalGpuHandle);
                        atlasNormalCoarseBindless = feature->GetAtlasNormalCoarseBindlessIndex(globalGpuHandle);
                        atlasHeightBindless = feature->GetAtlasHeightBindlessIndex(globalGpuHandle);
                        atlasCoarseBindless = feature->GetAtlasCoarseBindlessIndex(globalGpuHandle);

                        atlasBacked = true;
                        atlasGeo = geo;
                        atlasHeightTex = feature->GetInitializedCbtHeightTexture(globalGpuHandle, TerrainCbtHeightTexture::AtlasHeight);
                        atlasCoarseTex = feature->GetInitializedCbtHeightTexture(globalGpuHandle, TerrainCbtHeightTexture::AtlasCoarse);
                        atlasCoarseDim = cd;
                        atlasTableVersion = ctrl->TableVersion();
                        // The indirection snapshot rides TerrainInstanceInfo to the render thread
                        // EVERY frame (a small vector, KiBs). The render side gates the GPU upload on
                        // a per-ring-slot version so a parked camera writes nothing — parking the CPU
                        // copy too would leave a ring slot that missed the window with no rows to
                        // recover from (F1's dirty reset then re-uploads stale rows). The GPU
                        // quiescence that matters is the render-side gate, not this copy.
                        atlasRows = ctrl->Table().Rows;
                    }
                }

                // ---- ONE TerrainGPUParams + TerrainInstanceInfo (mirrors the single path) ----
                //
                // The tiled terrain now presents a single unified texture set, so its
                // params/instance are shaped exactly like an untiled terrain: CBT binds
                // one heightmap, the surface reads terrains[0].
                //
                // The render extent is the REAL area the unified heightmap covers
                // (extent.WorldSizeX/Z = tilesPerAxis * tileWorldSize), computed above —
                // NOT a power-of-two square, which would
                // stretch a non-square / non-pow2-tile-count terrain. CBT maps
                // world = origin + uv*size and samples the same uv, so size must match it.
                Terrain::TerrainGPUParams params{};
                params.WorldOriginX = worldX;
                params.WorldOriginZ = worldZ;
                params.WorldSizeX = extent.WorldSizeX;
                params.WorldSizeZ = extent.WorldSizeZ;
                params.LatticeOverhangX = std::max(extent.WorldSizeX - terrain.SizeX, 0.0f);
                params.LatticeOverhangZ = std::max(extent.WorldSizeZ - terrain.SizeZ, 0.0f);
                params.HeightScale = terrain.HeightScale;
                params.InvHeightmapWidth = 1.0f / static_cast<float32>(unifiedW);
                params.InvHeightmapHeight = 1.0f / static_cast<float32>(unifiedH);
                params.TexelSize = 1.0f / static_cast<float32>(unifiedW - 1);
                params.WorldOriginY = (worldXf.GetPosition() - Mathematics::WorldPosition{}).y;
                params.SplatmapBindless = splatmapBindless;
                params.NormalmapBindless = normalmapBindless;
                params.HeightmapBindless = heightmapBindless;
                params.MaterialTiling = terrain.MaterialTiling;
                params.LayerCount = Terrain::kMaxTerrainMaterialLayers;
                AppendTerrainMaterials(params, materialTable, terrain,
                                       feature->MaterialLibraries().Get(
                                           terrain.MaterialLibraryGuid.ToGuid(),
                                           MakeTerrainTextureDeclarer(m_RenderServices)),
                                       m_RenderServices, renderedViews.RenderOriginSector);
                params.GridDimHalf = static_cast<float32>(Terrain::kDefaultGridSize) * 0.5f;
                params.Flags = (terrain.ReceiveShadows ? Terrain::kTerrainFlagReceiveShadows : 0u)
                    | (atlasBacked ? Terrain::kTerrainFlagAtlasBacked : 0u)
                    | (feature->GetHeightmapTexture(globalGpuHandle).IsValid()
                           ? Terrain::kTerrainFlagHasHeightmap : 0u)
                    | (feature->GetNormalmapTexture(globalGpuHandle).IsValid()
                           ? Terrain::kTerrainFlagHasNormalmap : 0u)
                    | (feature->GetSplatmapTexture(globalGpuHandle).IsValid()
                           ? Terrain::kTerrainFlagHasSplatmap : 0u);

                // Atlas-backed terrains have no unified heightmap (HeightmapBindless == 0). The grass
                // placement reads such a terrain's ground from its surface pages (TerrainPageFeature)
                // and places no blade where no page answers (the kTerrainFlagAtlasBacked bit, set
                // above).
                bool grassControlsActive = false;
                bool grassControlsSuppressed = false;
                if (grass)
                {
                    grassControlsActive = atlasBacked
                        ? m_GrassFieldUploader->UpdateAtlas(*feature, globalGpuHandle, *tiled, atlasGeo, atlasRows,
                                                            world.GetJobSystem())
                        : m_GrassFieldUploader->UpdateUnified(*feature, globalGpuHandle, tiled->GrassUnifiedField);
                    feature->RegisterFieldsBindless(globalGpuHandle, *m_RenderServices);
                    const bool required = atlasBacked
                        ? tiled->GrassRegionsActive || !tiled->GrassCoarseField.Initialized
                        : tiled->GrassUnifiedField.GatesPlacement();
                    const bool namedMaps = m_RenderServices->GetProfile().IsCompat();
                    const bool sampleable = atlasBacked
                        ? feature->FieldCanBeSampled(TerrainField::GrassControl, globalGpuHandle, TerrainFieldMap::Atlas)
                          && feature->FieldCanBeSampled(TerrainField::GrassControl, globalGpuHandle, TerrainFieldMap::Coarse)
                          && (namedMaps || (feature->GetFieldBindlessIndex(TerrainField::GrassControl, globalGpuHandle, TerrainFieldMap::Atlas) != 0
                                           && feature->GetFieldBindlessIndex(TerrainField::GrassControl, globalGpuHandle, TerrainFieldMap::Coarse) != 0))
                        : feature->FieldCanBeSampled(TerrainField::GrassControl, globalGpuHandle, TerrainFieldMap::Unified)
                          && (namedMaps || feature->GetFieldBindlessIndex(TerrainField::GrassControl, globalGpuHandle, TerrainFieldMap::Unified) != 0);
                    // A defined white clear is not yet authored content, and a field
                    // whose first compose has not landed says nothing yet. Keep both
                    // out of placement until upload + publication.
                    if (required && (!grassControlsActive || !sampleable))
                    {
                        grassControlsSuppressed = true;
                        ++m_GrassControlSuppressedTicks;
                    }
                }
                else
                    feature->ReleaseFieldResources(TerrainField::GrassControl, globalGpuHandle);
                WriteGrassParams(params, grass, grassControlsSuppressed, m_GrassDensityScale, m_RenderServices);
                if (grassControlsActive && !atlasBacked)
                {
                    params.Flags |= Terrain::kTerrainFlagHasGrassControls;
                    params.GrassControlBindless = feature->GetFieldBindlessIndex(TerrainField::GrassControl, globalGpuHandle, TerrainFieldMap::Unified);
                }
                const TerrainColorMapBinding colorMap = atlasBacked
                    ? PublishAtlasColorMap(*m_ColorMapUploader, *feature, *m_RenderServices, globalGpuHandle, *tiled,
                                           atlasGeo, atlasRows, world.GetJobSystem())
                    : PublishUnifiedColorMap(*m_ColorMapUploader, *feature, *m_RenderServices, globalGpuHandle,
                                             tiled->ColorUnifiedMap);
                if (colorMap.Unified)
                {
                    params.Flags |= Terrain::kTerrainFlagHasColorMap;
                    params.ColorMapBindless = colorMap.UnifiedBindless;
                }
                paramsArray.push_back(params);

                // GE_TERRAIN_GRASS_DEBUG: one line of the tiled terrain's grass-relevant params +
                // resolved bindless indices, so a runtime tiled-grass absence can be pinned to the
                // upstream binding without a capture — the device/bake oracles proved the compact
                // places on these params, so the live question is whether these values are the ones
                // the compute receives (a zero height index roots blades at the base plane -> buried;
                // a zero splat index takes the procedural mask; disabled/zero grass scale -> no draw).
                static const bool kGrassDebug = std::getenv("GE_TERRAIN_GRASS_DEBUG") != nullptr;
                // Throttle to on-change: the grass params are steady per frame, so a per-frame line is
                // pure spam. Key on the fields that actually gate/route grass.
                static uint32 s_LastKey = 0xFFFFFFFFu;
                const uint32 changeKey = params.GrassEnabled ^ (params.HeightmapBindless << 1)
                    ^ (params.SplatmapBindless << 2) ^ (atlasHeightBindless << 3)
                    ^ (static_cast<uint32>(params.WorldSizeX) << 4) ^ (atlasBacked ? 0x40000000u : 0u);
                if (kGrassDebug && changeKey != s_LastKey)
                {
                    s_LastKey = changeKey;
                    LOG_INFO("Terrain.GrassParams tiled atlas={} worldSize=({:.0f},{:.0f}) originY={:.1f} "
                             "heightScale={:.1f} heightBindless={} splatBindless={} normalBindless={} "
                             "grassEnabled={} density={:.2f} bladeH={:.3f} bladeW={:.3f} "
                             "mask={:.2f} layer={} atlasHeightBindless={} atlasSplatBindless={} atlasRows={}",
                             atlasBacked, params.WorldSizeX, params.WorldSizeZ, params.WorldOriginY,
                             params.HeightScale, params.HeightmapBindless, params.SplatmapBindless,
                             params.NormalmapBindless, params.GrassEnabled,
                             params.GrassDensity, params.GrassBladeHeight, params.GrassBladeWidth,
                             params.GrassMaskThreshold, params.GrassLayerIndex,
                             atlasHeightBindless, atlasSplatBindless, static_cast<uint32>(atlasRows.size()));
                }

                TerrainInstanceInfo info{};
                info.Corner = corner;
                info.WorldOriginY = (worldXf.GetPosition() - Mathematics::WorldPosition{}).y;
                info.SizeX = extent.WorldSizeX;
                info.SizeZ = extent.WorldSizeZ;
                info.AuthoredSizeX = terrain.SizeX;
                info.AuthoredSizeZ = terrain.SizeZ;
                info.HeightScale = terrain.HeightScale;
                SetWorldHeightExtent(*terrainService, terrain, worldXf, info);
                info.GrassFarThinning = grass ? Math::Clamp01(grass->FarThinning) : 1.0f;
                info.LODRangeScale = Terrain::kDefaultLODRangeScale;
                info.LODLevels = globalData->Config.LODLevels;
                info.MaterialTiling = terrain.MaterialTiling;
                info.Handle = globalGpuHandle;
                info.HeightmapTexture = infoHeightTex;
                info.HeightmapBindlessIndex = heightmapBindless;
                info.SplatmapTexture = infoSplatTex;
                info.SplatmapBindlessIndex = splatmapBindless;
                info.NormalmapBindlessIndex = normalmapBindless;
                info.IsTiled = true;
                info.CastShadows = terrain.CastShadows;
                info.RenderLayers = terrain.RenderLayers;
                // Phase E: the CBT render feature reads these to bind the atlas height texture
                // + indirection SSBO and set the atlas-enabled flag in the frame params.
                info.AtlasBacked = atlasBacked;
                info.AtlasHeightTexture = atlasHeightTex;
                info.AtlasCoarseTexture = atlasCoarseTex;
                info.AtlasCoarseDim = atlasCoarseDim;
                info.AtlasSplatBindlessIndex = atlasSplatBindless;
                info.AtlasNormalBindlessIndex = atlasNormalBindless;
                info.AtlasSplatCoarseBindlessIndex = atlasSplatCoarseBindless;
                info.AtlasNormalCoarseBindlessIndex = atlasNormalCoarseBindless;
                info.AtlasHeightBindlessIndex = atlasHeightBindless;
                info.AtlasCoarseBindlessIndex = atlasCoarseBindless;
                info.GrassRegionsActive = grassControlsActive;
                info.AtlasGrassBindlessIndex = feature->GetFieldBindlessIndex(TerrainField::GrassControl, globalGpuHandle, TerrainFieldMap::Atlas);
                info.AtlasGrassCoarseBindlessIndex = feature->GetFieldBindlessIndex(TerrainField::GrassControl, globalGpuHandle, TerrainFieldMap::Coarse);
                info.GrassControlBindlessIndex = params.GrassControlBindless;
                info.GrassControlsSuppressedPlacement = grassControlsSuppressed;
                info.ColorMapBindlessIndex = params.ColorMapBindless;
                info.AtlasColorBindlessIndex = colorMap.AtlasBindless;
                info.AtlasColorCoarseBindlessIndex = colorMap.AtlasCoarseBindless;
                info.AtlasDim = atlasGeo.AtlasDim;
                info.AtlasSlotStride = atlasGeo.SlotStride;
                info.AtlasSlotsPerRow = atlasGeo.SlotsPerRow;
                info.AtlasTileRes = atlasGeo.TileRes;
                info.AtlasTilesPerAxisX = atlasGeo.TilesPerAxisX;
                info.AtlasTilesPerAxisZ = atlasGeo.TilesPerAxisZ;
                info.AtlasTableVersion = atlasTableVersion;
                static_assert(sizeof(TileAtlasSlot) == 16, "indirection row must be 16 B");
                info.AtlasRowCount = static_cast<uint32>(atlasRows.size());
                info.AtlasRowBytes.resize(atlasRows.size() * sizeof(TileAtlasSlot));
                if (!atlasRows.empty())
                    std::memcpy(info.AtlasRowBytes.data(), atlasRows.data(),
                                info.AtlasRowBytes.size());
                info.PatchGridSize = Terrain::kDefaultGridSize;
                activeDrawOrder.push_back({DrawOrderKey(terrain, entity), entity, activeInfos.size()});
                activeInfos.push_back(std::move(info));

                // Tile unloading is handled by TileStreamingManager::UnloadDistantTiles.

                return; // Skip single-terrain path below.
            }

            // ---- Single-terrain path (non-tiled) ----
            // If switching from tiled to non-tiled, release the tiled terrain's unified
            // GPU textures (keyed by its global handle) and destroy the tiled data.
            if (terrain.TiledTerrainHandle != 0 || terrain.TiledTerrainGeneration != 0)
            {
                TiledTerrainHandle oldTiled{terrain.TiledTerrainHandle, terrain.TiledTerrainGeneration};
                if (auto* oldTiledData = terrainService->GetTiledTerrainData(oldTiled))
                {
                    if (hasGpu)
                        feature->ReleaseTerrainResources(TerrainHandle{
                            oldTiledData->GlobalGpuHandleIndex, oldTiledData->GlobalGpuHandleGeneration});
                }
                ForgetTiledTerrain(oldTiled.Index); // fresh trackers if this index is reused
                terrainService->DestroyTiledTerrain(oldTiled);
                Components::Terrain& written = TerrainForWrite(world, entity);
                written.TiledTerrainHandle = 0;
                written.TiledTerrainGeneration = 0;
            }
            TerrainHandle handle{terrain.TerrainDataHandle, terrain.TerrainDataGeneration};
            auto* data = terrainService->GetTerrainData(handle);

            // Check if structural config changed (requires full terrain recreation).
            if (data)
            {
                const bool structuralChange =
                    data->Config.HeightmapWidth != desired.HeightmapWidth ||
                    data->Config.HeightmapHeight != desired.HeightmapHeight ||
                    data->Config.PatchGridSize != desired.PatchGridSize ||
                    data->Config.LODLevels != desired.LODLevels;

                if (structuralChange)
                {
                    if (hasGpu)
                        feature->ReleaseTerrainResources(handle);
                    terrainService->DestroyTerrain(handle);
                    Components::Terrain& written = TerrainForWrite(world, entity);
                    written.TerrainDataHandle = 0;
                    written.TerrainDataGeneration = 0;
                    data = nullptr;
                    handle = {};
                }
            }

            // Check if lightweight config changed (morph ranges need recomputation).
            if (data)
            {
                bool morphDirty = false;
                if (data->Config.WorldSizeX != terrain.SizeX)
                {
                    data->Config.WorldSizeX = terrain.SizeX;
                    morphDirty = true;
                }
                if (data->Config.WorldSizeZ != terrain.SizeZ)
                {
                    data->Config.WorldSizeZ = terrain.SizeZ;
                    morphDirty = true;
                }
                if (data->Config.LODRangeScale != Terrain::kDefaultLODRangeScale)
                {
                    data->Config.LODRangeScale = Terrain::kDefaultLODRangeScale;
                    morphDirty = true;
                }
                if (data->Config.HeightScale != terrain.HeightScale)
                    data->Config.HeightScale = terrain.HeightScale;

                if (morphDirty)
                    data->MorphRangesComputed = false;
            }

            // Create terrain data if it doesn't exist yet.
            if (!data)
            {
                // A heightmap base is made once its decode ends, so no frame draws a flat stand-in.
                if (terrain.BaseSource == Components::TerrainBaseSource::HeightmapAsset &&
                    !terrainService->RequestHeightmapAsset(terrain.TerrainAssetGuid.ToGuid()))
                    return;

                // The handle named nothing, so it is stale: drop it and provision
                // fresh. Refusing to recreate would leave an undone terrain-entity
                // delete permanently terrainless.
                Components::Terrain& written = TerrainForWrite(world, entity);
                ClearUnresolvedTerrainHandles(written);

                // The base fill gives rendering and physics heights before any modifier bake.
                const auto newHandle = terrainService->CreateTerrainFromBase(desired, terrain);
                written.TerrainDataHandle = newHandle.Index;
                written.TerrainDataGeneration = newHandle.Generation;

                data = terrainService->GetTerrainData(newHandle);
                if (!data)
                    return;

                // Size the splatmap and commit the bake range. It stays unbaked (reads as
                // channel 0) until the modifier system composites the surface rules over
                // it — a new terrain's materials come from its rules, not from creation.
                data->ResetSplatmapAndCommitRange();

                handle = TerrainHandle{terrain.TerrainDataHandle, terrain.TerrainDataGeneration};
            }

            if (!hasGpu)
                return;

            // Grid mesh is now updated on the render thread (BuildForView)
            // to avoid races between extraction and rendering.

            // Compute and cache morph ranges once (they only depend on config)
            if (!data->MorphRangesComputed)
            {
                const uint32 numLevels = data->Config.LODLevels;
                const uint32 finestNodesPerAxis = data->Quadtree.IsBuilt()
                    ? data->Quadtree.GetNodesPerAxisAtLevel(0) : 1;
                const float32 patchSizeX = data->Config.WorldSizeX / static_cast<float32>(finestNodesPerAxis);
                const float32 patchSizeZ = data->Config.WorldSizeZ / static_cast<float32>(finestNodesPerAxis);
                const float32 baseRange = std::max(patchSizeX, patchSizeZ) * data->Config.LODRangeScale;
                constexpr float32 kMorphStartRatio = 0.66f;

                for (uint32 i = 0; i < numLevels; ++i)
                    data->VisRanges[i] = Terrain::CDLODSelection::ComputeLODRange(i, baseRange, data->Config.LODRangeScale);

                float32 prevMorphStart = 0.0f;
                for (uint32 i = 0; i < numLevels; ++i)
                {
                    data->MorphEnd[i] = data->VisRanges[i];
                    data->MorphStart[i] = prevMorphStart + (data->MorphEnd[i] - prevMorphStart) * kMorphStartRatio;
                    prevMorphStart = data->MorphStart[i];
                }

                data->MorphRangesComputed = true;
            }

            // Upload dirty heightfield data to GPU, consuming this system's
            // own cursor into the dirty-region log (physics keeps its own —
            // nobody clears shared state). When the dirty rect is a sub-region
            // the upload is a horizontal band (full width, rows [minZ,maxZ)):
            // the device sub-region copy writes only those rows and preserves
            // the rest of the texture. The same rect drives the CPU normal regen.
            const uint32 hfWidth = data->Heightfield.GetWidth();
            const uint32 hfHeight = data->Heightfield.GetHeight();
            bool hfWasDirty = false;
            bool hfDirtyIsRegion = false;
            int32 hfDirtyMinX = 0, hfDirtyMinZ = 0, hfDirtyMaxX = 0, hfDirtyMaxZ = 0;
            auto& hfCursor = m_HeightfieldUploadCursors[handle.Index];
            if (hfCursor.Generation != handle.Generation)
                hfCursor = {handle.Generation, 0};
            DirtyRegionLog::Region hfRegion;
            if (reuploadAll)
            {
                hfRegion.MinX = hfRegion.MinZ = 0;
                hfRegion.MaxX = static_cast<int32>(hfWidth);
                hfRegion.MaxZ = static_cast<int32>(hfHeight);
                // Only the GPU copies were lost: the splat re-uploads and the colour map, unchanged on
                // the CPU, re-uploads through its rebuilt uploader without a recompose.
                data->SplatmapDirty = true;
                data->SplatmapFullDirty = true;
            }
            if (reuploadAll || data->HeightfieldDirtyLog.CollectSince(hfCursor.Version, hfRegion))
            {
                hfWasDirty = true;
                hfDirtyMinX = std::max(hfRegion.MinX, 0);
                hfDirtyMinZ = std::max(hfRegion.MinZ, 0);
                hfDirtyMaxX = std::min(hfRegion.MaxX, static_cast<int32>(hfWidth));  // exclusive
                hfDirtyMaxZ = std::min(hfRegion.MaxZ, static_cast<int32>(hfHeight)); // exclusive
                hfDirtyIsRegion = hfDirtyMinX > 0 || hfDirtyMinZ > 0 ||
                                  hfDirtyMaxX < static_cast<int32>(hfWidth) ||
                                  hfDirtyMaxZ < static_cast<int32>(hfHeight);

                TerrainRenderFeature::UploadBand hfBand{};
                if (hfDirtyIsRegion)
                {
                    hfBand.DstRow = static_cast<uint32>(hfDirtyMinZ);
                    hfBand.RowCount = static_cast<uint32>(hfDirtyMaxZ - hfDirtyMinZ);
                }
                feature->UploadHeightmap(handle,
                                          data->Heightfield.GetRawSamples(),
                                          hfWidth,
                                          hfHeight,
                                          hfBand);
                hfCursor.Version = data->HeightfieldVersion;
            }

            // Upload dirty splatmap data to GPU
            if (data->SplatmapDirty && !data->Splatmap.empty())
            {
                // Regenerate the normal map (no neighbors for single terrain).
                // Normals only depend on heights: when this frame's heightfield
                // dirty rect was a sub-region, recompute just that region
                // padded by the central-difference radius; when heights didn't
                // change at all, the existing normalmap is already correct.
                const bool normalmapSized = !data->Normalmap.empty()
                    && data->NormalmapWidth == hfWidth && data->NormalmapHeight == hfHeight;
                const bool normalFullRegen = !normalmapSized || (hfWasDirty && !hfDirtyIsRegion);
                // Region regen implies normalmapSized && hfWasDirty && hfDirtyIsRegion.
                const bool normalRegionRegen = !normalFullRegen && hfWasDirty;
                if (normalFullRegen)
                {
                    GenerateNormalmapFromHeightfield(
                        data->Heightfield, data->Config.WorldSizeX, data->Config.WorldSizeZ,
                        terrain.HeightScale,
                        data->Normalmap, data->NormalmapWidth, data->NormalmapHeight);
                }
                else if (normalRegionRegen)
                {
                    GenerateNormalmapRegionFromHeightfield(
                        data->Heightfield, data->Config.WorldSizeX, data->Config.WorldSizeZ,
                        terrain.HeightScale, data->Normalmap,
                        hfDirtyMinX - 1, hfDirtyMinZ - 1,
                        hfDirtyMaxX, hfDirtyMaxZ); // dirty max is exclusive → +1 pad inclusive
                }

                // Splat has no independent dirty rect. A REGION splat regen is
                // co-located with the height rect, so the band rides it — but a
                // FULL regen (SplatmapFullDirty: global height range shifted,
                // every texel renormalized) must upload full-texture, and
                // paint-only edits (no height rect) upload full too.
                TerrainRenderFeature::UploadBand splatBand{};
                if (!data->SplatmapFullDirty && hfWasDirty && hfDirtyIsRegion &&
                    data->SplatmapWidth == hfWidth && data->SplatmapHeight == hfHeight)
                {
                    splatBand.DstRow = static_cast<uint32>(hfDirtyMinZ);
                    splatBand.RowCount = static_cast<uint32>(hfDirtyMaxZ - hfDirtyMinZ);
                }
                feature->UploadSplatmap(handle,
                                         data->Splatmap.data(),
                                         data->SplatmapWidth,
                                         data->SplatmapHeight,
                                         splatBand);

                if (!data->Normalmap.empty())
                {
                    // Band the upload only when a region regen ran — a full regen
                    // rewrote the whole map (and left dims matching), so re-deriving
                    // the band from dimensions would wrongly skip the outside rows.
                    // Central-difference normals change one row beyond the height
                    // rect on each side; match GenerateNormalmapRegion's padded
                    // footprint so the band covers every regenerated row.
                    TerrainRenderFeature::UploadBand normalBand{};
                    if (normalRegionRegen)
                    {
                        const int32 nMinZ = std::max(hfDirtyMinZ - 1, 0);
                        const int32 nMaxZ = std::min(hfDirtyMaxZ + 1, static_cast<int32>(hfHeight));
                        normalBand.DstRow = static_cast<uint32>(nMinZ);
                        normalBand.RowCount = static_cast<uint32>(nMaxZ - nMinZ);
                    }
                    feature->UploadNormalmap(handle,
                                              data->Normalmap.data(),
                                              data->NormalmapWidth,
                                              data->NormalmapHeight,
                                              normalBand);
                }

                data->SplatmapDirty = false;
                data->SplatmapFullDirty = false;
            }

            // Lazily register textures with the global bindless texture set.
            feature->RegisterHeightmapBindless(handle, *m_RenderServices);
            feature->RegisterSplatmapBindless(handle, *m_RenderServices);
            feature->RegisterNormalmapBindless(handle, *m_RenderServices);

            const uint32 splatmapBindless = feature->GetSplatmapBindlessIndex(handle);
            const uint32 heightmapBindless = feature->GetHeightmapBindlessIndex(handle);
            const uint32 normalmapBindless = feature->GetNormalmapBindlessIndex(handle);

            // Build TerrainGPUParams for this terrain
            Terrain::TerrainGPUParams params{};
            params.WorldOriginX = worldX;
            params.WorldOriginZ = worldZ;
            params.WorldSizeX = terrain.SizeX;
            params.WorldSizeZ = terrain.SizeZ;
            params.HeightScale = terrain.HeightScale;
            params.InvHeightmapWidth = 1.0f / static_cast<float32>(data->Heightfield.GetWidth());
            params.InvHeightmapHeight = 1.0f / static_cast<float32>(data->Heightfield.GetHeight());
            params.TexelSize = 1.0f / static_cast<float32>(data->Heightfield.GetWidth() - 1);
            params.WorldOriginY = (worldXf.GetPosition() - Mathematics::WorldPosition{}).y;
            params.SplatmapBindless = splatmapBindless;
            params.NormalmapBindless = normalmapBindless;
            params.HeightmapBindless = heightmapBindless;
            params.MaterialTiling = terrain.MaterialTiling;
            params.LayerCount = Terrain::kMaxTerrainMaterialLayers;
            AppendTerrainMaterials(params, materialTable, terrain,
                                   feature->MaterialLibraries().Get(
                                       terrain.MaterialLibraryGuid.ToGuid(),
                                       MakeTerrainTextureDeclarer(m_RenderServices)),
                                   m_RenderServices, renderedViews.RenderOriginSector);
            params.GridDimHalf = static_cast<float32>(data->Config.PatchGridSize) * 0.5f;
            params.Flags = (terrain.ReceiveShadows ? Terrain::kTerrainFlagReceiveShadows : 0u)
                | (feature->GetHeightmapTexture(handle).IsValid()
                       ? Terrain::kTerrainFlagHasHeightmap : 0u)
                | (feature->GetNormalmapTexture(handle).IsValid()
                       ? Terrain::kTerrainFlagHasNormalmap : 0u)
                | (feature->GetSplatmapTexture(handle).IsValid()
                       ? Terrain::kTerrainFlagHasSplatmap : 0u);
            bool grassControlsSuppressed = false;
            if (grass)
            {
                const bool ready = m_GrassFieldUploader->UpdateUnified(*feature, handle, data->GrassField);
                if (ready) params.Flags |= Terrain::kTerrainFlagHasGrassControls;
                feature->RegisterFieldsBindless(handle, *m_RenderServices);
                params.GrassControlBindless = feature->GetFieldBindlessIndex(TerrainField::GrassControl, handle, TerrainFieldMap::Unified);
                const bool sampleable = feature->FieldCanBeSampled(TerrainField::GrassControl, handle, TerrainFieldMap::Unified)
                    && (m_RenderServices->GetProfile().IsCompat() || params.GrassControlBindless != 0);
                if (data->GrassField.GatesPlacement() && (!ready || !sampleable))
                {
                    grassControlsSuppressed = true;
                    ++m_GrassControlSuppressedTicks;
                }
            }
            else
                feature->ReleaseFieldResources(TerrainField::GrassControl, handle);
            WriteGrassParams(params, grass, grassControlsSuppressed, m_GrassDensityScale, m_RenderServices);
            const TerrainColorMapBinding colorMap = PublishUnifiedColorMap(
                *m_ColorMapUploader, *feature, *m_RenderServices, handle, data->ColorMap);
            if (colorMap.Unified)
            {
                params.Flags |= Terrain::kTerrainFlagHasColorMap;
                params.ColorMapBindless = colorMap.UnifiedBindless;
            }
            paramsArray.push_back(params);

            // Cache terrain instance info for render node.
            // A snapshot, so the render thread never reads TerrainData directly
            // (the modifier system rewrites it on the main thread).
            TerrainInstanceInfo info{};
            info.Corner = corner;
            info.WorldOriginY = (worldXf.GetPosition() - Mathematics::WorldPosition{}).y;
            info.SizeX = terrain.SizeX;
            info.SizeZ = terrain.SizeZ;
            info.AuthoredSizeX = terrain.SizeX;
            info.AuthoredSizeZ = terrain.SizeZ;
            info.HeightScale = terrain.HeightScale;
            SetWorldHeightExtent(*terrainService, terrain, worldXf, info);
            info.GrassFarThinning = grass ? Math::Clamp01(grass->FarThinning) : 1.0f;
            info.LODRangeScale = Terrain::kDefaultLODRangeScale;
            info.LODLevels = data->Config.LODLevels;
            info.MaterialTiling = terrain.MaterialTiling;
            info.Handle = handle;
            info.CastShadows = terrain.CastShadows;
            info.RenderLayers = terrain.RenderLayers;
            info.HeightmapTexture = feature->GetInitializedCbtHeightTexture(handle, TerrainCbtHeightTexture::Heightmap);
            info.HeightmapBindlessIndex = feature->GetHeightmapBindlessIndex(handle);
            info.SplatmapTexture = feature->GetSplatmapTexture(handle);
            info.SplatmapBindlessIndex = splatmapBindless;
            info.NormalmapBindlessIndex = normalmapBindless;
            info.GrassControlBindlessIndex = params.GrassControlBindless;
            info.GrassControlsSuppressedPlacement = grassControlsSuppressed;
            info.ColorMapBindlessIndex = params.ColorMapBindless;
            info.GrassRegionsActive = (params.Flags & Terrain::kTerrainFlagHasGrassControls) != 0;
            info.PatchGridSize = data->Config.PatchGridSize;
            info.MorphRangesComputed = data->MorphRangesComputed;
            if (data->MorphRangesComputed)
            {
                std::memcpy(info.VisRanges, data->VisRanges, sizeof(info.VisRanges));
                std::memcpy(info.MorphStart, data->MorphStart, sizeof(info.MorphStart));
                std::memcpy(info.MorphEnd, data->MorphEnd, sizeof(info.MorphEnd));
            }

            activeDrawOrder.push_back({DrawOrderKey(terrain, entity), entity, activeInfos.size()});
            activeInfos.push_back(std::move(info));
        });

    if (hasWorldTerrains || m_HadWorldTerrains)
    {
        if (hasGpu)
        {
            GE_CPU_PROFILE_SCOPE("Terrain.Publish");
            PublishInDrawnTerrainOrder(world);

            GrassSceneWind sceneWind{};
            const auto field = Engine::Renderer::WindField::Read(world);
            if (field.HasGlobalProfile() || field.Profile().Frame().IsPlanet())
            {
                sceneWind = GrassSceneWind::FromQuery(field.Profile());
                if (!field.HasGlobalProfile())
                    sceneWind.GustScale = 0.0f;
            }

            // Upload the params array (one entry per terrain) and the material table its LayerRole
            // indices address, in one call so both land on the same ring element. Called even when empty
            // after a world's last terrain leaves so per-frame counts do not retain stale terrain/grass state.
            feature->UploadTerrainParamsArray(paramsArray, activeInfos, materialTable, deviceFrameIndex);
            // Same published slot as the params, so a grass draw binds the volumes extracted with
            // the params it reads. The blades are in the 32-bit world frame of the terrain corner
            // (TerrainCorner), so the volume centers are offsets from the world origin.
            field.ExtractOverlays({}, m_GrassWindVolumes);
            feature->GrassWindVolumes().Upload(*device, feature->GetLastTerrainParamsSlot(),
                                               m_GrassWindVolumes.data(), static_cast<uint32>(m_GrassWindVolumes.size()),
                                               sceneWind);

            m_GrassFieldUploader->ForgetRetired(*terrainService);
            m_ColorMapUploader->ForgetRetired(*terrainService);
        }
        {
            GE_CPU_PROFILE_SCOPE("Terrain.HeightPages");
            UpdateHeightPages(*terrainService, hasGpu ? feature : nullptr,
                              hasGpu ? &m_RenderServices->EnsureFeature<TerrainPageFeature>() : nullptr,
                              atlasFrame, deltaTime, cameraTeleport,
                              hasGpu ? std::max(2u, device->GetFramesInFlight()) : 2u);
        }
        if (hasGpu)
        {
            activeInfos = feature->SetActiveTerrains(std::move(activeInfos));
            activeInfos.clear(); // Release the previous frame's owned data outside the render feature lock.
        }
        m_HadWorldTerrains = hasWorldTerrains;
    }
    m_GiTerrainBlas.Publish(world, m_RenderServices);
}

} // namespace GameEngine::TerrainECS
