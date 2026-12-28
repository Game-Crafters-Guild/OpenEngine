// The streamed-tile height bake and the route query it spends its time in: the segment grid gives
// the scan's answer bit for bit, and the arrival bake's bytes are pinned for a scene with a route,
// a polygon area and noise across a tile border.

#include <gtest/gtest.h>

#include "TerrainTestHelpers.h"

#include "Components/Spline/SplineComponent.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Memory/Testing/ScopedAllocationFault.h"
#include "Spline/SplineData.h"
#include "SplineECS/SplineService.h"
#include "Terrain/Heightfield.h"
#include "TerrainECS/DirtyRegionLog.h"
#include "TerrainECS/TerrainHeightFunction/ITerrainHeightFunction.h"
#include "TerrainECS/TerrainHeightFunction/RevocableTerrainHeightFunction.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainRoutePolyline.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainZonePayload.h"
#include "TerrainECS/TileCompose.h"
#include "TerrainECS/TileStreamingManager.h"
#include "CameraTeleportWindow.h"
#include "CoarseTileStandInSplat.h"
#include "TerrainModifierSystemTestAccess.h"
#include "TerrainRowBands.h" // TerrainECS/Source: kBakeBandRows
#include "EngineLogCapture.h"
#include "Types/Fnv1a.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace
{
using namespace GameEngine;
using namespace GameEngine::TerrainECS;

// The side of a tile of the pinned scene. AuthorScene's positions are written for it.
constexpr float32 kTileWorld = 1024.0f;
// The side of a tile of a scene whose bytes no test pins, at one sample a meter. Its splat arrives over several
// frames, and its bakes split into row bands.
constexpr float32 kSceneTileWorld = 512.0f;
constexpr uint32 kSceneTileSamples = static_cast<uint32>(kSceneTileWorld) + 1u;
static_assert(kSceneTileSamples > TerrainModifierSystem::kArrivalSplatRowsPerFrame);
static_assert(static_cast<uint64>(kSceneTileSamples) * kSceneTileSamples >= kParallelBakeMinTexels);
constexpr float32 kHeightScale = 64.0f;
constexpr float32 kRouteRadius = 4.0f;
constexpr float32 kStationSpacing = 0.5f;

// A road that winds and turns back on itself, so segments far apart in index lie
// near each other in XZ. Crosses the border between tiles 0 and 1 at X = kTileWorld.
const std::vector<Mathematics::Vector3> kRoutePoints = {
    {760.0f, 4.0f, 300.0f},  {900.0f, 9.0f, 380.0f},  {1060.0f, 15.0f, 340.0f},
    {1180.0f, 12.0f, 420.0f}, {1090.0f, 7.0f, 470.0f}, {960.0f, 3.0f, 430.0f},
};

// A closed area in tile 1.
const std::vector<Mathematics::Vector3> kAreaPoints = {
    {1500.0f, 0.0f, 560.0f}, {1620.0f, 0.0f, 590.0f}, {1600.0f, 0.0f, 700.0f}, {1480.0f, 0.0f, 660.0f},
};

SplineECS::SplineHandle MakeSpline(const std::vector<Mathematics::Vector3>& points, bool closed)
{
    auto& svc = SplineECS::SplineService::Get();
    const SplineECS::SplineHandle handle = svc.CreateSpline(Spline::SplineType::CatmullRom, closed);
    auto* data = svc.GetSplineData(handle);
    for (const auto& p : points)
        data->AddPoint(p, kRouteRadius);
    svc.RebuildCache(handle);
    return handle;
}

ECS::EntityHandle AddSplineVolume(ECS::World& world, const std::vector<Mathematics::Vector3>& points, bool closed,
                                  Components::TerrainVolumeShape shape, float32 falloff, float32 priority)
{
    const SplineECS::SplineHandle handle = MakeSpline(points, closed);
    auto e = world.CreateEntity();
    Components::SplineComponent comp{};
    comp.SplineDataIndex = handle.Index();
    comp.SplineDataGeneration = handle.Generation();
    world.AddComponentImmediate<Components::SplineComponent>(e, comp);
    world.AddComponentImmediate<Components::WorldTransform>(e, Components::WorldTransform{});
    Components::TerrainModifierVolume volume{};
    volume.Shape = shape;
    volume.Falloff = falloff;
    volume.Priority = priority;
    volume.StationSpacing = kStationSpacing;
    world.AddComponentImmediate<Components::TerrainModifierVolume>(e, volume);
    return e;
}

// The entities of the authored scene that a test edits.
struct AuthoredScene
{
    ECS::EntityHandle Area;
    ECS::EntityHandle Noise;
};

std::vector<Mathematics::Vector3> ScaledInXZ(std::vector<Mathematics::Vector3> points, float32 scale)
{
    for (Mathematics::Vector3& point : points)
    {
        point.x *= scale;
        point.z *= scale;
    }
    return points;
}

// The entity of the terrain at `handle`, and its modifiers. Their XZ positions and the noise circle scale with the
// terrain's tile side, so they reach the same tiles at each size.
AuthoredScene AuthorScene(ECS::World& world, TiledTerrainHandle handle)
{
    const TiledTerrainConfig& config = TerrainService::Get().GetTiledTerrainData(handle)->Config;
    const float32 scale = config.TileWorldSize / kTileWorld;
    auto terrainEntity = world.CreateEntity();
    Components::Terrain terrain{};
    terrain.SizeX = config.WorldSizeX;
    terrain.SizeZ = config.WorldSizeZ;
    terrain.HeightScale = kHeightScale;
    terrain.TiledTerrainHandle = handle.Index;
    terrain.TiledTerrainGeneration = handle.Generation;
    world.AddComponentImmediate<Components::Terrain>(terrainEntity, terrain);
    world.AddComponentImmediate<Components::WorldTransform>(
        terrainEntity, TerrainTests::TransformOfATerrainWithItsCornerAt(handle, terrain));

    // The route: a pooled flatten that grades to the route's own heights.
    const auto road = AddSplineVolume(world, ScaledInXZ(kRoutePoints, scale), false,
                                      Components::TerrainVolumeShape::SplinePath, 10.0f, 10.0f);
    Components::TerrainFlattenEffect roadFlatten{};
    roadFlatten.Blend = Components::TerrainModifierBlend::Average;
    roadFlatten.UseVolumeHeight = true;
    world.AddComponentImmediate(road, roadFlatten);

    // The polygon area.
    const auto area = AddSplineVolume(world, ScaledInXZ(kAreaPoints, scale), true,
                                      Components::TerrainVolumeShape::SplineArea, 12.0f, 20.0f);
    Components::TerrainFlattenEffect areaFlatten{};
    areaFlatten.TargetHeight = 6.0f;
    world.AddComponentImmediate(area, areaFlatten);

    // Noise on a circle across the tile border.
    auto noiseEntity = world.CreateEntity();
    Components::TerrainModifierVolume noiseVolume{};
    noiseVolume.Shape = Components::TerrainVolumeShape::Circle;
    noiseVolume.Radius = 90.0f * scale;
    noiseVolume.Falloff = 20.0f * scale;
    noiseVolume.Priority = 5.0f;
    world.AddComponentImmediate<Components::TerrainModifierVolume>(noiseEntity, noiseVolume);
    Components::WorldTransform noiseTransform{};
    noiseTransform.Position.X = 1020.0f * scale;
    noiseTransform.Position.Z = 600.0f * scale;
    world.AddComponentImmediate<Components::WorldTransform>(noiseEntity, noiseTransform);
    Components::TerrainNoiseEffect noise{};
    noise.Amplitude = 5.0f;
    noise.FeatureSize = 128.0f;
    noise.Octaves = 3u;
    world.AddComponentImmediate(noiseEntity, noise);
    return AuthoredScene{area, noiseEntity};
}

// Streams tile `coord` in as Full with every sample at zero, not at the base noise. The arrival
// bake writes every sample, so a row it skips keeps zero and changes the pinned bytes.
void StreamInFullTile(TerrainService& svc, TiledTerrainHandle handle, TileCoord coord)
{
    const auto& tileConfig = svc.GetTiledTerrainData(handle)->Config.TileConfig;
    svc.CreateEmptyTile(handle, coord);
    Terrain::HeightfieldData heightfield;
    heightfield.Resize(tileConfig.HeightmapWidth, tileConfig.HeightmapHeight, 0.0f);
    svc.SetTileHeightfield(handle, coord, std::move(heightfield), 0.0f, 0.0f);
}

struct StreamedBake
{
    uint64 Tile0Hash = 0;
    uint64 Tile1Hash = 0;
    uint32 ArrivalHeightBands = 0;
};

uint64 HeightHash(const TerrainTileData& tile)
{
    return Hashing::Fnv1a64(tile.Heightfield().GetRawSamples(), tile.Heightfield().GetSampleCount() * sizeof(float32));
}

// Tile 0 resident and fully baked; then tile 1 streams in and takes the arrival bake.
StreamedBake BakeStreamedScene(JobSystem::WorkStealingThreadPool* pool)
{
    if (TerrainService::IsInitialized())
        TerrainService::Shutdown();
    TerrainService::Initialize();
    if (SplineECS::SplineService::IsInitialized())
        SplineECS::SplineService::Shutdown();
    SplineECS::SplineService::Initialize();
    auto& svc = TerrainService::Get();

    TiledTerrainConfig config{};
    config.Base = TerrainTests::GeneratedNoiseBase();
    config.WorldSizeX = 2.0f * kTileWorld;
    config.WorldSizeZ = kTileWorld;
    config.HeightScale = kHeightScale;
    config.SamplesPerMeter = 1.0f;
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(config);
    auto* tiled = svc.GetTiledTerrainData(handle);
    svc.LoadTile(handle, TileCoord{0, 0})->LodState = TileLodState::Full;

    ECS::World world;
    world.SetJobSystem(pool);
    EnableTerrainModifierLifecycleEvents(world);
    AuthorScene(world, handle);

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    StreamInFullTile(svc, handle, TileCoord{1, 0});
    const TerrainTileData& arrival = *tiled->Tiles.at(TileCoord{1, 0});
    const uint32 maxFrames = arrival.Heightfield().GetHeight() / TerrainModifierSystem::kArrivalSplatRowsPerFrame + 4u;
    for (uint32 frame = 0; frame < maxFrames && !arrival.ModifiersApplied; ++frame)
        system.Update(world, 1.0f / 60.0f);

    StreamedBake result;
    EXPECT_TRUE(arrival.ModifiersApplied) << "the arrival bake must finish within the row budget's frames";
    result.Tile0Hash = HeightHash(*tiled->Tiles.at(TileCoord{0, 0}));
    result.Tile1Hash = HeightHash(arrival);
    result.ArrivalHeightBands = system.GetLastArrivalHeightBandCountForTests();

    SplineECS::SplineService::Shutdown();
    TerrainService::Shutdown();
    return result;
}

// How a batched load treats the gather while tiles stream in.
enum class StreamingGather
{
    AsTheGateDecides,
    // Each streaming frame writes the noise effect with its own values, so the gate gathers again.
    EveryFrame,
};

// Whether the area's spline moves in the frame the second batch streams in.
enum class SplineEdit
{
    None,
    WithSecondBatch,
};

struct BatchedLoad
{
    // Tiles (0,0), (1,0), (0,1), (1,1).
    std::vector<uint64> TileHashes;
    uint64 GathersWhileStreaming = 0;
    uint32 StreamingFrames = 0;
};

void TickAndSwap(ECS::World& world, TerrainModifierSystem& system)
{
    system.Update(world, 1.0f / 60.0f);
    world.SwapLifecycleEvents();
}

bool AllModifiersApplied(const TiledTerrainData& tiled, const std::vector<TileCoord>& coords)
{
    for (const TileCoord coord : coords)
    {
        if (!tiled.Tiles.at(coord)->ModifiersApplied)
            return false;
    }
    return true;
}

// A 2x2-tile terrain: tile (0,0) resident at the first update, (1,0) streams in, then (0,1) and (1,1).
// A second noise circle sits on the corner of all four tiles, so each batch has modifier work.
BatchedLoad LoadInBatches(StreamingGather mode, SplineEdit splineEdit)
{
    if (TerrainService::IsInitialized())
        TerrainService::Shutdown();
    TerrainService::Initialize();
    if (SplineECS::SplineService::IsInitialized())
        SplineECS::SplineService::Shutdown();
    SplineECS::SplineService::Initialize();
    auto& svc = TerrainService::Get();

    TiledTerrainConfig config{};
    config.Base = TerrainTests::GeneratedNoiseBase();
    config.WorldSizeX = 2.0f * kTileWorld;
    config.WorldSizeZ = 2.0f * kTileWorld;
    config.HeightScale = kHeightScale;
    config.SamplesPerMeter = 1.0f;
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(config);
    auto* tiled = svc.GetTiledTerrainData(handle);
    svc.LoadTile(handle, TileCoord{0, 0})->LodState = TileLodState::Full;

    ECS::World world;
    EnableTerrainModifierLifecycleEvents(world);
    const AuthoredScene scene = AuthorScene(world, handle);
    auto corner = world.CreateEntity();
    Components::TerrainModifierVolume cornerVolume{};
    cornerVolume.Shape = Components::TerrainVolumeShape::Circle;
    cornerVolume.Radius = 80.0f;
    cornerVolume.Falloff = 20.0f;
    world.AddComponentImmediate<Components::TerrainModifierVolume>(corner, cornerVolume);
    Components::WorldTransform cornerTransform{};
    cornerTransform.Position.X = 1000.0f;
    cornerTransform.Position.Z = 1040.0f;
    world.AddComponentImmediate<Components::WorldTransform>(corner, cornerTransform);
    Components::TerrainNoiseEffect cornerNoise{};
    cornerNoise.Amplitude = 4.0f;
    cornerNoise.FeatureSize = 170.0f;
    cornerNoise.Octaves = 2u;
    world.AddComponentImmediate(corner, cornerNoise);

    // The first ticks gather the authored set and consume its lifecycle events.
    TerrainModifierSystem system;
    for (int frame = 0; frame < 6; ++frame)
        TickAndSwap(world, system);
    BatchedLoad result;

    const uint64 beforeStreaming = TerrainModifierSystem::GetGatherCount();
    const std::vector<std::vector<TileCoord>> batches = {{TileCoord{1, 0}}, {TileCoord{0, 1}, TileCoord{1, 1}}};
    for (std::size_t batch = 0; batch < batches.size(); ++batch)
    {
        for (const TileCoord coord : batches[batch])
            StreamInFullTile(svc, handle, coord);
        if (splineEdit == SplineEdit::WithSecondBatch && batch == 1)
        {
            const auto* splineComp = world.GetComponent<Components::SplineComponent>(scene.Area);
            const SplineECS::SplineHandle area(splineComp->SplineDataIndex, splineComp->SplineDataGeneration);
            // The area moves across Z = 1024 into tile (1,1), which streams in with this batch.
            for (auto& point : SplineECS::SplineService::Get().GetSplineData(area)->Points)
                point.Position.z += 420.0f;
            SplineECS::SplineService::Get().RebuildCache(area);
        }
        const uint32 tileFrames = static_cast<uint32>(kTileWorld) / TerrainModifierSystem::kArrivalSplatRowsPerFrame + 4u;
        const uint32 maxFrames = 4u * tileFrames;
        for (uint32 frame = 0; frame < maxFrames && !AllModifiersApplied(*tiled, batches[batch]); ++frame)
        {
            if (mode == StreamingGather::EveryFrame)
                world.GetComponentForWrite<Components::TerrainNoiseEffect>(scene.Noise);
            TickAndSwap(world, system);
            ++result.StreamingFrames;
        }
        EXPECT_TRUE(AllModifiersApplied(*tiled, batches[batch]))
            << "batch " << batch << " must finish its bake within the row budget's frames";
    }
    result.GathersWhileStreaming = TerrainModifierSystem::GetGatherCount() - beforeStreaming;

    for (const TileCoord coord : {TileCoord{0, 0}, TileCoord{1, 0}, TileCoord{0, 1}, TileCoord{1, 1}})
        result.TileHashes.push_back(HeightHash(*tiled->Tiles.at(coord)));

    SplineECS::SplineService::Shutdown();
    TerrainService::Shutdown();
    return result;
}

// The bytes of the scene's heights as the station scan bakes them.
constexpr uint64 kPinnedTile0Hash = 6702989984608946326ull;
constexpr uint64 kPinnedTile1Hash = 14377725904230279024ull;
constexpr float32 kRouteFalloff = 10.0f;

RoutePolyline BuildFixtureRoute()
{
    SplineECS::SplineService::Initialize();
    const SplineECS::SplineHandle handle = MakeSpline(kRoutePoints, false);
    RoutePolyline polyline;
    BuildRoutePolyline(*SplineECS::SplineService::Get().GetSplineData(handle), kStationSpacing, kRouteFalloff,
                       polyline);
    SplineECS::SplineService::Shutdown();
    return polyline;
}

// The same stations with no segment grid: the query scans every segment.
RoutePolyline WithoutGrid(const RoutePolyline& polyline)
{
    RoutePolyline scanned = polyline;
    scanned.SegmentGrid = RouteSegmentGrid{};
    return scanned;
}

bool SameBits(const RouteSample& a, const RouteSample& b)
{
    return std::memcmp(&a.Distance, &b.Distance, sizeof(float32)) == 0 &&
           std::memcmp(&a.Height, &b.Height, sizeof(float32)) == 0 &&
           std::memcmp(&a.HalfWidth, &b.HalfWidth, sizeof(float32)) == 0;
}

uint64 HashSample(const RouteSample& sample, uint64 seed)
{
    const float32 values[3] = {sample.Distance, sample.Height, sample.HalfWidth};
    return Hashing::Fnv1a64(values, sizeof(values), seed);
}

} // namespace

