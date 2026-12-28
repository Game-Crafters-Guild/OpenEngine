// Times CrowdManager::Update with 128 agents that walk, and the bake of navigation mesh tiles, on a flat plane and
// on rolling ground. Run it in Release; other configurations only show that it runs. Each case is one test: select
// it with --gtest_filter. A case prints one line: its median, and counts that are not times and that show the scene.

#include <gtest/gtest.h>
#include "Pathfinding/DetourNavMap.h"
#include "Pathfinding/ObstacleAvoidance.h"
#include "Mathematics/WorldPosition.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include <DetourNavMesh.h>

using namespace GameEngine;
using namespace GameEngine::Pathfinding;

namespace
{

using SteadyClock = std::chrono::steady_clock;

// Meters. The two Cell Size values of the cases.
constexpr float32 kHalfMeterCells = 0.5f;
constexpr float32 kEighthMeterCells = 0.125f;

// The crowd: a block of rows of agents, kAgentSpacing meters apart, that walks a leg and turns back.
constexpr uint32 kAgents = 128;
constexpr uint32 kAgentsInARow = 16;
constexpr float32 kAgentSpacing = 1.1f;
constexpr float32 kAgentRadius = 0.4f;
constexpr float32 kAgentSpeed = 2.0f; // meters per second
// Meters between the standing passive members of a case that has them.
constexpr float32 kPassiveSpacing = 2.0f;
// Meters. The height of a standing passive member.
constexpr float32 kPassiveMemberHeight = 2.0f;
constexpr uint32 kOnePassiveMember = 1;
constexpr uint32 kFiftyPassiveMembers = 50;
// Standing agents, each a passive member of an agent's radius, where the block walks through them.
constexpr uint32 kThreeHundredStandingAgents = 300;
constexpr float32 kStepSeconds = 1.0f / 60.0f;
// The path requests of the agents are served in the first steps, so those steps are not timed.
constexpr uint32 kWarmSteps = 120;
constexpr uint32 kTimedSteps = 3600;
// A crowd that walks less than this for each agent did not find its paths.
constexpr double kLeastMetersWalkedByAnAgent = 10.0;

constexpr double kMillimetersPerMeter = 1000.0;
constexpr double kMicrosecondsPerMillisecond = 1000.0;

constexpr uint32 kWarmBakes = 3;
constexpr uint32 kOneTileBakes = 200;
constexpr uint32 kRegionBakes = 40;
constexpr uint32 kDirtyTileBakes = 200;
// The region of the hill patch: 4 by 4 tiles from tile (2, 2). Tile (kInnerTile, kInnerTile) has a tile on each side.
constexpr int32 kRegionFirstTile = 2;
constexpr int32 kRegionTilesPerSide = 4;
constexpr int32 kInnerTile = 3;

float32 FlatHeight(float32 /*x*/, float32 /*z*/)
{
    return 0.0f;
}

// Smooth hills with slopes under 26 degrees: the patch of DetourNavMapChartTests.cpp.
float32 HillHeight(float32 x, float32 z)
{
    return 30.0f + 4.0f * std::sin(x * 0.045f) * std::cos(z * 0.037f) + 1.5f * std::sin((x + z) * 0.11f);
}

// A square of ground from the origin: a grid of 1 m quads, each cut along the diagonal from (x + 1, z) to (x, z + 1).
// The block of agents starts at Start and walks Leg on X and Z; it turns back every StepsOfALeg steps.
struct Ground
{
    int32 Side = 0; // meters
    float32 (*Height)(float32 x, float32 z) = nullptr;
    float32 Start = 0.0f;
    float32 LegX = 0.0f;
    float32 LegZ = 0.0f;
    uint32 StepsOfALeg = 0;
};

// The 20 m plane of DetourNavMapTests.cpp. The block walks 8.5 m across it and back.
constexpr Ground kFlat{20, FlatHeight, 1.75f, 0.0f, 8.5f, 320};
// The 256 m hill patch. The block walks along the diagonal and does not come to its turn in one run.
constexpr Ground kHills{256, HillHeight, 24.0f, 100.0f, 100.0f, 4500};

// The height of the ground's triangles at a point, in meters.
float32 SurfaceHeight(const Ground& ground, float32 x, float32 z)
{
    const float32 quadX = std::clamp(std::floor(x), 0.0f, static_cast<float32>(ground.Side - 1));
    const float32 quadZ = std::clamp(std::floor(z), 0.0f, static_cast<float32>(ground.Side - 1));
    const float32 alongX = x - quadX;
    const float32 alongZ = z - quadZ;
    const float32 atNextX = ground.Height(quadX + 1.0f, quadZ);
    const float32 atNextZ = ground.Height(quadX, quadZ + 1.0f);
    if (alongX + alongZ <= 1.0f)
    {
        const float32 atCorner = ground.Height(quadX, quadZ);
        return atCorner + alongX * (atNextX - atCorner) + alongZ * (atNextZ - atCorner);
    }
    const float32 atFarCorner = ground.Height(quadX + 1.0f, quadZ + 1.0f);
    return atFarCorner + (1.0f - alongX) * (atNextZ - atFarCorner) + (1.0f - alongZ) * (atNextX - atFarCorner);
}

// The triangles that the build of one tile reads, in the form that BuildTile takes.
struct TileTriangles
{
    std::vector<float32> Vertices;
    std::vector<uint32> Indices;

