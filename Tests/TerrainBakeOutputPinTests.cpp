// Pins of the modifier bake output: an evaluator, base noise or splat rule change that moves a
// texel fails here, and the change bumps kTerrainBakeVersion, which seeds every surface page store
// key (TerrainBakeKeyBuilder.h), so stores baked before the change miss.

#include <gtest/gtest.h>

#include "TerrainZoneTexelTestAccess.h"
#include "AssetCore/GUID.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "SplineECS/SplineService.h"
#include "Terrain/Heightfield.h"
#include "Terrain/TerrainTypes.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainZonePayload.h"
#include "TerrainTestHelpers.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <array>
#include <span>
#include <vector>

namespace
{
using namespace GameEngine;
using namespace GameEngine::TerrainECS;

constexpr uint32 kDim = 129;
constexpr float32 kWorldSize = 256.0f;
constexpr float32 kHeightScale = 64.0f;

struct BakeResult
{
    std::vector<float32> Heights;
    std::vector<uint8> Splat;
};

uint64 OutputHash(const BakeResult& bake)
{
    const uint64 heights = Hashing::Fnv1a64(bake.Heights.data(), bake.Heights.size() * sizeof(float32));
    return Hashing::Fnv1a64(bake.Splat.data(), bake.Splat.size(), heights);
}

BakeResult ResultOf(const TerrainData& data)
{
    BakeResult result;
    result.Heights.assign(data.Heightfield.GetRawSamples(),
                          data.Heightfield.GetRawSamples() + data.Heightfield.GetSampleCount());
    result.Splat = data.Splatmap;
    return result;
}

// A kDim x kDim terrain of kWorldSize meters.
TerrainHandle CreatePinTerrain(TerrainService& service)
{
    Terrain::TerrainConfig config{};
    config.HeightmapWidth = kDim;
    config.HeightmapHeight = kDim;
    config.WorldSizeX = kWorldSize;
    config.WorldSizeZ = kWorldSize;
    config.HeightScale = kHeightScale;
    config.LODLevels = 4;
    return service.CreateTerrain(config);
}

// A modifier volume of `shape` centered on world (x, z).
ECS::EntityHandle AddVolume(ECS::World& world, float32 x, float32 z, Components::TerrainVolumeShape shape,
                            float32 radius)
{
    auto e = world.CreateEntity();
    Components::TerrainModifierVolume volume{};
    volume.Shape = shape;
    volume.Radius = radius;
    volume.Falloff = 8.0f;
    world.AddComponentImmediate<Components::TerrainModifierVolume>(e, volume);
    Components::WorldTransform xf{};
    xf.Position.X = x;
    xf.Position.Z = z;
    world.AddComponentImmediate<Components::WorldTransform>(e, xf);
    return e;
}

void AddTerrainEntity(ECS::World& world, TerrainHandle handle, Components::TerrainBaseSource base, const GUID& heightmap)
{
    auto e = world.CreateEntity();
    Components::Terrain terrain{};
    terrain.SizeX = kWorldSize;
    terrain.SizeZ = kWorldSize;
    terrain.HeightScale = kHeightScale;
    terrain.TerrainDataHandle = handle.Index;
    terrain.TerrainDataGeneration = handle.Generation;
    terrain.BaseSource = base;
    if (!heightmap.IsNull())
        terrain.TerrainAssetGuid.Set(heightmap);
    world.AddComponentImmediate<Components::Terrain>(e, terrain);
    world.AddComponentImmediate<Components::WorldTransform>(e, Components::WorldTransform{});
}

// A heightmap base with a flatten, a noise, a masked stamp, a paint layer, surface rules, a
// spline-path flatten and a sculpt zone, through the modifier system's first (full) bake.
BakeResult BakeAuthoredScene()
{
    if (TerrainService::IsInitialized())
        TerrainService::Shutdown();
    TerrainService::Initialize();
    if (SplineECS::SplineService::IsInitialized())
        SplineECS::SplineService::Shutdown();
    SplineECS::SplineService::Initialize();
    auto& svc = TerrainService::Get();

    const GUID heightmapGuid = GUID::Generate();
    const GUID maskGuid = GUID::Generate();
    const GUID payloadGuid = GUID::Generate();
    Terrain::HeightfieldData heightmap(33, 33);
    heightmap.FillWithNoise(3.0f, 1.0f, 4, 99);
    svc.SeedDecodedHeightmapForTests(heightmapGuid, heightmap);
    TerrainZonePayload payload;
    payload.Allocate(ZonePayloadFormat::SculptOffsetR32F, 17, 17);
    for (uint32 i = 0; i < 17u * 17u; ++i)
        TestZoneTexels::Offset(payload, i) = 30.0f * static_cast<float32>(i % 17u) / 16.0f;
    svc.SeedZonePayloadForTests(payloadGuid, payload);

    const TerrainHandle handle = CreatePinTerrain(svc);
    ECS::World world;
    EnableTerrainModifierLifecycleEvents(world);
    AddTerrainEntity(world, handle, Components::TerrainBaseSource::HeightmapAsset, heightmapGuid);
    {
        Components::TerrainFlattenEffect flatten{};
        flatten.TargetHeight = 20.0f;
        world.AddComponentImmediate(AddVolume(world, 30.0f, 40.0f, Components::TerrainVolumeShape::Circle, 25.0f),
                                    flatten);
        Components::TerrainNoiseEffect noise{};
        noise.Amplitude = 5.0f;
        noise.FeatureSize = 32.0f;
        noise.Octaves = 3u;
        world.AddComponentImmediate(AddVolume(world, -50.0f, 10.0f, Components::TerrainVolumeShape::Circle, 25.0f),
                                    noise);
        Components::TerrainStampEffect stamp{};
        stamp.HeightScale = 20.0f;
        stamp.StampAssetGuid.Set(maskGuid);
        world.AddComponentImmediate(AddVolume(world, 60.0f, -60.0f, Components::TerrainVolumeShape::Circle, 25.0f),
                                    stamp);
        Components::TerrainPaintLayerEffect paint{};
        paint.LayerIndex = 1;
        paint.Strength = 0.8f;
        world.AddComponentImmediate(AddVolume(world, -30.0f, -60.0f, Components::TerrainVolumeShape::Circle, 20.0f),
                                    paint);
        Components::TerrainSurfaceRulesEffect rules{};
        rules.RuleCount = 1;
        rules.Rules[0].MaterialSlot = 2;
        rules.Rules[0].Strength = 1.0f;
        rules.Rules[0].ConditionCount = 1;
        rules.Rules[0].Conditions[0].Kind = Components::TerrainRuleConditionKind::HeightMeters;
        rules.Rules[0].Conditions[0].Min = 0.3f * kHeightScale;
        rules.Rules[0].Conditions[0].Max = 0.9f * kHeightScale;
        world.AddComponentImmediate(AddVolume(world, 0.0f, 0.0f, Components::TerrainVolumeShape::Global, 0.0f), rules);
    }
    {
        auto& splines = SplineECS::SplineService::Get();
        const SplineECS::SplineHandle spline = splines.CreateSpline(Spline::SplineType::CatmullRom, false);
        auto* points = splines.GetSplineData(spline);
        for (int i = 0; i < 4; ++i)
            points->AddPoint(Mathematics::Vector3(-100.0f + 60.0f * static_cast<float32>(i), 0.0f,
                                                  80.0f - 20.0f * static_cast<float32>(i)),
                             10.0f);
        splines.RebuildCache(spline);
        auto e = AddVolume(world, 0.0f, 0.0f, Components::TerrainVolumeShape::SplinePath, 0.0f);
        Components::SplineComponent component{};
        component.SplineDataIndex = spline.Index();
        component.SplineDataGeneration = spline.Generation();
        world.AddComponentImmediate<Components::SplineComponent>(e, component);
        Components::TerrainFlattenEffect pathFlatten{};
        pathFlatten.TargetHeight = 12.0f;
        world.AddComponentImmediate(e, pathFlatten);
    }
    {
        auto e = world.CreateEntity();
        Components::TerrainSculptZone zone{};
        zone.ExtentX = 40.0f;
        zone.ExtentZ = 40.0f;
        zone.Priority = 1000.0f;
        zone.PayloadRef.Set(payloadGuid);
        world.AddComponentImmediate<Components::TerrainSculptZone>(e, zone);
        Components::WorldTransform xf{};
        xf.Position.X = 80.0f;
        xf.Position.Z = 60.0f;
        world.AddComponentImmediate<Components::WorldTransform>(e, xf);
    }

    std::vector<float32> mask(16u * 16u);
    for (uint32 i = 0; i < mask.size(); ++i)
        mask[i] = 0.15f + 0.7f * static_cast<float32>(i % 16u) / 15.0f;
    TerrainModifierSystem system;
    system.SeedDecodedStampMaskForTests(maskGuid, mask, 16, 16);
    system.Update(world, 1.0f / 60.0f);

    const BakeResult result = ResultOf(*svc.GetTerrainData(handle));
    SplineECS::SplineService::Shutdown();
    TerrainService::Shutdown();
    return result;
}

// A Flat base with the effect kinds BakeAuthoredScene lacks: a height offset, an eroded noise, a
// ground claim, grass and a paint zone.
BakeResult BakeFlatBaseScene()
{
    if (TerrainService::IsInitialized())
        TerrainService::Shutdown();
    TerrainService::Initialize();
    auto& svc = TerrainService::Get();
    const GUID maskGuid = GUID::Generate();
    TerrainZonePayload mask;
    mask.Allocate(ZonePayloadFormat::PaintMaskR8, 17, 17);
    for (uint32 i = 0; i < 17u * 17u; ++i)
        TestZoneTexels::Mask(mask, i) = static_cast<uint8>((i * 13u) % 256u);
    svc.SeedZonePayloadForTests(maskGuid, mask);

    const TerrainHandle handle = CreatePinTerrain(svc);
    ECS::World world;
    EnableTerrainModifierLifecycleEvents(world);
    AddTerrainEntity(world, handle, Components::TerrainBaseSource::Flat, GUID{});
    {
        Components::TerrainHeightOffsetEffect offset{};
        offset.Offset = 6.0f;
        world.AddComponentImmediate(AddVolume(world, 40.0f, 30.0f, Components::TerrainVolumeShape::Circle, 30.0f),
                                    offset);
        Components::TerrainNoiseEffect eroded{};
        eroded.Amplitude = 8.0f;
        eroded.FeatureSize = 32.0f;
        eroded.ErosionStrength = 0.6f;
        world.AddComponentImmediate(AddVolume(world, -40.0f, -20.0f, Components::TerrainVolumeShape::Circle, 35.0f),
                                    eroded);
        Components::TerrainGroundClaimEffect claim{};
        world.AddComponentImmediate(AddVolume(world, -40.0f, -20.0f, Components::TerrainVolumeShape::Circle, 15.0f),
                                    claim);
        Components::TerrainGrassEffect grass{};
        grass.HeightScale = 0.5f;
        grass.DensityScale = 0.5f;
        world.AddComponentImmediate(AddVolume(world, 0.0f, 60.0f, Components::TerrainVolumeShape::Circle, 20.0f),
                                    grass);

        auto zoneEntity = world.CreateEntity();
        Components::TerrainPaintZone zone{};
        zone.ExtentX = 30.0f;
        zone.ExtentZ = 30.0f;
        zone.LayerIndex = 2;
        zone.PayloadRef.Set(maskGuid);
        world.AddComponentImmediate<Components::TerrainPaintZone>(zoneEntity, zone);
        Components::WorldTransform xf{};
        xf.Position.X = 60.0f;
        xf.Position.Z = -50.0f;
        world.AddComponentImmediate<Components::WorldTransform>(zoneEntity, xf);
    }
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    const BakeResult result = ResultOf(*svc.GetTerrainData(handle));
    TerrainService::Shutdown();
    return result;
}

// The splats of every tile of `tiled`, row by row of tiles.
uint64 TiledSplatHash(const TiledTerrainData& tiled)
{
    uint64 hash = Hashing::kFnv1a64OffsetBasis;
    for (uint32 z = 0; z < tiled.Config.TilesPerAxisZ; ++z)
        for (uint32 x = 0; x < tiled.Config.TilesPerAxisX; ++x)
        {
            const TerrainTileData& tile = *tiled.Tiles.at(TileCoord{static_cast<int32>(x), static_cast<int32>(z)});
            hash = Hashing::Fnv1a64(tile.Splatmap.data(), tile.Splatmap.size(), hash);
        }
    return hash;
}

// A rule row that paints `slot` where the slope is in [min, max] degrees.
void AddSlopeRule(Components::TerrainSurfaceRulesEffect& rules, uint32 slot, float32 min, float32 max, float32 feather)
{
    Components::TerrainSurfaceRule& rule = rules.Rules[rules.RuleCount++];
    rule.MaterialSlot = slot;
    rule.Strength = 1.0f;
    rule.ConditionCount = 1;
    rule.Conditions[0].Kind = Components::TerrainRuleConditionKind::SlopeDegrees;
    rule.Conditions[0].Min = min;
    rule.Conditions[0].Max = max;
    rule.Conditions[0].Feather = feather;
}

// Four rule rows of slope and height that overlap and leave texels to the remainder.
Components::TerrainSurfaceRulesEffect TiledSceneRules()
{
    Components::TerrainSurfaceRulesEffect rules{};
    AddSlopeRule(rules, 0, 0.0f, 16.0f, 10.0f);
    AddSlopeRule(rules, 2, 18.0f, 27.0f, 6.0f);
    AddSlopeRule(rules, 1, 30.0f, 90.0f, 9.0f);
    AddSlopeRule(rules, 3, 0.0f, 25.0f, 8.0f);
    rules.Rules[3].ConditionCount = 2;
    rules.Rules[3].Conditions[1].Kind = Components::TerrainRuleConditionKind::HeightMeters;
    rules.Rules[3].Conditions[1].Min = 0.6f * kHeightScale;
    rules.Rules[3].Conditions[1].Max = kHeightScale;
    rules.Rules[3].Conditions[1].Feather = 0.15f * kHeightScale;
    return rules;
}

void AddTiledTerrainEntity(ECS::World& world, TiledTerrainHandle handle, const TiledTerrainConfig& config)
{
    auto e = world.CreateEntity();
    Components::Terrain terrain{};
    terrain.SizeX = config.WorldSizeX;
    terrain.SizeZ = config.WorldSizeZ;
    terrain.HeightScale = kHeightScale;
    terrain.TiledTerrainHandle = handle.Index;
    terrain.TiledTerrainGeneration = handle.Generation;
    world.AddComponentImmediate<Components::Terrain>(e, terrain);
    world.AddComponentImmediate<Components::WorldTransform>(
        e, TerrainTests::TransformOfATerrainWithItsCornerAt(handle, terrain));
}

// The splat hash after each bake of BakeTiledRulesScene, and the texels of the last region splat pass
// after it.
struct TiledRulesBakes
{
    std::array<uint64, 4> Splats{};
    std::array<uint64, 4> RegionSplatTexels{};
};

// The splat of 2 x 2 tiles of 1025 samples at `samplesPerMeter` on `workers` workers: a global volume with four
// rows, a local rule area on the corner of the four tiles and a flatten beside a seam. One hash after each of the
// first bake, a move of the flatten across the seam, an edit of the global volume and an edit of the local area.
TiledRulesBakes BakeTiledRulesScene(float32 samplesPerMeter, uint32 workers)
{
    if (TerrainService::IsInitialized())
        TerrainService::Shutdown();
    TerrainService::Initialize();
    auto& svc = TerrainService::Get();
    // The scene's places are authored for 1024 m at 2 samples per meter.
    const float32 scale = 2.0f / samplesPerMeter;
    TiledTerrainConfig config{};
    config.Base = TerrainTests::GeneratedNoiseBase();
    config.WorldSizeX = 1024.0f * scale;
    config.WorldSizeZ = 1024.0f * scale;
    config.HeightScale = kHeightScale;
    config.SamplesPerMeter = samplesPerMeter;
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(config);
    TiledTerrainData& tiled = *svc.GetTiledTerrainData(handle);
    for (uint32 z = 0; z < tiled.Config.TilesPerAxisZ; ++z)
        for (uint32 x = 0; x < tiled.Config.TilesPerAxisX; ++x)
            svc.LoadTile(handle, TileCoord{static_cast<int32>(x), static_cast<int32>(z)})->LodState =
                TileLodState::Full;

    JobSystem::WorkStealingThreadPool pool(workers);
    ECS::World world;
    world.SetJobSystem(&pool);
    EnableTerrainModifierLifecycleEvents(world);
    AddTiledTerrainEntity(world, handle, config);
    const ECS::EntityHandle global = AddVolume(world, 0.0f, 0.0f, Components::TerrainVolumeShape::Global, 0.0f);
    world.AddComponentImmediate(global, TiledSceneRules());
    Components::TerrainSurfaceRulesEffect areaRules{};
    AddSlopeRule(areaRules, 2, 8.0f, 20.0f, 4.0f);
    const ECS::EntityHandle area =
        AddVolume(world, 512.0f * scale, 512.0f * scale, Components::TerrainVolumeShape::Circle, 40.0f * scale);
    world.AddComponentImmediate(area, areaRules);
    Components::TerrainFlattenEffect flatten{};
    flatten.TargetHeight = 30.0f;
    const ECS::EntityHandle dab =
        AddVolume(world, 500.0f * scale, 300.0f * scale, Components::TerrainVolumeShape::Circle, 10.0f * scale);
    world.AddComponentImmediate(dab, flatten);

    TerrainModifierSystem system;
    TiledRulesBakes bakes;
    system.Update(world, 1.0f / 60.0f);
    bakes.Splats[0] = TiledSplatHash(tiled);
    bakes.RegionSplatTexels[0] = system.GetLastSplatBakeCountsForTests().Texels;
    world.GetComponentForWrite<Components::WorldTransform>(dab)->Position.X = 524.0f * scale;
    system.Update(world, 1.0f / 60.0f);
    bakes.Splats[1] = TiledSplatHash(tiled);
    bakes.RegionSplatTexels[1] = system.GetLastSplatBakeCountsForTests().Texels;
    world.GetComponentForWrite<Components::TerrainModifierVolume>(global)->Falloff = 9.0f;
    system.Update(world, 1.0f / 60.0f);
    bakes.Splats[2] = TiledSplatHash(tiled);
    bakes.RegionSplatTexels[2] = system.GetLastSplatBakeCountsForTests().Texels;
    world.GetComponentForWrite<Components::TerrainModifierVolume>(area)->Radius = 44.0f * scale;
    system.Update(world, 1.0f / 60.0f);
    bakes.Splats[3] = TiledSplatHash(tiled);
    bakes.RegionSplatTexels[3] = system.GetLastSplatBakeCountsForTests().Texels;
    TerrainService::Shutdown();
    return bakes;
}

// The tile grid of a neighbor scene: `TilesX` x `TilesZ` square tiles of `TileWorld` meters.
struct NeighborSceneGrid
{
    uint32 TilesX = 0;
    uint32 TilesZ = 0;
    float32 TileWorld = 0.0f;
    float32 SamplesPerMeter = 0.0f;
    uint32 PatchGridSize = Terrain::kDefaultGridSize;
};

// The splat hash of every tile after an edit of the global rules volume, and the texels that edit baked.
struct NeighborSceneBake
{
    uint64 Splats = 0;
    uint64 Texels = 0;
};

// The rows of TiledSceneRules and a flatten of radius half a tile at the center, whose slope reaches the seams
// of a middle tile. After the first bake the tiles of `coarse` leave full detail with zero heights, so a
// bake that reads them differs.
NeighborSceneBake BakeBesideCoarseTiles(const NeighborSceneGrid& grid, std::span<const TileCoord> coarse)
{
    if (TerrainService::IsInitialized())
        TerrainService::Shutdown();
    TerrainService::Initialize();
    auto& svc = TerrainService::Get();
    TiledTerrainConfig config{};
    config.Base = TerrainTests::GeneratedNoiseBase();
    config.WorldSizeX = static_cast<float32>(grid.TilesX) * grid.TileWorld;
    config.WorldSizeZ = static_cast<float32>(grid.TilesZ) * grid.TileWorld;
    config.HeightScale = kHeightScale;
    config.SamplesPerMeter = grid.SamplesPerMeter;
    config.PatchGridSize = grid.PatchGridSize;
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(config);
    TiledTerrainData& tiled = *svc.GetTiledTerrainData(handle);
    EXPECT_EQ(tiled.Config.TilesPerAxisX, grid.TilesX);
    EXPECT_EQ(tiled.Config.TilesPerAxisZ, grid.TilesZ);
    for (uint32 z = 0; z < tiled.Config.TilesPerAxisZ; ++z)
        for (uint32 x = 0; x < tiled.Config.TilesPerAxisX; ++x)
            svc.LoadTile(handle, TileCoord{static_cast<int32>(x), static_cast<int32>(z)})->LodState =
                TileLodState::Full;

    JobSystem::WorkStealingThreadPool pool(4u);
    ECS::World world;
    world.SetJobSystem(&pool);
    EnableTerrainModifierLifecycleEvents(world);
    AddTiledTerrainEntity(world, handle, config);
    const ECS::EntityHandle global = AddVolume(world, 0.0f, 0.0f, Components::TerrainVolumeShape::Global, 0.0f);
    world.AddComponentImmediate(global, TiledSceneRules());
    Components::TerrainFlattenEffect flatten{};
    flatten.TargetHeight = 30.0f;
    world.AddComponentImmediate(AddVolume(world, 0.5f * config.WorldSizeX, 0.5f * config.WorldSizeZ,
                                          Components::TerrainVolumeShape::Circle, 0.5f * grid.TileWorld),
                                flatten);

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    for (const TileCoord& coord : coarse)
    {
        TerrainTileData& tile = *tiled.Tiles.at(coord);
        tile.LodState = TileLodState::Coarse;
        std::fill_n(tile.WritableHeightfield().GetMutableSamples(), tile.Heightfield().GetSampleCount(), 0.0f);
    }
    world.GetComponentForWrite<Components::TerrainModifierVolume>(global)->Falloff = 9.0f;
    system.Update(world, 1.0f / 60.0f);
    const NeighborSceneBake bake{TiledSplatHash(tiled), system.GetLastSplatBakeCountsForTests().Texels};
    TerrainService::Shutdown();
    return bake;
}

// Expects `bake` to hold `pinnedSplats` and the texels of `fullTiles` tiles of `grid`.
void ExpectNeighborScenePinned(const NeighborSceneBake& bake, uint64 pinnedSplats, const NeighborSceneGrid& grid,
                               uint32 fullTiles)
{
    const uint64 tileSamples = static_cast<uint64>(Terrain::TerrainConfig::FromSamplesPerMeter(
                                                       grid.TileWorld, grid.TileWorld, kHeightScale,
                                                       grid.SamplesPerMeter, grid.PatchGridSize)
                                                       .HeightmapWidth);
    EXPECT_EQ(bake.Texels, fullTiles * tileSamples * tileSamples) << "the edit did not bake every full tile";
    EXPECT_EQ(bake.Splats, pinnedSplats) << std::hex << "the splat changed (now 0x" << bake.Splats
                                         << "): bump kTerrainBakeVersion, then pin the new value";
}

} // namespace