// Every sample of a lattice over the route's footprint, the grid's cell borders and points far
// outside: the grid's answer has the scan's bits.
TEST(TerrainRouteSegmentGrid, TheGridGivesTheScansAnswerOnEverySample)
{
    if (SplineECS::SplineService::IsInitialized())
        SplineECS::SplineService::Shutdown();
    const RoutePolyline polyline = BuildFixtureRoute();
    ASSERT_GT(polyline.Stations.size(), 1000u);
    const RouteSegmentGrid& grid = polyline.SegmentGrid;
    ASSERT_GT(grid.CellsX * grid.CellsZ, 1u) << "a one-cell grid would not test the ring search";
    const RoutePolyline reference = WithoutGrid(polyline);

    std::vector<std::pair<float32, float32>> queries;
    for (float32 z = 250.0f; z <= 520.0f; z += 1.25f)
        for (float32 x = 700.0f; x <= 1240.0f; x += 1.25f)
            queries.emplace_back(x, z);
    for (uint32 i = 0; i <= grid.CellsX; ++i)
        for (uint32 k = 0; k <= grid.CellsZ; ++k)
            queries.emplace_back(grid.OriginX + static_cast<float32>(i) * grid.CellSize,
                                 grid.OriginZ + static_cast<float32>(k) * grid.CellSize);
    queries.emplace_back(-5000.0f, 300.0f);
    queries.emplace_back(4000.0f, -2500.0f);

    uint64 scanHash = Hashing::kFnv1a64OffsetBasis;
    uint64 gridHash = Hashing::kFnv1a64OffsetBasis;
    uint32 mismatches = 0;
    const auto scanStart = std::chrono::steady_clock::now();
    std::vector<RouteSample> scanned;
    scanned.reserve(queries.size());
    for (const auto& [x, z] : queries)
        scanned.push_back(ClosestStationXZ(reference, x, z));
    const auto gridStart = std::chrono::steady_clock::now();
    std::vector<RouteSample> gridded;
    gridded.reserve(queries.size());
    for (const auto& [x, z] : queries)
        gridded.push_back(ClosestStationXZ(polyline, x, z));
    const auto gridEnd = std::chrono::steady_clock::now();

    for (std::size_t i = 0; i < queries.size(); ++i)
    {
        scanHash = HashSample(scanned[i], scanHash);
        gridHash = HashSample(gridded[i], gridHash);
        if (!SameBits(scanned[i], gridded[i]) && ++mismatches <= 5u)
            ADD_FAILURE() << "query (" << queries[i].first << ", " << queries[i].second << "): scan distance "
                          << scanned[i].Distance << " height " << scanned[i].Height << ", grid distance "
                          << gridded[i].Distance << " height " << gridded[i].Height;
    }
    EXPECT_EQ(mismatches, 0u);
    EXPECT_EQ(gridHash, scanHash);

    // The bake queries only the swept band: time that subset on its own.
    std::vector<std::pair<float32, float32>> band;
    for (std::size_t i = 0; i < queries.size(); ++i)
        if (scanned[i].Distance <= kRouteRadius + kRouteFalloff)
            band.push_back(queries[i]);
    float32 sink = 0.0f;
    const auto bandScanStart = std::chrono::steady_clock::now();
    for (const auto& [x, z] : band)
        sink += ClosestStationXZ(reference, x, z).Height;
    const auto bandGridStart = std::chrono::steady_clock::now();
    for (const auto& [x, z] : band)
        sink -= ClosestStationXZ(polyline, x, z).Height;
    const auto bandGridEnd = std::chrono::steady_clock::now();
    RecordProperty("BandHeightResidual", std::to_string(sink));

    using Ms = std::chrono::duration<double, std::milli>;
    RecordProperty("BandQueries", static_cast<int>(band.size()));
    RecordProperty("BandScanMs", std::to_string(Ms(bandGridStart - bandScanStart).count()));
    RecordProperty("BandGridMs", std::to_string(Ms(bandGridEnd - bandGridStart).count()));
    RecordProperty("Queries", static_cast<int>(queries.size()));
    RecordProperty("Segments", static_cast<int>(polyline.Stations.size() - 1u));
    RecordProperty("ScanMs", std::to_string(Ms(gridStart - scanStart).count()));
    RecordProperty("GridMs", std::to_string(Ms(gridEnd - gridStart).count()));
}

// A hairpin: the sample midway between its legs is equally near a segment of each. The scan keeps
// the lower segment index, so the grid must too.
TEST(TerrainRouteSegmentGrid, ATieBetweenTwoSegmentsResolvesToTheLowerIndex)
{
    std::vector<RouteStation> stations;
    for (int32 i = 0; i <= 200; ++i)
        stations.push_back(RouteStation{0.5f * static_cast<float32>(i), 0.0f, 0.0f, 1.0f});
    for (int32 i = 200; i >= 0; --i)
        stations.push_back(RouteStation{0.5f * static_cast<float32>(i), 4.0f, 8.0f, 3.0f});
    RoutePolyline polyline;
    BuildRoutePolyline(std::move(stations), 0.0f, polyline);
    ASSERT_FALSE(polyline.SegmentGrid.CellStart.empty());

    const RouteSample scan = ClosestStationXZ(WithoutGrid(polyline), 50.25f, 2.0f);
    const RouteSample gridded = ClosestStationXZ(polyline, 50.25f, 2.0f);
    EXPECT_EQ(scan.Distance, 2.0f);
    EXPECT_EQ(scan.Height, 0.0f) << "the lower leg holds the lower segment index";
    EXPECT_TRUE(SameBits(scan, gridded)) << "grid height " << gridded.Height << ", width " << gridded.HalfWidth;
}

// The arrival bake of a scene with a route, a polygon area and noise across the tile border keeps
// the bytes the station scan baked.
TEST(TerrainStreamedBake, TheArrivalBakeKeepsItsPinnedBytes)
{
    const StreamedBake bake = BakeStreamedScene(nullptr);
    EXPECT_EQ(bake.Tile0Hash, kPinnedTile0Hash);
    EXPECT_EQ(bake.Tile1Hash, kPinnedTile1Hash);
}

// The arrival's height compose runs in row bands on the pool's workers, and its bytes do not depend
// on the worker count: one worker and many give the pinned bytes the whole-tile compose gives.
TEST(TerrainStreamedBake, TheArrivalComposeRunsOnThePoolWithTheSameBytesForAnyWorkerCount)
{
    const StreamedBake whole = BakeStreamedScene(nullptr);
    EXPECT_EQ(whole.ArrivalHeightBands, 0u) << "with no pool the compose runs whole on the calling thread";

    for (const uint32 workers : {1u, 8u})
    {
        JobSystem::WorkStealingThreadPool pool(workers);
        const StreamedBake banded = BakeStreamedScene(&pool);
        EXPECT_GT(banded.ArrivalHeightBands, 1u) << workers << " workers: the compose must fan out in row bands";
        EXPECT_EQ(banded.Tile0Hash, kPinnedTile0Hash) << workers << " workers";
        EXPECT_EQ(banded.Tile1Hash, kPinnedTile1Hash) << workers << " workers";
    }
}

namespace
{

// A global surface rules row: material 1 where the ground is 4 to 20 m high.
void AddHeightRulesRow(ECS::World& world)
{
    Components::TerrainSurfaceRulesEffect rules{};
    auto& rule = rules.Rules[rules.RuleCount++];
    rule.MaterialSlot = 1;
    rule.Strength = 1.0f;
    rule.ConditionCount = 1;
    rule.Conditions[0].Kind = Components::TerrainRuleConditionKind::HeightMeters;
    rule.Conditions[0].Min = 4.0f;
    rule.Conditions[0].Max = 20.0f;
    rule.Conditions[0].Feather = 2.0f;
    const auto rulesEntity = world.CreateEntity();
    world.AddComponentImmediate(rulesEntity,
                                Components::TerrainModifierVolume{.Shape = Components::TerrainVolumeShape::Global});
    world.AddComponentImmediate(rulesEntity, rules);
    world.AddComponentImmediate(rulesEntity, Components::WorldTransform{});
}

// A global surface rules row: material 2 where the ground slopes 20 to 90 degrees.
void AddSlopeRulesRow(ECS::World& world)
{
    Components::TerrainSurfaceRulesEffect rules{};
    auto& rule = rules.Rules[rules.RuleCount++];
    rule.MaterialSlot = 2;
    rule.Strength = 1.0f;
    rule.ConditionCount = 1;
    rule.Conditions[0].Kind = Components::TerrainRuleConditionKind::SlopeDegrees;
    rule.Conditions[0].Min = 20.0f;
    rule.Conditions[0].Max = 90.0f;
    rule.Conditions[0].Feather = 5.0f;
    const auto rulesEntity = world.CreateEntity();
    world.AddComponentImmediate(rulesEntity,
                                Components::TerrainModifierVolume{.Shape = Components::TerrainVolumeShape::Global});
    world.AddComponentImmediate(rulesEntity, rules);
    world.AddComponentImmediate(rulesEntity, Components::WorldTransform{});
}

// The arrival of BakeStreamedScene's tile 1, with a surface rules row, and what an off-frame compose of that tile takes.
struct ArrivalSnapshot
{
    TiledTerrainConfig Config;
    float32 WorldOriginX = 0.0f;
    float32 WorldOriginZ = 0.0f;
    float32 WorldOriginY = 0.0f;
    float32 HeightScale = 0.0f;
    std::shared_ptr<const ModifierStack> Stack;
    float32 TileOriginX = 0.0f;
    float32 TileOriginZ = 0.0f;
    // The arrival tile after the frame's bake.
    Terrain::HeightfieldData Heights;
    std::vector<uint8> Splatmap;
    float32 MinH = 0.0f;
    float32 MaxH = 0.0f;
};

// Sets the terrain component's height scale and the world Y of its transform.
void SetTerrainHeightScaleAndY(ECS::World& world, float32 heightScale, float32 y)
{
    world.Query<ECS::Write<Components::Terrain>, ECS::Write<Components::WorldTransform>>().Each(
        [heightScale, y](Components::Terrain& terrain, Components::WorldTransform& transform) {
            terrain.HeightScale = heightScale;
            transform.Position.Y = y;
        });
}

// Bakes the arrival of a tile `tileWorld` wide with the terrain component's height scale and world Y, takes the
// snapshot, then moves the component's height scale and Y and the set's height scale. The services shut down before it
// returns.
ArrivalSnapshot BakeArrivalAndSnapshot(float32 terrainHeightScale, float32 terrainY,
                                       float32 tileWorld = kSceneTileWorld)
{
    if (TerrainService::IsInitialized())
        TerrainService::Shutdown();
    TerrainService::Initialize();
    if (SplineECS::SplineService::IsInitialized())
        SplineECS::SplineService::Shutdown();
    SplineECS::SplineService::Initialize();
    auto& svc = TerrainService::Get();

    TiledTerrainConfig config{};
    config.Base = TerrainTests::GeneratedNoiseBase();
    config.WorldSizeX = 2.0f * tileWorld;
    config.WorldSizeZ = tileWorld;
    config.HeightScale = kHeightScale;
    config.SamplesPerMeter = 1.0f;
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(config);
    auto* tiled = svc.GetTiledTerrainData(handle);
    svc.LoadTile(handle, TileCoord{0, 0})->LodState = TileLodState::Full;

    ECS::World world;
    EnableTerrainModifierLifecycleEvents(world);
    AuthorScene(world, handle);
    SetTerrainHeightScaleAndY(world, terrainHeightScale, terrainY);
    AddHeightRulesRow(world);

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    StreamInFullTile(svc, handle, TileCoord{1, 0});
    const TerrainTileData& arrival = *tiled->Tiles.at(TileCoord{1, 0});
    const uint32 maxFrames = arrival.Heightfield().GetHeight() / TerrainModifierSystem::kArrivalSplatRowsPerFrame + 4u;
    for (uint32 frame = 0; frame < maxFrames && !arrival.ModifiersApplied; ++frame)
        system.Update(world, 1.0f / 60.0f);
    EXPECT_TRUE(arrival.ModifiersApplied);

    ArrivalSnapshot snapshot{.Config = tiled->Config,
                             .WorldOriginX = tiled->Corner().Float32X(),
                             .WorldOriginZ = tiled->Corner().Float32Z(),
                             .WorldOriginY = terrainY,
                             .HeightScale = terrainHeightScale,
                             .Stack = tiled->GatheredModifierStack,
                             .TileOriginX = TileWorldOrigin(tiled->Corner().Float32X(), 1, tiled->Config.TileWorldSize),
                             .TileOriginZ = TileWorldOrigin(tiled->Corner().Float32Z(), 0, tiled->Config.TileWorldSize),
                             .Heights = arrival.Heightfield(),
                             .Splatmap = arrival.Splatmap,
                             .MinH = arrival.CachedMinH,
                             .MaxH = arrival.CachedMaxH};
    SetTerrainHeightScaleAndY(world, 3.0f * terrainHeightScale, terrainY + 40.0f);
    tiled->Config.HeightScale = 3.0f * kHeightScale;

    SplineECS::SplineService::Shutdown();
    TerrainService::Shutdown();
    return snapshot;
}

// Whether the caller of a compose sizes its heights buffer first.
enum class HeightsBuffer
{
    Sized,
    Unsized,
};

// Composes the snapshot's tile off the frame: heights, range, splat and normals, from the snapshot alone.
ComposedTile ComposeSnapshot(const ArrivalSnapshot& snapshot, JobSystem::WorkStealingThreadPool* pool,
                             HeightsBuffer buffer = HeightsBuffer::Sized)
{
    const ModifierBakeInputs inputs{.Config = snapshot.Config,
                                    .WorldOriginX = snapshot.WorldOriginX,
                                    .WorldOriginZ = snapshot.WorldOriginZ,
                                    .WorldOriginY = snapshot.WorldOriginY,
                                    .HeightScale = snapshot.HeightScale,
                                    .Stack = snapshot.Stack};
    ComposedTile tile;
    if (buffer == HeightsBuffer::Sized)
        tile.Heightfield.Resize(snapshot.Config.TileConfig.HeightmapWidth, snapshot.Config.TileConfig.HeightmapHeight,
                                0.0f);
    ComposeTile(inputs,
                TileComposeRequest{.TileWorldOriginX = snapshot.TileOriginX,
                                   .TileWorldOriginZ = snapshot.TileOriginZ,
                                   .Normals = true},
                tile, pool);
    return tile;
}

std::vector<float32> Samples(const Terrain::HeightfieldData& heights)
{
    return {heights.GetRawSamples(), heights.GetRawSamples() + heights.GetSampleCount()};
}

} // namespace

// A tile composed by the one function, off the frame and from the snapshot alone, has the arrival bake's pinned
// heights. Its splat, range and normals equal the bake's own passes over those heights.
TEST(TerrainStreamedBake, ATileComposedOffTheFrameHasTheArrivalBakesBytes)
{
    const ArrivalSnapshot snapshot = BakeArrivalAndSnapshot(kHeightScale, 0.0f, kTileWorld);
    const ComposedTile tile = ComposeSnapshot(snapshot, nullptr);

    EXPECT_EQ(Hashing::Fnv1a64(tile.Heightfield.GetRawSamples(), tile.Heightfield.GetSampleCount() * sizeof(float32)),
              kPinnedTile1Hash);
    EXPECT_EQ(Samples(tile.Heightfield), Samples(snapshot.Heights)) << "the frame's arrival bake";

    std::vector<uint8> splat;
    uint32 splatWidth = 0;
    uint32 splatHeight = 0;
    ResetSplatmap(snapshot.Heights, splat, splatWidth, splatHeight);
    TerrainModifierSystemTestAccess::ApplySplatModifiers(
        splat, snapshot.Heights,
        TiledTerrainPlacement{snapshot.Config, snapshot.WorldOriginX, snapshot.WorldOriginZ, 0.0f, 0.0f,
                              Mathematics::WorldPosition{snapshot.WorldOriginX, 0.0, snapshot.WorldOriginZ}},
        TileCoord{1, 0},
        MakeGridSplatLattice(snapshot.TileOriginX, snapshot.TileOriginZ,
                             Mathematics::WorldPosition{snapshot.TileOriginX, 0.0, snapshot.TileOriginZ}, kTileWorld,
                             kTileWorld, splatWidth, splatHeight),
        snapshot.HeightScale, snapshot.WorldOriginY, snapshot.Stack->AppliedModifiers);
    ASSERT_GT(std::count_if(splat.begin(), splat.end(), [](uint8 weight) { return weight != 0; }), 0)
        << "the rules row placed nothing: zeros would match zeros";
    EXPECT_EQ(tile.Splatmap, splat);
    EXPECT_EQ(tile.Splatmap, snapshot.Splatmap) << "the frame's arrival bake";

    const auto [minSample, maxSample] = std::minmax_element(
        snapshot.Heights.GetRawSamples(), snapshot.Heights.GetRawSamples() + snapshot.Heights.GetSampleCount());
    EXPECT_EQ(tile.CachedMinH, *minSample);
    EXPECT_EQ(tile.CachedMaxH, *maxSample);
    EXPECT_EQ(tile.CachedMinH, snapshot.MinH) << "the frame's arrival bake";
    EXPECT_EQ(tile.CachedMaxH, snapshot.MaxH) << "the frame's arrival bake";

    std::vector<uint8> normals;
    uint32 normalWidth = 0;
    uint32 normalHeight = 0;
    GenerateNormalmapFromHeightfield(snapshot.Heights, kTileWorld, kTileWorld, snapshot.HeightScale, normals,
                                     normalWidth, normalHeight);
    EXPECT_EQ(tile.Normalmap, normals) << "the normal the extraction makes from the composed heights";
}

// One worker and many compose a tile with the bytes the calling thread composes alone.
TEST(TerrainStreamedBake, OneWorkerAndManyComposeATileWithTheSameBytes)
{
    const ArrivalSnapshot snapshot = BakeArrivalAndSnapshot(kHeightScale, 0.0f);
    const ComposedTile whole = ComposeSnapshot(snapshot, nullptr);
    EXPECT_EQ(whole.HeightBands + whole.SplatBands, 0u) << "with no pool the compose runs whole on the calling thread";

    for (const uint32 workers : {1u, 8u})
    {
        JobSystem::WorkStealingThreadPool pool(workers);
        const ComposedTile banded = ComposeSnapshot(snapshot, &pool);
        EXPECT_GT(banded.HeightBands, 1u) << workers << " workers";
        EXPECT_GT(banded.SplatBands, 1u) << workers << " workers";
        EXPECT_EQ(Samples(banded.Heightfield), Samples(whole.Heightfield)) << workers << " workers";
        EXPECT_EQ(banded.Splatmap, whole.Splatmap) << workers << " workers";
        EXPECT_EQ(banded.CachedMinH, whole.CachedMinH) << workers << " workers";
        EXPECT_EQ(banded.CachedMaxH, whole.CachedMaxH) << workers << " workers";
        EXPECT_EQ(banded.Normalmap, whole.Normalmap) << workers << " workers";
    }
}

