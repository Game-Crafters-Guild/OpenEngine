#include "TerrainECS/TerrainColorMap/TerrainColorMapBaker.h"

#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainGrass.h"
#include "Components/Transform.h"
#include "Core/CpuProfiler.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Mathematics/Interpolation.h"
#include "ModifierStack/TerrainModifierGroundDirt.h"
#include "ModifierStack/TerrainModifierStack/TerrainModifierStackFrames.h"
#include "ModifierStack/TerrainModifierStack/TerrainModifierStackChange.h"
#include "Terrain/TerrainTypes.h"
#include "TerrainECS/TerrainAtlas.h"
#include "TerrainECS/TerrainBakeFrame.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainSizingPlan.h"
#include "TerrainRowBands.h"
#include "Types/Color.h"
#include "Types/ColorUtils.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <bit>
#include <cstring>

namespace GameEngine::TerrainECS
{
namespace
{

uint64 TiledKey(uint32 index, uint32 generation)
{
    return (static_cast<uint64>(generation) << 32) | index;
}

// A tile whose map composed in this update, and the tile texels it composed.
struct RecomposedTile
{
    TileCoord Coord;
    std::vector<BakeBandRegion> Rects;
};

// The rect that holds every texel of a width x height lattice.
BakeBandRegion WholeLattice(uint32 width, uint32 height)
{
    return BakeBandRegion{0, 0, static_cast<int32>(width) - 1, static_cast<int32>(height) - 1};
}

// Adds to `dirt` the ground under the changed texels of `grass`, whose lattice spans the rect of `source`. A map reads
// the field bilinearly, so a texel reaches one step on each side.
void AddGrassChanges(const TerrainGrassField& grass, const TerrainColorGrassSource& source, FrameGroundDirt& dirt)
{
    if (grass.Width < 2 || grass.Height < 2)
        return;
    const float32 stepX = source.SizeX / static_cast<float32>(grass.Width - 1);
    const float32 stepZ = source.SizeZ / static_cast<float32>(grass.Height - 1);
    for (const BakeBandRegion& rect : grass.ColorChanges.Rects)
        dirt.Boxes.push_back(GroundBox{source.OriginX + stepX * static_cast<float32>(rect.MinX - 1),
                                       source.OriginZ + stepZ * static_cast<float32>(rect.MinZ - 1),
                                       source.OriginX + stepX * static_cast<float32>(rect.MaxX + 1),
                                       source.OriginZ + stepZ * static_cast<float32>(rect.MaxZ + 1)});
}

// True when a map that read version `readVersion` of `grass` is out of date and the field's record does not name
// every texel that changed since.
bool GrassNeedsWholeMap(const TerrainGrassField& grass, uint64 readVersion)
{
    return readVersion != grass.Version && (readVersion != grass.ColorReadVersion || grass.ColorChanges.Whole);
}

// Empties the field's record: every map that follows it is current.
void TakeGrassChanges(TerrainGrassField& grass)
{
    grass.ColorChanges.Clear();
    grass.ColorReadVersion = grass.Version;
}

// Copies the texels `rect` of `tile`'s region into the unified map, whose region of the tile starts at (dstX, dstZ). A
// tile whose map is on a coarser lattice than its unified region is resampled. Returns whether a byte changed.
bool CopyTileIntoUnified(const TerrainColorMap& tile, uint32 regionDim, TerrainColorMap& unified, uint32 dstX,
                         uint32 dstZ, const BakeBandRegion& rect)
{
    bool changed = false;
    const bool native = tile.Width == regionDim && tile.Height == regionDim;
    const uint32 x0 = static_cast<uint32>(rect.MinX);
    const uint32 z0 = static_cast<uint32>(rect.MinZ);
    const uint32 x1 = static_cast<uint32>(rect.MaxX) + 1u;
    const uint32 z1 = static_cast<uint32>(rect.MaxZ) + 1u;
    for (uint32 z = z0; z < z1 && dstZ + z < unified.Height; ++z)
        for (uint32 x = x0; x < x1 && dstX + x < unified.Width; ++x)
        {
            uint8 texel[kTerrainColorMapChannels] = {0, 0, 0, 0};
            if (tile.IsActive() && native)
                std::memcpy(texel, tile.Pixels.data() + (static_cast<size_t>(z) * tile.Width + x) * kTerrainColorMapChannels,
                            kTerrainColorMapChannels);
            else if (tile.IsActive() && tile.Width >= 2 && tile.Height >= 2)
            {
                // Nearest texel of the coarser lattice: a streaming transient, replaced by the
                // tile's own map once it streams in at full detail.
                const uint32 sx = std::min(tile.Width - 1, static_cast<uint32>(
                    static_cast<float32>(x) / static_cast<float32>(regionDim - 1) * static_cast<float32>(tile.Width - 1) + 0.5f));
                const uint32 sz = std::min(tile.Height - 1, static_cast<uint32>(
                    static_cast<float32>(z) / static_cast<float32>(regionDim - 1) * static_cast<float32>(tile.Height - 1) + 0.5f));
                std::memcpy(texel, tile.Pixels.data() + (static_cast<size_t>(sz) * tile.Width + sx) * kTerrainColorMapChannels,
                            kTerrainColorMapChannels);
            }
            uint8* stored = unified.Pixels.data()
                + (static_cast<size_t>(dstZ + z) * unified.Width + dstX + x) * kTerrainColorMapChannels;
            if (std::memcmp(stored, texel, kTerrainColorMapChannels) == 0)
                continue;
            std::memcpy(stored, texel, kTerrainColorMapChannels);
            changed = true;
        }
    return changed;
}

bool AnyTileColorMapActive(const TiledTerrainData& tiled)
{
    return std::any_of(tiled.Tiles.begin(), tiled.Tiles.end(),
                       [](const auto& item) { return item.second && item.second->ColorMap.IsActive(); });
}

// Composes the map of an untiled terrain on its sample lattice, in its bake frame.
void UpdateUntiledTerrain(TerrainData& data, const TerrainBakeFrame& frame, const TerrainColorGroundWrite& write,
                          std::span<const ResolvedModifier> zones, uint64 zonesStamp)
{
    const float32 originX = frame.CornerX();
    const float32 originZ = frame.CornerZ();
    std::vector<float64> exactX;
    std::vector<float64> exactZ;
    FillExactGridAxes(originX, originZ, data.Config.WorldSizeX, data.Config.WorldSizeZ, frame.ExactCorner(),
                      data.Heightfield.GetWidth(), data.Heightfield.GetHeight(), exactX, exactZ);
    const TerrainColorComposeInputs inputs =
        TerrainColorMapBaker::SingleTerrainInputs(data, originX, originZ, exactX, exactZ, write, zones);
    TerrainColorMapBaker::UpdateSingle(
        data, inputs, TerrainColorMapBaker::InputsStamp(inputs, data.GrassField.Version, zonesStamp));
}

// Assembles the unified map of a tiled terrain from the maps of its tiles. Copies every tile when the map has no
// texels, changes size or `terrainChanged` is true; else copies only the texels `recomposed` names.
void UpdateUnifiedMap(TiledTerrainData& tiled, const TiledRenderExtent& extent, bool terrainChanged,
                      std::span<const RecomposedTile> recomposed)
{
    TerrainColorMap& map = tiled.ColorUnifiedMap;
    if (!AnyTileColorMapActive(tiled))
    {
        if (map.IsActive())
        {
            std::vector<uint8>{}.swap(map.Pixels);
            ++map.Version;
            map.MarkDirty(0, 0, extent.UnifiedWidth, extent.UnifiedHeight);
        }
        map.Width = extent.UnifiedWidth;
        map.Height = extent.UnifiedHeight;
        map.Initialized = true;
        return;
    }
    // A tile that streams in or upgrades recomposes its own map, which lands below as a region copy; only a
    // change every tile shares rebuilds the whole.
    const bool rebuild =
        !map.IsActive() || map.Width != extent.UnifiedWidth || map.Height != extent.UnifiedHeight || terrainChanged;
    if (rebuild)
    {
        map.Width = extent.UnifiedWidth;
        map.Height = extent.UnifiedHeight;
        map.Pixels.assign(static_cast<size_t>(map.Width) * map.Height * kTerrainColorMapChannels, 0);
    }
    const uint32 regionDim = tiled.Config.TileConfig.HeightmapWidth;
    const BakeBandRegion wholeRegion = WholeLattice(regionDim, regionDim);
    bool changed = rebuild;
    for (auto& [coord, tileData] : tiled.Tiles)
    {
        if (!tileData || coord.X < 0 || coord.Z < 0)
            continue;
        std::span<const BakeBandRegion> rects{&wholeRegion, 1};
        if (!rebuild)
        {
            const auto it = std::find_if(recomposed.begin(), recomposed.end(),
                                         [&coord](const RecomposedTile& tile) { return tile.Coord == coord; });
            if (it == recomposed.end())
                continue;
            // A map on a coarser lattice than the region changes the whole region.
            if (tileData->ColorMap.Width == regionDim && tileData->ColorMap.Height == regionDim)
                rects = it->Rects;
        }
        const uint32 dstX = static_cast<uint32>(coord.X) * extent.TileInteriorX;
        const uint32 dstZ = static_cast<uint32>(coord.Z) * extent.TileInteriorZ;
        for (const BakeBandRegion& rect : rects)
        {
            if (!CopyTileIntoUnified(tileData->ColorMap, regionDim, map, dstX, dstZ, rect))
                continue;
            changed = true;
            if (!rebuild)
                map.MarkDirty(dstX + static_cast<uint32>(rect.MinX), dstZ + static_cast<uint32>(rect.MinZ),
                              std::min(map.Width, dstX + static_cast<uint32>(rect.MaxX) + 1u),
                              std::min(map.Height, dstZ + static_cast<uint32>(rect.MaxZ) + 1u));
        }
    }
    map.Initialized = true;
    if (rebuild)
        map.MarkDirty(0, 0, map.Width, map.Height);
    if (changed)
        ++map.Version;
}

} // namespace

TerrainColorGroundWrite TerrainColorMapBaker::ResolveGroundWrite(const ECS::World& world,
                                                                 ECS::EntityHandle terrainEntity)
{
    TerrainColorGroundWrite write;
    const auto* terrain = world.GetComponent<Components::Terrain>(terrainEntity);
    const auto* grass = world.GetComponent<Components::TerrainGrass>(terrainEntity);
    if (!terrain || !grass || terrain->Domain != Components::TerrainDomain::Planar)
        return write;
    if (!ECS::Entity(const_cast<ECS::World*>(&world), terrainEntity).IsEnabled<Components::TerrainGrass>())
        return write;
    // The placement's own predicate (Terrain::TerrainGrassRowPlaces): a row that places no blade
    // has no field to write the ground of.
    const float32 nearDensity = grass->TextureGrass ? grass->TextureCardsPerSquareMeter : grass->BladesPerSquareMeter;
    const float32 amount = std::isfinite(grass->GroundDarkening) ? Math::Clamp01(grass->GroundDarkening) : 0.0f;
    if (!(nearDensity > 0.0f) || !(grass->BladeHeight > 0.0f) || !(grass->BladeWidth > 0.0f) || amount <= 0.0f)
        return write;
    const ColorLinear soil = ColorUtils::ArgbToLinear(grass->SoilColor);
    write.Enabled = true;
    write.Amount = amount;
    write.SoilLinear = ColorLinear(soil.r, soil.g, soil.b);
    write.GrassLayer = std::min(grass->LayerIndex, Terrain::kMaxTerrainMaterialLayers - 1u);
    write.MaskThreshold = Math::Clamp01(grass->MaskThreshold);
    return write;
}

TerrainColorComposeInputs TerrainColorMapBaker::SingleTerrainInputs(const TerrainData& data, float32 originX,
                                                                    float32 originZ,
                                                                    std::span<const float64> exactX,
                                                                    std::span<const float64> exactZ,
                                                                    const TerrainColorGroundWrite& write,
                                                                    std::span<const ResolvedModifier> zones)
{
    TerrainColorComposeInputs in;
    in.Width = data.Heightfield.GetWidth();
    in.Height = data.Heightfield.GetHeight();
    in.OriginX = originX;
    in.OriginZ = originZ;
    in.SizeX = data.Config.WorldSizeX;
    in.SizeZ = data.Config.WorldSizeZ;
    in.ExactX = exactX;
    in.ExactZ = exactZ;
    in.Splat.HasSplatmap = !data.Splatmap.empty();
    if (data.SplatmapWidth >= 2 && data.SplatmapHeight >= 2
        && data.Splatmap.size() == static_cast<size_t>(data.SplatmapWidth) * data.SplatmapHeight * 4u)
    {
        in.Splat.Texels = data.Splatmap.data();
        in.Splat.Width = data.SplatmapWidth;
        in.Splat.Height = data.SplatmapHeight;
    }
    in.Grass = {&data.GrassField, originX, originZ, data.Config.WorldSizeX, data.Config.WorldSizeZ};
    in.Write = write;
    in.Zones = zones;
    return in;
}

uint64 TerrainColorMapBaker::InputsStamp(const TerrainColorComposeInputs& inputs, uint64 grassFieldVersion,
                                         uint64 zonesStamp)
{
    uint64 hash = Hashing::kFnv1a64OffsetBasis;
    hash = Hashing::Fnv1a64Value(hash, inputs.Width);
    hash = Hashing::Fnv1a64Value(hash, inputs.Height);
    hash = Hashing::Fnv1a64Value(hash, inputs.OriginX);
    hash = Hashing::Fnv1a64Value(hash, inputs.OriginZ);
    hash = Hashing::Fnv1a64Value(hash, inputs.SizeX);
    hash = Hashing::Fnv1a64Value(hash, inputs.SizeZ);
    hash = Hashing::Fnv1a64Value(hash, static_cast<uint32>(inputs.Write.Enabled ? 1u : 0u));
    if (inputs.Write.Enabled)
    {
        hash = Hashing::Fnv1a64Value(hash, inputs.Write.Amount);
        hash = Hashing::Fnv1a64Value(hash, inputs.Write.SoilLinear.r);
        hash = Hashing::Fnv1a64Value(hash, inputs.Write.SoilLinear.g);
        hash = Hashing::Fnv1a64Value(hash, inputs.Write.SoilLinear.b);
        hash = Hashing::Fnv1a64Value(hash, inputs.Write.GrassLayer);
        hash = Hashing::Fnv1a64Value(hash, inputs.Write.MaskThreshold);
    }
    hash = Hashing::Fnv1a64Value(hash, static_cast<uint32>(inputs.Splat.HasSplatmap ? 1u : 0u));
    hash = Hashing::Fnv1a64Value(hash, grassFieldVersion);
    hash = Hashing::Fnv1a64Value(hash, zonesStamp);
    // 0 means never composed.
    return hash == 0 ? 1 : hash;
}

void TerrainColorMapBaker::UpdateSingle(TerrainData& data, const TerrainColorComposeInputs& inputs, uint64 stamp)
{
    TerrainColorMap& map = data.ColorMap;
    const bool whole = map.InputsStamp != stamp || data.SplatColorDirty.Whole || !map.Initialized
        || map.Width != inputs.Width || map.Height != inputs.Height;
    if (whole)
        ComposeTerrainColorMap(map, inputs);
    else if (!data.SplatColorDirty.Rects.empty())
    {
        MakeDisjointRects(data.SplatColorDirty.Rects, kGroundCellSamples);
        ComposeTerrainColorMap(map, inputs, data.SplatColorDirty.Rects);
    }
    map.InputsStamp = stamp;
    data.SplatColorDirty.Clear();
    TakeGrassChanges(data.GrassField); // a change of the grass moves the stamp, which composes the whole map
}

uint64 TerrainColorMapBaker::FrameZonesStamp(uint64 zonesStamp, const TerrainBakeFrame& frame)
{
    uint64 hash = Hashing::Fnv1a64Value(Hashing::kFnv1a64OffsetBasis, zonesStamp);
    hash = Hashing::Fnv1a64Value(hash, std::bit_cast<uint64>(frame.Anchor().X));
    hash = Hashing::Fnv1a64Value(hash, std::bit_cast<uint64>(frame.Anchor().Z));
    hash = Hashing::Fnv1a64Value(hash, std::bit_cast<uint64>(frame.ExactCorner().X));
    return Hashing::Fnv1a64Value(hash, std::bit_cast<uint64>(frame.ExactCorner().Z));
}

void TerrainColorMapBaker::Update(ECS::World& world, TerrainService& service, const TerrainModifierStackFrames& frames,
                                  JobSystem::WorkStealingThreadPool* pool)
{
    if (service.IsInteractiveModifierEdit())
        return;

    GE_CPU_PROFILE_SCOPE("Terrain.ColorMap");
    // The tiled terrains this update reaches; the state of any other is dropped below, so a
    // destroyed or re-provisioned terrain leaves nothing behind.
    m_Live.clear();

    world.Query<ECS::Read<Components::Terrain>, ECS::Read<Components::WorldTransform>>().Each(
        [this, &world, &service, &frames, pool](ECS::EntityHandle entity, const Components::Terrain& terrain,
                                                const Components::WorldTransform& transform)
        { UpdateTerrain(world, service, frames, entity, terrain, transform, pool); });
    m_Tiled.EraseIf([this](uint64 key, const TiledState&)
                    { return std::find(m_Live.begin(), m_Live.end(), key) == m_Live.end(); });
}

void TerrainColorMapBaker::UpdateTerrain(ECS::World& world, TerrainService& service,
                                         const TerrainModifierStackFrames& frames, ECS::EntityHandle entity,
                                         const Components::Terrain& terrain,
                                         const Components::WorldTransform& transform,
                                         JobSystem::WorkStealingThreadPool* pool)
{
    if (terrain.Domain != Components::TerrainDomain::Planar)
        return;
    const TerrainColorGroundWrite write = ResolveGroundWrite(world, entity);
    // The map composes in the terrain's bake frame, from the zones of the stack in that frame.
    const TerrainBakeFrame frame(transform.GetPosition(), terrain.SizeX, terrain.SizeZ);
    const std::shared_ptr<const ModifierStack>& stack = frames.Find(frame.Anchor());

    if (terrain.TiledTerrainHandle == 0 && terrain.TiledTerrainGeneration == 0)
    {
        TerrainData* data = service.GetTerrainData({terrain.TerrainDataHandle, terrain.TerrainDataGeneration});
        if (!data || data->Heightfield.GetWidth() < 2 || data->Heightfield.GetHeight() < 2)
            return;
        UpdateUntiledTerrain(*data, frame, write, stack->ColorZones, FrameZonesStamp(stack->ColorZonesStamp, frame));
        return;
    }

    TiledTerrainData* tiled = service.GetTiledTerrainData({terrain.TiledTerrainHandle, terrain.TiledTerrainGeneration});
    if (!tiled)
        return;
    const uint64 tiledKey = TiledKey(terrain.TiledTerrainHandle, terrain.TiledTerrainGeneration);
    m_Live.push_back(tiledKey);
    // The reference stays valid: UpdateTiledTerrain adds no entry to m_Tiled and erases none.
    TiledState& state = m_Tiled.GetOrInsert(tiledKey);
    UpdateTiledTerrain(*tiled, state, service, frame, write, stack, pool);
}

void TerrainColorMapBaker::UpdateTiledTerrain(TiledTerrainData& tiled, TiledState& state,
                                              const TerrainService& service, const TerrainBakeFrame& frame,
                                              const TerrainColorGroundWrite& write,
                                              const std::shared_ptr<const ModifierStack>& stack,
                                              JobSystem::WorkStealingThreadPool* pool)
{
    const std::span<const ResolvedModifier> zones = stack->ColorZones;
    const float32 originX = frame.CornerX();
    const float32 originZ = frame.CornerZ();
    const TiledRenderExtent extent = ComputeTiledRenderExtent(tiled.Config);
    const bool unified =
        extent.UnifiedWidth <= kMaxUnifiedTiledResolution && extent.UnifiedHeight <= kMaxUnifiedTiledResolution;
    const float32 tileSize = tiled.Config.TileWorldSize;
    TerrainGrassField& terrainGrass = unified ? tiled.GrassUnifiedField : tiled.GrassCoarseField;
    const TerrainColorGrassSource terrainGrassSource{&terrainGrass, originX, originZ, extent.WorldSizeX,
                                                     extent.WorldSizeZ};

    // Everything a tile's map depends on besides its splat, its grass field and the zones, whose changes name the
    // texels they reached.
    TerrainColorComposeInputs terrainInputs;
    terrainInputs.Width = extent.TilesPerAxisX;
    terrainInputs.Height = extent.TilesPerAxisZ;
    terrainInputs.OriginX = originX;
    terrainInputs.OriginZ = originZ;
    terrainInputs.SizeX = extent.WorldSizeX;
    terrainInputs.SizeZ = extent.WorldSizeZ;
    terrainInputs.Splat.HasSplatmap = true;
    terrainInputs.Write = write;
    const uint64 terrainStamp = InputsStamp(terrainInputs, 0, FrameZonesStamp(0, frame));
    const bool terrainChanged = state.Stamp != terrainStamp;
    const uint64 zonesStamp = stack->ColorZonesStamp;
    const uint64 lastZonesStamp = state.Stack ? state.Stack->ColorZonesStamp : 0;
    FrameGroundDirt zonesDirt;
    const bool zonesDirtIsKnown = TakeZoneChanges(state, stack, service, frame, zonesDirt);
    FrameGroundDirt grassDirt;
    AddGrassChanges(terrainGrass, terrainGrassSource, grassDirt);

    std::vector<RecomposedTile> recomposed;
    std::vector<BakeBandRegion> rects;
    // The exact positions of the lattice being composed (FillExactGridAxes).
    std::vector<float64> exactX;
    std::vector<float64> exactZ;
    for (auto& [coord, tileData] : tiled.Tiles)
    {
        if (!tileData || tileData->LodState == TileLodState::Empty || tileData->SplatmapWidth < 2
            || tileData->SplatmapHeight < 2)
            continue;
        // While its arrival bake runs, a tile keeps the map it showed while Coarse, as the
        // uploaders keep its coarse splat; the bake's end marks the splat changed.
        if (!tileData->ArrivalSplatStandIn.empty())
            continue;
        TerrainTileData& tile = *tileData;
        TerrainColorComposeInputs inputs;
        inputs.Width = tile.SplatmapWidth;
        inputs.Height = tile.SplatmapHeight;
        inputs.OriginX = originX + static_cast<float32>(coord.X) * tileSize;
        inputs.OriginZ = originZ + static_cast<float32>(coord.Z) * tileSize;
        inputs.SizeX = tileSize;
        inputs.SizeZ = tileSize;
        inputs.Splat = {tile.Splatmap.data(), tile.SplatmapWidth, tile.SplatmapHeight, true};
        const bool ownGrass = !unified && tile.GrassField.Initialized && tile.GrassField.Width >= 2;
        inputs.Grass = ownGrass
            ? TerrainColorGrassSource{&tile.GrassField, inputs.OriginX, inputs.OriginZ, tileSize, tileSize}
            : terrainGrassSource;
        inputs.Write = write;
        inputs.Zones = zones;
        TerrainColorMap& map = tile.ColorMap;
        TerrainGrassField& grass = ownGrass ? tile.GrassField : terrainGrass;
        const uint64 stamp = Hashing::Fnv1a64Value(terrainStamp, ownGrass ? 1u : 0u);
        const bool whole = map.InputsStamp != stamp || tile.SplatColorDirty.Whole || !map.Initialized
            || map.Width != inputs.Width || map.Height != inputs.Height || GrassNeedsWholeMap(grass, map.GrassVersion)
            || (map.ZonesStamp != zonesStamp && !(zonesDirtIsKnown && map.ZonesStamp == lastZonesStamp));
        // A texel's compose reads the splat of that texel only, so a splat rect recomposes that rect.
        rects = tile.SplatColorDirty.Rects;
        if (whole)
        {
            rects.assign(1u, WholeLattice(inputs.Width, inputs.Height));
        }
        else
        {
            const GroundLattice lattice{inputs.OriginX, inputs.OriginZ, tileSize, tileSize, inputs.Width, inputs.Height};
            FrameGroundDirt ownGrassDirt;
            if (ownGrass)
                AddGrassChanges(grass, inputs.Grass, ownGrassDirt);
            AppendSampleRects(ownGrass ? ownGrassDirt : grassDirt, lattice, 1, 0, rects);
            AppendSampleRects(zonesDirt, lattice, 1, 0, rects);
            MakeDisjointRects(rects, kGroundCellSamples);
        }
        tile.SplatColorDirty.Clear();
        map.InputsStamp = stamp;
        map.GrassVersion = grass.Version;
        map.ZonesStamp = zonesStamp;
        if (ownGrass)
            TakeGrassChanges(grass);
        if (rects.empty())
            continue;
        FillExactGridAxes(inputs.OriginX, inputs.OriginZ, tileSize, tileSize,
                          ExactTileCorner(frame.ExactCorner(), tileSize, coord), inputs.Width, inputs.Height, exactX,
                          exactZ);
        inputs.ExactX = exactX;
        inputs.ExactZ = exactZ;
        ComposeTerrainColorMap(map, inputs, rects, pool);
        recomposed.push_back({coord, rects});
    }

    const bool residencyChanged = state.Revision != tiled.Revision;
    if (unified)
    {
        UpdateUnifiedMap(tiled, extent, terrainChanged, recomposed);
        tiled.ColorMapActive = tiled.ColorUnifiedMap.IsActive();
    }
    else
    {
        // The coarse map: the write and the zones evaluated on the coarse splat, whose
        // texels that never streamed read splat layer 0, so the soil continues past the
        // resident window rather than stopping at its frontier.
        TerrainColorMap& coarse = tiled.ColorCoarseMap;
        if (residencyChanged || terrainChanged || !recomposed.empty() || !coarse.Initialized
            || coarse.GrassVersion != terrainGrass.Version || coarse.ZonesStamp != zonesStamp)
        {
            ComposeCoarseMap(tiled, frame, extent, terrainGrassSource, write, zones, exactX, exactZ);
            coarse.InputsStamp = terrainStamp;
            coarse.GrassVersion = terrainGrass.Version;
            coarse.ZonesStamp = zonesStamp;
        }
        tiled.ColorMapActive = tiled.ColorCoarseMap.IsActive() || AnyTileColorMapActive(tiled);
    }
    TakeGrassChanges(terrainGrass);
    state.Stamp = terrainStamp;
    state.Revision = tiled.Revision;
}

bool TerrainColorMapBaker::TakeZoneChanges(TiledState& state, const std::shared_ptr<const ModifierStack>& stack,
                                           const TerrainService& service, const TerrainBakeFrame& frame,
                                           FrameGroundDirt& dirt)
{
    const std::shared_ptr<const ModifierStack>& gathered = stack->Gathered ? stack->Gathered : stack;
    bool known = false;
    if (state.Stack && state.Stack->ColorZonesStamp == gathered->ColorZonesStamp)
        known = true;
    else if (state.Stack)
    {
        const ModifierListChange change =
            CompareModifierLists(state.Stack->ColorZones, state.Stack->ColorZoneHashes, gathered->ColorZones,
                                 gathered->ColorZoneHashes, service);
        dirt = change.Ground.InFrame(frame);
        known = change.Any();
    }
    state.Stack = gathered;
    return known;
}

void TerrainColorMapBaker::ComposeCoarseMap(TiledTerrainData& tiled, const TerrainBakeFrame& frame,
                                            const TiledRenderExtent& extent,
                                            const TerrainColorGrassSource& terrainGrassSource,
                                            const TerrainColorGroundWrite& write,
                                            std::span<const ResolvedModifier> zones, std::vector<float64>& exactX,
                                            std::vector<float64>& exactZ)
{
    const uint8 kCoarseSplatFallback[4] = {255u, 0u, 0u, 0u};
    BuildCoarseFieldU8(
        kAtlasCoarseFieldDim, tiled.Config.TilesPerAxisX, tiled.Config.TilesPerAxisZ, 4u, kCoarseSplatFallback,
        [&tiled](int32 tileX, int32 tileZ) -> CoarseTileSourceU8 {
            auto it = tiled.Tiles.find(TileCoord{tileX, tileZ});
            if (it == tiled.Tiles.end() || !it->second || it->second->LodState == TileLodState::Empty
                || it->second->Splatmap.empty())
                return {};
            return {it->second->Splatmap.data(), it->second->SplatmapWidth, it->second->SplatmapHeight, 4u};
        },
        m_CoarseSplat);
    TerrainColorComposeInputs inputs;
    inputs.Width = kAtlasCoarseFieldDim;
    inputs.Height = kAtlasCoarseFieldDim;
    inputs.OriginX = frame.CornerX();
    inputs.OriginZ = frame.CornerZ();
    inputs.SizeX = extent.WorldSizeX;
    inputs.SizeZ = extent.WorldSizeZ;
    inputs.Splat = {m_CoarseSplat.empty() ? nullptr : m_CoarseSplat.data(), kAtlasCoarseFieldDim,
                    kAtlasCoarseFieldDim, true};
    inputs.Grass = terrainGrassSource;
    inputs.Write = write;
    inputs.Zones = zones;
    FillExactGridAxes(inputs.OriginX, inputs.OriginZ, inputs.SizeX, inputs.SizeZ, frame.ExactCorner(),
                      kAtlasCoarseFieldDim, kAtlasCoarseFieldDim, exactX, exactZ);
    inputs.ExactX = exactX;
    inputs.ExactZ = exactZ;
    ComposeTerrainColorMap(tiled.ColorCoarseMap, inputs);
}

} // namespace GameEngine::TerrainECS