// When a pin fails on purpose, bump kTerrainBakeVersion and take the new value from the failure
// message.
TEST(TerrainBakeOutputPin, TheAuthoredBakeOutputIsPinnedToTheBakeVersion)
{
    constexpr uint64 kPinnedOutput = 0x59d393cc01141e67ull;
    const uint64 output = OutputHash(BakeAuthoredScene());
    EXPECT_EQ(output, kPinnedOutput) << std::hex << "the bake output changed (now 0x" << output
                                     << "): bump kTerrainBakeVersion, then pin the new value";
}

TEST(TerrainBakeOutputPin, TheFlatBaseBakeOutputIsPinnedToTheBakeVersion)
{
    // One value on every platform: the eroded noise takes its sin, cos and pow from Math (Transcendental.h).
    constexpr uint64 kPinnedOutput = 0x2de8266dd2b90ad8ull;
    const uint64 output = OutputHash(BakeFlatBaseScene());
    EXPECT_EQ(output, kPinnedOutput) << std::hex << "the flat-base bake output changed (now 0x" << output
                                     << "): bump kTerrainBakeVersion, then pin the new value";
}

TEST(TerrainBakeOutputPin, TheTiledRulesSplatIsPinnedToTheBakeVersion)
{
    constexpr std::array<uint64, 4> kPinnedSplats{0x1222cc8782cd277full, 0x98acb4b6aee56119ull,
                                                  0x58980f3232ffedb9ull, 0x1a435c451a7d484full};
    const std::array<uint64, 4> splats = BakeTiledRulesScene(2.0f, 4u).Splats;
    for (std::size_t i = 0; i < splats.size(); ++i)
        EXPECT_EQ(splats[i], kPinnedSplats[i]) << std::hex << "the splat after bake " << i << " changed (now 0x"
                                               << splats[i] << "): bump kTerrainBakeVersion, then pin the new value";
}