// The compose reads the height scale and the world Y of its snapshot: moving the terrain component and the set after
// the snapshot changes nothing, and the set's own height scale (here unlike the component's) is never read.
TEST(TerrainStreamedBake, ATileComposeReadsItsSnapshotNotTheTerrainItWasTakenFrom)
{
    const ArrivalSnapshot snapshot = BakeArrivalAndSnapshot(2.0f * kHeightScale, 7.0f);
    const ComposedTile tile = ComposeSnapshot(snapshot, nullptr);
    EXPECT_EQ(Samples(tile.Heightfield), Samples(snapshot.Heights)) << "the frame's arrival bake";
    EXPECT_EQ(tile.Splatmap, snapshot.Splatmap) << "the frame's arrival bake";

    ArrivalSnapshot setScaleAsComponent = snapshot;
    setScaleAsComponent.Config.HeightScale = snapshot.HeightScale;
    const ComposedTile sameSetScale = ComposeSnapshot(setScaleAsComponent, nullptr);
    EXPECT_EQ(Samples(sameSetScale.Heightfield), Samples(snapshot.Heights)) << "the compose read the set's height scale";
    EXPECT_EQ(sameSetScale.Splatmap, snapshot.Splatmap) << "the compose read the set's height scale";
    EXPECT_EQ(sameSetScale.Normalmap, tile.Normalmap) << "the compose read the set's height scale";

    ArrivalSnapshot otherScale = snapshot;
    otherScale.HeightScale = kHeightScale;
    otherScale.WorldOriginY = 0.0f;
    EXPECT_NE(Samples(ComposeSnapshot(otherScale, nullptr).Heightfield), Samples(snapshot.Heights))
        << "the scene's heights must depend on the height scale and Y, or this test measures nothing";
}

// A compose given an unsized heights buffer sizes it from the tile's config: it composes the arrival bake's heights and
// splat, and is not a silent no-op.
TEST(TerrainStreamedBake, AComposeSizesAnUnsizedHeightsBufferFromTheTileConfig)
{
    const ArrivalSnapshot snapshot = BakeArrivalAndSnapshot(kHeightScale, 0.0f);
    const ComposedTile tile = ComposeSnapshot(snapshot, nullptr, HeightsBuffer::Unsized);
    EXPECT_EQ(tile.Heightfield.GetWidth(), snapshot.Config.TileConfig.HeightmapWidth);
    EXPECT_EQ(tile.Heightfield.GetHeight(), snapshot.Config.TileConfig.HeightmapHeight);
    EXPECT_EQ(Samples(tile.Heightfield), Samples(snapshot.Heights)) << "the frame's arrival bake";
    EXPECT_EQ(tile.Splatmap, snapshot.Splatmap) << "the frame's arrival bake";
}

namespace
{

// The heights and the splats of the two arrivals of BakeTwoArrivals, as the frame bakes them on the calling thread.
constexpr uint64 kPinnedSplitArrivalsHash = 3870239258201872340ull;
constexpr uint64 kPinnedSmallArrivalsHash = 3915396251077929170ull;

void RestartTerrainAndSplineServices()
{
    if (TerrainService::IsInitialized())
        TerrainService::Shutdown();
    TerrainService::Initialize();
    if (SplineECS::SplineService::IsInitialized())
        SplineECS::SplineService::Shutdown();
    SplineECS::SplineService::Initialize();
}

// A tiled terrain of `tilesX` square tiles of `tileWorld` meters along X and one along Z, with tile (0, 0) resident,
// and its terrain entity at the world origin.
TiledTerrainHandle CreateTerrainRow(ECS::World& world, uint32 tilesX, float32 tileWorld)
{
    TiledTerrainConfig config{};
    config.Base = TerrainTests::GeneratedNoiseBase();
    config.WorldSizeX = static_cast<float32>(tilesX) * tileWorld;
    config.WorldSizeZ = tileWorld;
    config.HeightScale = kHeightScale;
    config.SamplesPerMeter = 1.0f;
    auto& svc = TerrainService::Get();
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(config);
    svc.LoadTile(handle, TileCoord{0, 0})->LodState = TileLodState::Full;

    const auto terrainEntity = world.CreateEntity();
    Components::Terrain terrain{};
    terrain.SizeX = config.WorldSizeX;
    terrain.SizeZ = config.WorldSizeZ;
    terrain.HeightScale = kHeightScale;
    terrain.TiledTerrainHandle = handle.Index;
    terrain.TiledTerrainGeneration = handle.Generation;
    world.AddComponentImmediate<Components::Terrain>(terrainEntity, terrain);
    world.AddComponentImmediate<Components::WorldTransform>(
        terrainEntity, TerrainTests::TransformOfATerrainWithItsCornerAt(handle, terrain));
    return handle;
}

// The splat rows that the last frame baked of `tile`, whose next row was `rowBefore`. A finished tile's next row is 0.
uint32 SplatRowsBaked(const TerrainTileData& tile, uint32 rowBefore)
{
    return (tile.ModifiersApplied ? tile.SplatmapHeight : tile.ArrivalSplatNextRow) - rowBefore;
}

// Two tiles that stream in together, and what the frames that bake them ran.
struct TwoArrivals
{
    uint32 HeightBands = 0; ///< Of the arrivals' height compose.
    /// Of the frame whose splat rows fall across both tiles: the rows of each tile, and the frame's splat bands.
    uint32 SplitRowsA = 0;
    uint32 SplitRowsB = 0;
    uint32 SplitSplatBands = 0;
    uint64 Hash = 0; ///< The heights and the splats of both tiles.
};

// Tiles (1,0) and (2,0) of a row of three tiles of `tileWorld` meters stream in together, under noise across their
// border and the rules row. Tile (0,0) bakes first.
TwoArrivals BakeTwoArrivals(float32 tileWorld, JobSystem::WorkStealingThreadPool* pool)
{
    RestartTerrainAndSplineServices();
    ECS::World world;
    world.SetJobSystem(pool);
    EnableTerrainModifierLifecycleEvents(world);
    const TiledTerrainHandle handle = CreateTerrainRow(world, 3u, tileWorld);
    AddHeightRulesRow(world);
    const auto noiseEntity = world.CreateEntity();
    Components::TerrainModifierVolume noiseVolume{};
    noiseVolume.Shape = Components::TerrainVolumeShape::Circle;
    noiseVolume.Radius = 0.2f * tileWorld;
    noiseVolume.Falloff = 20.0f;
    world.AddComponentImmediate<Components::TerrainModifierVolume>(noiseEntity, noiseVolume);
    Components::WorldTransform noiseTransform{};
    noiseTransform.Position.X = 2.0f * tileWorld;
    noiseTransform.Position.Z = 0.5f * tileWorld;
    world.AddComponentImmediate<Components::WorldTransform>(noiseEntity, noiseTransform);
    Components::TerrainNoiseEffect noise{};
    noise.Amplitude = 5.0f;
    noise.FeatureSize = 0.125f * tileWorld;
    noise.Octaves = 3u;
    world.AddComponentImmediate(noiseEntity, noise);

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    auto& svc = TerrainService::Get();
    StreamInFullTile(svc, handle, TileCoord{1, 0});
    StreamInFullTile(svc, handle, TileCoord{2, 0});
    const auto* tiled = svc.GetTiledTerrainData(handle);
    const TerrainTileData& a = *tiled->Tiles.at(TileCoord{1, 0});
    const TerrainTileData& b = *tiled->Tiles.at(TileCoord{2, 0});
    TwoArrivals result;
    const uint32 maxFrames = 2u * a.Heightfield().GetHeight() / TerrainModifierSystem::kArrivalSplatRowsPerFrame + 4u;
    for (uint32 frame = 0; frame < maxFrames && !(a.ModifiersApplied && b.ModifiersApplied); ++frame)
    {
        const uint32 rowA = a.ArrivalSplatNextRow;
        const uint32 rowB = b.ArrivalSplatNextRow;
        system.Update(world, 1.0f / 60.0f);
        if (a.ArrivalSplatNextRow == rowA || b.ArrivalSplatNextRow == rowB)
            continue;
        result.SplitRowsA = SplatRowsBaked(a, rowA);
        result.SplitRowsB = SplatRowsBaked(b, rowB);
        result.SplitSplatBands = system.GetLastBakeBandCountForTests();
    }
    EXPECT_TRUE(a.ModifiersApplied && b.ModifiersApplied) << "the arrivals must finish within the row budget's frames";
    result.HeightBands = system.GetLastArrivalHeightBandCountForTests();
    result.Hash = Hashing::Fnv1a64(a.Splatmap.data(), a.Splatmap.size(), HeightHash(a));
    result.Hash = Hashing::Fnv1a64(b.Heightfield().GetRawSamples(), b.Heightfield().GetSampleCount() * sizeof(float32),
                                   result.Hash);
    result.Hash = Hashing::Fnv1a64(b.Splatmap.data(), b.Splatmap.size(), result.Hash);

    SplineECS::SplineService::Shutdown();
    TerrainService::Shutdown();
    return result;
}

std::size_t CountContaining(const std::vector<std::string>& lines, std::string_view text)
{
    return static_cast<std::size_t>(std::count_if(lines.begin(), lines.end(), [text](const std::string& line) {
        return line.find(text) != std::string::npos;
    }));
}

} // namespace

// The frame decides the splat's fan-out on all the rows it composes, however they fall across tiles: a frame whose
// 128 rows split 1 and 127 across two 1025-row arrivals runs the bands of one call over both.
TEST(TerrainStreamedBake, AFrameWhoseSplatRowsSplitAcrossTwoArrivalsFansOutAsOneCall)
{
    const TwoArrivals whole = BakeTwoArrivals(kTileWorld, nullptr);
    EXPECT_EQ(std::min(whole.SplitRowsA, whole.SplitRowsB), 1u);
    EXPECT_EQ(std::max(whole.SplitRowsA, whole.SplitRowsB), 127u);
    EXPECT_EQ(whole.SplitSplatBands, 0u) << "with no pool the frame runs on the calling thread";
    EXPECT_EQ(whole.Hash, kPinnedSplitArrivalsHash);

    JobSystem::WorkStealingThreadPool pool(4);
    const TwoArrivals banded = BakeTwoArrivals(kTileWorld, &pool);
    EXPECT_EQ(banded.SplitSplatBands, 4u)
        << "128 rows of 1025 texels are over the fan-out threshold: 1 + 3 bands, the last 31 rows join the band before";
    EXPECT_EQ(banded.Hash, kPinnedSplitArrivalsHash);
}

// Small arrivals that stream in together compose their heights in the bands of one call: two tiles of 257 x 257
// samples are over the fan-out threshold together and under it each.
TEST(TerrainStreamedBake, SmallArrivalsInOneFrameComposeTheirHeightsInBands)
{
    const TwoArrivals whole = BakeTwoArrivals(256.0f, nullptr);
    EXPECT_EQ(whole.HeightBands, 0u) << "with no pool the frame runs on the calling thread";
    EXPECT_EQ(whole.Hash, kPinnedSmallArrivalsHash);

    JobSystem::WorkStealingThreadPool pool(4);
    const TwoArrivals banded = BakeTwoArrivals(256.0f, &pool);
    EXPECT_EQ(banded.HeightBands, 18u) << "257 rows are 9 bands of 32 rows a tile";
    EXPECT_EQ(banded.Hash, kPinnedSmallArrivalsHash);
}

// One out-of-range paint layer under two terrains, each with an arrival: the frame's splat passes report it once an
// update, however many bake calls meet it, and again in each update that bakes.
TEST(TerrainStreamedBake, TheFrameBakesReportAProblemOnceAnUpdate)
{
    RestartTerrainAndSplineServices();
    constexpr float32 kSmallTile = 256.0f;
    ECS::World world;
    EnableTerrainModifierLifecycleEvents(world);
    const std::array<TiledTerrainHandle, 2> handles = {CreateTerrainRow(world, 2u, kSmallTile),
                                                       CreateTerrainRow(world, 2u, kSmallTile)};
    const auto paintEntity = world.CreateEntity();
    world.AddComponentImmediate(paintEntity,
                                Components::TerrainModifierVolume{.Shape = Components::TerrainVolumeShape::Global});
    world.AddComponentImmediate(paintEntity, Components::WorldTransform{});
    Components::TerrainPaintLayerEffect paint{};
    paint.LayerIndex = 99u;
    paint.Strength = 1.0f;
    world.AddComponentImmediate(paintEntity, paint);

    std::vector<std::string> warnings;
    {
        TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        TerrainModifierSystem system;
        system.Update(world, 1.0f / 60.0f);
        Logger::Log::Flush();
        EXPECT_EQ(CountContaining(warnings, "layer index 99"), 1u) << "the full bakes of both terrains in one update";

        auto& svc = TerrainService::Get();
        std::vector<const TerrainTileData*> arrivals;
        for (const TiledTerrainHandle handle : handles)
        {
            StreamInFullTile(svc, handle, TileCoord{1, 0});
            arrivals.push_back(svc.GetTiledTerrainData(handle)->Tiles.at(TileCoord{1, 0}).get());
        }
        uint32 bakingUpdates = 0;
        for (uint32 frame = 0; frame < 16u && !(arrivals[0]->ModifiersApplied && arrivals[1]->ModifiersApplied); ++frame)
        {
            const uint32 rowsBefore = arrivals[0]->ArrivalSplatNextRow + arrivals[1]->ArrivalSplatNextRow;
            system.Update(world, 1.0f / 60.0f);
            if (arrivals[0]->ArrivalSplatNextRow + arrivals[1]->ArrivalSplatNextRow != rowsBefore)
                ++bakingUpdates;
        }
        EXPECT_TRUE(arrivals[0]->ModifiersApplied && arrivals[1]->ModifiersApplied);
        EXPECT_GE(bakingUpdates, 2u);
        Logger::Log::Flush();
        EXPECT_EQ(CountContaining(warnings, "layer index 99"), 1u + bakingUpdates)
            << "each update that bakes reports once for both terrains' arrivals";
    }
    SplineECS::SplineService::Shutdown();
    TerrainService::Shutdown();
}

// A load that streams its tiles in two batches gathers the modifiers once: the streamed tiles' bakes
// read that gather, because no modifier input changed since.
TEST(TerrainStreamedBake, ALoadThatStreamsTwoBatchesGathersTheModifiersOnce)
{
    const BatchedLoad load = LoadInBatches(StreamingGather::AsTheGateDecides, SplineEdit::None);
    EXPECT_GT(load.StreamingFrames, 2u) << "each batch must take its own frames";
    EXPECT_EQ(load.GathersWhileStreaming, 0u) << "a streamed tile's bake gathered the unchanged modifiers again";
}

// The streamed tiles bake the same bytes from the one gather as from a gather on every frame.
TEST(TerrainStreamedBake, TilesStreamedFromOneGatherHaveTheBytesOfAGatherEveryFrame)
{
    const BatchedLoad once = LoadInBatches(StreamingGather::AsTheGateDecides, SplineEdit::None);
    const BatchedLoad everyFrame = LoadInBatches(StreamingGather::EveryFrame, SplineEdit::None);
    EXPECT_GE(everyFrame.GathersWhileStreaming, everyFrame.StreamingFrames)
        << "the comparison arm must gather on every streaming frame";
    EXPECT_EQ(once.TileHashes, everyFrame.TileHashes);
}

// A spline edit in the frame a batch streams in gathers once, although the batch also waits for its bake.
// The edit moves the area into tile (1,1) of the batch. The batch bakes the moved spline: its bytes equal
// those of a gather on every frame with the same edit.
TEST(TerrainStreamedBake, ASplineEditWhileTilesStreamInGathersOnceAndBakesTheMovedSpline)
{
    const BatchedLoad load = LoadInBatches(StreamingGather::AsTheGateDecides, SplineEdit::WithSecondBatch);
    const BatchedLoad everyFrame = LoadInBatches(StreamingGather::EveryFrame, SplineEdit::WithSecondBatch);
    const BatchedLoad unedited = LoadInBatches(StreamingGather::AsTheGateDecides, SplineEdit::None);
    EXPECT_EQ(load.GathersWhileStreaming, 1u);
    EXPECT_NE(everyFrame.TileHashes[3], unedited.TileHashes[3]) << "the edit must reach tile (1,1) of the batch";
    EXPECT_EQ(load.TileHashes[3], everyFrame.TileHashes[3]) << "the batch must bake the moved spline into tile (1,1)";
    EXPECT_EQ(load.TileHashes, everyFrame.TileHashes) << "every tile must have the bytes of a gather on every frame";
}

namespace
{
// The authored scene on a terrain of two tiles `tileWorld` wide with no tile resident, streamed by a
// TileStreamingManager as the extraction system drives it; `base` is every tile's ground. A scene of kTileWorld has the
// pinned bytes. With `gather`, one modifier update publishes the stack before the first stream update. With
// `slopeRules`, the scene also has AddSlopeRulesRow's row, so a slope change moves the splat.
struct StreamedScene
{
    explicit StreamedScene(bool gather, float32 tileWorld = kSceneTileWorld, bool slopeRules = false,
                           TiledTerrainBase base = TerrainTests::GeneratedNoiseBase())
        : TileWorld(tileWorld)
    {
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
        TerrainService::Initialize();
        if (SplineECS::SplineService::IsInitialized())
            SplineECS::SplineService::Shutdown();
        SplineECS::SplineService::Initialize();
        TiledTerrainConfig config{};
        config.Base = std::move(base);
        config.WorldSizeX = 2.0f * tileWorld;
        config.WorldSizeZ = tileWorld;
        config.HeightScale = kHeightScale;
        config.SamplesPerMeter = 1.0f;
        Handle = TerrainService::Get().CreateTiledTerrain(config);
        Tiled = TerrainService::Get().GetTiledTerrainData(Handle);
        EnableTerrainModifierLifecycleEvents(World);
        Authored = AuthorScene(World, Handle);
        if (slopeRules)
            AddSlopeRulesRow(World);
        if (gather)
            TickAndSwap(World, System);
    }

    ~StreamedScene()
    {
        SplineECS::SplineService::Shutdown();
        TerrainService::Shutdown();
    }

    // One update of the streaming manager at the component's HeightScale. With `compose` its jobs compose, as for a set
    // whose config matches its component. The camera over tile (1,0) puts that tile first among one update's results. A
    // test that counts updates streams with StreamingConfigBoundByTilesOnly: each update then takes both tiles.
    void Stream(TileStreamingManager& streaming, bool compose = true) const
    {
        Stream(streaming, compose, OverTile1());
    }
    // The same from `camera`, which looks along `view`.
    void Stream(TileStreamingManager& streaming, bool compose, const Mathematics::Vector3& camera,
                const Mathematics::Vector3& view = Mathematics::Vector3{0.0f, 0.0f, 1.0f},
                CameraTeleportWindow* teleport = nullptr) const
    {
        const std::vector<Mathematics::WorldPosition> cameras{Mathematics::WorldPosition::FromVector3(camera)};
        const std::array<Rendering::ViewId, 1> viewIds{1u};
        const bool teleportActive = teleport ? teleport->Update(viewIds, cameras, nullptr, 1.0f / 60.0f) : false;
        const TileComposeTerrainValues values{.HeightScale = HeightScale, .WorldOriginY = 0.0f};
        streaming.Update(Handle, *Tiled, TerrainService::Get(), cameras, view, 4.0f * TileWorld, 1.0f / 60.0f, values,
                         compose, teleportActive);
    }

