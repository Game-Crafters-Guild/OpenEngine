// Times one simulation step of navigation in an ECS world as a game runs it: NavigationPathfindingSystem and
// NavigationMovementSystem, which steps the engine's own crowd of 128 places, on the hill patch of the crowd cases,
// with walking agents among standing agents or obstacle bodies. Run it in Release; other configurations only show
// that it runs. Each case is one test: select it with --gtest_filter. A case prints one line: its median, and counts
// that are not times and that show the case is valid on the arm it runs on.

#include <gtest/gtest.h>
#include "Components/Navigation/NavigationAgent.h"
#include "Components/Navigation/NavigationSurface.h"
#include "Components/Transform.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Mathematics/WorldPosition.h"
#include "Pathfinding/DetourNavMap.h"
#include "Pathfinding/NavigationWorld.h"
#include "Pathfinding/ObstacleAvoidance.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "PathfindingECS/Components/NavigationObstacle.h"
#include "PathfindingECS/NavigationScriptApi.h"
#include "PathfindingECS/NavigationService.h"
#include "PathfindingECS/Systems/NavigationMovementSystem.h"
#include "PathfindingECS/Systems/NavigationPathfindingSystem.h"
#include "PathfindingECS/Systems/NavigationWorldHooks.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Pathfinding;