    DetourNavMap::InputGeometry Input() const
    {
        DetourNavMap::InputGeometry input;
        input.Vertices = Vertices.data();
        input.VertexCount = static_cast<uint32>(Vertices.size() / 3);
        input.Indices = Indices.data();
        input.TriangleCount = static_cast<uint32>(Indices.size() / 3);
        return input;
    }
};

NavMeshSettings SettingsFor(float32 cellSize)
{
    NavMeshSettings settings;
    settings.CellSize = cellSize;
    return settings;
}

// The chart of every case: its origin is the world's, so a chart-local point is a world point.
NavMeshChart ChartFor(const NavMeshSettings& settings)
{
    NavMeshChart chart;
    chart.Span = static_cast<float32>(kNavChartTilesPerSide) * DetourNavMap::GetTileSize(settings);
    return chart;
}

// The ground's quads under tile `key` and under the border that the tile's build reads around it.
TileTriangles TrianglesUnderTile(const Ground& ground, const NavMeshSettings& settings, const NavTileKey& key)
{
    float32 minX = 0.0f;
    float32 minZ = 0.0f;
    float32 maxX = 0.0f;
    float32 maxZ = 0.0f;
    DetourNavMap::GetTileBounds(settings, key.X, key.Z, minX, minZ, maxX, maxZ);
    const float32 border = DetourNavMap::GetTileBorder(settings);
    const int32 firstX = std::max(0, static_cast<int32>(std::floor(minX - border)));
    const int32 firstZ = std::max(0, static_cast<int32>(std::floor(minZ - border)));
    const int32 lastX = std::min(ground.Side, static_cast<int32>(std::ceil(maxX + border)));
    const int32 lastZ = std::min(ground.Side, static_cast<int32>(std::ceil(maxZ + border)));
    TileTriangles triangles;
    if (lastX <= firstX || lastZ <= firstZ)
        return triangles;
    for (int32 z = firstZ; z <= lastZ; ++z)
    {
        for (int32 x = firstX; x <= lastX; ++x)
        {
            const float32 pointX = static_cast<float32>(x);
            const float32 pointZ = static_cast<float32>(z);
            triangles.Vertices.insert(triangles.Vertices.end(), {pointX, ground.Height(pointX, pointZ), pointZ});
        }
    }
    const uint32 pointsInARow = static_cast<uint32>(lastX - firstX + 1);
    for (uint32 z = 0; z < static_cast<uint32>(lastZ - firstZ); ++z)
    {
        for (uint32 x = 0; x + 1 < pointsInARow; ++x)
        {
            const uint32 corner = z * pointsInARow + x;
            const uint32 nextRow = corner + pointsInARow;
            triangles.Indices.insert(triangles.Indices.end(),
                                     {corner, nextRow, corner + 1, corner + 1, nextRow, nextRow + 1});
        }
    }
    return triangles;
}

// Builds tile `key` of the ground and puts it into `map`. False when the build or the map refuses it.
bool BakeTile(const NavMeshSettings& settings, const NavTileKey& key, const TileTriangles& triangles, DetourNavMap& map)
{
    NavMeshTileData tile;
    std::string error;
    return DetourNavMap::BuildTile(settings, key, triangles.Input(), tile, error) && map.AddTile(tile);
}

// Starts `map` empty and bakes every tile of the ground into it.
bool BakeGround(const Ground& ground, const NavMeshSettings& settings, DetourNavMap& map)
{
    const NavMeshChart chart = ChartFor(settings);
    if (!map.Initialize(settings, chart))
        return false;
    const int32 tilesPerSide =
        static_cast<int32>(std::ceil(static_cast<float32>(ground.Side) / DetourNavMap::GetTileSize(settings)));
    for (int32 z = 0; z < tilesPerSide; ++z)
    {
        for (int32 x = 0; x < tilesPerSide; ++x)
        {
            const NavTileKey key{chart.Id, x, z};
            if (!BakeTile(settings, key, TrianglesUnderTile(ground, settings, key), map))
                return false;
        }
    }
    return true;
}

// What a bake made: counts that show the scene and are not times.
struct MeshCounts
{
    uint32 Tiles = 0;
    uint64 TileBytes = 0;
    uint32 Polygons = 0;
    uint32 DetailTriangles = 0;
};

MeshCounts CountMesh(const DetourNavMap& map)
{
    MeshCounts counts{map.GetTileCount(), map.GetTileDataBytes(), map.GetPolygonCount(), 0};
    const auto* mesh = static_cast<const dtNavMesh*>(map.GetDetourNavMesh());
    for (int32 slot = 0; slot < mesh->getMaxTiles(); ++slot)
    {
        const dtMeshTile* tile = mesh->getTile(slot);
        if (tile && tile->header)
            counts.DetailTriangles += static_cast<uint32>(tile->header->detailTriCount);
    }
    return counts;
}

struct Times
{
    double MedianMs = 0.0;
    double P95Ms = 0.0;
};

Times MedianAndP95(std::vector<double>& milliseconds)
{
    std::sort(milliseconds.begin(), milliseconds.end());
    return {milliseconds[milliseconds.size() / 2], milliseconds[(milliseconds.size() * 95) / 100]};
}

double MillisecondsBetween(SteadyClock::time_point begin, SteadyClock::time_point end)
{
    return std::chrono::duration<double, std::milli>(end - begin).count();
}

// Prints the start of the line that a timing run reads: the case, its median and its counts. The caller ends the line.
void PrintRowStart(const Times& times, size_t readings, const MeshCounts& mesh)
{
    std::printf("[NAV-BENCH] case=%s median=%.5fms p95=%.5fms readings=%zu tiles=%u tileBytes=%llu polygons=%u "
                "detailTriangles=%u",
                ::testing::UnitTest::GetInstance()->current_test_info()->name(), times.MedianMs, times.P95Ms, readings,
                mesh.Tiles, static_cast<unsigned long long>(mesh.TileBytes), mesh.Polygons, mesh.DetailTriangles);
}

// The world point of the ground under (x, z).
Mathematics::WorldPosition OnGround(const Ground& ground, float32 x, float32 z)
{
    return {x, SurfaceHeight(ground, x, z), z};
}

// Adds `count` standing passive members in rows of kAgentsInARow, kPassiveSpacing meters apart, from the middle of the
// block's leg, where the walking block meets them.
std::vector<CrowdAgentHandle> AddPassiveMembers(CrowdManager& crowd, const Ground& ground, uint32 count,
                                                std::vector<CrowdPassiveMember>& members)
{
    std::vector<CrowdAgentHandle> handles;
    for (uint32 member = 0; member < count; ++member)
    {
        const float32 x = ground.Start + 0.5f * ground.LegX + kPassiveSpacing * static_cast<float32>(member % kAgentsInARow);
        const float32 z = ground.Start + 0.5f * ground.LegZ + kPassiveSpacing * static_cast<float32>(member / kAgentsInARow);
        members.push_back({OnGround(ground, x, z), {}, kAgentRadius, kPassiveMemberHeight});
        handles.push_back(crowd.AddPassiveMember(members.back()));
    }
    return handles;
}

// Times each crowd step of kAgents agents that walk on the ground at `cellSize`, among `passiveMembers` standing
// passive members that the step places again, as navigation does. Beside the median it prints the meters that the
// agents walked and their mean height above the ground's triangles.
void TimeCrowdSteps(const Ground& ground, float32 cellSize, uint32 passiveMembers = 0)
{
    DetourNavMap map;
    ASSERT_TRUE(BakeGround(ground, SettingsFor(cellSize), map));
    CrowdManager crowd;
    ASSERT_TRUE(crowd.Initialize(map, kAgents + passiveMembers));
    CrowdAgentParams params;
    params.Radius = kAgentRadius;
    params.MaxSpeed = kAgentSpeed;
    std::vector<CrowdPassiveMember> members;
    const std::vector<CrowdAgentHandle> memberHandles = AddPassiveMembers(crowd, ground, passiveMembers, members);
    for (const CrowdAgentHandle member : memberHandles)
        ASSERT_NE(crowd.GetPassiveMemberSerial(member), 0u);

    std::vector<CrowdAgentHandle> agents;
    std::vector<Mathematics::WorldPosition> starts;
    std::vector<Mathematics::WorldPosition> ends;
    for (uint32 agent = 0; agent < kAgents; ++agent)
    {
        const float32 startX = ground.Start + kAgentSpacing * static_cast<float32>(agent % kAgentsInARow);
        const float32 startZ = ground.Start + kAgentSpacing * static_cast<float32>(agent / kAgentsInARow);
        starts.push_back(OnGround(ground, startX, startZ));
        ends.push_back(OnGround(ground, startX + ground.LegX, startZ + ground.LegZ));
        agents.push_back(crowd.AddAgent(starts.back(), params));
        ASSERT_NE(agents.back(), kInvalidCrowdAgent);
        crowd.SetAgentTarget(agents.back(), ends.back());
    }

    std::vector<Mathematics::WorldPosition> places = starts;
    std::vector<double> stepMilliseconds;
    stepMilliseconds.reserve(kTimedSteps);
    double walkedMeters = 0.0;
    double liftMeters = 0.0;
    bool towardEnds = true;
    for (uint32 step = 0; step < kWarmSteps + kTimedSteps; ++step)
    {
        if (step > 0 && step % ground.StepsOfALeg == 0)
        {
            towardEnds = !towardEnds;
            for (uint32 agent = 0; agent < kAgents; ++agent)
                crowd.SetAgentTarget(agents[agent], towardEnds ? ends[agent] : starts[agent]);
        }
        const SteadyClock::time_point begin = SteadyClock::now();
        for (size_t member = 0; member < memberHandles.size(); ++member)
            crowd.PlacePassiveMember(memberHandles[member], members[member]);
        crowd.Update(kStepSeconds);
        const SteadyClock::time_point end = SteadyClock::now();
        if (step >= kWarmSteps)
            stepMilliseconds.push_back(MillisecondsBetween(begin, end));
        for (uint32 agent = 0; agent < kAgents; ++agent)
        {
            const Mathematics::WorldPosition place = crowd.GetAgentPosition(agents[agent]);
            walkedMeters += std::hypot(place.X - places[agent].X, place.Z - places[agent].Z);
            liftMeters += place.Y - SurfaceHeight(ground, static_cast<float32>(place.X), static_cast<float32>(place.Z));
            places[agent] = place;
        }
    }

    const Times times = MedianAndP95(stepMilliseconds);
    PrintRowStart(times, stepMilliseconds.size(), CountMesh(map));
    const double meanLiftMillimeters =
        kMillimetersPerMeter * liftMeters / (static_cast<double>(kAgents) * (kWarmSteps + kTimedSteps));
    std::printf(" perAgent=%.3fus agents=%u passiveMembers=%u walkedMeters=%.0f meanLiftMm=%.1f\n",
                kMicrosecondsPerMillisecond * times.MedianMs / kAgents, kAgents, passiveMembers, walkedMeters,
                meanLiftMillimeters);
    EXPECT_GT(walkedMeters, kLeastMetersWalkedByAnAgent * kAgents) << "the agents did not walk";
}

// Times BuildTile for one tile of the ground at `cellSize`, without the add to a map.
void TimeOneTileBake(const Ground& ground, float32 cellSize, int32 tileAlongEachAxis)
{
    const NavMeshSettings settings = SettingsFor(cellSize);
    const NavTileKey key{ChartFor(settings).Id, tileAlongEachAxis, tileAlongEachAxis};
    const TileTriangles triangles = TrianglesUnderTile(ground, settings, key);
    std::vector<double> bakeMilliseconds;
    MeshCounts built;
    for (uint32 bake = 0; bake < kWarmBakes + kOneTileBakes; ++bake)
    {
        NavMeshTileData tile;
        std::string error;
        const SteadyClock::time_point begin = SteadyClock::now();
        const bool done = DetourNavMap::BuildTile(settings, key, triangles.Input(), tile, error);
        const SteadyClock::time_point end = SteadyClock::now();
        ASSERT_TRUE(done) << error;
        ASSERT_FALSE(tile.Data.empty()) << "the tile has no walkable area";
        if (bake >= kWarmBakes)
            bakeMilliseconds.push_back(MillisecondsBetween(begin, end));
        const auto* header = reinterpret_cast<const dtMeshHeader*>(tile.Data.data());
        built = {1, tile.Data.size(), tile.PolygonCount, static_cast<uint32>(header->detailTriCount)};
    }
    PrintRowStart(MedianAndP95(bakeMilliseconds), bakeMilliseconds.size(), built);
    std::printf(" inputTriangles=%u\n", triangles.Input().TriangleCount);
}

// The tiles of the region of the hill patch, with the triangles that each tile's build reads.
struct Region
{
    NavMeshSettings Settings;
    NavMeshChart Chart;
    std::vector<NavTileKey> Keys;
    std::vector<TileTriangles> Triangles;
};

Region MakeHillRegion(float32 cellSize)
{
    Region region;
    region.Settings = SettingsFor(cellSize);
    region.Chart = ChartFor(region.Settings);
    for (int32 z = kRegionFirstTile; z < kRegionFirstTile + kRegionTilesPerSide; ++z)
    {
        for (int32 x = kRegionFirstTile; x < kRegionFirstTile + kRegionTilesPerSide; ++x)
        {
            region.Keys.push_back({region.Chart.Id, x, z});
            region.Triangles.push_back(TrianglesUnderTile(kHills, region.Settings, region.Keys.back()));
        }
    }
    return region;
}

// Builds every tile of the region and puts it into `map`.
bool BakeRegion(const Region& region, DetourNavMap& map)
{
    for (size_t tile = 0; tile < region.Keys.size(); ++tile)
        if (!BakeTile(region.Settings, region.Keys[tile], region.Triangles[tile], map))
            return false;
    return true;
}

// The triangles that the builds of the region's tiles read. The count does not change with the build of the mesh.
uint32 CountInputTriangles(const Region& region)
{
    uint32 count = 0;
    for (const TileTriangles& triangles : region.Triangles)
        count += triangles.Input().TriangleCount;
    return count;
}

// Times the bake of the region into an empty map: the build and the add of each of its tiles.
void TimeRegionBake(float32 cellSize)
{
    const Region region = MakeHillRegion(cellSize);
    DetourNavMap map;
    std::vector<double> bakeMilliseconds;
    for (uint32 bake = 0; bake < kWarmBakes + kRegionBakes; ++bake)
    {
        ASSERT_TRUE(map.Initialize(region.Settings, region.Chart));
        const SteadyClock::time_point begin = SteadyClock::now();
        const bool done = BakeRegion(region, map);
        const SteadyClock::time_point end = SteadyClock::now();
        ASSERT_TRUE(done);
        if (bake >= kWarmBakes)
            bakeMilliseconds.push_back(MillisecondsBetween(begin, end));
    }
    PrintRowStart(MedianAndP95(bakeMilliseconds), bakeMilliseconds.size(), CountMesh(map));
    std::printf(" inputTriangles=%u\n", CountInputTriangles(region));
}

// Times the bake of one tile inside the baked region again: its build, and the add that takes the place of the tile
// that the map holds. The mesh counts are of the whole region after the last bake; the triangles are that tile's.
void TimeDirtyTileBake(float32 cellSize)
{
    const Region region = MakeHillRegion(cellSize);
    DetourNavMap map;
    ASSERT_TRUE(map.Initialize(region.Settings, region.Chart));
    ASSERT_TRUE(BakeRegion(region, map));
    const NavTileKey dirty{region.Chart.Id, kInnerTile, kInnerTile};
    const TileTriangles triangles = TrianglesUnderTile(kHills, region.Settings, dirty);
    std::vector<double> bakeMilliseconds;
    for (uint32 bake = 0; bake < kWarmBakes + kDirtyTileBakes; ++bake)
    {
        const SteadyClock::time_point begin = SteadyClock::now();
        const bool done = BakeTile(region.Settings, dirty, triangles, map);
        const SteadyClock::time_point end = SteadyClock::now();
        ASSERT_TRUE(done);
        if (bake >= kWarmBakes)
            bakeMilliseconds.push_back(MillisecondsBetween(begin, end));
    }
    PrintRowStart(MedianAndP95(bakeMilliseconds), bakeMilliseconds.size(), CountMesh(map));
    std::printf(" inputTriangles=%u\n", triangles.Input().TriangleCount);
}

} // namespace