    const TerrainTileData* Tile(TileCoord coord) const
    {
        const auto it = Tiled->Tiles.find(coord);
        return it != Tiled->Tiles.end() ? it->second.get() : nullptr;
    }

    // 50 m over the center of tile (1,0).
    Mathematics::Vector3 OverTile1() const { return {1.5f * TileWorld, 50.0f, 0.5f * TileWorld}; }

    float32 TileWorld;
    TiledTerrainHandle Handle;
    TiledTerrainData* Tiled = nullptr;
    // The terrain component's Height Scale, which each Stream passes. The set is made at kHeightScale.
    float32 HeightScale = kHeightScale;
    ECS::World World;
    TerrainModifierSystem System;
    AuthoredScene Authored;
};

// Composes the tile at `coord` from the set's current stack, as a Full job of this update would.
ComposedTile ComposeFromTheCurrentStack(const TiledTerrainData& tiled, TileCoord coord)
{
    ModifierBakeInputs inputs;
    inputs.Config = tiled.Config;
    inputs.WorldOriginX = tiled.Corner().Float32X();
    inputs.WorldOriginZ = tiled.Corner().Float32Z();
    inputs.HeightScale = kHeightScale;
    inputs.Stack = tiled.GatheredModifierStack;
    ComposedTile tile;
    ComposeTile(inputs,
                TileComposeRequest{.TileWorldOriginX = static_cast<float32>(coord.X) * tiled.Config.TileWorldSize,
                                   .TileWorldOriginZ = static_cast<float32>(coord.Z) * tiled.Config.TileWorldSize},
                tile, nullptr);
    return tile;
}

struct BakedTileBytes
{
    std::vector<float32> Heights;
    std::vector<uint8> Splatmap;
};

// Tile (1,0) of the full bake of the scene with its slope rules: both tiles are resident at its first modifier update,
// with the noise's amplitude.
BakedTileBytes FullBakeOfTile1(float32 noiseAmplitude)
{
    StreamedScene scene(false, kSceneTileWorld, /*slopeRules*/ true);
    for (const TileCoord coord : {TileCoord{0, 0}, TileCoord{1, 0}})
        TerrainService::Get().LoadTile(scene.Handle, coord)->LodState = TileLodState::Full;
    scene.World.GetComponentForWrite<Components::TerrainNoiseEffect>(scene.Authored.Noise)->Amplitude = noiseAmplitude;
    const TerrainTileData& tile = *scene.Tile(TileCoord{1, 0});
    for (uint32 frame = 0; frame < 32u && !tile.ModifiersApplied; ++frame)
        TickAndSwap(scene.World, scene.System);
    EXPECT_TRUE(tile.ModifiersApplied) << "the full bake";
    return BakedTileBytes{.Heights = Samples(tile.Heightfield()), .Splatmap = tile.Splatmap};
}
} // namespace

// A tile that streams in after the gather turns Full in one step, composed by its Full job on a worker: no update shows
// it Full with its modifiers not applied (no coarse stand-in phase), and it has the frame arrival bake's bytes.
TEST(TerrainStreamedBake, AStreamedTileTurnsFullComposedByItsJobWithTheArrivalBakesBytes)
{
    StreamedScene scene(true, kTileWorld);
    ASSERT_NE(scene.Tiled->GatheredModifierStack, nullptr);
    JobSystem::WorkStealingThreadPool pool(2);
    TileStreamingManager streaming(&pool);
    const TileCoord coord{1, 0};

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    const TerrainTileData* arrival = nullptr;
    while (!(arrival && arrival->LodState == TileLodState::Full) && std::chrono::steady_clock::now() < deadline)
    {
        scene.Stream(streaming);
        arrival = scene.Tile(coord);
        ASSERT_FALSE(arrival && arrival->LodState == TileLodState::Full && !arrival->ModifiersApplied)
            << "the tile turned Full before its modifiers were applied";
    }
    ASSERT_TRUE(arrival && arrival->LodState == TileLodState::Full) << "the tile did not stream in within the deadline";
    EXPECT_TRUE(arrival->ArrivalSplatStandIn.empty()) << "a composed tile has no coarse splat to show";
    EXPECT_EQ(HeightHash(*arrival), kPinnedTile1Hash);
    EXPECT_EQ(arrival->NormalmapVersion, arrival->HeightfieldVersion) << "the job's normal is of the composed heights";
    const std::vector<uint8> jobSplat = arrival->Splatmap;
    const std::vector<uint8> jobNormal = arrival->Normalmap;

    // The frame's arrival bake of the same tile, from a zero heightfield.
    StreamInFullTile(TerrainService::Get(), scene.Handle, coord);
    for (uint32 frame = 0; frame < 32u && !arrival->ModifiersApplied; ++frame)
        TickAndSwap(scene.World, scene.System);
    ASSERT_TRUE(arrival->ModifiersApplied);
    EXPECT_EQ(HeightHash(*arrival), kPinnedTile1Hash) << "the frame's arrival bake";
    EXPECT_EQ(arrival->Splatmap, jobSplat) << "the frame's arrival bake";
    std::vector<uint8> normal;
    uint32 normalWidth = 0;
    uint32 normalHeight = 0;
    GenerateNormalmapFromHeightfield(arrival->Heightfield(), kTileWorld, kTileWorld, kHeightScale, normal, normalWidth,
                                     normalHeight);
    EXPECT_EQ(jobNormal, normal) << "the normal the extraction makes from the composed heights";
}

// An edit while a Full job runs moves the stack's keys: the tile is not shown composed from the old stack. It stays
// Coarse, its next Full job fills the base only, and the modifier system composes it from the new stack. On a pool
// with no worker a job runs at submit, and a job that DispatchPendingJobs starts is taken in the same update. The tile
// then has the bytes of a full bake of the new stack, its border at the seam with (0,0) too. The noise circle spans
// that seam and a slope rules row reads it, so the edit moves the heights and the splat.
TEST(TerrainStreamedBake, AnEditDuringTheFullJobLeavesTheTileToTheFrameBake)
{
    const BakedTileBytes fullBake = FullBakeOfTile1(9.0f);
    ASSERT_NE(FullBakeOfTile1(5.0f).Splatmap, fullBake.Splatmap) << "the edit must move the splat";
    StreamedScene scene(true, kSceneTileWorld, /*slopeRules*/ true);
    JobSystem::WorkStealingThreadPool pool(0);
    TileStreamingManager streaming(&pool, TerrainTests::StreamingConfigBoundByTilesOnly());
    const TileCoord coord{1, 0};

    // The coarse result integrates and starts the Full job, which delivers to the next update.
    scene.Stream(streaming);
    ASSERT_NE(scene.Tile(coord), nullptr);
    ASSERT_EQ(scene.Tile(coord)->LodState, TileLodState::Coarse) << "no Full job ran between two updates";
    const TerrainTileData& arrival = *scene.Tile(coord);

    const ModifierBakeKeys keysOfTheJob = scene.Tiled->GatheredModifierKeys;
    scene.World.GetComponentForWrite<Components::TerrainNoiseEffect>(scene.Authored.Noise)->Amplitude = 9.0f;
    TickAndSwap(scene.World, scene.System);
    ASSERT_NE(scene.Tiled->GatheredModifierKeys, keysOfTheJob) << "the edit did not move the keys";

    scene.Stream(streaming);
    EXPECT_EQ(arrival.LodState, TileLodState::Coarse) << "the tile turned Full composed from the old stack";

    scene.Stream(streaming);
    ASSERT_EQ(arrival.LodState, TileLodState::Full) << "the base-only job was not taken in the update that started it";
    EXPECT_FALSE(arrival.ModifiersApplied) << "a base-only result must leave the compose to the frame";

    for (uint32 frame = 0; frame < 32u && !arrival.ModifiersApplied; ++frame)
        TickAndSwap(scene.World, scene.System);
    ASSERT_TRUE(arrival.ModifiersApplied);
    const ComposedTile current = ComposeFromTheCurrentStack(*scene.Tiled, coord);
    EXPECT_EQ(Samples(arrival.Heightfield()), Samples(current.Heightfield)) << "the tile must show the new stack";
    EXPECT_EQ(arrival.Splatmap, current.Splatmap) << "the tile must show the new stack";
    EXPECT_EQ(Samples(arrival.Heightfield()), fullBake.Heights) << "the full bake of the new stack";
    EXPECT_EQ(arrival.Splatmap, fullBake.Splatmap) << "the full bake of the new stack";
}

// A set the extraction system made in this update has no stack until the next modifier update: its Full jobs make no
// inputs and fill the base only, and its tiles turn Full with their modifiers not applied, for the frame to compose.
TEST(TerrainStreamedBake, ASetWithNoGatheredStackStreamsItsBaseForTheFrameToCompose)
{
    StreamedScene scene(false);
    ASSERT_EQ(scene.Tiled->GatheredModifierStack, nullptr);
    JobSystem::WorkStealingThreadPool pool(0);
    TileStreamingManager streaming(&pool);
    const TileCoord coord{1, 0};
    for (uint32 update = 0; update < 4u && !(scene.Tile(coord) && scene.Tile(coord)->LodState == TileLodState::Full);
         ++update)
        scene.Stream(streaming);
    ASSERT_NE(scene.Tile(coord), nullptr);
    ASSERT_EQ(scene.Tile(coord)->LodState, TileLodState::Full);
    EXPECT_FALSE(scene.Tile(coord)->ModifiersApplied);
}

namespace
{
struct TileVersions
{
    uint64 Normalmap = 0;
    uint64 Heightfield = 0;
};

// The versions of tile (1,0) of a scene with no gathered stack once its base-only Full job integrates, with the
// component's Height Scale at `integrateHeightScale` in the update that integrates it. On a pool with no worker the
// Full job runs in the update that integrates the coarse result, at kHeightScale, and delivers to the next update.
TileVersions VersionsAfterTheBaseOnlyFullJob(float32 integrateHeightScale)
{
    StreamedScene scene(false);
    JobSystem::WorkStealingThreadPool pool(0);
    TileStreamingManager streaming(&pool, TerrainTests::StreamingConfigBoundByTilesOnly());
    const TileCoord coord{1, 0};
    scene.Stream(streaming);
    EXPECT_TRUE(scene.Tile(coord) && scene.Tile(coord)->LodState == TileLodState::Coarse)
        << "no Full job ran between two updates";
    scene.HeightScale = integrateHeightScale;
    scene.Stream(streaming);
    const TerrainTileData* tile = scene.Tile(coord);
    EXPECT_TRUE(tile && tile->LodState == TileLodState::Full);
    return tile ? TileVersions{tile->NormalmapVersion, tile->HeightfieldVersion} : TileVersions{};
}
} // namespace

// A base-only Full job makes its tile's normal at the component's Height Scale. With no edit, the tile keeps the job's
// normal as current, so the extraction does not make it again. After an edit while the job runs, the normal is at the
// old scale: the tile turns Full with a normal that is not current, and the extraction makes it again.
TEST(TerrainStreamedBake, AHeightScaleEditDuringTheFullJobLeavesTheTilesNormalToBeMadeAgain)
{
    const TileVersions unedited = VersionsAfterTheBaseOnlyFullJob(kHeightScale);
    EXPECT_EQ(unedited.Normalmap, unedited.Heightfield) << "a tile with no edit does not keep its job's normal";
    const TileVersions edited = VersionsAfterTheBaseOnlyFullJob(2.0f * kHeightScale);
    EXPECT_NE(edited.Normalmap, edited.Heightfield)
        << "the normal the job made at the old height scale is taken as current";
}

namespace
{
bool BothTilesAre(const StreamedScene& scene, TileLodState lod)
{
    for (const TileCoord coord : {TileCoord{0, 0}, TileCoord{1, 0}})
        if (!scene.Tile(coord) || scene.Tile(coord)->LodState != lod)
            return false;
    return true;
}

// Clears the upload marks of both tiles, as the extraction's pack does: a remake waits while an upload is due.
void PackBothTiles(StreamedScene& scene)
{
    for (const TileCoord coord : {TileCoord{0, 0}, TileCoord{1, 0}})
        scene.Tiled->Tiles.at(coord)->ClearDirty();
}
} // namespace

// The normal remakes of a Height Scale edit wait until the value has held NormalRemakeQuietTime (100 ms) of unscaled
// update time: writes 50 ms apart start no job, and the first job starts in the sixth update of 1/60 s after the last.
// With a start cap of 1, no update starts more than one job.
TEST(TerrainStreamedBake, AHeightScaleEditStartsNoNormalRemakeUntilTheValueHoldsTheQuietTime)
{
    StreamedScene scene(false);
    JobSystem::WorkStealingThreadPool pool(0);
    StreamingConfig config;
    config.NormalRemakesStartedPerFrame = 1;
    TileStreamingManager streaming(&pool, config);
    for (uint32 update = 0; update < 4u && !BothTilesAre(scene, TileLodState::Full); ++update)
        scene.Stream(streaming, false);
    ASSERT_TRUE(BothTilesAre(scene, TileLodState::Full));
    PackBothTiles(scene);
    ASSERT_EQ(streaming.GetConfig().NormalRemakeQuietTime, std::chrono::duration<float32>(0.1f));

    constexpr uint32 kWrites = 6;
    constexpr uint32 kUpdatesAWrite = 3;
    for (uint32 write = 1; write <= kWrites; ++write)
    {
        scene.HeightScale = kHeightScale * (1.0f + 0.25f * static_cast<float32>(write));
        for (uint32 update = 0; update < kUpdatesAWrite; ++update)
        {
            scene.Stream(streaming, false);
            EXPECT_EQ(scene.Tiled->NormalRemakeCounts.JobsStarted, 0u)
                << "write " << write << ", update " << update << ": a job started while the writes came 50 ms apart";
        }
    }
    uint32 updatesToTheFirstStart = kUpdatesAWrite - 1;
    while (scene.Tiled->NormalRemakeCounts.JobsStarted == 0 && updatesToTheFirstStart < 60u)
    {
        scene.Stream(streaming, false);
        ++updatesToTheFirstStart;
    }
    EXPECT_EQ(updatesToTheFirstStart, 6u) << "the first remake job did not start once the value held 100 ms";
    uint32 started = scene.Tiled->NormalRemakeCounts.JobsStarted;
    EXPECT_EQ(started, 1u) << "the first update past the wait started more jobs than the cap";
    for (uint32 update = 0; update < 10u && started < 2u; ++update)
    {
        scene.Stream(streaming, false);
        EXPECT_LE(scene.Tiled->NormalRemakeCounts.JobsStarted, 1u) << "update " << update << " passed the start cap";
        started += scene.Tiled->NormalRemakeCounts.JobsStarted;
    }
    EXPECT_EQ(started, 2u) << "the second tile's remake never started";
}

// With one take a frame and both remakes finished, the tile nearest the camera takes its normal first: the camera is
// over tile (1,0), the later one in the tile order.
TEST(TerrainStreamedBake, TheFinishedRemakeNearestTheCameraIsTakenFirst)
{
    StreamedScene scene(false);
    JobSystem::WorkStealingThreadPool pool(0);
    StreamingConfig config;
    config.NormalRemakesTakenPerFrame = 1;
    TileStreamingManager streaming(&pool, config);
    for (uint32 update = 0; update < 4u && !BothTilesAre(scene, TileLodState::Full); ++update)
        scene.Stream(streaming, false);
    ASSERT_TRUE(BothTilesAre(scene, TileLodState::Full));
    PackBothTiles(scene);

    scene.HeightScale = 2.0f * kHeightScale;
    for (uint32 update = 0; update < 30u && scene.Tiled->NormalRemakeCounts.NormalsApplied == 0; ++update)
        scene.Stream(streaming, false);
    ASSERT_EQ(scene.Tiled->NormalRemakeCounts.NormalsApplied, 1u);
    EXPECT_EQ(scene.Tile({1, 0})->NormalmapVersion, scene.Tile({1, 0})->HeightfieldVersion)
        << "the tile under the camera was not taken first";
    EXPECT_EQ(scene.Tile({0, 0})->NormalmapVersion, 0u) << "the farther tile was taken first";
    scene.Stream(streaming, false);
    EXPECT_EQ(scene.Tile({0, 0})->NormalmapVersion, scene.Tile({0, 0})->HeightfieldVersion)
        << "the farther tile was not taken in the next frame";
}

namespace
{
bool BothTilesTookTheirNormal(const StreamedScene& scene)
{
    for (const TileCoord coord : {TileCoord{0, 0}, TileCoord{1, 0}})
        if (scene.Tile(coord)->NormalmapVersion != scene.Tile(coord)->HeightfieldVersion)
            return false;
    return true;
}

// The size that a copy of `heights` asks operator new for: the standard library can ask for more than the samples'
// bytes for a large block. Throws std::logic_error when no size up to 64 bytes over the samples matches.
std::size_t AllocationSizeOfACopy(const Terrain::HeightfieldData& heights)
{
    constexpr std::size_t kMaxExtra = 64;
    const std::size_t sampleBytes = heights.GetSampleCount() * sizeof(float32);
    for (std::size_t extra = 0; extra <= kMaxExtra; ++extra)
    {
        Memory::Testing::ScopedAllocationFault fault(sampleBytes + extra, 1, Memory::Testing::FaultRepeat::Once);
        try
        {
            const Terrain::HeightfieldData copy = heights;
            Memory::Testing::ObserveAllocation(copy.GetRawSamples());
        }
        catch (const std::bad_alloc&)
        {
            return sampleBytes + extra;
        }
    }
    throw std::logic_error("the height-copy probe found no request of " + FormatGroupedInteger(sampleBytes) + " to " +
                           FormatGroupedInteger(sampleBytes + kMaxExtra) +
                           " bytes. The probe must pass the copy's samples to Memory::Testing::ObserveAllocation, "
                           "and a copy of the heights must ask for one block of its samples.");
}
} // namespace