namespace
{

using SteadyClock = std::chrono::steady_clock;

// The steps of the crowd cases of NavigationBench.cpp: the first ones serve the path requests and are not timed.
constexpr uint32 kWarmSteps = 120;
constexpr uint32 kTimedSteps = 3600;
constexpr float32 kStepSeconds = 1.0f / 60.0f;
// Meters. The hill patch of NavigationBench.cpp, its cell size, and the corridor along its diagonal that the walkers
// walk and the standing bodies fill.
constexpr int32 kSide = 256;
constexpr float32 kCellSize = 0.5f;
constexpr float32 kWalkStart = 20.0f;
// Meters along X and along Z from a walker's start to its destination: more than it walks in the run.
constexpr float32 kWalkLeg = 200.0f;
constexpr float32 kFieldStart = 40.0f;
constexpr float32 kFieldEnd = 230.0f;
constexpr float32 kAgentSpacing = 1.5f;
constexpr uint32 kAgentsInARow = 16;
// Meters across the corridor between the lanes of standing bodies, and the lanes.
constexpr float32 kLaneSpacing = 3.0f;
constexpr uint32 kLanes = 5;
constexpr float32 kObstacleRadius = 0.4f;
constexpr float32 kObstacleHeight = 2.0f;
constexpr double kMicrosecondsPerMillisecond = 1000.0;

float32 HillHeight(float32 x, float32 z)
{
    return 30.0f + 4.0f * std::sin(x * 0.045f) * std::cos(z * 0.037f) + 1.5f * std::sin((x + z) * 0.11f);
}

// The height of the hill patch's triangles at a point: 1 m quads, each cut from (x + 1, z) to (x, z + 1).
float32 GroundHeight(float32 x, float32 z)
{
    const float32 quadX = std::clamp(std::floor(x), 0.0f, static_cast<float32>(kSide - 1));
    const float32 quadZ = std::clamp(std::floor(z), 0.0f, static_cast<float32>(kSide - 1));
    const float32 alongX = x - quadX;
    const float32 alongZ = z - quadZ;
    const float32 atNextX = HillHeight(quadX + 1.0f, quadZ);
    const float32 atNextZ = HillHeight(quadX, quadZ + 1.0f);
    if (alongX + alongZ <= 1.0f)
    {
        const float32 atCorner = HillHeight(quadX, quadZ);
        return atCorner + alongX * (atNextX - atCorner) + alongZ * (atNextZ - atCorner);
    }
    const float32 atFarCorner = HillHeight(quadX + 1.0f, quadZ + 1.0f);
    return atFarCorner + (1.0f - alongX) * (atNextZ - atFarCorner) + (1.0f - alongZ) * (atNextX - atFarCorner);
}

Mathematics::WorldPosition OnGround(float32 x, float32 z)
{
    return {x, GroundHeight(x, z), z};
}

// Builds tile `key` of the hill patch from its quads and the border that the build reads, and adds it to `map`.
bool BakeTile(const NavMeshSettings& settings, const NavTileKey& key, DetourNavMap& map)
{
    float32 minX = 0.0f, minZ = 0.0f, maxX = 0.0f, maxZ = 0.0f;
    DetourNavMap::GetTileBounds(settings, key.X, key.Z, minX, minZ, maxX, maxZ);
    const float32 border = DetourNavMap::GetTileBorder(settings);
    const int32 firstX = std::max(0, static_cast<int32>(std::floor(minX - border)));
    const int32 firstZ = std::max(0, static_cast<int32>(std::floor(minZ - border)));
    const int32 lastX = std::min(kSide, static_cast<int32>(std::ceil(maxX + border)));
    const int32 lastZ = std::min(kSide, static_cast<int32>(std::ceil(maxZ + border)));
    std::vector<float32> vertices;
    std::vector<uint32> indices;
    for (int32 z = firstZ; z <= lastZ; ++z)
        for (int32 x = firstX; x <= lastX; ++x)
            vertices.insert(vertices.end(), {static_cast<float32>(x), HillHeight(static_cast<float32>(x), static_cast<float32>(z)),
                                             static_cast<float32>(z)});
    const uint32 pointsInARow = static_cast<uint32>(lastX - firstX + 1);
    for (uint32 z = 0; z < static_cast<uint32>(lastZ - firstZ); ++z)
        for (uint32 x = 0; x + 1 < pointsInARow; ++x)
        {
            const uint32 corner = z * pointsInARow + x;
            const uint32 nextRow = corner + pointsInARow;
            indices.insert(indices.end(), {corner, nextRow, corner + 1, corner + 1, nextRow, nextRow + 1});
        }
    DetourNavMap::InputGeometry input;
    input.Vertices = vertices.data();
    input.VertexCount = static_cast<uint32>(vertices.size() / 3);
    input.Indices = indices.data();
    input.TriangleCount = static_cast<uint32>(indices.size() / 3);
    NavMeshTileData tile;
    std::string error;
    return DetourNavMap::BuildTile(settings, key, input, tile, error) && map.AddTile(tile);
}

// Bakes the hill patch into a mesh map of the navigation service and binds it to a NavigationSurface, as a bake leaves
// a surface. The world's chart origin is the world's, so a chart-local point is a world point.
void CreateHillSurface(ECS::World& world)
{
    NavigationWorld& navigation = PathfindingECS::NavigationService::Get();
    const NavMapHandle handle = navigation.AddDetourNavMap();
    DetourNavMap* map = navigation.GetDetourNavMap(handle);
    ASSERT_NE(map, nullptr);
    NavMeshSettings settings;
    settings.CellSize = kCellSize;
    NavMeshChart chart;
    chart.Span = static_cast<float32>(kNavChartTilesPerSide) * DetourNavMap::GetTileSize(settings);
    ASSERT_TRUE(map->Initialize(settings, chart));
    const int32 tilesPerSide = static_cast<int32>(std::ceil(static_cast<float32>(kSide) / DetourNavMap::GetTileSize(settings)));
    for (int32 z = 0; z < tilesPerSide; ++z)
        for (int32 x = 0; x < tilesPerSide; ++x)
            ASSERT_TRUE(BakeTile(settings, NavTileKey{chart.Id, x, z}, *map));

    Components::NavigationSurface surface{};
    surface.Mode = Components::NavigationSurfaceMode::Mesh;
    surface.BakedMode = Components::NavigationSurfaceMode::Mesh;
    surface.BakePhase = Components::NavigationBakePhase::Baked;
    surface.MapHoldsBake = true;
    surface.CellSize = kCellSize;
    surface.FitBounds = false;
    surface.NavMapIndex = handle.Index;
    surface.NavMapGeneration = handle.Generation;
    surface.OwnerWorldId = world.GetWorldId();
    auto entity = world.Create();
    entity.Set(surface);
    world.ProcessCommands();
}

void Place(ECS::Entity& entity, const Mathematics::WorldPosition& position)
{
    Components::Transform transform{};
    transform.Position = position;
    entity.Set(transform);
    Components::WorldTransform placed{};
    placed.Position = position;
    placed.Version = 1u;
    entity.Set(placed);
}

ECS::Entity CreateAgent(ECS::World& world, const Mathematics::WorldPosition& position)
{
    auto entity = world.Create();
    Components::NavigationAgent agent{};
    agent.ReplanInterval = 0.0f;
    entity.Set(agent);
    Place(entity, position);
    // An order needs the agent's components in place.
    world.ProcessCommands();
    return entity;
}

// The place of standing body `index` of `count`: along the corridor, in kLanes lanes across it.
Mathematics::WorldPosition StandingPlace(uint32 index, uint32 count)
{
    const float32 along = kFieldStart + (kFieldEnd - kFieldStart) * static_cast<float32>(index) / static_cast<float32>(count);
    const float32 across = kLaneSpacing * (static_cast<float32>(index % kLanes) - 0.5f * static_cast<float32>(kLanes - 1));
    // The corridor runs along the diagonal; `across` moves a body at right angles to it.
    return OnGround(along + across * 0.7071f, along - across * 0.7071f);
}

// The passive member serial of a crowd handle, on an arm whose crowd has passive members; 0 on an arm without them.
template <typename Crowd>
uint32 PassiveSerialOf(const Crowd& crowd, CrowdAgentHandle handle)
{
    if constexpr (requires { crowd.GetPassiveMemberSerial(handle); })
        return crowd.GetPassiveMemberSerial(handle);
    else
        return 0;
}

struct BodyCounts
{
    uint32 WalkersInCrowd = 0;
    uint32 Arrived = 0;
    uint32 BodiesWithAPlace = 0;
};

BodyCounts CountBodies(ECS::World& world, const std::vector<ECS::Entity>& walkers, uint32 crowdPlaces)
{
    BodyCounts counts;
    for (const ECS::Entity& walker : walkers)
    {
        const auto* state = walker.Get<Components::NavigationAgentState>();
        if (state && state->CrowdAgentHandle >= 0)
            ++counts.WalkersInCrowd;
        if (Navigation::GetStatus(world, walker.GetHandle()).State == Navigation::AgentState::Arrived)
            ++counts.Arrived;
    }
    const auto* state = walkers.front().Get<Components::NavigationAgentState>();
    const CrowdManager* crowd = state ? PathfindingECS::NavigationService::Get().GetCrowd(state->CrowdMap) : nullptr;
    for (uint32 handle = 0; crowd && handle < crowdPlaces; ++handle)
        if (PassiveSerialOf(*crowd, static_cast<CrowdAgentHandle>(handle)) != 0)
            ++counts.BodiesWithAPlace;
    return counts;
}

// Times each play step of `walkers` walking agents among `standing` standing agents and `obstacles` obstacle bodies
// without Carve, the bodies along the walkers' corridor. Every walker walks the whole run.
void TimePlaySteps(uint32 walkers, uint32 standing, uint32 obstacles)
{
    constexpr uint32 kCrowdPlaces = 128;
    PathfindingECS::NavigationService::Initialize();
    {
        auto world = std::make_unique<ECS::World>();
        PathfindingECS::RegisterNavigationWorldHooks(*world);
        CreateHillSurface(*world);
        PathfindingECS::NavigationPathfindingSystem paths;
        PathfindingECS::NavigationMovementSystem movement;

        std::vector<ECS::Entity> walking;
        for (uint32 index = 0; index < walkers; ++index)
        {
            const float32 x = kWalkStart + kAgentSpacing * static_cast<float32>(index % kAgentsInARow);
            const float32 z = kWalkStart + kAgentSpacing * static_cast<float32>(index / kAgentsInARow);
            walking.push_back(CreateAgent(*world, OnGround(x, z)));
            ASSERT_TRUE(Navigation::SetDestination(*world, walking.back().GetHandle(),
                                                   OnGround(x + kWalkLeg, z + kWalkLeg)));
        }
        for (uint32 index = 0; index < standing; ++index)
            CreateAgent(*world, StandingPlace(index, standing));
        for (uint32 index = 0; index < obstacles; ++index)
        {
            auto body = world->Create();
            body.Set(Components::NavigationObstacle{kObstacleRadius, kObstacleHeight, false});
            Place(body, StandingPlace(index, obstacles));
        }
        world->ProcessCommands();

        std::vector<double> stepMilliseconds;
        stepMilliseconds.reserve(kTimedSteps);
        for (uint32 step = 0; step < kWarmSteps + kTimedSteps; ++step)
        {
            const SteadyClock::time_point begin = SteadyClock::now();
            paths.Update(*world, kStepSeconds);
            movement.Update(*world, kStepSeconds);
            world->ProcessCommands();
            const SteadyClock::time_point end = SteadyClock::now();
            if (step >= kWarmSteps)
                stepMilliseconds.push_back(std::chrono::duration<double, std::milli>(end - begin).count());
        }

        const BodyCounts counts = CountBodies(*world, walking, kCrowdPlaces);
        std::sort(stepMilliseconds.begin(), stepMilliseconds.end());
        const double median = stepMilliseconds[stepMilliseconds.size() / 2];
        const double p95 = stepMilliseconds[(stepMilliseconds.size() * 95) / 100];
        std::printf("[NAV-BENCH] case=%s median=%.5fms p95=%.5fms readings=%zu walkers=%u walkersInCrowd=%u "
                    "arrived=%u standing=%u obstacles=%u bodiesWithAPlace=%u perWalker=%.3fus\n",
                    ::testing::UnitTest::GetInstance()->current_test_info()->name(), median, p95,
                    stepMilliseconds.size(), walkers, counts.WalkersInCrowd, counts.Arrived, standing, obstacles,
                    counts.BodiesWithAPlace, kMicrosecondsPerMillisecond * median / walkers);
        EXPECT_EQ(counts.WalkersInCrowd, walkers) << "a walker holds no crowd place: the case does not time the crowd";
        EXPECT_EQ(counts.Arrived, 0u) << "a walker arrived before the last step";
    }
    ECS::ComponentRegistry::Clear();
    PathfindingECS::NavigationService::Shutdown();
}

} // namespace

TEST(NavigationEngineBench, PlayStepHillsSixtyFourWalkersAmongThreeHundredStandingAgents)
{
    TimePlaySteps(64, 300, 0);
}

TEST(NavigationEngineBench, PlayStepHillsSixtyFourWalkersAmongFiftyObstacles)
{
    TimePlaySteps(64, 0, 50);
}

TEST(NavigationEngineBench, PlayStepHillsOneHundredTwentyEightWalkersAmongThreeHundredStandingAgents)
{
    TimePlaySteps(128, 300, 0);
}

TEST(NavigationEngineBench, PlayStepHillsSixtyFourWalkers)
{
    TimePlaySteps(64, 0, 0);
}