// The scene of TheTiledRulesSplatIsPinnedToTheBakeVersion at 16 samples per meter, where the border box
// reaches 16 samples, on 4 workers and on 2: the bytes do not depend on the pool.
TEST(TerrainBakeOutputPin, TheTiledRulesSplatAt16SamplesPerMeterIsPinnedToTheBakeVersion)
{
    constexpr std::array<uint64, 4> kPinnedSplats{0x261f2c62d2545109ull, 0x010231f4254009d3ull,
                                                  0x010231f4254009d3ull, 0xcfbcead273684f2full};
    for (const uint32 workers : {4u, 2u})
    {
        SCOPED_TRACE(workers);
        const TiledRulesBakes bakes = BakeTiledRulesScene(16.0f, workers);
        EXPECT_EQ(bakes.RegionSplatTexels[2], 4u * 1025u * 1025u) << "the edit of the global volume bakes every tile";
        const std::array<uint64, 4>& splats = bakes.Splats;
        for (std::size_t i = 0; i < splats.size(); ++i)
            EXPECT_EQ(splats[i], kPinnedSplats[i]) << std::hex << "the splat after bake " << i << " changed (now 0x"
                                                   << splats[i] << "): bump kTerrainBakeVersion, then pin the new value";
    }
}

// Three tiles in a row, the last coarse: the ring of tile (1, 0) has a full neighbor on one side and a
// coarse one on the other.
TEST(TerrainBakeOutputPin, TheSplatBesideAFullAndACoarseNeighborIsPinned)
{
    constexpr uint64 kPinnedSplats = 0x22c555c9af85054cull;
    const NeighborSceneGrid grid{.TilesX = 3u, .TilesZ = 1u, .TileWorld = 64.0f, .SamplesPerMeter = 2.0f};
    const std::array<TileCoord, 1> coarse{TileCoord{2, 0}};
    ExpectNeighborScenePinned(BakeBesideCoarseTiles(grid, coarse), kPinnedSplats, grid, /*fullTiles*/ 2u);
}