// A remake job shares its tile's heights: no update after a Height Scale edit allocates a tile's heights on the calling
// thread. Every allocation of that size there is denied, and the remakes still finish on the pool's workers.
TEST(TerrainStreamedBake, AHeightScaleEditAllocatesNoTileHeightsOnTheUpdatingThread)
{
    StreamedScene scene(false);
    JobSystem::WorkStealingThreadPool pool(2);
    TileStreamingManager streaming(&pool);
    const auto loadDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!BothTilesAre(scene, TileLodState::Full) && std::chrono::steady_clock::now() < loadDeadline)
        scene.Stream(streaming, false);
    ASSERT_TRUE(BothTilesAre(scene, TileLodState::Full)) << "the tiles did not stream in within the deadline";
    PackBothTiles(scene);
    const std::size_t tileHeightBytes = AllocationSizeOfACopy(scene.Tile({1, 0})->Heightfield());
    RecordProperty("TileHeightsCopyRequestBytes", tileHeightBytes);

    scene.HeightScale = 2.0f * kHeightScale;
    uint32 jobsStarted = 0;
    const auto remakeDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    do
    {
        Memory::Testing::ScopedAllocationFault fault(tileHeightBytes, 1, Memory::Testing::FaultRepeat::Every);
        try
        {
            scene.Stream(streaming, false);
        }
        catch (const std::bad_alloc&)
        {
            FAIL() << "an update allocated " << tileHeightBytes << " bytes, a tile's heights, on the updating thread";
        }
        jobsStarted += scene.Tiled->NormalRemakeCounts.JobsStarted;
    } while (!BothTilesTookTheirNormal(scene) && std::chrono::steady_clock::now() < remakeDeadline);
    EXPECT_EQ(jobsStarted, 2u);
    EXPECT_TRUE(BothTilesTookTheirNormal(scene)) << "the remakes did not finish within the deadline";
}

// The scan for remakes to start runs only when a waiting tile can be free to start. With one take a frame, the second
// remade normal waits one update for its take, and that update reads no waiting tile.
TEST(TerrainStreamedBake, AnUpdateThatCanStartNoRemakeScansNoWaitingTile)
{
    StreamedScene scene(false);
    JobSystem::WorkStealingThreadPool pool(0);
    StreamingConfig config;
    config.NormalRemakesTakenPerFrame = 1;
    TileStreamingManager streaming(&pool, config);
    for (uint32 update = 0; update < 4u && !BothTilesAre(scene, TileLodState::Full); ++update)
        scene.Stream(streaming, false);
    ASSERT_TRUE(BothTilesAre(scene, TileLodState::Full));
    PackBothTiles(scene);

    scene.HeightScale = 2.0f * kHeightScale;
    uint32 scanningUpdates = 0;
    for (uint32 update = 0; update < 30u && (update == 0 || !BothTilesTookTheirNormal(scene)); ++update)
    {
        scene.Stream(streaming, false);
        const TerrainNormalRemakeCounts& counts = scene.Tiled->NormalRemakeCounts;
        if (counts.TilesScanned > 0)
            ++scanningUpdates;
        if (counts.JobsStarted == 0)
            EXPECT_EQ(counts.TilesScanned, 0u) << "update " << update << " scanned the waiting tiles and started no job";
    }
    EXPECT_TRUE(BothTilesTookTheirNormal(scene));
    EXPECT_EQ(scanningUpdates, 1u) << "the scan that starts both jobs";
}

// A remake job that ends with no result frees its tile, and a later update scans for the tile again. The pool shuts down
// after the tiles load, so it refuses every start.
TEST(TerrainStreamedBake, ARemakeJobThatEndsWithNoResultIsScannedForAgain)
{
    StreamedScene scene(false);
    JobSystem::WorkStealingThreadPool pool(2);
    TileStreamingManager streaming(&pool);
    const auto loadDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!BothTilesAre(scene, TileLodState::Full) && std::chrono::steady_clock::now() < loadDeadline)
        scene.Stream(streaming, false);
    ASSERT_TRUE(BothTilesAre(scene, TileLodState::Full)) << "the tiles did not stream in within the deadline";
    PackBothTiles(scene);
    pool.Shutdown();

    scene.HeightScale = 2.0f * kHeightScale;
    uint32 scanningUpdates = 0;
    for (uint32 update = 0; update < 30u && scanningUpdates < 2u; ++update)
    {
        scene.Stream(streaming, false);
        if (scene.Tiled->NormalRemakeCounts.TilesScanned > 0)
            ++scanningUpdates;
    }
    EXPECT_EQ(scanningUpdates, 2u) << "the tiles whose jobs the pool refused were not scanned again";
}

// A job's reference to a tile's heights keeps the heights it took. A write or a replacement while the reference lives
// gives the tile new heights; with no reference left, a write changes the tile's heights in place.
TEST(TerrainStreamedBake, AWriteToATileLeavesTheHeightsThatAJobHolds)
{
    TerrainTileData tile;
    tile.SetHeightfield(Terrain::HeightfieldData(4, 4, 0.25f));
    std::shared_ptr<const Terrain::HeightfieldData> held = tile.ShareHeightfield();
    tile.WritableHeightfield().SetSample(1, 2, 0.75f);
    EXPECT_FLOAT_EQ(held->GetSample(1, 2), 0.25f);
    EXPECT_FLOAT_EQ(tile.Heightfield().GetSample(1, 2), 0.75f);

    held = tile.ShareHeightfield();
    tile.SetHeightfield(Terrain::HeightfieldData(4, 4, 0.5f));
    EXPECT_FLOAT_EQ(held->GetSample(1, 2), 0.75f);
    EXPECT_FLOAT_EQ(tile.Heightfield().GetSample(1, 2), 0.5f);

    held = tile.ShareHeightfield();
    const Terrain::HeightfieldData taken = tile.TakeHeightfield();
    ASSERT_EQ(held->GetSampleCount(), 16u) << "a take while a reference lives moved the shared heights";
    EXPECT_FLOAT_EQ(held->GetSample(1, 2), 0.5f);
    EXPECT_FLOAT_EQ(taken.GetSample(1, 2), 0.5f);

    held.reset();
    const Terrain::HeightfieldData* heights = &tile.Heightfield();
    EXPECT_EQ(&tile.WritableHeightfield(), heights) << "a write with no reference left copied the heights";
}

// A tile in front of the camera takes its remade normal before a nearer tile behind it: the camera over the near side of
// tile (1,0) looks along -X, toward tile (0,0).
TEST(TerrainStreamedBake, AFinishedRemakeInFrontOfTheCameraIsTakenBeforeANearerOneBehindIt)
{
    StreamedScene scene(false);
    JobSystem::WorkStealingThreadPool pool(0);
    StreamingConfig config;
    config.NormalRemakesTakenPerFrame = 1;
    TileStreamingManager streaming(&pool, config);
    const Mathematics::Vector3 camera{1.1f * scene.TileWorld, 50.0f, 0.5f * scene.TileWorld};
    const Mathematics::Vector3 towardTile0{-1.0f, 0.0f, 0.0f};
    for (uint32 update = 0; update < 4u && !BothTilesAre(scene, TileLodState::Full); ++update)
        scene.Stream(streaming, false, camera, towardTile0);
    ASSERT_TRUE(BothTilesAre(scene, TileLodState::Full));
    PackBothTiles(scene);

    scene.HeightScale = 2.0f * kHeightScale;
    for (uint32 update = 0; update < 30u && scene.Tiled->NormalRemakeCounts.NormalsApplied == 0; ++update)
        scene.Stream(streaming, false, camera, towardTile0);
    ASSERT_EQ(scene.Tiled->NormalRemakeCounts.NormalsApplied, 1u);
    EXPECT_EQ(scene.Tile({0, 0})->NormalmapVersion, scene.Tile({0, 0})->HeightfieldVersion)
        << "the tile in front of the camera was not taken first";
    EXPECT_EQ(scene.Tile({1, 0})->NormalmapVersion, 0u) << "the nearer tile behind the camera was taken first";
}

// A Height Scale edit makes the stand-in of each resident Coarse tile again on the job system: the tile takes the
// stand-in that it would build at the new scale and is marked for one whole upload.
TEST(TerrainStreamedBake, AHeightScaleEditRemakesTheStandInOfAResidentCoarseTile)
{
    StreamedScene scene(false);
    JobSystem::WorkStealingThreadPool pool(0);
    StreamingConfig config;
    // No Full job starts beside the coarse ones, and a camera that jumps every update keeps teleport mode on, which
    // loads coarse only: both tiles stay Coarse.
    config.MaxConcurrentJobs = 2;
    config.TeleportThreshold = 0.25f * scene.TileWorld;
    TileStreamingManager streaming(&pool, config);
    CameraTeleportWindow teleport(config.TeleportThreshold, config.TeleportFullDetailWait);
    const Mathematics::Vector3 here{1.0f * scene.TileWorld, 50.0f, 0.5f * scene.TileWorld};
    const Mathematics::Vector3 there{1.5f * scene.TileWorld, 50.0f, 0.5f * scene.TileWorld};
    uint32 update = 0;
    for (; update < 8u; ++update)
        scene.Stream(streaming, false, update % 2 == 0 ? here : there, Mathematics::Vector3{0.0f, 0.0f, 1.0f},
                     &teleport);
    ASSERT_TRUE(BothTilesAre(scene, TileLodState::Coarse)) << "a tile left Coarse while the camera jumped";
    PackBothTiles(scene);

    const float32 editedScale = 2.0f * kHeightScale;
    scene.HeightScale = editedScale;
    uint32 taken = 0;
    for (uint32 after = 0; after < 30u; ++after, ++update)
    {
        scene.Stream(streaming, false, update % 2 == 0 ? here : there, Mathematics::Vector3{0.0f, 0.0f, 1.0f},
                     &teleport);
        taken += scene.Tiled->NormalRemakeCounts.NormalsApplied;
    }
    ASSERT_TRUE(BothTilesAre(scene, TileLodState::Coarse));
    EXPECT_EQ(taken, 2u) << "each Coarse tile takes its remade stand-in once";
    const uint32 tileRes = scene.Tiled->Config.TileConfig.HeightmapWidth;
    for (const TileCoord coord : {TileCoord{0, 0}, TileCoord{1, 0}})
    {
        const TerrainTileData& tile = *scene.Tile(coord);
        ASSERT_NE(tile.CoarseStandIn, nullptr);
        EXPECT_TRUE(tile.CoarseStandIn->Matches(tileRes, scene.TileWorld, editedScale, tile.HeightfieldVersion))
            << "tile (" << coord.X << ", 0) keeps the stand-in of the old height scale";
        EXPECT_TRUE(tile.HeightfieldDirty) << "tile (" << coord.X << ", 0) is not marked for its upload";
        CoarseTileStandIn atTheEditedScale;
        BuildCoarseTileStandIn(tile.Heightfield(), tileRes, scene.TileWorld, editedScale, atTheEditedScale);
        EXPECT_EQ(tile.CoarseStandIn->Normalmap, atTheEditedScale.Normalmap) << "tile (" << coord.X << ", 0)";
    }
}

// A Coarse tile whose heights change after its stand-in remake starts and before the remake is applied keeps the
// stand-in it had: the remake was made from the older heights. The new heights are written and uploaded through the
// tile, as a GPU height readback does.
TEST(TerrainStreamedBake, AStandInRemadeFromOlderHeightsIsNotApplied)
{
    StreamedScene scene(false);
    JobSystem::WorkStealingThreadPool pool(0);
    StreamingConfig config;
    config.MaxConcurrentJobs = 2;
    config.TeleportThreshold = 0.25f * scene.TileWorld;
    TileStreamingManager streaming(&pool, config);
    CameraTeleportWindow teleport(config.TeleportThreshold, config.TeleportFullDetailWait);
    const Mathematics::Vector3 here{1.0f * scene.TileWorld, 50.0f, 0.5f * scene.TileWorld};
    const Mathematics::Vector3 there{1.5f * scene.TileWorld, 50.0f, 0.5f * scene.TileWorld};
    uint32 update = 0;
    for (; update < 8u; ++update)
        scene.Stream(streaming, false, update % 2 == 0 ? here : there, Mathematics::Vector3{0.0f, 0.0f, 1.0f},
                     &teleport);
    ASSERT_TRUE(BothTilesAre(scene, TileLodState::Coarse)) << "a tile left Coarse while the camera jumped";
    PackBothTiles(scene);

    scene.HeightScale = 2.0f * kHeightScale;
    for (uint32 after = 0; after < 30u && scene.Tiled->NormalRemakeCounts.JobsStarted == 0; ++after, ++update)
        scene.Stream(streaming, false, update % 2 == 0 ? here : there, Mathematics::Vector3{0.0f, 0.0f, 1.0f},
                     &teleport);
    ASSERT_EQ(scene.Tiled->NormalRemakeCounts.JobsStarted, 2u);
    TerrainTileData& moved = *scene.Tiled->Tiles.at(TileCoord{0, 0});
    moved.MarkFullDirty();
    moved.ClearDirty();
    const CoarseTileStandIn* kept = moved.CoarseStandIn.get();

    scene.Stream(streaming, false, update % 2 == 0 ? here : there, Mathematics::Vector3{0.0f, 0.0f, 1.0f}, &teleport);
    EXPECT_EQ(scene.Tiled->NormalRemakeCounts.NormalsApplied, 1u) << "only the tile with unchanged heights applies";
    EXPECT_EQ(moved.CoarseStandIn.get(), kept) << "the stand-in remade from the older heights was applied";
    EXPECT_FALSE(moved.HeightfieldDirty) << "the dropped remake marked an upload";
}

// A height scale of 0 is a legal terrain: its Full job composes the tile, with the bytes of the frame's arrival bake at
// the component's scale of 0. The scene has a rules row and no height effect, so the heights stay finite.
TEST(TerrainStreamedBake, ATerrainWithAHeightScaleOf0IsComposedByItsJobAsTheFrameComposesIt)
{
    RestartTerrainAndSplineServices();
    TiledTerrainConfig config{};
    config.Base = TerrainTests::GeneratedNoiseBase();
    config.WorldSizeX = 2.0f * kSceneTileWorld;
    config.WorldSizeZ = kSceneTileWorld;
    config.HeightScale = kHeightScale;
    config.SamplesPerMeter = 1.0f;
    const TiledTerrainHandle handle = TerrainService::Get().CreateTiledTerrain(config);
    TiledTerrainData& tiled = *TerrainService::Get().GetTiledTerrainData(handle);
    ECS::World world;
    EnableTerrainModifierLifecycleEvents(world);
    Components::Terrain terrain{};
    terrain.SizeX = 2.0f * kSceneTileWorld;
    terrain.SizeZ = kSceneTileWorld;
    terrain.HeightScale = 0.0f;
    terrain.TiledTerrainHandle = handle.Index;
    terrain.TiledTerrainGeneration = handle.Generation;
    const auto terrainEntity = world.CreateEntity();
    world.AddComponentImmediate<Components::Terrain>(terrainEntity, terrain);
    world.AddComponentImmediate<Components::WorldTransform>(
        terrainEntity, TerrainTests::TransformOfATerrainWithItsCornerAt(handle, terrain));
    AddHeightRulesRow(world);
    TerrainModifierSystem system;
    TickAndSwap(world, system);
    ASSERT_NE(tiled.GatheredModifierStack, nullptr);

    const TileCoord coord{1, 0};
    std::vector<float32> jobHeights;
    std::vector<uint8> jobSplat;
    {
        JobSystem::WorkStealingThreadPool pool(2);
        TileStreamingManager streaming(&pool);
        const std::vector<Mathematics::WorldPosition> cameras{
            Mathematics::WorldPosition{1.5f * kSceneTileWorld, 50.0f, 0.5f * kSceneTileWorld}};
        const TileComposeTerrainValues zeroScale{.HeightScale = 0.0f, .WorldOriginY = 0.0f};
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        const TerrainTileData* arrival = nullptr;
        while (!(arrival && arrival->LodState == TileLodState::Full) && std::chrono::steady_clock::now() < deadline)
        {
            streaming.Update(handle, tiled, TerrainService::Get(), cameras, Mathematics::Vector3{0.0f, 0.0f, 1.0f},
                             4.0f * kSceneTileWorld, 1.0f / 60.0f, zeroScale, true, false);
            const auto it = tiled.Tiles.find(coord);
            arrival = it != tiled.Tiles.end() ? it->second.get() : nullptr;
        }
        ASSERT_TRUE(arrival && arrival->LodState == TileLodState::Full)
            << "the tile did not stream in within the deadline";
        ASSERT_TRUE(arrival->ModifiersApplied) << "the Full job composes a terrain with a height scale of 0";
        jobHeights = Samples(arrival->Heightfield());
        jobSplat = arrival->Splatmap;
    }
    EXPECT_TRUE(std::all_of(jobHeights.begin(), jobHeights.end(), [](float32 h) { return std::isfinite(h); }));

    // The frame's arrival bake of the same tile, from the base heights that a base-only job leaves. No height modifier
    // reaches the tile, so the frame keeps the heights it arrives with.
    TerrainService::Get().UnloadTile(handle, coord);
    TerrainTileData& frameTile = *TerrainService::Get().LoadTile(handle, coord);
    frameTile.LodState = TileLodState::Full;
    ASSERT_FALSE(frameTile.ModifiersApplied) << "the base tile waits for the frame's arrival bake";
    for (uint32 frame = 0; frame < 32u && !frameTile.ModifiersApplied; ++frame)
        TickAndSwap(world, system);
    ASSERT_TRUE(frameTile.ModifiersApplied) << "the frame's arrival bake";
    EXPECT_EQ(Samples(frameTile.Heightfield()), jobHeights) << "the frame's arrival bake";
    EXPECT_EQ(frameTile.Splatmap, jobSplat) << "the frame's arrival bake";
    SplineECS::SplineService::Shutdown();
    TerrainService::Shutdown();
}