TEST(NavigationBench, CrowdStepFlatHalfMeterCells)
{
    TimeCrowdSteps(kFlat, kHalfMeterCells);
}

TEST(NavigationBench, CrowdStepFlatHalfMeterCellsOnePassiveMember)
{
    TimeCrowdSteps(kFlat, kHalfMeterCells, kOnePassiveMember);
}

TEST(NavigationBench, CrowdStepFlatHalfMeterCellsFiftyPassiveMembers)
{
    TimeCrowdSteps(kFlat, kHalfMeterCells, kFiftyPassiveMembers);
}

TEST(NavigationBench, CrowdStepHillsHalfMeterCells)
{
    TimeCrowdSteps(kHills, kHalfMeterCells);
}

// The flat plane holds no room for 300 more bodies beside the block, so the case walks the hill patch, beside
// CrowdStepHillsHalfMeterCells with none.
TEST(NavigationBench, CrowdStepHillsHalfMeterCellsThreeHundredStandingAgents)
{
    TimeCrowdSteps(kHills, kHalfMeterCells, kThreeHundredStandingAgents);
}

TEST(NavigationBench, CrowdStepFlatEighthMeterCells)
{
    TimeCrowdSteps(kFlat, kEighthMeterCells);
}

TEST(NavigationBench, CrowdStepHillsEighthMeterCells)
{
    TimeCrowdSteps(kHills, kEighthMeterCells);
}

// The tile of the flat plane at the origin: the whole plane at 0.5 m cells, 8 m of it at 0.125 m cells.
TEST(NavigationBench, BakeOneTileFlatHalfMeterCells)
{
    TimeOneTileBake(kFlat, kHalfMeterCells, 0);
}

TEST(NavigationBench, BakeOneTileFlatEighthMeterCells)
{
    TimeOneTileBake(kFlat, kEighthMeterCells, 0);
}

TEST(NavigationBench, BakeOneTileHillsHalfMeterCells)
{
    TimeOneTileBake(kHills, kHalfMeterCells, kInnerTile);
}

TEST(NavigationBench, BakeOneTileHillsEighthMeterCells)
{
    TimeOneTileBake(kHills, kEighthMeterCells, kInnerTile);
}

TEST(NavigationBench, BakeRegionHillsHalfMeterCells)
{
    TimeRegionBake(kHalfMeterCells);
}

TEST(NavigationBench, RebakeDirtyTileHillsHalfMeterCells)
{
    TimeDirtyTileBake(kHalfMeterCells);
}