// Of 2 x 2 tiles, the one on the diagonal of tile (0, 0) is coarse: the corner of each ring past it.
TEST(TerrainBakeOutputPin, TheSplatBesideACoarseDiagonalNeighborIsPinned)
{
    constexpr uint64 kPinnedSplats = 0x0648a1132c94796full;
    // A square terrain has tiles of the largest size: 1025 samples.
    const NeighborSceneGrid grid{.TilesX = 2u, .TilesZ = 2u, .TileWorld = 512.0f, .SamplesPerMeter = 2.0f};
    const std::array<TileCoord, 1> coarse{TileCoord{1, 1}};
    ExpectNeighborScenePinned(BakeBesideCoarseTiles(grid, coarse), kPinnedSplats, grid, /*fullTiles*/ 3u);
}

// Tiles of 1 m at 8 samples per meter have 8 intervals, and the box reaches 8 samples: a tile's ring
// crosses its neighbor into the tile past it.
TEST(TerrainBakeOutputPin, TheSplatOfTilesNarrowerThanTheRingIsPinned)
{
    constexpr uint64 kPinnedSplats = 0x57bab991b5e35385ull;
    const NeighborSceneGrid grid{
        .TilesX = 8u, .TilesZ = 1u, .TileWorld = 1.0f, .SamplesPerMeter = 8.0f, .PatchGridSize = Terrain::kMinPatchSize};
    ExpectNeighborScenePinned(BakeBesideCoarseTiles(grid, {}), kPinnedSplats, grid, /*fullTiles*/ 8u);
}