namespace
{
// Waits until the pool runs and holds no job, so that every job the stream started has ended.
void WaitForThePoolsJobs(const JobSystem::WorkStealingThreadPool& pool)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (pool.GetPendingTasksApprox() > 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
}

// Streams tile (1,0) until its composing Full job ends, moves the stack, then counts the updates until the tile is Full
// and the frames until its modifiers are applied. Each update waits for the jobs it started.
struct StackMovedCost
{
    uint32 UpdatesUntilFull = 0;
    uint32 FramesUntilApplied = 0;
    bool FullWithModifiersApplied = false;
};

StackMovedCost StreamAResultWhoseStackMoved(uint32 workers)
{
    StreamedScene scene(true);
    JobSystem::WorkStealingThreadPool pool(workers);
    TileStreamingManager streaming(&pool);
    const TileCoord coord{1, 0};
    for (uint32 update = 0; update < 8u && !scene.Tile(coord); ++update)
    {
        scene.Stream(streaming);
        WaitForThePoolsJobs(pool);
    }
    StackMovedCost cost;
    if (scene.Tile(coord) == nullptr)
    {
        ADD_FAILURE() << "the tile did not stream in";
        return cost;
    }
    const TerrainTileData& tile = *scene.Tile(coord);
    EXPECT_EQ(tile.LodState, TileLodState::Coarse);
    scene.World.GetComponentForWrite<Components::TerrainNoiseEffect>(scene.Authored.Noise)->Amplitude = 9.0f;
    TickAndSwap(scene.World, scene.System);

    while (cost.UpdatesUntilFull < 16u && tile.LodState != TileLodState::Full)
    {
        scene.Stream(streaming);
        WaitForThePoolsJobs(pool);
        ++cost.UpdatesUntilFull;
    }
    cost.FullWithModifiersApplied = tile.ModifiersApplied;
    while (cost.FramesUntilApplied < 64u && !tile.ModifiersApplied)
    {
        TickAndSwap(scene.World, scene.System);
        scene.Stream(streaming);
        ++cost.FramesUntilApplied;
    }
    EXPECT_TRUE(tile.ModifiersApplied);
    const ComposedTile current = ComposeFromTheCurrentStack(*scene.Tiled, coord);
    EXPECT_EQ(Samples(tile.Heightfield()), Samples(current.Heightfield)) << workers << " workers";
    EXPECT_EQ(tile.Splatmap, current.Splatmap) << workers << " workers";
    return cost;
}
} // namespace

// A Full result whose stack moved before its integrate is not shown: the tile stays Coarse until the result of a
// base-only job lands, then the frame composes it from the new stack. The test's properties hold each pool's counts.
TEST(TerrainStreamedBake, AResultWhoseStackMovedTurnsTheTileFullFromOneBaseOnlyJob)
{
    for (const uint32 workers : {0u, 2u})
    {
        const StackMovedCost cost = StreamAResultWhoseStackMoved(workers);
        const std::string arm = "workers" + std::to_string(workers);
        RecordProperty(arm + "_updates_until_full", static_cast<int>(cost.UpdatesUntilFull));
        RecordProperty(arm + "_frames_until_applied", static_cast<int>(cost.FramesUntilApplied));
        EXPECT_FALSE(cost.FullWithModifiersApplied) << arm << ": the tile turned Full from the moved stack's result";
        EXPECT_LE(cost.UpdatesUntilFull, 3u) << arm << ": a drop, a base-only dispatch and its integrate";
    }
}

// The Coarse job composes the coarse splat from the published stack: the tile arrives Coarse with the bytes of the
// modifier system's coarse pass. A coarse splat composed under a stack that moved is left to that pass.
TEST(TerrainStreamedBake, ACoarseTileArrivesWithTheCoarseSplatItsJobComposed)
{
    const TileCoord coord{1, 0};
    {
        StreamedScene scene(false);
        AddHeightRulesRow(scene.World);
        TickAndSwap(scene.World, scene.System);
        JobSystem::WorkStealingThreadPool pool(0);
        TileStreamingManager streaming(&pool);
        scene.Stream(streaming);
        TerrainTileData& coarse = *scene.Tiled->Tiles.at(coord);
        ASSERT_EQ(coarse.LodState, TileLodState::Coarse);
        EXPECT_TRUE(coarse.CoarseSplatBaked) << "the Coarse job did not compose the coarse splat";
        const std::vector<uint8> jobSplat = coarse.Splatmap;
        ASSERT_NE(jobSplat, std::vector<uint8>(jobSplat.size(), 0u)) << "the scene paints nothing on the tile";

        coarse.CoarseSplatBaked = false;
        TickAndSwap(scene.World, scene.System);
        ASSERT_TRUE(coarse.CoarseSplatBaked);
        EXPECT_EQ(coarse.Splatmap, jobSplat) << "the modifier system's coarse pass";
    }
    StreamedScene scene(true);
    JobSystem::WorkStealingThreadPool pool(2);
    TileStreamingManager streaming(&pool);
    scene.Stream(streaming);
    scene.World.GetComponentForWrite<Components::TerrainNoiseEffect>(scene.Authored.Noise)->Amplitude = 9.0f;
    TickAndSwap(scene.World, scene.System);
    WaitForThePoolsJobs(pool);
    scene.Stream(streaming);
    ASSERT_NE(scene.Tile(coord), nullptr);
    EXPECT_FALSE(scene.Tile(coord)->CoarseSplatBaked) << "a coarse splat composed under a stack that moved was kept";
}

namespace
{
// The coarse splat of `tile` at the set's tile resolution as the frame's upload takes it, and the bytes the frame
// upsamples from the tile's coarse splat. FromStandIn is true when the frame took the stand-in's splat.
struct CoarseSplatUpload
{
    std::vector<uint8> Uploaded;
    std::vector<uint8> FrameUpsample;
    bool FromStandIn = false;
};

CoarseSplatUpload UploadCoarseSplat(const TiledTerrainData& tiled, const TerrainTileData& tile,
                                    const CoarseTileStandIn* standIn)
{
    const uint32 tileRes = tiled.Config.TileConfig.HeightmapWidth;
    CoarseSplatUpload upload;
    UpsampleSplatmapBilinear(tile.Splatmap.data(), tile.SplatmapWidth, upload.FrameUpsample, tileRes);
    std::vector<uint8> scratch;
    const uint8* texels = CoarseSplatAtTileRes(standIn, tile.Splatmap, tile.SplatmapWidth, tileRes, scratch);
    upload.FromStandIn = standIn != nullptr && texels == standIn->Splatmap.data() && scratch.empty();
    upload.Uploaded.assign(texels, texels + static_cast<size_t>(tileRes) * tileRes * 4u);
    return upload;
}
} // namespace

// The Coarse job upsamples the coarse splat to the tile's resolution: the frame uploads the stand-in's splat, the bytes
// it would upsample from the tile's splat, and upsamples nothing.
TEST(TerrainStreamedBake, ACoarseTileArrivesWithItsSplatUpsampledByItsJob)
{
    StreamedScene scene(false);
    AddHeightRulesRow(scene.World);
    TickAndSwap(scene.World, scene.System);
    JobSystem::WorkStealingThreadPool pool(0);
    TileStreamingManager streaming(&pool);
    scene.Stream(streaming);
    const TerrainTileData& coarse = *scene.Tiled->Tiles.at(TileCoord{1, 0});
    ASSERT_EQ(coarse.LodState, TileLodState::Coarse);
    ASSERT_TRUE(coarse.CoarseSplatBaked);
    ASSERT_NE(coarse.CoarseStandIn, nullptr);
    ASSERT_NE(coarse.Splatmap, std::vector<uint8>(coarse.Splatmap.size(), 0u)) << "the scene paints nothing on the tile";

    const CoarseSplatUpload upload = UploadCoarseSplat(*scene.Tiled, coarse, coarse.CoarseStandIn.get());
    EXPECT_TRUE(upload.FromStandIn) << "the frame upsampled the splat that the Coarse job carried";
    EXPECT_EQ(upload.Uploaded, upload.FrameUpsample);
}

// An edit while the Coarse job runs: the tile arrives with the old stack's splat and shows it as the frame would. The
// modifier system's coarse pass then composes the new stack's splat: the frame upsamples it, not the stand-in's.
TEST(TerrainStreamedBake, ACoarseSplatComposedAgainAfterItsJobIsUpsampledByTheFrame)
{
    StreamedScene scene(false);
    AddHeightRulesRow(scene.World);
    TickAndSwap(scene.World, scene.System);
    JobSystem::WorkStealingThreadPool pool(2);
    TileStreamingManager streaming(&pool);
    const TileCoord coord{1, 0};
    scene.Stream(streaming);
    scene.World.Query<ECS::Write<Components::TerrainSurfaceRulesEffect>>().Each(
        [](Components::TerrainSurfaceRulesEffect& rules) { rules.Rules[0].MaterialSlot = 2; });
    TickAndSwap(scene.World, scene.System);
    for (uint32 update = 0; update < 8u && !scene.Tile(coord); ++update)
    {
        WaitForThePoolsJobs(pool);
        scene.Stream(streaming);
    }
    ASSERT_NE(scene.Tile(coord), nullptr) << "the tile did not stream in";
    const TerrainTileData& coarse = *scene.Tile(coord);
    ASSERT_EQ(coarse.LodState, TileLodState::Coarse);
    ASSERT_FALSE(coarse.CoarseSplatBaked) << "the job's splat was taken as the new stack's";
    const std::shared_ptr<const CoarseTileStandIn> standIn = coarse.CoarseStandIn;
    ASSERT_NE(standIn, nullptr);
    const CoarseSplatUpload atArrival = UploadCoarseSplat(*scene.Tiled, coarse, standIn.get());
    EXPECT_TRUE(atArrival.FromStandIn) << "the arrival upsampled the splat that the Coarse job carried";
    EXPECT_EQ(atArrival.Uploaded, atArrival.FrameUpsample);

    const std::vector<uint8> jobSplat = coarse.Splatmap;
    TickAndSwap(scene.World, scene.System);
    ASSERT_TRUE(coarse.CoarseSplatBaked);
    ASSERT_NE(coarse.Splatmap, jobSplat) << "the edit did not move the coarse splat";
    const CoarseSplatUpload afterPass = UploadCoarseSplat(*scene.Tiled, coarse, standIn.get());
    EXPECT_FALSE(afterPass.FromStandIn) << "the stand-in's splat of the old stack was taken";
    EXPECT_EQ(afterPass.Uploaded, afterPass.FrameUpsample);
}

// The stand-in's splat is read only at the tile size it was built for. At a smaller or a larger tile the frame upsamples
// the same coarse splat into its scratch, so no reader of tileRes^2 texels runs past the end of the stand-in's splat.
TEST(TerrainStreamedBake, ACoarseStandInSplatIsReadOnlyAtTheTileSizeItWasBuiltFor)
{
    constexpr uint32 kStandInCoarseDim = 5;
    constexpr uint32 kStandInTileRes = 17;
    std::vector<uint8> coarseSplat(static_cast<size_t>(kStandInCoarseDim) * kStandInCoarseDim * 4u);
    for (size_t texel = 0; texel < coarseSplat.size(); ++texel)
        coarseSplat[texel] = static_cast<uint8>(texel * 7u);
    CoarseTileStandIn standIn;
    UpsampleCoarseSplatIntoStandIn(coarseSplat, kStandInCoarseDim, kStandInTileRes, standIn);
    std::vector<uint8> unusedScratch;
    ASSERT_EQ(CoarseSplatAtTileRes(&standIn, coarseSplat, kStandInCoarseDim, kStandInTileRes, unusedScratch),
              standIn.Splatmap.data())
        << "the stand-in's splat was not taken at its own tile size";

    for (const uint32 askedRes : {kStandInTileRes - 8u, kStandInTileRes + 16u})
    {
        std::vector<uint8> scratch;
        const uint8* texels = CoarseSplatAtTileRes(&standIn, coarseSplat, kStandInCoarseDim, askedRes, scratch);
        EXPECT_EQ(texels, scratch.data()) << "the stand-in built at " << kStandInTileRes << " was read at " << askedRes;
        EXPECT_EQ(scratch.size(), static_cast<size_t>(askedRes) * askedRes * 4u);
    }
}

// A tile that turns Full composed shows no stand-in, so the colour map composes its splat in the next modifier update.
TEST(TerrainStreamedBake, TheColorMapComposesATileThatTurnsFullComposedInTheNextUpdate)
{
    StreamedScene scene(true);
    JobSystem::WorkStealingThreadPool pool(0);
    TileStreamingManager streaming(&pool, TerrainTests::StreamingConfigBoundByTilesOnly());
    const TileCoord coord{1, 0};
    scene.Stream(streaming);
    scene.Stream(streaming);
    const TerrainTileData& tile = *scene.Tile(coord);
    ASSERT_EQ(tile.LodState, TileLodState::Full);
    ASSERT_TRUE(tile.ModifiersApplied);
    EXPECT_TRUE(tile.SplatColorDirty.Whole);
    TickAndSwap(scene.World, scene.System);
    EXPECT_FALSE(tile.SplatColorDirty.Whole) << "the colour map did not compose the tile's splat";
    EXPECT_EQ(tile.ColorMap.Width, tile.SplatmapWidth);
}

// A tile evicted while its composing Full job runs, then streamed back: the old job's result is dropped, and the tile
// turns Full composed by the jobs of its return (cases 4 and 26).
TEST(TerrainStreamedBake, ATileEvictedWhileItsComposingJobRunsTakesTheJobOfItsReturn)
{
    StreamedScene scene(true, kTileWorld);
    JobSystem::WorkStealingThreadPool pool(2);
    TileStreamingManager streaming(&pool);
    const TileCoord coord{1, 0};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (scene.Tile(coord) == nullptr && std::chrono::steady_clock::now() < deadline)
        scene.Stream(streaming);
    ASSERT_NE(scene.Tile(coord), nullptr);
    ASSERT_EQ(scene.Tile(coord)->LodState, TileLodState::Coarse);

    // The coarse integrate of the last update started the Full job, which composes 1025 x 1025 samples. Camera steps
    // under the manager's teleport jump (2000 m) leave the unload radius (6144 m) and come back.
    for (const float32 z : {2400.0f, 4300.0f, 6200.0f, 8100.0f})
        scene.Stream(streaming, true, Mathematics::Vector3{1.5f * kTileWorld, 50.0f, z});
    ASSERT_EQ(scene.Tile(coord), nullptr) << "the tile was not evicted";
    for (const float32 z : {6200.0f, 4300.0f, 2400.0f})
        scene.Stream(streaming, true, Mathematics::Vector3{1.5f * kTileWorld, 50.0f, z});
    scene.Stream(streaming);
    WaitForThePoolsJobs(pool);
    const TerrainTileData* tile = scene.Tile(coord);
    while (!(tile && tile->LodState == TileLodState::Full) && std::chrono::steady_clock::now() < deadline)
    {
        scene.Stream(streaming);
        tile = scene.Tile(coord);
        ASSERT_FALSE(tile && tile->LodState == TileLodState::Full && !tile->ModifiersApplied)
            << "the tile turned Full before its modifiers were applied";
    }
    ASSERT_TRUE(tile && tile->LodState == TileLodState::Full) << "the tile did not stream back in";
    EXPECT_EQ(HeightHash(*tile), kPinnedTile1Hash);
}

// A set made again in the slot of a set whose composing Full job has delivered (a reload): the stream starts over, and
// the new set's tile streams in from its own jobs, never from the old set's result (case 12).
TEST(TerrainStreamedBake, ASetMadeAgainInItsSlotTakesNoResultOfTheOldSet)
{
    StreamedScene scene(true, kTileWorld);
    JobSystem::WorkStealingThreadPool pool(0);
    TileStreamingManager streaming(&pool, TerrainTests::StreamingConfigBoundByTilesOnly());
    const TileCoord coord{1, 0};
    scene.Stream(streaming);
    const TiledTerrainHandle oldSet = scene.Handle;
    const std::shared_ptr<const ModifierStack> stack = scene.Tiled->GatheredModifierStack;
    const ModifierBakeKeys keys = scene.Tiled->GatheredModifierKeys;
    const TiledTerrainConfig config = scene.Tiled->Config;
    TerrainService::Get().DestroyTiledTerrain(oldSet);
    scene.Handle = TerrainService::Get().CreateTiledTerrain(config);
    scene.Tiled = TerrainService::Get().GetTiledTerrainData(scene.Handle);
    ASSERT_EQ(scene.Handle.Index, oldSet.Index) << "the new set must take the old set's slot";
    // The publish of the same stack on the new set, as the modifier update after a reload makes it.
    scene.Tiled->GatheredModifierStack = stack;
    scene.Tiled->GatheredModifierKeys = keys;

    scene.Stream(streaming);
    ASSERT_NE(scene.Tile(coord), nullptr);
    EXPECT_EQ(scene.Tile(coord)->LodState, TileLodState::Coarse) << "the old set's Full result reached the new set";
    scene.Stream(streaming);
    ASSERT_EQ(scene.Tile(coord)->LodState, TileLodState::Full);
    EXPECT_TRUE(scene.Tile(coord)->ModifiersApplied);
    EXPECT_EQ(HeightHash(*scene.Tile(coord)), kPinnedTile1Hash);
}

// The extraction system streams a set whose config differs from its component with no compose values: a result
// composed before is not shown, and the tile turns Full with the base only.
TEST(TerrainStreamedBake, ARetiringSetsArrivalComposesNothing)
{
    StreamedScene scene(true);
    JobSystem::WorkStealingThreadPool pool(0);
    TileStreamingManager streaming(&pool, TerrainTests::StreamingConfigBoundByTilesOnly());
    const TileCoord coord{1, 0};
    scene.Stream(streaming);
    scene.Stream(streaming, false);
    ASSERT_NE(scene.Tile(coord), nullptr);
    EXPECT_EQ(scene.Tile(coord)->LodState, TileLodState::Coarse) << "a composed result was shown for a retiring set";
    scene.Stream(streaming, false);
    ASSERT_EQ(scene.Tile(coord)->LodState, TileLodState::Full);
    EXPECT_FALSE(scene.Tile(coord)->ModifiersApplied);
}

// A dab on a zone moves the gather count: a Full result composed before the dab is not shown, and the tile ends with
// the dab's bytes.
TEST(TerrainStreamedBake, ADabOnAZoneDuringAComposingJobEndsInTheTile)
{
    StreamedScene scene(false);
    const GUID payload = GUID::Generate();
    TerrainZonePayload zeros;
    zeros.Allocate(ZonePayloadFormat::SculptOffsetR32F, 33, 33);
    TerrainService::Get().SeedZonePayloadForTests(payload, std::move(zeros));
    scene.World.EnableLifecycleEvents<Components::TerrainSculptZone>();
    const auto zoneEntity = scene.World.CreateEntity();
    Components::TerrainSculptZone zone{};
    zone.ExtentX = 256.0f;
    zone.ExtentZ = 256.0f;
    zone.Falloff = 0.0f;
    zone.Priority = 1000.0f;
    zone.Blend = Components::TerrainModifierBlend::Add;
    zone.PayloadRef.Set(payload);
    scene.World.AddComponentImmediate<Components::TerrainSculptZone>(zoneEntity, zone);
    Components::WorldTransform zoneTransform{};
    zoneTransform.Position = Mathematics::WorldPosition{1.5 * scene.TileWorld, 0.0, 0.5 * scene.TileWorld};
    scene.World.AddComponentImmediate<Components::WorldTransform>(zoneEntity, zoneTransform);
    TickAndSwap(scene.World, scene.System);
    ASSERT_NE(scene.Tiled->GatheredModifierStack, nullptr);

    JobSystem::WorkStealingThreadPool pool(0);
    TileStreamingManager streaming(&pool);
    const TileCoord coord{1, 0};
    scene.Stream(streaming);
    const ComposedTile beforeDab = ComposeFromTheCurrentStack(*scene.Tiled, coord);
    const uint64 gatherOfTheJob = scene.Tiled->GatheredModifierKeys.StackGeneration;
    {
        std::optional<ZoneTexelWriter> writer = TerrainService::Get().EditZoneTexels(payload);
        ASSERT_TRUE(writer.has_value());
        for (uint32 z = 12; z < 20u; ++z)
            for (uint32 x = 12; x < 20u; ++x)
                writer->Offset(x, z) += 20.0f;
    }
    TerrainService::Get().NotifyZonePayloadEdited(payload, 12, 12, 20, 20);
    TickAndSwap(scene.World, scene.System);
    EXPECT_NE(scene.Tiled->GatheredModifierKeys.StackGeneration, gatherOfTheJob) << "the dab did not move G";

    const TerrainTileData& tile = *scene.Tile(coord);
    for (uint32 update = 0; update < 4u && tile.LodState != TileLodState::Full; ++update)
        scene.Stream(streaming);
    ASSERT_EQ(tile.LodState, TileLodState::Full);
    for (uint32 frame = 0; frame < 32u && !tile.ModifiersApplied; ++frame)
        TickAndSwap(scene.World, scene.System);
    ASSERT_TRUE(tile.ModifiersApplied);
    const ComposedTile afterDab = ComposeFromTheCurrentStack(*scene.Tiled, coord);
    ASSERT_NE(Samples(beforeDab.Heightfield), Samples(afterDab.Heightfield)) << "the dab must change the tile";
    EXPECT_EQ(Samples(tile.Heightfield()), Samples(afterDab.Heightfield)) << "the tile must show the dab";
}

// A height write on a Coarse tile while its Full job runs moves the tile's heightfield version: the composed result is
// not shown, and the tile turns Full from a base-only job for the frame to compose. No engine path writes a Coarse
// tile's heights during its job; the test writes them through the tile, as a GPU height readback does.
TEST(TerrainStreamedBake, AHeightWriteOnACoarseTileDuringItsFullJobLeavesTheTileToTheFrameBake)
{
    StreamedScene scene(true, kTileWorld);
    JobSystem::WorkStealingThreadPool pool(0);
    TileStreamingManager streaming(&pool, TerrainTests::StreamingConfigBoundByTilesOnly());
    const TileCoord coord{1, 0};
    scene.Stream(streaming);
    ASSERT_NE(scene.Tile(coord), nullptr);
    ASSERT_EQ(scene.Tile(coord)->LodState, TileLodState::Coarse) << "no Full job ran between two updates";

    TerrainTileData& tile = *scene.Tiled->Tiles.at(coord);
    tile.WritableHeightfield().SetSample(0, 0, tile.Heightfield().GetSample(0, 0) + 1.0f);
    tile.MarkRegionDirty(0, 0, 1, 1);
    scene.Stream(streaming);
    EXPECT_EQ(tile.LodState, TileLodState::Coarse) << "the tile turned Full composed over heights that moved";

    scene.Stream(streaming);
    ASSERT_EQ(tile.LodState, TileLodState::Full) << "the base-only job was not taken in the update that started it";
    EXPECT_FALSE(tile.ModifiersApplied) << "a base-only result must leave the compose to the frame";
    for (uint32 frame = 0; frame < 32u && !tile.ModifiersApplied; ++frame)
        TickAndSwap(scene.World, scene.System);
    ASSERT_TRUE(tile.ModifiersApplied);
    EXPECT_EQ(HeightHash(tile), kPinnedTile1Hash);
}

// A whole upload, as a set's textures made again need, moves no heights: a Coarse tile marked for it while its Full job
// runs turns Full from that job. On the Full tile, a region edit that waits for the upload then takes the whole tile.
TEST(TerrainStreamedBake, AWholeUploadMarkKeepsTheFullJobsResultAndTakesTheWholeTile)
{
    StreamedScene scene(true);
    JobSystem::WorkStealingThreadPool pool(0);
    TileStreamingManager streaming(&pool, TerrainTests::StreamingConfigBoundByTilesOnly());
    const TileCoord coord{1, 0};
    scene.Stream(streaming);
    ASSERT_NE(scene.Tile(coord), nullptr);
    ASSERT_EQ(scene.Tile(coord)->LodState, TileLodState::Coarse) << "no Full job ran between two updates";

    TerrainTileData& tile = *scene.Tiled->Tiles.at(coord);
    tile.MarkForWholeUpload();
    scene.Stream(streaming);
    ASSERT_EQ(tile.LodState, TileLodState::Full) << "the whole upload dropped the Full job's result";
    EXPECT_TRUE(tile.ModifiersApplied);

    const DirtyRegionLog::Region wholeTile{0, 0, static_cast<int32>(tile.Heightfield().GetWidth()),
                                           static_cast<int32>(tile.Heightfield().GetHeight())};
    tile.MarkRegionDirty(4, 4, 8, 8);
    tile.MarkForWholeUpload();
    DirtyRegionLog::Region waiting;
    ASSERT_TRUE(tile.HeightfieldDirtyLog.CollectSince(tile.NormalmapVersion, waiting));
    EXPECT_TRUE(waiting.Contains(wholeTile)) << "a region edit before a whole upload must not take the region path";
}

// A composed Full arrival widens the set's height range to the composed tile; the height page driver reads that range
// for its pages. The raised area lifts tile (1,0) above the range its Coarse arrival left.
TEST(TerrainStreamedBake, AComposedArrivalWidensTheSetsHeightRangeToTheComposedTile)
{
    StreamedScene scene(true);
    scene.World.GetComponentForWrite<Components::TerrainFlattenEffect>(scene.Authored.Area)->TargetHeight = 200.0f;
    TickAndSwap(scene.World, scene.System);
    JobSystem::WorkStealingThreadPool pool(0);
    TileStreamingManager streaming(&pool, TerrainTests::StreamingConfigBoundByTilesOnly());
    const TileCoord coord{1, 0};
    scene.Stream(streaming);
    ASSERT_NE(scene.Tile(coord), nullptr);
    ASSERT_EQ(scene.Tile(coord)->LodState, TileLodState::Coarse) << "no Full job ran between two updates";
    const float32 maxAfterCoarse = scene.Tiled->CachedGlobalMaxH;
    const ComposedTile current = ComposeFromTheCurrentStack(*scene.Tiled, coord);
    ASSERT_GT(current.CachedMaxH, maxAfterCoarse) << "the raised area must lift the tile above the set's range";

    scene.Stream(streaming);
    ASSERT_EQ(scene.Tile(coord)->LodState, TileLodState::Full);
    EXPECT_EQ(scene.Tiled->CachedGlobalMaxH, current.CachedMaxH) << "the set's range must hold the composed tile";
}

// A Full job that ended before teleport mode gave its tile up delivers a result that the tracker no longer waits for.
// It is not shown: teleport mode loads coarse only. On a pool with no worker the result waits for the next update.
TEST(TerrainStreamedBake, AFullResultThatTeleportModeGaveUpIsNotShown)
{
    StreamedScene scene(true, kTileWorld);
    JobSystem::WorkStealingThreadPool pool(0);
    TileStreamingManager streaming(&pool);
    CameraTeleportWindow teleport(streaming.GetConfig().TeleportThreshold,
                                  streaming.GetConfig().TeleportFullDetailWait);
    const Mathematics::Vector3 nearCamera{1.5f * kTileWorld, 50.0f, 0.5f * kTileWorld};
    const Mathematics::Vector3 forward{0.0f, 0.0f, 1.0f};
    const TileCoord coord{1, 0};
    scene.Stream(streaming, true, nearCamera, forward, &teleport);
    ASSERT_NE(scene.Tile(coord), nullptr);
    ASSERT_EQ(scene.Tile(coord)->LodState, TileLodState::Coarse) << "no Full job ran between two updates";

    // A jump over the teleport threshold (2000 m) to beyond the streaming radius (4096 m) and inside the unload radius
    // (6144 m): the tracker gives the tile up, and the tile stays resident.
    scene.Stream(streaming, true, Mathematics::Vector3{1.5f * kTileWorld, 50.0f, 0.5f * kTileWorld + 5000.0f}, forward,
                 &teleport);
    ASSERT_NE(scene.Tile(coord), nullptr) << "the tile was unloaded";
    EXPECT_EQ(scene.Tile(coord)->LodState, TileLodState::Coarse) << "a result that the tracker gave up was shown";

    const TerrainTileData* tile = scene.Tile(coord);
    for (uint32 update = 0; update < 64u && !(tile && tile->LodState == TileLodState::Full); ++update)
    {
        scene.Stream(streaming, true, nearCamera, forward, &teleport);
        tile = scene.Tile(coord);
        ASSERT_FALSE(tile && tile->LodState == TileLodState::Full && !tile->ModifiersApplied)
            << "the tile turned Full before its modifiers were applied";
    }
    ASSERT_TRUE(tile && tile->LodState == TileLodState::Full) << "the tile did not stream back in";
    EXPECT_EQ(HeightHash(*tile), kPinnedTile1Hash);
}

namespace
{

constexpr uint32 kHeldRowTiles = 8u;
// Tile 0's center is the only one in this radius of kTile0CenterX; the far position is between two tiles.
constexpr float32 kHeldRowRadius = 1000.0f;
constexpr float32 kTile0CenterX = 0.5f * kTileWorld;

// One bit per tile of the row: the tiles whose base fill waits, and the tiles whose fill has started.
struct TileFillGate
{
    std::atomic<uint32> Held = 0u;
    std::atomic<uint32> Started = 0u;
};

// A flat base whose fill of a held tile waits on its worker until the test releases the tile. A fill's row starts at
// its tile's corner, so the row's first X names the tile.
class HeldTileBase final : public ITerrainHeightFunction
{
public:
    explicit HeldTileBase(std::shared_ptr<TileFillGate> gate)
        : m_Gate(std::move(gate))
    {
    }
    void HeightRow(float32, std::span<const float32> x, float32, std::span<float32> outMeters) const override
    {
        const uint32 tile = 1u << static_cast<uint32>(std::lround(x.front() / kTileWorld));
        m_Gate->Started.fetch_or(tile);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while ((m_Gate->Held.load() & tile) != 0u && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        std::ranges::fill(outMeters, 0.0f);
    }
    TerrainHeightRange HeightRange(float32, float32, float32, float32, float32) const override
    {
        return {0.0f, 1.0f};
    }

private:
    std::shared_ptr<TileFillGate> m_Gate;
};

// A row of eight tiles whose base fills are all held, streamed by a manager that runs `maxConcurrentJobs` jobs at a time
// on a pool with free workers.
struct HeldTileRow
{
    explicit HeldTileRow(uint32 maxConcurrentJobs)
        : Streaming{&Pool, StreamingConfig{.MaxConcurrentJobs = maxConcurrentJobs}}
    {
        RestartTerrainAndSplineServices();
        Gate->Held = (1u << kHeldRowTiles) - 1u;
        TiledTerrainConfig config{};
        config.Base.Source = Components::TerrainBaseSource::Function;
        config.Base.HeightFunction =
            std::make_shared<RevocableTerrainHeightFunction>(std::make_unique<HeldTileBase>(Gate));
        config.WorldSizeX = static_cast<float32>(kHeldRowTiles) * kTileWorld;
        config.WorldSizeZ = kTileWorld;
        config.HeightScale = kHeightScale;
        config.SamplesPerMeter = 1.0f;
        Handle = TerrainService::Get().CreateTiledTerrain(config);
        Tiled = TerrainService::Get().GetTiledTerrainData(Handle);
    }

    // Releases every fill and waits for the jobs before the pool and the services go.
    ~HeldTileRow()
    {
        Gate->Held = 0u;
        WaitForThePoolsJobs(Pool);
        SplineECS::SplineService::Shutdown();
        TerrainService::Shutdown();
    }

    // One update with the camera at `cameraX`. Returns the jobs that the update started.
    uint32 Stream(float32 cameraX)
    {
        uint32 started = 0u;
        {
            const JobSystem::WorkStealingThreadPool::PublishCountScope count(started);
            const std::vector<Mathematics::WorldPosition> cameras{
                Mathematics::WorldPosition{cameraX, 50.0f, 0.5f * kTileWorld}};
            Streaming.Update(Handle, *Tiled, TerrainService::Get(), cameras, Mathematics::Vector3{0.0f, 0.0f, 1.0f},
                             kHeldRowRadius, 1.0f / 60.0f,
                             TileComposeTerrainValues{.HeightScale = kHeightScale, .WorldOriginY = 0.0f}, false, false);
        }
        JobsStarted += started;
        return started;
    }

    // True when the fills of every tile in `tiles` have started within the deadline.
    bool WaitUntilStarted(uint32 tiles) const
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while ((Gate->Started.load() & tiles) != tiles && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        return (Gate->Started.load() & tiles) == tiles;
    }

    // Releases tile 0, whose job was cancelled while it ran, and streams until its result lets a job start, then for
    // eight updates more. Returns the jobs that run at the end: each of them waits in the fill of a held tile.
    uint32 JobsRunningAfterTile0Ends(float32 cameraX)
    {
        Gate->Held.fetch_and(~1u);
        const uint32 startedBefore = JobsStarted;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (JobsStarted == startedBefore && std::chrono::steady_clock::now() < deadline)
            Stream(cameraX);
        for (uint32 update = 0; update < 8u; ++update)
            Stream(cameraX);
        // Each job fills one tile, and no tile is started twice.
        while (static_cast<uint32>(std::popcount(Gate->Started.load())) < JobsStarted &&
               std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        return static_cast<uint32>(std::popcount(Gate->Started.load() & Gate->Held.load()));
    }

    std::shared_ptr<TileFillGate> Gate = std::make_shared<TileFillGate>();
    TiledTerrainHandle Handle;
    TiledTerrainData* Tiled = nullptr;
    uint32 JobsStarted = 0u;
    JobSystem::WorkStealingThreadPool Pool{3};
    TileStreamingManager Streaming;
};

} // namespace

// Teleport mode gives up a tile whose job runs. Cancel cannot stop a running job: it ends and delivers its result, so
// it holds its slot until then. No job starts in the slot while it runs, and its result frees the slot once.
TEST(TerrainStreamedBake, AJobThatTeleportModeCancelsWhileItRunsHoldsItsSlotUntilItsResultArrives)
{
    HeldTileRow row{1u};
    ASSERT_EQ(row.Stream(kTile0CenterX), 1u);
    ASSERT_TRUE(row.WaitUntilStarted(1u)) << "the job of tile 0 did not start";

    // A jump over the teleport threshold (2000 m) to between tiles 6 and 7.
    const float32 farX = 7.0f * kTileWorld;
    const uint32 startedWhileItRuns = row.Stream(farX) + row.Stream(farX);
    EXPECT_EQ(startedWhileItRuns, 0u) << "a job started in the slot of the cancelled job that still runs";
    EXPECT_EQ(row.JobsRunningAfterTile0Ends(farX), 1u) << "more jobs run than MaxConcurrentJobs";
}

// The same for a tile that leaves the unload radius (1500 m) while its job runs.
TEST(TerrainStreamedBake, AJobThatAnUnloadCancelsWhileItRunsHoldsItsSlotUntilItsResultArrives)
{
    HeldTileRow row{1u};
    ASSERT_EQ(row.Stream(kTile0CenterX), 1u);
    ASSERT_TRUE(row.WaitUntilStarted(1u)) << "the job of tile 0 did not start";

    // A step under the teleport threshold that leaves tile 0's center 1588 m away and brings tiles 1 and 2 in.
    const float32 nextX = 2100.0f;
    const uint32 startedWhileItRuns = row.Stream(nextX) + row.Stream(nextX);
    EXPECT_EQ(startedWhileItRuns, 0u) << "a job started in the slot of the cancelled job that still runs";
    EXPECT_EQ(row.JobsRunningAfterTile0Ends(nextX), 1u) << "more jobs run than MaxConcurrentJobs";
}

// Teleport mode gives up two running jobs. The result of the first frees one slot while the second job still runs, so
// one job starts in it and two run.
TEST(TerrainStreamedBake, AResultThatTeleportModeGaveUpFreesOneSlotWhileAnotherGivenUpJobRuns)
{
    HeldTileRow row{2u};
    // Between tiles 0 and 1: both centers are in the radius.
    ASSERT_EQ(row.Stream(kTileWorld), 2u);
    ASSERT_TRUE(row.WaitUntilStarted(3u)) << "the jobs of tiles 0 and 1 did not start";

    const float32 farX = 7.0f * kTileWorld;
    ASSERT_EQ(row.Stream(farX), 0u) << "a job started in the slot of a cancelled job that still runs";
    EXPECT_EQ(row.JobsRunningAfterTile0Ends(farX), 2u) << "more jobs run than MaxConcurrentJobs";
}

namespace
{

// A flatten to 30 m whose footprint stops half a meter before the seam at x = kSceneTileWorld: a step one sample before
// the seam, which the slope and the border box of tile (1, 0)'s first column read.
void AddFlattenBesideTheSeam(ECS::World& world)
{
    const auto entity = world.CreateEntity();
    Components::TerrainModifierVolume volume{};
    volume.Shape = Components::TerrainVolumeShape::Circle;
    volume.Radius = 10.0f;
    volume.Falloff = 0.5f;
    world.AddComponentImmediate(entity, volume);
    Components::WorldTransform transform{};
    transform.Position.X = kSceneTileWorld - 11.0f;
    transform.Position.Z = 128.0f;
    world.AddComponentImmediate(entity, transform);
    Components::TerrainFlattenEffect flatten{};
    flatten.TargetHeight = 30.0f;
    world.AddComponentImmediate(entity, flatten);
}

// How tile (1, 0) of the seam scene gets its heights and splat.
enum class SeamBake
{
    ArrivalBesideABakedNeighbor, // (0, 0) bakes first, then (1, 0) streams in: its rules read (0, 0)'s heights.
    ArrivalAlone,                // (1, 0) streams in with no tile (0, 0): its rules compose (0, 0)'s heights.
    FullBake,                    // Both tiles are resident at the first bake.
};

// Tile (1, 0) after the frame's bake, and the splat a compose makes from the terrain's inputs after the bake.
struct SeamTileBake
{
    std::vector<uint8> Splatmap;
    uint64 HeightsHash = 0;
    uint64 ComposedSamples = 0; ///< The rule-height samples the last arrival splat pass composed, not read.
    std::vector<uint8> ComposedSplatmap; ///< Composed after tile (0, 0)'s heights were set to zero.
};

// Bakes tile (1, 0) of a two-tile terrain with AuthorScene, a flatten beside the seam and a slope rules row. Then it sets
// tile (0, 0)'s heights to zero and composes tile (1, 0) from the terrain's inputs. The services shut down before it
// returns.
SeamTileBake BakeSeamTile(SeamBake mode)
{
    RestartTerrainAndSplineServices();
    auto& svc = TerrainService::Get();
    TiledTerrainConfig config{};
    config.Base = TerrainTests::GeneratedNoiseBase();
    config.WorldSizeX = 2.0f * kSceneTileWorld;
    config.WorldSizeZ = kSceneTileWorld;
    config.HeightScale = kHeightScale;
    config.SamplesPerMeter = 1.0f;
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(config);
    TiledTerrainData& tiled = *svc.GetTiledTerrainData(handle);
    if (mode != SeamBake::ArrivalAlone)
        svc.LoadTile(handle, TileCoord{0, 0})->LodState = TileLodState::Full;
    if (mode == SeamBake::FullBake)
        svc.LoadTile(handle, TileCoord{1, 0})->LodState = TileLodState::Full;

    ECS::World world;
    EnableTerrainModifierLifecycleEvents(world);
    AuthorScene(world, handle);
    AddFlattenBesideTheSeam(world);
    AddSlopeRulesRow(world);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    if (mode != SeamBake::FullBake)
        StreamInFullTile(svc, handle, TileCoord{1, 0});
    const TerrainTileData& tile = *tiled.Tiles.at(TileCoord{1, 0});
    const uint32 maxFrames = tile.Heightfield().GetHeight() / TerrainModifierSystem::kArrivalSplatRowsPerFrame + 4u;
    for (uint32 frame = 0; frame < maxFrames && !tile.ModifiersApplied; ++frame)
        system.Update(world, 1.0f / 60.0f);
    EXPECT_TRUE(tile.ModifiersApplied);

    SeamTileBake bake{.Splatmap = tile.Splatmap,
                      .HeightsHash = HeightHash(tile),
                      .ComposedSamples = system.GetLastSplatBakeCountsForTests().ComposedSamples};
    if (const auto neighbor = tiled.Tiles.find(TileCoord{0, 0}); neighbor != tiled.Tiles.end())
        std::fill_n(neighbor->second->WritableHeightfield().GetMutableSamples(), neighbor->second->Heightfield().GetSampleCount(),
                    0.0f);
    const ModifierBakeInputs inputs{.Config = tiled.Config,
                                    .WorldOriginX = tiled.Corner().Float32X(),
                                    .WorldOriginZ = tiled.Corner().Float32Z(),
                                    .WorldOriginY = 0.0f,
                                    .HeightScale = kHeightScale,
                                    .Stack = tiled.GatheredModifierStack};
    ComposedTile composed;
    ComposeTile(inputs,
                TileComposeRequest{.TileWorldOriginX = TileWorldOrigin(tiled.Corner().Float32X(), 1, tiled.Config.TileWorldSize),
                                   .TileWorldOriginZ = TileWorldOrigin(tiled.Corner().Float32Z(), 0, tiled.Config.TileWorldSize)},
                composed, nullptr);
    bake.ComposedSplatmap = composed.Splatmap;
    SplineECS::SplineService::Shutdown();
    TerrainService::Shutdown();
    return bake;
}

} // namespace

// The slope rules of a tile's first column read the heights past the seam. A compose off the frame makes them from its
// inputs: its splat equals the arrival bake's, which reads a baked neighbor or composes one that is not resident, and
// the full bake's. A neighbor changed after the bake does not reach the compose.
TEST(TerrainStreamedBake, ATileComposeAtASeamHasTheSplatOfEveryFrameBake)
{
    const SeamTileBake besideBaked = BakeSeamTile(SeamBake::ArrivalBesideABakedNeighbor);
    const SeamTileBake alone = BakeSeamTile(SeamBake::ArrivalAlone);
    const SeamTileBake full = BakeSeamTile(SeamBake::FullBake);
    EXPECT_EQ(besideBaked.ComposedSamples, 0u) << "the arrival bake must read the baked neighbor";
    EXPECT_GT(alone.ComposedSamples, 0u) << "the arrival bake must compose the neighbor that is not resident";
    EXPECT_EQ(alone.HeightsHash, besideBaked.HeightsHash);
    EXPECT_EQ(full.HeightsHash, besideBaked.HeightsHash);
    EXPECT_EQ(alone.Splatmap, besideBaked.Splatmap) << "read or composed, the arrival bake's bytes are the same";
    EXPECT_EQ(full.Splatmap, besideBaked.Splatmap) << "the full bake";
    EXPECT_EQ(besideBaked.ComposedSplatmap, besideBaked.Splatmap) << "the compose beside a neighbor changed after the bake";
    EXPECT_EQ(alone.ComposedSplatmap, besideBaked.Splatmap) << "the compose";
    EXPECT_EQ(full.ComposedSplatmap, besideBaked.Splatmap) << "the compose";
}

namespace
{

// The heights of two full tiles after the frame's full bake under a height rules row, at the terrain component's height
// scale `scale`. A rules row moves no height, so they are the base.
std::vector<float32> FullBakeHeightsUnderARulesRow(float32 scale)
{
    RestartTerrainAndSplineServices();
    auto& svc = TerrainService::Get();
    TiledTerrainConfig config{};
    config.Base = TerrainTests::GeneratedNoiseBase();
    config.WorldSizeX = 2.0f * kSceneTileWorld;
    config.WorldSizeZ = kSceneTileWorld;
    config.HeightScale = kHeightScale;
    config.SamplesPerMeter = 1.0f;
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(config);
    TiledTerrainData& tiled = *svc.GetTiledTerrainData(handle);
    const std::array<TileCoord, 2> coords{TileCoord{0, 0}, TileCoord{1, 0}};
    for (const TileCoord& coord : coords)
        svc.LoadTile(handle, coord)->LodState = TileLodState::Full;

    ECS::World world;
    EnableTerrainModifierLifecycleEvents(world);
    Components::Terrain terrain{};
    terrain.SizeX = 2.0f * kSceneTileWorld;
    terrain.SizeZ = kSceneTileWorld;
    terrain.HeightScale = scale;
    terrain.TiledTerrainHandle = handle.Index;
    terrain.TiledTerrainGeneration = handle.Generation;
    const auto terrainEntity = world.CreateEntity();
    world.AddComponentImmediate<Components::Terrain>(terrainEntity, terrain);
    world.AddComponentImmediate<Components::WorldTransform>(
        terrainEntity, TerrainTests::TransformOfATerrainWithItsCornerAt(handle, terrain));
    AddHeightRulesRow(world);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    const TerrainTileData& last = *tiled.Tiles.at(coords[1]);
    const uint32 maxFrames = last.Heightfield().GetHeight() / TerrainModifierSystem::kArrivalSplatRowsPerFrame + 4u;
    for (uint32 frame = 0; frame < maxFrames && !last.ModifiersApplied; ++frame)
        system.Update(world, 1.0f / 60.0f);

    std::vector<float32> heights;
    for (const TileCoord& coord : coords)
    {
        const TerrainTileData& tile = *tiled.Tiles.at(coord);
        EXPECT_TRUE(tile.ModifiersApplied) << "scale " << scale;
        const float32* samples = tile.Heightfield().GetRawSamples();
        heights.insert(heights.end(), samples, samples + tile.Heightfield().GetSampleCount());
    }
    SplineECS::SplineService::Shutdown();
    TerrainService::Shutdown();
    return heights;
}

} // namespace

// The terrain component's height scale is a plain field: a script or a scene can set 0 or a negative value. The frame's
// full bake composes such a terrain: under a rules row its heights stay finite and equal the base.
TEST(TerrainStreamedBake, AFullBakeAtAHeightScaleOfZeroOrBelowKeepsTheBaseHeights)
{
    const std::vector<float32> base = FullBakeHeightsUnderARulesRow(kHeightScale);
    ASSERT_FALSE(base.empty());
    EXPECT_LT(*std::min_element(base.begin(), base.end()), *std::max_element(base.begin(), base.end()))
        << "the noise base";
    for (const float32 scale : {0.0f, -kHeightScale})
    {
        const std::vector<float32> heights = FullBakeHeightsUnderARulesRow(scale);
        EXPECT_TRUE(std::all_of(heights.begin(), heights.end(), [](float32 h) { return std::isfinite(h); }))
            << "scale " << scale;
        EXPECT_TRUE(heights == base) << "scale " << scale;
    }
}

namespace
{
// The rows of a coarse job's base are this long or shorter. A full tile's rows are longer.
constexpr std::size_t kCoarseRowSamples = StreamingConfig{}.CoarseResolution;

// A Function base of flat ground that counts the rows it fills that are longer than a coarse row. At the first such
// row it sets `firstRow`. With `release`, it then waits at that row until `release` is set.
class RowCountingBase final : public ITerrainHeightFunction
{
public:
    RowCountingBase(std::atomic<uint32>& rows, std::atomic<bool>& firstRow, const std::atomic<bool>* release)
        : m_Rows(rows)
        , m_FirstRow(firstRow)
        , m_Release(release)
    {
    }
    void HeightRow(float32, std::span<const float32> x, float32, std::span<float32> outMeters) const override
    {
        std::fill(outMeters.begin(), outMeters.end(), 0.0f);
        if (x.size() <= kCoarseRowSamples || m_Rows.fetch_add(1) > 0)
            return;
        m_FirstRow.store(true);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (m_Release != nullptr && !m_Release->load() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
    }
    TerrainHeightRange HeightRange(float32, float32, float32, float32, float32) const override { return {}; }

private:
    std::atomic<uint32>& m_Rows;
    std::atomic<bool>& m_FirstRow;
    const std::atomic<bool>* m_Release = nullptr;
};

TiledTerrainBase RowCountingFunctionBase(std::atomic<uint32>& rows, std::atomic<bool>& firstRow,
                                         const std::atomic<bool>* release)
{
    TiledTerrainBase base;
    base.Source = Components::TerrainBaseSource::Function;
    base.HeightFunction = std::make_shared<RevocableTerrainHeightFunction>(
        std::make_unique<RowCountingBase>(rows, firstRow, release));
    return base;
}
} // namespace

// A tile compose whose owner cancelled it writes no map: a streaming job that nobody will read ends at once and does
// not hold the pool's join at shutdown. A cancel set while the heights compose stops them at the next row band, and
// the splat and the normals do not start.
TEST(TerrainStreamedBake, ATileComposeWithItsCancelSetWritesNoMap)
{
    RestartTerrainAndSplineServices();
    auto& svc = TerrainService::Get();
    TiledTerrainConfig config{};
    config.Base = TerrainTests::GeneratedNoiseBase();
    config.WorldSizeX = kTileWorld;
    config.WorldSizeZ = kTileWorld;
    config.HeightScale = kHeightScale;
    config.SamplesPerMeter = 1.0f;
    const TiledTerrainData& tiled = *svc.GetTiledTerrainData(svc.CreateTiledTerrain(config));
    const ModifierBakeInputs inputs{.Config = tiled.Config,
                                    .HeightScale = kHeightScale,
                                    .Stack = std::make_shared<const ModifierStack>()};

    constexpr float32 kUntouched = 7.0f;
    ComposedTile tile;
    tile.Heightfield.Resize(tiled.Config.TileConfig.HeightmapWidth, tiled.Config.TileConfig.HeightmapHeight, kUntouched);
    const std::atomic<bool> cancel{true};
    ComposeTile(inputs, TileComposeRequest{.Normals = true, .CancelRequested = &cancel}, tile, nullptr);

    const float32* samples = tile.Heightfield.GetRawSamples();
    EXPECT_TRUE(std::all_of(samples, samples + tile.Heightfield.GetSampleCount(),
                            [](float32 h) { return h == kUntouched; }))
        << "a cancelled compose must not write the heights";
    EXPECT_TRUE(tile.Splatmap.empty()) << "a cancelled compose must not write the splat";
    EXPECT_TRUE(tile.Normalmap.empty()) << "a cancelled compose must not write the normals";

    std::atomic<uint32> rows{0};
    std::atomic<bool> cancelAtTheFirstRow{false};
    TiledTerrainConfig countedConfig = tiled.Config;
    countedConfig.Base = RowCountingFunctionBase(rows, cancelAtTheFirstRow, nullptr);
    const ModifierBakeInputs countedInputs{.Config = countedConfig,
                                           .HeightScale = kHeightScale,
                                           .Stack = std::make_shared<const ModifierStack>()};
    ComposedTile counted;
    ComposeTile(countedInputs, TileComposeRequest{.Normals = true, .CancelRequested = &cancelAtTheFirstRow}, counted,
                nullptr);
    EXPECT_EQ(rows.load(), static_cast<uint32>(kBakeBandRows))
        << "of " << tiled.Config.TileConfig.HeightmapHeight << " rows: the heights must stop at the next band";
    EXPECT_TRUE(counted.Splatmap.empty()) << "the splat must not start after a cancel during the heights";
    EXPECT_TRUE(counted.Normalmap.empty()) << "the normals must not start after a cancel during the heights";
    SplineECS::SplineService::Shutdown();
    TerrainService::Shutdown();
}

// Closing the editor destroys the streaming manager while a Full job composes. The job stops at the next row band of
// its heights, so the pool's join does not wait for the rest of a tile that nobody will read. One worker runs the
// jobs, and the base holds the compose at its first row until the manager is gone.
TEST(TerrainStreamedBake, DestroyingTheStreamingManagerStopsARunningFullComposeAtTheNextRowBand)
{
    std::atomic<uint32> rows{0};
    std::atomic<bool> composing{false};
    // The scene's first modifier update composes the base's rows for the terrain's height range: let it run through,
    // then count and hold only the rows of the streaming job.
    std::atomic<bool> release{true};
    StreamedScene scene(true, kSceneTileWorld, false, RowCountingFunctionBase(rows, composing, &release));
    ASSERT_NE(scene.Tiled->GatheredModifierStack, nullptr);
    rows.store(0);
    composing.store(false);
    release.store(false);
    {
        JobSystem::WorkStealingThreadPool pool(1);
        auto streaming = std::make_unique<TileStreamingManager>(&pool);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (!composing.load() && std::chrono::steady_clock::now() < deadline)
            scene.Stream(*streaming);
        ASSERT_TRUE(composing.load()) << "no Full job started its compose within the deadline";
        streaming.reset();
        release.store(true);
    }
    EXPECT_EQ(rows.load(), static_cast<uint32>(kBakeBandRows))
        << "of " << scene.Tiled->Config.TileConfig.HeightmapHeight
        << " rows: the running compose must stop at the next band once its stream is cancelled";
}

#if GTEST_HAS_DEATH_TEST && !defined(NDEBUG)
// Built where asserts are live. Inputs that no terrain filled have no height scale, so a compose of such inputs stops.
TEST(TerrainStreamedBakeDeathTest, ATileComposeOfInputsWithoutAHeightScaleAsserts)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    const ModifierBakeInputs inputs{.Stack = std::make_shared<const ModifierStack>()};
    ComposedTile tile;
    EXPECT_DEATH(ComposeTile(inputs, TileComposeRequest{}, tile, nullptr), "height scale");
}

// A full tile's rules measure the tile lattice, so a splat over held heights of another size stops. Coarse is not set.
TEST(TerrainStreamedBakeDeathTest, ATileComposeOfAFullTilesSplatOverHeightsNotTileSizedAsserts)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    const ModifierBakeInputs inputs{.HeightScale = 1.0f, .Stack = std::make_shared<const ModifierStack>()};
    ComposedTile tile;
    tile.Heightfield.Resize(4, 4, 0.0f);
    EXPECT_DEATH(ComposeTile(inputs, TileComposeRequest{.Heights = false}, tile, nullptr), "tile-sized heights");
}

// Values whose height scale no caller filled are a caller's error, so a streaming update with them stops.
TEST(TerrainStreamedBakeDeathTest, AStreamingUpdateWithValuesThatNoCallerFilledAsserts)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    StreamedScene scene(true);
    JobSystem::WorkStealingThreadPool pool(0);
    TileStreamingManager streaming(&pool);
    const std::vector<Mathematics::WorldPosition> cameras{
        Mathematics::WorldPosition::FromVector3(scene.OverTile1())};
    const TileComposeTerrainValues unfilled{.WorldOriginY = 0.0f};
    EXPECT_DEATH(streaming.Update(scene.Handle, *scene.Tiled, TerrainService::Get(), cameras,
                                  Mathematics::Vector3{0.0f, 0.0f, 1.0f}, 4.0f * scene.TileWorld, 1.0f / 60.0f,
                                  unfilled, true, false),
                 "TileStreamingManager::Update needs compose values");
}
#endif

#ifdef NDEBUG
// Built where asserts are off. Values whose height scale no caller filled make no compose inputs, also with a gathered
// stack: the jobs fill the base only, and the tile turns Full with its modifiers not applied, for the frame to compose.
TEST(TerrainStreamedBake, AStreamingUpdateWithValuesThatNoCallerFilledStreamsTheBaseForTheFrame)
{
    StreamedScene scene(true);
    ASSERT_NE(scene.Tiled->GatheredModifierStack, nullptr);
    JobSystem::WorkStealingThreadPool pool(0);
    TileStreamingManager streaming(&pool);
    const std::vector<Mathematics::WorldPosition> cameras{
        Mathematics::WorldPosition::FromVector3(scene.OverTile1())};
    const TileComposeTerrainValues unfilled{.WorldOriginY = 0.0f};
    const TileCoord coord{1, 0};
    for (uint32 update = 0; update < 4u && !(scene.Tile(coord) && scene.Tile(coord)->LodState == TileLodState::Full);
         ++update)
        streaming.Update(scene.Handle, *scene.Tiled, TerrainService::Get(), cameras,
                         Mathematics::Vector3{0.0f, 0.0f, 1.0f}, 4.0f * scene.TileWorld, 1.0f / 60.0f, unfilled, true,
                         false);
    ASSERT_NE(scene.Tile(coord), nullptr);
    ASSERT_EQ(scene.Tile(coord)->LodState, TileLodState::Full);
    EXPECT_FALSE(scene.Tile(coord)->ModifiersApplied) << "the jobs composed with a height scale that no caller filled";
}
#endif
