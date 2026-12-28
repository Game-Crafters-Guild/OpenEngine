#include "NavigationTestSurfaces.h"

#include "Components/Navigation/NavigationAgent.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "Components/Navigation/NavigationSurface.h"
#include "PathfindingECS/Navigation.h"
#include "PathfindingECS/NavigationScriptApi.h"
#include "PathfindingECS/NavigationService.h"
#include "PathfindingECS/Systems/NavigationMovementSystem.h"
#include "PathfindingECS/Systems/NavigationPathfindingSystem.h"
#include "PathfindingECS/Systems/NavigationSurfaceSystem.h"
#include "PathfindingECS/Systems/NavigationWorldHooks.h"
#include "PhysicsECS/Components/BoxColliderShape.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Components/PhysicsCollider.h"
#include "Systems/Navigation/NavigationAgentReservations.h"

#include "Components/Transform.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "EngineLogCapture.h"
#include "Memory/AllocationCountScope.h"
#include "Pathfinding/GridMap.h"
#include "Pathfinding/NavigationWorld.h"
#include "Pathfinding/ObstacleAvoidance.h"
#include "Pathfinding/PathBuffer.h"
#include "Pathfinding/PathfindingTypes.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::PathfindingECS;
using Navigation::AgentState;
using Navigation::StatusReason;

namespace
{

constexpr float32 kDt = 1.0f / 60.0f;
// The x, in meters, of the point that OrderAGroupToOnePoint orders its agents to.
constexpr float32 kGroupPointX = 6.0f;
// Meters before that point where an agent ordered to it starts: it comes to an agent on the point in half a second.
constexpr float32 kBeforeThePointMeters = 2.0f;

class NavigationAgentTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        NavigationService::Initialize();
        world = std::make_unique<ECS::World>();
        RegisterNavigationWorldHooks(*world);
    }

    void TearDown() override
    {
        world.reset();
        ECS::ComponentRegistry::Clear();
        NavigationService::Shutdown();
    }

    // An agent standing at (x, 0, z) whose Surface is `surface` (empty: the only surface).
    ECS::Entity CreateAgent(float32 x, float32 z, ECS::EntityHandle surface = {})
    {
        auto entity = world->Create();
        Components::NavigationAgent agent{};
        agent.Surface = surface;
        agent.ReplanInterval = 0.0f;
        entity.Set(agent);
        Components::Transform transform{};
        transform.Position = Mathematics::WorldPosition{x, 0.0, z};
        entity.Set(transform);
        Components::WorldTransform worldTransform{};
        worldTransform.Position = transform.Position;
        entity.Set(worldTransform);
        world->ProcessCommands();
        return entity;
    }

    // A mesh surface over level ground, `extent` meters on each side of the origin, not baked yet.
    ECS::Entity CreateMeshSurface(float32 extent)
    {
        Testing::CreateGroundPlane(*world);
        auto entity = world->Create();
        Components::NavigationSurface surface{};
        surface.FitBounds = false;
        surface.Extent = {extent, 10.0f, extent};
        entity.Set(surface);
        world->ProcessCommands();
        return entity;
    }

    void Solve(uint32 frames = 1)
    {
        for (uint32 i = 0; i < frames; ++i)
            paths.Update(*world, kDt);
    }

    // Solves and moves the agents for `frames` frames.
    void Walk(uint32 frames)
    {
        for (uint32 i = 0; i < frames; ++i)
        {
            paths.Update(*world, kDt);
            movement.Update(*world, kDt);
            world->ProcessCommands();
        }
    }

    // Orders `count` agents standing 1.2 m apart in rows of up to 10 on a baked mesh to one point.
    std::vector<ECS::Entity> OrderAGroupToOnePoint(int count)
    {
        CreateMeshSurface(16.0f);
        Testing::BakeSurfaces(*world);
        constexpr int kRow = 10;
        std::vector<ECS::Entity> agents;
        for (int i = 0; i < count; ++i)
        {
            const int inRow = std::min(kRow, count - (i / kRow) * kRow);
            const float32 z = 1.2f * (static_cast<float32>(i % kRow) - 0.5f * static_cast<float32>(inRow - 1));
            agents.push_back(CreateAgent(-6.0f - 1.2f * static_cast<float32>(i / kRow), z));
        }
        for (auto& agent : agents)
            EXPECT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {kGroupPointX, 0.0f, 0.0f}));
        return agents;
    }

    // On a baked mesh, an agent with Speed 0 and an order elsewhere stands on the point of OrderAGroupToOnePoint, and
    // an agent kBeforeThePointMeters before the point is ordered to it. Returns the two: the standing agent first.
    std::pair<ECS::Entity, ECS::Entity> OrderAnAgentToAPointThatAnAgentWithSpeedZeroStandsOn()
    {
        CreateMeshSurface(16.0f);
        Testing::BakeSurfaces(*world);
        ECS::Entity standing = CreateAgent(kGroupPointX, 0.0f);
        standing.GetForWrite<Components::NavigationAgent>()->Speed = 0.0f;
        world->ProcessCommands();
        EXPECT_TRUE(Navigation::SetDestination(*world, standing.GetHandle(), {-6.0f, 0.0f, 6.0f}));
        ECS::Entity mover = CreateAgent(kGroupPointX - kBeforeThePointMeters, 0.0f);
        EXPECT_TRUE(Navigation::SetDestination(*world, mover.GetHandle(), {kGroupPointX, 0.0f, 0.0f}));
        return {standing, mover};
    }

    // Frames of kDt in `seconds`.
    static uint32 FramesOf(float32 seconds) { return static_cast<uint32>(std::lround(seconds / kDt)); }

    int CountArrived(const std::vector<ECS::Entity>& agents)
    {
        int arrived = 0;
        for (const auto& agent : agents)
            if (Navigation::GetStatus(*world, agent.GetHandle()).State == AgentState::Arrived)
                ++arrived;
        return arrived;
    }

    // Orders a group to one point, walks it for 1,200 frames at 1/60 s, and counts those that read Arrived.
    int ArrivedOfAGroupOrderedToOnePoint(int count)
    {
        const std::vector<ECS::Entity> agents = OrderAGroupToOnePoint(count);
        Walk(1200);
        return CountArrived(agents);
    }

    float64 DistanceToTheGroupsPoint(ECS::Entity& agent)
    {
        const Mathematics::WorldPosition position = Testing::SimulatedPosition(agent);
        return std::hypot(position.X - kGroupPointX, position.Z);
    }

    // Walks `agents` (OrderAGroupToOnePoint) for 1,200 frames at 1/60 s and counts those that read
    // Arrived. Each agent must read Arrived inside the disc of the pile (Testing::PileRadius), after it
    // walked one Testing::ArrivalReach.
    int ArrivedInThePileAroundThePoint(std::vector<ECS::Entity>& agents, float32 largestRadius)
    {
        const float64 reach = Testing::ArrivalReach(largestRadius);
        const float64 pileRadius = Testing::PileRadius(largestRadius, agents.size());
        std::vector<float64> spawnDistances;
        for (auto& agent : agents)
            spawnDistances.push_back(DistanceToTheGroupsPoint(agent));
        std::vector<bool> arrived(agents.size(), false);
        for (int frame = 1; frame <= 1200; ++frame)
        {
            Walk(1);
            for (size_t index = 0; index < agents.size(); ++index)
            {
                if (arrived[index] ||
                    Navigation::GetStatus(*world, agents[index].GetHandle()).State != AgentState::Arrived)
                    continue;
                arrived[index] = true;
                const float64 distance = DistanceToTheGroupsPoint(agents[index]);
                EXPECT_LE(distance, pileRadius) << "agent " << index << " read Arrived at frame " << frame
                                                << ", " << distance << " m from the point, outside the pile";
                EXPECT_GE(spawnDistances[index] - distance, reach)
                    << "agent " << index << " read Arrived at frame " << frame << " before it walked to the pile";
            }
        }
        return static_cast<int>(std::count(arrived.begin(), arrived.end(), true));
    }

    // Sets the Radius of each agent: `radii` in turn.
    void SetRadii(std::vector<ECS::Entity>& agents, std::initializer_list<float32> radii)
    {
        for (size_t index = 0; index < agents.size(); ++index)
            agents[index].GetForWrite<Components::NavigationAgent>()->Radius = *(radii.begin() + index % radii.size());
        world->ProcessCommands();
    }

    // The scheduler at `timeScale` times real time with up to 8 simulation steps a frame.
    void ScheduleAtTimeScale(ECS::SystemManager& systems, float64 timeScale)
    {
        systems.AddSystem<NavigationPathfindingSystem>();
        systems.AddSystem<NavigationMovementSystem>();
        world->GetSimulationClock().SetTimeScale(timeScale);
        world->GetSimulationClock().SetMaxStepsPerFrame(8);
    }

    // Orders a block of 4 rows of 10 agents 1.2 m apart, its front row at x = -15 on a baked mesh,
    // to kFarPoint, 30 m ahead of the front row.
    std::vector<ECS::Entity> OrderABlockToAFarPoint()
    {
        CreateMeshSurface(24.0f);
        Testing::BakeSurfaces(*world);
        std::vector<ECS::Entity> block;
        for (int row = 0; row < 4; ++row)
            for (int column = 0; column < 10; ++column)
                block.push_back(CreateAgent(-15.0f - 1.2f * static_cast<float32>(row),
                                            1.2f * (static_cast<float32>(column) - 4.5f)));
        for (auto& agent : block)
            EXPECT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), kFarPoint));
        return block;
    }

    float64 DistanceToTheFarPoint(ECS::Entity& agent)
    {
        const Mathematics::WorldPosition position = Testing::SimulatedPosition(agent);
        const float64 dx = position.X - kFarPoint.X;
        const float64 dz = position.Z - kFarPoint.Z;
        return std::sqrt(dx * dx + dz * dz);
    }

    static constexpr Mathematics::WorldPosition kFarPoint{15.0, 0.0, 0.0};

    // Runs `frames` frames of the scheduler at kDt.
    void RunScheduled(ECS::SystemManager& systems, uint32 frames)
    {
        for (uint32 i = 0; i < frames; ++i)
        {
            systems.Update(*world, kDt);
            world->ProcessCommands();
        }
    }

    Pathfinding::PathHandle PathOf(ECS::Entity& agent)
    {
        return {StateOf(agent).PathIndex, StateOf(agent).PathGeneration};
    }

    // How many of `paths` the store still has.
    static uint32 CountStored(const std::vector<Pathfinding::PathHandle>& paths)
    {
        const Pathfinding::PathBuffer& store = NavigationService::Get().GetPathBuffer();
        return static_cast<uint32>(std::ranges::count_if(
            paths, [&store](Pathfinding::PathHandle path) { return store.GetPointCount(path) > 0u; }));
    }

    const Components::NavigationAgentState& StateOf(ECS::Entity& agent)
    {
        return *agent.Get<Components::NavigationAgentState>();
    }

    // Places `entity` at world (x, y, z).
    void PlaceAt(ECS::Entity& entity, float64 x, float64 y, float64 z)
    {
        Components::Transform transform{};
        transform.Position = Mathematics::WorldPosition{x, y, z};
        entity.Set(transform);
        Components::WorldTransform placed{};
        placed.Position = transform.Position;
        placed.Version = 1u;
        entity.Set(placed);
        world->ProcessCommands();
    }

    // The positions, as offsets from (offset, 0, offset), that an agent takes on each of `frames` frames
    // when it walks from (1.5, 1.5) to (14.5, 14.5) on a 16 m grid of 1 m cells or from (0, 0) to (6, 0)
    // on a mesh, the level placed at (offset, 0, offset). The world starts again, so each walk has the
    // crowd and the clock to itself.
    std::vector<Mathematics::WorldPosition> WalkTrace(float64 offset, bool onMesh, uint32 frames)
    {
        world.reset();
        ECS::ComponentRegistry::Clear();
        NavigationService::Shutdown();
        NavigationService::Initialize();
        world = std::make_unique<ECS::World>();
        RegisterNavigationWorldHooks(*world);
        NavigationPathfindingSystem pathSystem;
        NavigationMovementSystem moveSystem;

        auto ground = Testing::CreateGroundPlane(*world);
        PlaceAt(ground, offset, 0.0, offset);
        auto surfaceEntity = world->Create();
        Components::NavigationSurface surface{};
        surface.FitBounds = false;
        if (onMesh)
        {
            surface.Extent = {16.0f, 10.0f, 16.0f};
        }
        else
        {
            surface.Mode = Components::NavigationSurfaceMode::Grid;
            surface.CellSize = 1.0f;
            surface.Center = {8.0f, 0.0f, 8.0f};
            surface.Extent = {8.0f, 1.0f, 8.0f};
        }
        surfaceEntity.Set(surface);
        PlaceAt(surfaceEntity, offset, 0.0, offset);
        Testing::BakeSurfaces(*world);

        const float64 start = onMesh ? 0.0 : 1.5;
        auto agent = world->Create();
        Components::NavigationAgent agentConfig{};
        agentConfig.ReplanInterval = 0.0f;
        agent.Set(agentConfig);
        PlaceAt(agent, offset + start, 0.0, offset + start);
        const Mathematics::WorldPosition end = onMesh ? Mathematics::WorldPosition{offset + 6.0, 0.0, offset}
                                                      : Mathematics::WorldPosition{offset + 14.5, 0.0, offset + 14.5};
        EXPECT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), end));

        std::vector<Mathematics::WorldPosition> trace;
        for (uint32 i = 0; i < frames; ++i)
        {
            pathSystem.Update(*world, kDt);
            moveSystem.Update(*world, kDt);
            world->ProcessCommands();
            const Mathematics::WorldPosition position = Testing::SimulatedPosition(agent);
            trace.push_back({position.X - offset, position.Y, position.Z - offset});
        }
        EXPECT_EQ(Navigation::GetStatus(*world, agent.GetHandle()).State, AgentState::Arrived) << "offset " << offset;
        return trace;
    }

    // The first frame on which the two walks are more than 1 mm apart on an axis, or the trace's
    // length when they never are.
    static size_t FirstDivergence(const std::vector<Mathematics::WorldPosition>& a,
                                  const std::vector<Mathematics::WorldPosition>& b)
    {
        constexpr float64 kMillimeter = 0.001;
        for (size_t i = 0; i < a.size(); ++i)
            if (std::abs(a[i].X - b[i].X) > kMillimeter || std::abs(a[i].Y - b[i].Y) > kMillimeter ||
                std::abs(a[i].Z - b[i].Z) > kMillimeter)
                return i;
        return a.size();
    }

    // The parameters the agent's crowd agent steers with.
    Pathfinding::CrowdAgentParams HeldCrowdParams(ECS::Entity& agent)
    {
        const auto& state = StateOf(agent);
        const auto* crowd = NavigationService::Get().GetCrowd(state.CrowdMap);
        return crowd ? crowd->GetAgentParams(state.CrowdAgentHandle) : Pathfinding::CrowdAgentParams{};
    }

    // Adds a static axis-aligned box collider centered at (centerX, halfHeight, centerZ).
    ECS::Entity CreateStaticBox(float32 centerX, float32 centerZ, float32 halfWidth, float32 halfHeight,
                                float32 halfDepth)
    {
        auto entity = world->Create();
        Components::PhysicsBody body{};
        body.motionType = Physics::MotionType::Static;
        entity.Set(body);
        entity.Set(Components::PhysicsCollider{});
        Components::BoxColliderShape box{};
        box.halfExtentsX = halfWidth;
        box.halfExtentsY = halfHeight;
        box.halfExtentsZ = halfDepth;
        entity.Set(box);
        Components::Transform transform{};
        transform.Position = Mathematics::WorldPosition{centerX, halfHeight, centerZ};
        entity.Set(transform);
        Components::WorldTransform worldTransform{};
        worldTransform.Position = transform.Position;
        entity.Set(worldTransform);
        world->ProcessCommands();
        return entity;
    }

    // Creates and bakes a 32 m mesh surface at `cellSize` with a 12 m wall across x = 0.
    ECS::Entity CreateWallMeshSurface(float32 cellSize, float32 wallHalfThickness = 0.25f)
    {
        Testing::CreateGroundPlane(*world);
        CreateStaticBox(0.0f, 0.0f, wallHalfThickness, 2.0f, 6.0f);
        auto surface = world->Create();
        Components::NavigationSurface navigation{};
        navigation.FitBounds = false;
        navigation.Extent = {16.0f, 10.0f, 16.0f};
        navigation.CellSize = cellSize;
        surface.Set(navigation);
        world->ProcessCommands();
        Testing::BakeSurfaces(*world);
        return surface;
    }

    std::unique_ptr<ECS::World> world;
    NavigationPathfindingSystem paths;
    NavigationMovementSystem movement;
};

} // namespace

TEST_F(NavigationAgentTest, AnEmptySurfaceWalksTheOnlySurfaceInTheScene)
{
    auto surface = Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
    auto agent = CreateAgent(1.5f, 1.5f);

    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {14.5f, 0.0f, 14.5f}));
    Solve();

    const Navigation::AgentStatus status = Navigation::GetStatus(*world, agent.GetHandle());
    EXPECT_EQ(status.State, AgentState::Walking);
    EXPECT_EQ(status.Reason, StatusReason::None);
    const auto* bound = agent.Get<Components::NavigationAgentState>();
    EXPECT_EQ((Pathfinding::NavMapHandle{bound->NavMapIndex, bound->NavMapGeneration}),
              Testing::SurfaceMap(*world, surface));
}

TEST_F(NavigationAgentTest, AnEmptySurfaceAmongTwoSurfacesWaitsWithNoSurface)
{
    Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
    auto second = Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
    auto agent = CreateAgent(1.5f, 1.5f);

    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines);
        EXPECT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {14.5f, 0.0f, 14.5f}));
        Solve(29);
        {
            const Memory::AllocationCountScope count(Memory::CountWindow::ThisThread);
            Solve();
            EXPECT_EQ(count.Count(), 0u);
        }
        Logger::Log::Flush();
    }
    const Navigation::AgentStatus waiting = Navigation::GetStatus(*world, agent.GetHandle());
    EXPECT_EQ(waiting.State, AgentState::Waiting);
    EXPECT_EQ(waiting.Reason, StatusReason::NoSurface);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Navigation agent on entity " + agent.GetHandle().ToString() +
                                                       ": it has no navigation surface to walk"),
              1u);

    // The order waits: naming the surface lets it go on, with no new order.
    agent.GetForWrite<Components::NavigationAgent>()->Surface = second.GetHandle();
    world->ProcessCommands();
    Solve();
    EXPECT_EQ(Navigation::GetStatus(*world, agent.GetHandle()).State, AgentState::Walking);
    const auto* bound = agent.Get<Components::NavigationAgentState>();
    EXPECT_EQ((Pathfinding::NavMapHandle{bound->NavMapIndex, bound->NavMapGeneration}),
              Testing::SurfaceMap(*world, second));
}

// A walker moved to another surface leaves no cell on the first: its cell there is free in the step of the move,
// also when the game zeroed the state's map handle with the move.
TEST_F(NavigationAgentTest, AWalkerMovedToAnotherGridSurfaceFreesItsCellOnTheFirstAtOnce)
{
    auto first = Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
    auto second = Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
    auto kept = CreateAgent(1.5f, 1.5f, first.GetHandle());
    auto zeroed = CreateAgent(5.5f, 5.5f, first.GetHandle());
    Walk(2);
    const auto* firstGrid = NavigationService::Get().GetGridMap(Testing::SurfaceMap(*world, first));
    ASSERT_NE(firstGrid, nullptr);
    ASSERT_EQ(firstGrid->GetCellReservation(1, 1).AgentId, NavigationAgentId(kept.GetHandle()));
    ASSERT_EQ(firstGrid->GetCellReservation(5, 5).AgentId, NavigationAgentId(zeroed.GetHandle()));

    kept.GetForWrite<Components::NavigationAgent>()->Surface = second.GetHandle();
    zeroed.GetForWrite<Components::NavigationAgent>()->Surface = second.GetHandle();
    auto* state = zeroed.GetForWrite<Components::NavigationAgentState>();
    state->NavMapIndex = 0;
    state->NavMapGeneration = 0;
    Walk(1);
    EXPECT_FALSE(firstGrid->GetCellReservation(1, 1).IsActive(0.0f)) << "the cell of the walker that kept its map handle";
    EXPECT_FALSE(firstGrid->GetCellReservation(5, 5).IsActive(0.0f)) << "the cell of the walker whose map handle was zeroed";
}

// A game moves a walker to another surface and writes that surface's map into the walker's map handle. The walker is
// destroyed before a step: its cell on the first surface is free.
TEST_F(NavigationAgentTest, AWalkerDestroyedWhileItsCellIsOnAnotherMapThanItsSurfacesFreesTheCell)
{
    auto first = Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
    auto second = Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
    auto walker = CreateAgent(1.5f, 1.5f, first.GetHandle());
    Walk(2);
    const auto* firstGrid = NavigationService::Get().GetGridMap(Testing::SurfaceMap(*world, first));
    ASSERT_NE(firstGrid, nullptr);
    ASSERT_EQ(firstGrid->GetCellReservation(1, 1).AgentId, NavigationAgentId(walker.GetHandle()));

    walker.GetForWrite<Components::NavigationAgent>()->Surface = second.GetHandle();
    const Pathfinding::NavMapHandle secondMap = Testing::SurfaceMap(*world, second);
    auto* state = walker.GetForWrite<Components::NavigationAgentState>();
    state->NavMapIndex = secondMap.Index;
    state->NavMapGeneration = secondMap.Generation;
    walker.Destroy();
    world->ProcessCommands();
    EXPECT_FALSE(firstGrid->GetCellReservation(1, 1).IsActive(0.0f));
}

// A copy of a walker holds the bytes of its source's state, which name the source's cells. The first stamp of the
// copy leaves those cells to the source.
TEST_F(NavigationAgentTest, TheFirstStampOfACopiedWalkerLeavesTheCellsOfItsSource)
{
    auto surface = Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
    auto source = CreateAgent(1.5f, 1.5f, surface.GetHandle());
    Walk(2);
    const auto* grid = NavigationService::Get().GetGridMap(Testing::SurfaceMap(*world, surface));
    ASSERT_NE(grid, nullptr);
    ASSERT_EQ(grid->GetCellReservation(1, 1).AgentId, NavigationAgentId(source.GetHandle()));

    const ECS::EntityHandle copy = world->CloneEntityBytes(source.GetHandle());
    world->ProcessCommands();
    auto* state = world->GetComponentForWrite<Components::NavigationAgentState>(copy);
    ASSERT_NE(state, nullptr);
    StampNavigationAgentOccupancy(copy, *world->GetComponent<Components::NavigationAgent>(copy), *state,
                                  Mathematics::WorldPosition{5.5, 0.0, 5.5}, 0.0f);
    EXPECT_EQ(grid->GetCellReservation(1, 1).AgentId, NavigationAgentId(source.GetHandle()))
        << "the copy's stamp cleared the cell of its source";
    EXPECT_EQ(grid->GetCellReservation(5, 5).AgentId, NavigationAgentId(copy)) << "the copy stamped no cell";
}

TEST_F(NavigationAgentTest, ADestinationOffTheSurfaceIsRefusedWithItsDistance)
{
    Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
    auto agent = CreateAgent(1.5f, 8.5f);

    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines);
        // 15 m beyond the center of the grid's last column.
        ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {30.5f, 0.0f, 8.5f}));
        Solve(30);
        Logger::Log::Flush();
    }

    const Navigation::AgentStatus status = Navigation::GetStatus(*world, agent.GetHandle());
    EXPECT_EQ(status.State, AgentState::Failed);
    EXPECT_EQ(status.Reason, StatusReason::DestinationOffSurface);
    EXPECT_FALSE(StateOf(agent).HasDestination);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "is 15 m from the nearest walkable ground"), 1u)
        << TestLog::FirstLineContaining(lines, "Navigation agent");
}

TEST_F(NavigationAgentTest, AFailedSolveLogsItsReasonOnce)
{
    auto surface = Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
    auto* grid = NavigationService::Get().GetGridMap(Testing::SurfaceMap(*world, surface));
    ASSERT_NE(grid, nullptr);
    for (uint32 z = 0; z < 16; ++z)
        grid->SetCellBlocked(8, z, true);
    auto agent = CreateAgent(2.5f, 8.5f);

    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines);
        ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {13.5f, 0.0f, 8.5f}));
        Solve(30);
        const auto solved = paths.GetStatistics().TotalSolved;
        ASSERT_GT(solved, 0u);
        {
            const Memory::AllocationCountScope count(Memory::CountWindow::ThisThread);
            Solve(30);
            EXPECT_EQ(count.Count(), 0u);
        }
        EXPECT_GT(paths.GetStatistics().TotalSolved, solved);
        Logger::Log::Flush();
    }

    const Navigation::AgentStatus status = Navigation::GetStatus(*world, agent.GetHandle());
    EXPECT_EQ(status.State, AgentState::Failed);
    EXPECT_EQ(status.Reason, StatusReason::NoRoute);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "no walkable route reaches"), 1u);
}

TEST_F(NavigationAgentTest, ARequestWaitsWhileItsSurfaceBakesAndCompletesOnceBaked)
{
    // 320 m on a side: 10 x 10 tiles of 32 m, more than one surface update bakes.
    auto surface = CreateMeshSurface(160.0f);
    auto agent = CreateAgent(0.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {100.0f, 0.0f, 100.0f}));

    NavigationSurfaceSystem surfaces;
    uint32 mostPendingTiles = 0;
    for (uint32 frame = 0; frame < 30 && Navigation::GetStatus(*world, agent.GetHandle()).State != AgentState::Walking;
         ++frame)
    {
        const Navigation::AgentStatus waiting = Navigation::GetStatus(*world, agent.GetHandle());
        EXPECT_EQ(waiting.State, AgentState::Waiting);
        if (frame > 0)
        {
            EXPECT_EQ(waiting.Reason, StatusReason::SurfaceNotBaked);
        }
        mostPendingTiles = std::max(mostPendingTiles, waiting.PendingTiles);
        surfaces.Update(*world, kDt);
        world->ProcessCommands();
        Solve();
    }

    const Navigation::AgentStatus status = Navigation::GetStatus(*world, agent.GetHandle());
    EXPECT_EQ(status.State, AgentState::Walking) << Navigation::FormatBakeStatus(*surface.Get<Components::NavigationSurface>());
    EXPECT_EQ(status.Reason, StatusReason::None);
    EXPECT_EQ(status.PendingTiles, 0u);
    EXPECT_GT(mostPendingTiles, 0u) << "the request never waited on unbaked tiles";
}

TEST_F(NavigationAgentTest, ADestinationAboveTheSurfaceMovesOntoIt)
{
    CreateMeshSurface(16.0f);
    Testing::BakeSurfaces(*world);
    auto agent = CreateAgent(0.0f, 0.0f);

    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {10.0f, 4.5f, 10.0f}));
    Solve();

    EXPECT_EQ(Navigation::GetStatus(*world, agent.GetHandle()).State, AgentState::Walking);
    EXPECT_NEAR(StateOf(agent).Destination.Y, 0.0, 0.5);
    EXPECT_DOUBLE_EQ(StateOf(agent).Destination.X, 10.0);
}

// A destination on the ground and one a cell height above it are both taken, and both lie at the ground's
// height: the mesh is at the ground, so the 5 m that a destination may be above or below counts from the ground.
TEST_F(NavigationAgentTest, ADestinationOnTheGroundOrACellHeightAboveItLiesOnTheGround)
{
    CreateMeshSurface(16.0f);
    Testing::BakeSurfaces(*world);
    auto onGround = CreateAgent(0.0f, 0.0f);
    auto aboveGround = CreateAgent(0.0f, 4.0f);

    ASSERT_TRUE(Navigation::SetDestination(*world, onGround.GetHandle(), {10.0f, 0.0f, 10.0f}));
    ASSERT_TRUE(Navigation::SetDestination(*world, aboveGround.GetHandle(), {10.0f, 0.2f, 6.0f}));
    Solve();

    constexpr float64 kMillimeter = 1.0e-3;
    for (ECS::Entity* agent : {&onGround, &aboveGround})
    {
        EXPECT_EQ(Navigation::GetStatus(*world, agent->GetHandle()).State, AgentState::Walking);
        EXPECT_NEAR(StateOf(*agent).Destination.Y, 0.0, kMillimeter);
    }
}

namespace
{

// Solves `request` on `map` with the navigation world, as a game does, and returns the points.
std::vector<Mathematics::WorldPosition> SolvePoints(Pathfinding::NavMapHandle map, const Pathfinding::PathRequest& request,
                                                    Pathfinding::PathStatus& status)
{
    auto& navigation = NavigationService::Get();
    Pathfinding::PathHandle path;
    status = navigation.FindPath(map, request, path);
    std::vector<Mathematics::WorldPosition> points(navigation.GetPathBuffer().GetPointCount(path));
    navigation.GetPathBuffer().CopyPoints(path, points.data(), static_cast<uint32>(points.size()));
    if (path.IsValid())
        navigation.GetPathBuffer().FreePath(path);
    return points;
}

} // namespace

// A walker that walks along row z=8 holds lookahead cells ahead of it. A solve of its own request to a point on
// that row, on the map it returns, stays on the row: its own cells cost nothing.
TEST_F(NavigationAgentTest, AnAgentPathRequestIgnoresTheAgentsOwnCells)
{
    auto surface = Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
    auto walker = CreateAgent(1.5f, 8.5f);
    walker.GetForWrite<Components::NavigationAgent>()->SmoothPaths = false;
    ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {14.5f, 0.0f, 8.5f}));
    Walk(30);
    const auto* grid = NavigationService::Get().GetGridMap(Testing::SurfaceMap(*world, surface));
    ASSERT_NE(grid, nullptr);
    ASSERT_EQ(grid->GetCellReservation(6, 8).AgentId, NavigationAgentId(walker.GetHandle()))
        << "the walker holds no lookahead cell ahead of it";

    Pathfinding::PathRequest request;
    const Pathfinding::NavMapHandle map =
        Navigation::MakeAgentPathRequest(*world, walker.GetHandle(), {12.5f, 0.0f, 8.5f}, request);
    EXPECT_EQ(map, Testing::SurfaceMap(*world, surface));
    Pathfinding::PathStatus status = Pathfinding::PathStatus::Invalid;
    const std::vector<Mathematics::WorldPosition> points = SolvePoints(map, request, status);
    EXPECT_EQ(status, Pathfinding::PathStatus::Complete);
    ASSERT_FALSE(points.empty());
    for (const Mathematics::WorldPosition& point : points)
        EXPECT_NEAR(point.Z, 8.5, 0.01) << "the path leaves the row at x=" << point.X;
}

// A walker with no order stands on row z=8 between a second walker and its point. A solve of the second walker's
// request goes round it, and equals the solve of the engine's own request at the navigation clock.
TEST_F(NavigationAgentTest, AnAgentPathRequestTaxesOtherAgentsCells)
{
    auto surface = Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
    auto walker = CreateAgent(2.5f, 8.5f);
    CreateAgent(7.5f, 8.5f);
    constexpr uint32 kSteps = 120;
    Walk(kSteps);

    const Mathematics::WorldPosition destination{12.5f, 0.0f, 8.5f};
    Pathfinding::PathRequest request;
    const Pathfinding::NavMapHandle map = Navigation::MakeAgentPathRequest(*world, walker.GetHandle(), destination, request);
    Pathfinding::PathStatus status = Pathfinding::PathStatus::Invalid;
    const std::vector<Mathematics::WorldPosition> points = SolvePoints(map, request, status);
    EXPECT_EQ(status, Pathfinding::PathStatus::Complete);
    const bool goesRound = std::any_of(points.begin(), points.end(),
                                       [](const Mathematics::WorldPosition& point) { return std::abs(point.Z - 8.5) > 0.4; });
    EXPECT_TRUE(goesRound) << "the path goes through the cell of the walker with no order";

    Pathfinding::PathRequest engine;
    engine.Start = {2.5f, 0.0f, 8.5f};
    engine.End = destination;
    const auto& config = *walker.Get<Components::NavigationAgent>();
    engine.AgentRadius = config.Radius;
    engine.AgentHeight = config.Height;
    engine.ExcludeAgentId = NavigationAgentId(walker.GetHandle());
    engine.CurrentTime = static_cast<float32>(kSteps) * kDt;
    engine.SmoothPath = config.SmoothPaths;
    Pathfinding::PathStatus engineStatus = Pathfinding::PathStatus::Invalid;
    EXPECT_EQ(points, SolvePoints(Testing::SurfaceMap(*world, surface), engine, engineStatus))
        << "the path differs from the solve at the navigation clock";
}

TEST_F(NavigationAgentTest, AnAgentPathRequestOfAnEntityWithoutAnAgentNamesNoMap)
{
    Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
    auto entity = world->Create();
    entity.Set(Components::Transform{});
    entity.Set(Components::WorldTransform{});
    world->ProcessCommands();

    Pathfinding::PathRequest request;
    request.End = {1.0f, 0.0f, 1.0f};
    EXPECT_FALSE(Navigation::MakeAgentPathRequest(*world, entity.GetHandle(), {12.5f, 0.0f, 8.5f}, request).IsValid());
    EXPECT_EQ(request.End, (Mathematics::WorldPosition{1.0f, 0.0f, 1.0f})) << "the request of no agent was written";
}

TEST_F(NavigationAgentTest, AnAgentOnADynamicBodyWaitsWithDynamicBody)
{
    Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
    auto agent = CreateAgent(1.5f, 1.5f);
    Components::PhysicsBody body{};
    body.motionType = Physics::MotionType::Dynamic;
    agent.Set(body);
    world->ProcessCommands();

    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {14.5f, 0.0f, 14.5f}));
    Solve();
    Navigation::AgentStatus status = Navigation::GetStatus(*world, agent.GetHandle());
    EXPECT_EQ(status.State, AgentState::Waiting);
    EXPECT_EQ(status.Reason, StatusReason::DynamicBody);

    agent.GetForWrite<Components::PhysicsBody>()->motionType = Physics::MotionType::Kinematic;
    Solve();
    status = Navigation::GetStatus(*world, agent.GetHandle());
    EXPECT_EQ(status.State, AgentState::Walking);
    EXPECT_EQ(status.Reason, StatusReason::None);
}

TEST_F(NavigationAgentTest, AMeshAgentArrivesAndASecondOrderWalksItAgain)
{
    CreateMeshSurface(16.0f);
    Testing::BakeSurfaces(*world);
    auto agent = CreateAgent(0.0f, 0.0f);

    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {6.0f, 0.0f, 0.0f}));
    Walk(600);
    EXPECT_EQ(Navigation::GetStatus(*world, agent.GetHandle()).State, AgentState::Arrived);
    // A lone agent arrives within its Stopping Distance.
    const float64 dx = Testing::SimulatedPosition(agent).X - 6.0;
    const float64 dz = Testing::SimulatedPosition(agent).Z;
    EXPECT_LE(std::sqrt(dx * dx + dz * dz), agent.Get<Components::NavigationAgent>()->StoppingDistance);

    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {-6.0f, 0.0f, 0.0f}));
    Walk(1);
    EXPECT_EQ(Navigation::GetStatus(*world, agent.GetHandle()).State, AgentState::Walking);
    Walk(600);
    EXPECT_EQ(Navigation::GetStatus(*world, agent.GetHandle()).State, AgentState::Arrived);
    EXPECT_NEAR(Testing::SimulatedPosition(agent).X, -6.0f, 0.2f) << "the second order did not move the agent";
}

TEST_F(NavigationAgentTest, AMeshAgentTakesANewOrderWhileItWalks)
{
    CreateMeshSurface(16.0f);
    Testing::BakeSurfaces(*world);
    auto agent = CreateAgent(0.0f, 0.0f);

    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {10.0f, 0.0f, 0.0f}));
    Walk(30);
    ASSERT_EQ(Navigation::GetStatus(*world, agent.GetHandle()).State, AgentState::Walking);
    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {0.0f, 0.0f, 8.0f}));
    Walk(600);
    EXPECT_EQ(Navigation::GetStatus(*world, agent.GetHandle()).State, AgentState::Arrived);
    EXPECT_NEAR(Testing::SimulatedPosition(agent).Z, 8.0f, 0.2f) << "the new order did not turn the agent";
}

TEST_F(NavigationAgentTest, AWalkingAgentKeepsItsPathWhileItsSurfaceBakesAgainAndReplansAfter)
{
    // 10 x 10 tiles: the rebake takes more than one surface update.
    auto surface = CreateMeshSurface(160.0f);
    NavigationSurfaceSystem surfaces;
    const auto bakeUntilBaked = [&] {
        for (int i = 0; i < 60 && surface.Get<Components::NavigationSurface>()->BakePhase !=
                                      Components::NavigationBakePhase::Baked;
             ++i)
        {
            surfaces.Update(*world, kDt);
            world->ProcessCommands();
        }
    };
    bakeUntilBaked();
    auto agent = CreateAgent(0.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {20.0f, 0.0f, 0.0f}));
    Solve();
    ASSERT_EQ(Navigation::GetStatus(*world, agent.GetHandle()).State, AgentState::Walking);
    const Pathfinding::PathHandle path{StateOf(agent).PathIndex, StateOf(agent).PathGeneration};
    ASSERT_TRUE(path.IsValid());

    ASSERT_TRUE(Navigation::RequestBake(*world, surface.GetHandle()));
    surfaces.Update(*world, kDt);
    world->ProcessCommands();
    ASSERT_EQ(surface.Get<Components::NavigationSurface>()->BakePhase, Components::NavigationBakePhase::Baking);
    Solve();
    const Navigation::AgentStatus walking = Navigation::GetStatus(*world, agent.GetHandle());
    EXPECT_EQ(walking.State, AgentState::Walking) << "a rebake held the walking agent back";
    EXPECT_EQ(walking.Reason, StatusReason::None);
    EXPECT_EQ(StateOf(agent).PathIndex, path.Index);
    EXPECT_EQ(StateOf(agent).PathGeneration, path.Generation);

    bakeUntilBaked();
    ASSERT_EQ(surface.Get<Components::NavigationSurface>()->BakePhase, Components::NavigationBakePhase::Baked);
    EXPECT_TRUE(StateOf(agent).ReplanRequested) << "the agent did not replan on the new tiles";
    Solve();
    EXPECT_EQ(Navigation::GetStatus(*world, agent.GetHandle()).State, AgentState::Walking);
    EXPECT_FALSE(StateOf(agent).ReplanRequested);
}

TEST_F(NavigationAgentTest, AnOrderOnASurfaceWhoseRebakeFailedSolvesOnItsTiles)
{
    auto surface = CreateMeshSurface(16.0f);
    Testing::BakeSurfaces(*world);
    auto agent = CreateAgent(0.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {6.0f, 0.0f, 0.0f}));
    Solve();
    ASSERT_EQ(Navigation::GetStatus(*world, agent.GetHandle()).State, AgentState::Walking);

    // Bounds wider than a chart's 64 tiles: the rebake fails and the current tiles keep serving.
    surface.GetForWrite<Components::NavigationSurface>()->Extent = {2000.0f, 10.0f, 2000.0f};
    ASSERT_TRUE(Navigation::RequestBake(*world, surface.GetHandle()));
    NavigationSurfaceSystem surfaces;
    surfaces.Update(*world, kDt);
    world->ProcessCommands();
    ASSERT_EQ(surface.Get<Components::NavigationSurface>()->BakePhase, Components::NavigationBakePhase::Failed);
    Solve();
    EXPECT_EQ(Navigation::GetStatus(*world, agent.GetHandle()).State, AgentState::Walking);

    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {-6.0f, 0.0f, 0.0f}));
    Solve();
    const Navigation::AgentStatus status = Navigation::GetStatus(*world, agent.GetHandle());
    EXPECT_EQ(status.State, AgentState::Walking);
    EXPECT_EQ(status.Reason, StatusReason::None);
}

TEST_F(NavigationAgentTest, TheUpdatesLeaveTheAgentsConfigurationUnwritten)
{
    CreateMeshSurface(16.0f);
    Testing::BakeSurfaces(*world);
    auto agent = CreateAgent(0.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {6.0f, 0.0f, 0.0f}));
    Walk(1);

    const ECS::ComponentTypeId configuration = ECS::GetComponentTypeId<Components::NavigationAgent>();
    const uint64 before = world->GetEntityColumnVersion(agent.GetHandle(), configuration);
    Walk(10);
    EXPECT_EQ(world->GetEntityColumnVersion(agent.GetHandle(), configuration), before);
    EXPECT_EQ(Navigation::GetStatus(*world, agent.GetHandle()).State, AgentState::Walking);
}

TEST_F(NavigationAgentTest, AWideAgentReachesADestinationBesideTheSurfaceWithinTwoOfItsRadii)
{
    Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
    auto agent = CreateAgent(1.5f, 8.5f);
    agent.GetForWrite<Components::NavigationAgent>()->Radius = 2.0f;
    world->ProcessCommands();

    // 2 m beyond the center of the grid's last column: farther than twice the surface's 0.5 m agent
    // radius, within twice the agent's own.
    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {17.5f, 0.0f, 8.5f}));
    Solve();

    EXPECT_NE(Navigation::GetStatus(*world, agent.GetHandle()).Reason, StatusReason::DestinationOffSurface);
    EXPECT_LT(StateOf(agent).Destination.X, 16.0);
}

TEST_F(NavigationAgentTest, AnAgentStandingOffTheSurfaceFailsWithStartOffSurface)
{
    Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
    // 24 m beyond the grid's last column.
    auto agent = CreateAgent(40.0f, 8.5f);

    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {8.5f, 0.0f, 8.5f}));
    Solve();

    const Navigation::AgentStatus status = Navigation::GetStatus(*world, agent.GetHandle());
    EXPECT_EQ(status.State, AgentState::Failed);
    EXPECT_EQ(status.Reason, StatusReason::StartOffSurface);
}

TEST_F(NavigationAgentTest, ADestinationAnObstacleCoversFailsWithDestinationOffSurface)
{
    auto surface = Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
    auto agent = CreateAgent(1.5f, 1.5f);
    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {9.5f, 0.0f, 9.5f}));
    Walk(1);
    ASSERT_EQ(Navigation::GetStatus(*world, agent.GetHandle()).State, AgentState::Walking);

    // An obstacle covers 4 m on every side of the destination once the order is under way.
    auto* grid = NavigationService::Get().GetGridMap(Testing::SurfaceMap(*world, surface));
    ASSERT_NE(grid, nullptr);
    for (uint32 z = 5; z <= 14; ++z)
        for (uint32 x = 5; x <= 14; ++x)
            grid->SetCellBlocked(x, z, true);
    Walk(5);

    const Navigation::AgentStatus status = Navigation::GetStatus(*world, agent.GetHandle());
    EXPECT_EQ(status.State, AgentState::Failed);
    EXPECT_EQ(status.Reason, StatusReason::DestinationOffSurface);
}

TEST_F(NavigationAgentTest, SixAgentsOrderedToOnePointAllArrive)
{
    EXPECT_EQ(ArrivedOfAGroupOrderedToOnePoint(6), 6);
}

TEST_F(NavigationAgentTest, TwelveAgentsOrderedToOnePointAllArrive)
{
    EXPECT_EQ(ArrivedOfAGroupOrderedToOnePoint(12), 12);
}

TEST_F(NavigationAgentTest, FortyAgentsOrderedToOnePointAllArrive)
{
    EXPECT_EQ(ArrivedOfAGroupOrderedToOnePoint(40), 40);
}

// No agent of a group reads Arrived outside the pile around its point, or before it walked there.
TEST_F(NavigationAgentTest, AGroupOrderedToOnePointArrivesOnlyInThePileAroundIt)
{
    std::vector<ECS::Entity> agents = OrderAGroupToOnePoint(40);
    ArrivedInThePileAroundThePoint(agents, Components::NavigationAgent{}.Radius);
}

// The avoidance stops small agents about as far from the pile, in meters, as 0.5 m agents: more of
// their radius. A group of 0.3 m agents, and one of 0.3 m and 0.5 m agents, arrive whole in the pile.
TEST_F(NavigationAgentTest, FortySmallAgentsOrderedToOnePointAllArriveInThePile)
{
    std::vector<ECS::Entity> agents = OrderAGroupToOnePoint(40);
    SetRadii(agents, {0.3f});
    EXPECT_EQ(ArrivedInThePileAroundThePoint(agents, 0.3f), 40);
}

TEST_F(NavigationAgentTest, FortyAgentsOfTwoSizesOrderedToOnePointAllArriveInThePile)
{
    std::vector<ECS::Entity> agents = OrderAGroupToOnePoint(40);
    SetRadii(agents, {0.3f, 0.5f});
    EXPECT_EQ(ArrivedInThePileAroundThePoint(agents, 0.5f), 40);
}

// An agent with Speed 0 and an order elsewhere stands on the point for 2 s, less than the wait for a holder. An agent
// ordered to the point waits beside it and keeps its order, and arrives at the point once that agent walks away.
TEST_F(NavigationAgentTest, AnAgentWhosePointAnAgentWithAnOrderElsewhereStandsOnArrivesOnceItLeaves)
{
    auto [standing, mover] = OrderAnAgentToAPointThatAnAgentWithSpeedZeroStandsOn();
    Walk(FramesOf(2.0f));
    EXPECT_EQ(Navigation::GetStatus(*world, mover.GetHandle()).State, AgentState::Walking);

    standing.GetForWrite<Components::NavigationAgent>()->Speed = Components::NavigationAgent{}.Speed;
    world->ProcessCommands();
    Walk(600);
    EXPECT_EQ(Navigation::GetStatus(*world, mover.GetHandle()).State, AgentState::Arrived);
    const Mathematics::WorldPosition position = Testing::SimulatedPosition(mover);
    EXPECT_LE(std::hypot(position.X - kGroupPointX, position.Z),
              mover.Get<Components::NavigationAgent>()->StoppingDistance);
}

// An agent with Speed 0 and an order elsewhere stays on the point. An agent ordered to the point waits beside it, and
// arrives beside it once that agent stood for the wait for a holder, as on a grid surface: not before, and not never.
TEST_F(NavigationAgentTest, AnAgentWhosePointAnAgentWithAnOrderElsewhereStaysOnArrivesBesideItAfterTheWait)
{
    auto [standing, mover] = OrderAnAgentToAPointThatAnAgentWithSpeedZeroStandsOn();
    Walk(FramesOf(Pathfinding::kDestinationHolderWaitSeconds));
    EXPECT_EQ(Navigation::GetStatus(*world, mover.GetHandle()).State, AgentState::Walking);

    Walk(FramesOf(1.0f));
    const Navigation::AgentStatus status = Navigation::GetStatus(*world, mover.GetHandle());
    EXPECT_EQ(status.State, AgentState::Arrived) << Navigation::FormatAgentStatus(status);
    const Mathematics::WorldPosition position = Testing::SimulatedPosition(mover);
    // Beside the standing agent: within three radii of the point.
    EXPECT_LE(std::hypot(position.X - kGroupPointX, position.Z), 3.0f * Components::NavigationAgent{}.Radius);
    EXPECT_EQ(Navigation::GetStatus(*world, standing.GetHandle()).State, AgentState::Walking);
}

// Speed 0: an agent at rest with a neighbor 1.2 m ahead on the line to their point, 30 m away. The
// neighbor holds it off, but far from the point: it keeps its destination.
TEST_F(NavigationAgentTest, AnAgentHeldOffFarFromItsGoalKeepsItsDestination)
{
    CreateMeshSurface(24.0f);
    Testing::BakeSurfaces(*world);
    auto behind = CreateAgent(-15.0f, 0.0f);
    auto ahead = CreateAgent(-13.8f, 0.0f);
    behind.GetForWrite<Components::NavigationAgent>()->Speed = 0.0f;
    ahead.GetForWrite<Components::NavigationAgent>()->Speed = 0.0f;
    world->ProcessCommands();
    ASSERT_TRUE(Navigation::SetDestination(*world, behind.GetHandle(), kFarPoint));
    ASSERT_TRUE(Navigation::SetDestination(*world, ahead.GetHandle(), kFarPoint));
    Walk(60);

    EXPECT_TRUE(StateOf(behind).HasDestination) << DistanceToTheFarPoint(behind) << " m from the point";
    EXPECT_EQ(Navigation::GetStatus(*world, behind.GetHandle()).State, AgentState::Walking);
}

// A block ordered to one point 30 m ahead, at 8 times real time with up to 8 simulation steps a
// frame: the rows in front are nearer the point and touch the rows behind, but they do not stand
// on the point, so no agent arrives 30 m short of it.
TEST_F(NavigationAgentTest, ABlockOrderedToAFarPointAtEightTimesRealTimeKeepsItsDestinations)
{
    ECS::SystemManager systems;
    ScheduleAtTimeScale(systems, 8.0);
    const std::vector<ECS::Entity> block = OrderABlockToAFarPoint();
    // 8 frames: 1.07 s of game time, four times the stall time.
    RunScheduled(systems, 8);
    for (size_t i = 0; i < block.size(); ++i)
    {
        ECS::Entity agent = block[i];
        EXPECT_TRUE(StateOf(agent).HasDestination) << "agent " << i << " lost its destination "
                                                   << DistanceToTheFarPoint(agent) << " m from the point";
    }
}

// A group ordered to one point at 8 times real time: the late agents stop around the first ones
// and all arrive within 20 s of game time, as at real time.
TEST_F(NavigationAgentTest, TwelveAgentsOrderedToOnePointAtEightTimesRealTimeAllArrive)
{
    ECS::SystemManager systems;
    ScheduleAtTimeScale(systems, 8.0);
    const std::vector<ECS::Entity> agents = OrderAGroupToOnePoint(12);
    RunScheduled(systems, 150);
    EXPECT_EQ(CountArrived(agents), 12);
}

TEST_F(NavigationAgentTest, AnArrivedMeshAgentStaysInTheCrowdUntilClearDestination)
{
    CreateMeshSurface(16.0f);
    Testing::BakeSurfaces(*world);
    auto agent = CreateAgent(0.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {6.0f, 0.0f, 0.0f}));
    Walk(600);
    ASSERT_EQ(Navigation::GetStatus(*world, agent.GetHandle()).State, AgentState::Arrived);
    EXPECT_GE(StateOf(agent).CrowdAgentHandle, 0) << "an arrived agent left the crowd";

    Navigation::ClearDestination(*world, agent.GetHandle());
    Walk(1);
    EXPECT_EQ(Navigation::GetStatus(*world, agent.GetHandle()).State, AgentState::Idle);
    EXPECT_LT(StateOf(agent).CrowdAgentHandle, 0);
}

TEST_F(NavigationAgentTest, AnArrivedMeshAgentYieldsToAPush)
{
    CreateMeshSurface(16.0f);
    Testing::BakeSurfaces(*world);
    auto first = CreateAgent(0.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, first.GetHandle(), {6.0f, 0.0f, 0.0f}));
    Walk(600);
    ASSERT_EQ(Navigation::GetStatus(*world, first.GetHandle()).State, AgentState::Arrived);
    const Mathematics::Vector3 rest = Testing::SimulatedPosition(first) - Mathematics::WorldPosition{};
    const float32 restX = rest.x;
    const float32 restZ = rest.z;

    // A late agent ordered to the same point, which steps in 0.6 m from the arrived one (their
    // radii sum to 1 m), pushes it aside.
    auto late = CreateAgent(restX - 0.6f, restZ);
    ASSERT_TRUE(Navigation::SetDestination(*world, late.GetHandle(), {6.0f, 0.0f, 0.0f}));
    Walk(120);
    const float64 dx = Testing::SimulatedPosition(first).X - restX;
    const float64 dz = Testing::SimulatedPosition(first).Z - restZ;
    EXPECT_GT(std::sqrt(dx * dx + dz * dz), 0.05f) << "the arrived agent did not yield to the push";
    EXPECT_EQ(Navigation::GetStatus(*world, first.GetHandle()).State, AgentState::Arrived);
    EXPECT_EQ(Navigation::GetStatus(*world, late.GetHandle()).State, AgentState::Arrived);
}

TEST_F(NavigationAgentTest, AStalledAgentThatIsNotHeldOffByOthersKeepsItsOrder)
{
    // A 12 m wall across x = 0 on level ground.
    Testing::CreateGroundPlane(*world);
    auto wall = world->Create();
    Components::PhysicsBody body{};
    body.motionType = Physics::MotionType::Static;
    wall.Set(body);
    wall.Set(Components::PhysicsCollider{});
    Components::BoxColliderShape box{};
    box.halfExtentsX = 0.25f;
    box.halfExtentsY = 2.0f;
    box.halfExtentsZ = 6.0f;
    wall.Set(box);
    Components::Transform wallTransform{};
    wallTransform.Position.Y = 2.0;
    wall.Set(wallTransform);
    Components::WorldTransform wallWorld{};
    wallWorld.Position.Y = 2.0;
    wall.Set(wallWorld);
    world->ProcessCommands();
    auto surface = world->Create();
    Components::NavigationSurface navigation{};
    navigation.FitBounds = false;
    navigation.Extent = {16.0f, 10.0f, 16.0f};
    surface.Set(navigation);
    world->ProcessCommands();
    Testing::BakeSurfaces(*world);

    // Speed 0: one 3 m from its goal with the wall between, one 3 m from its goal on open ground.
    auto behindTheWall = CreateAgent(-1.5f, 0.0f);
    auto inTheOpen = CreateAgent(-1.5f, 10.0f);
    behindTheWall.GetForWrite<Components::NavigationAgent>()->Speed = 0.0f;
    inTheOpen.GetForWrite<Components::NavigationAgent>()->Speed = 0.0f;
    world->ProcessCommands();
    ASSERT_TRUE(Navigation::SetDestination(*world, behindTheWall.GetHandle(), {1.5f, 0.0f, 0.0f}));
    ASSERT_TRUE(Navigation::SetDestination(*world, inTheOpen.GetHandle(), {-1.5f, 0.0f, 13.0f}));
    Walk(60);

    EXPECT_EQ(Navigation::GetStatus(*world, behindTheWall.GetHandle()).State, AgentState::Walking);
    EXPECT_EQ(Navigation::GetStatus(*world, inTheOpen.GetHandle()).State, AgentState::Walking);
    EXPECT_TRUE(StateOf(behindTheWall).HasDestination);
    EXPECT_TRUE(StateOf(inTheOpen).HasDestination);
}

TEST_F(NavigationAgentTest, AnOrderWhileTheSurfaceBakesANewLayoutWaits)
{
    // 10 x 10 tiles, baked; then bounds of 13 x 13 tiles: the rebake starts from an empty mesh.
    auto surface = CreateMeshSurface(160.0f);
    NavigationSurfaceSystem surfaces;
    for (int i = 0; i < 80 && surface.Get<Components::NavigationSurface>()->BakePhase !=
                                  Components::NavigationBakePhase::Baked;
         ++i)
    {
        surfaces.Update(*world, kDt);
        world->ProcessCommands();
    }
    ASSERT_EQ(surface.Get<Components::NavigationSurface>()->BakePhase, Components::NavigationBakePhase::Baked);
    auto agent = CreateAgent(0.0f, 0.0f);
    surface.GetForWrite<Components::NavigationSurface>()->Extent = {200.0f, 10.0f, 200.0f};
    ASSERT_TRUE(Navigation::RequestBake(*world, surface.GetHandle()));
    world->ProcessCommands();
    surfaces.Update(*world, kDt);
    world->ProcessCommands();
    ASSERT_EQ(surface.Get<Components::NavigationSurface>()->BakePhase, Components::NavigationBakePhase::Baking);

    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {20.0f, 0.0f, 0.0f}));
    Solve();
    const Navigation::AgentStatus status = Navigation::GetStatus(*world, agent.GetHandle());
    EXPECT_EQ(status.State, AgentState::Waiting);
    EXPECT_EQ(status.Reason, StatusReason::SurfaceNotBaked);
}

TEST_F(NavigationAgentTest, AnArrivedMeshAgentKeepsItsPlaceWhenTheCrowdStartsAgain)
{
    auto surface = CreateMeshSurface(16.0f);
    Testing::BakeSurfaces(*world);
    auto first = CreateAgent(0.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, first.GetHandle(), {6.0f, 0.0f, 0.0f}));
    Walk(600);
    ASSERT_EQ(Navigation::GetStatus(*world, first.GetHandle()).State, AgentState::Arrived);

    // A new cell size is a new layout: the rebake shuts the crowd down, and the next walker that
    // walks starts it again.
    surface.GetForWrite<Components::NavigationSurface>()->CellSize = 0.25f;
    ASSERT_TRUE(Navigation::RequestBake(*world, surface.GetHandle()));
    world->ProcessCommands();
    for (int i = 0; i < 64; ++i)
        Testing::BakeSurfaces(*world);
    auto second = CreateAgent(-6.0f, -6.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, second.GetHandle(), {-6.0f, 0.0f, 6.0f}));
    Walk(120);

    EXPECT_NEAR(Testing::SimulatedPosition(first).X, 6.0f, 0.5f) << "the arrived agent left its place";
    EXPECT_NEAR(Testing::SimulatedPosition(first).Z, 0.0f, 0.5f) << "the arrived agent left its place";
    EXPECT_EQ(Navigation::GetStatus(*world, first.GetHandle()).State, AgentState::Arrived);
    EXPECT_NE(StateOf(first).CrowdAgentHandle, StateOf(second).CrowdAgentHandle);
}

TEST_F(NavigationAgentTest, AnAgentArrivesAgainstAnArrivedAgentAfterTheCrowdStartsAgain)
{
    auto surface = CreateMeshSurface(16.0f);
    Testing::BakeSurfaces(*world);
    auto first = CreateAgent(-6.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, first.GetHandle(), {6.0f, 0.0f, 0.0f}));
    Walk(1200);
    ASSERT_EQ(Navigation::GetStatus(*world, first.GetHandle()).State, AgentState::Arrived);

    // A new cell size is a new layout: the rebake shuts the crowd down. The next walker that walks
    // starts it again, and the arrived walker rejoins it as a stationary member at its goal.
    surface.GetForWrite<Components::NavigationSurface>()->CellSize = 0.25f;
    ASSERT_TRUE(Navigation::RequestBake(*world, surface.GetHandle()));
    world->ProcessCommands();
    for (int i = 0; i < 64; ++i)
        Testing::BakeSurfaces(*world);

    // A second agent ordered to the same point is held off by the first and arrives against it.
    auto second = CreateAgent(-6.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, second.GetHandle(), {6.0f, 0.0f, 0.0f}));
    Walk(900);
    EXPECT_EQ(Navigation::GetStatus(*world, second.GetHandle()).State, AgentState::Arrived);
    EXPECT_EQ(Navigation::GetStatus(*world, first.GetHandle()).State, AgentState::Arrived);
}

// A grid agent steers itself along its path. 300 km out, where two adjacent 32-bit values are 31.25 mm
// apart, it takes the same steps and arrives at the same point as at the origin, to the millimeter.
TEST_F(NavigationAgentTest, AGridAgent300KilometersOutWalksTheSamePathAsAtTheOrigin)
{
    constexpr uint32 kFrames = 600;
    const auto nearTrace = WalkTrace(0.0, false, kFrames);
    const auto farTrace = WalkTrace(300000.0, false, kFrames);
    const size_t divergence = FirstDivergence(nearTrace, farTrace);
    ASSERT_EQ(divergence, kFrames) << "frame " << divergence << ": near (" << nearTrace[divergence].X << ", "
                                   << nearTrace[divergence].Z << "), far (" << farTrace[divergence].X << ", "
                                   << farTrace[divergence].Z << ")";
}

// A mesh agent steps in the crowd. 300 km out it takes the same steps and arrives at the same point as at
// the origin, to the millimeter.
TEST_F(NavigationAgentTest, AMeshAgent300KilometersOutWalksTheSamePathAsAtTheOrigin)
{
    constexpr uint32 kFrames = 300;
    const auto nearTrace = WalkTrace(0.0, true, kFrames);
    const auto farTrace = WalkTrace(300000.0, true, kFrames);
    const size_t divergence = FirstDivergence(nearTrace, farTrace);
    ASSERT_EQ(divergence, kFrames) << "frame " << divergence << ": near (" << nearTrace[divergence].X << ", "
                                   << nearTrace[divergence].Z << "), far (" << farTrace[divergence].X << ", "
                                   << farTrace[divergence].Z << ")";
}

TEST_F(NavigationAgentTest, ASpeedChangeReachesAMeshAgentWhileItWalksItsOrder)
{
    CreateMeshSurface(16.0f);
    Testing::BakeSurfaces(*world);
    auto agent = CreateAgent(-12.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {12.0f, 0.0f, 0.0f}));
    Walk(60);
    ASSERT_EQ(Navigation::GetStatus(*world, agent.GetHandle()).State, AgentState::Walking);
    const uint32 order = StateOf(agent).Order;

    agent.GetForWrite<Components::NavigationAgent>()->Speed = 1.0f;
    world->ProcessCommands();
    Walk(60);

    EXPECT_EQ(Navigation::GetStatus(*world, agent.GetHandle()).State, AgentState::Walking);
    EXPECT_EQ(StateOf(agent).Order, order);
    EXPECT_NEAR(std::hypot(StateOf(agent).Velocity.x, StateOf(agent).Velocity.z), 1.0f, 0.1f)
        << "the agent kept the speed it joined the crowd with";
}

TEST_F(NavigationAgentTest, AConfigurationChangeReachesTheCrowdAgentOfAnArrivedMeshAgent)
{
    CreateMeshSurface(16.0f);
    Testing::BakeSurfaces(*world);
    auto agent = CreateAgent(0.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {6.0f, 0.0f, 0.0f}));
    Walk(600);
    ASSERT_EQ(Navigation::GetStatus(*world, agent.GetHandle()).State, AgentState::Arrived);
    ASSERT_GE(StateOf(agent).CrowdAgentHandle, 0);

    // The first change reaches the agent while it stands arrived; each later step changes one field,
    // so a field the per-step compare misses keeps its old value.
    agent.GetForWrite<Components::NavigationAgent>()->Acceleration = 4.0f;
    world->ProcessCommands();
    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {-6.0f, 0.0f, 0.0f}));
    Walk(1);
    EXPECT_EQ(HeldCrowdParams(agent).MaxAcceleration, 4.0f);

    agent.GetForWrite<Components::NavigationAgent>()->Radius = 0.3f;
    world->ProcessCommands();
    Walk(1);
    EXPECT_EQ(HeldCrowdParams(agent).Radius, 0.3f);

    agent.GetForWrite<Components::NavigationAgent>()->Height = 1.5f;
    world->ProcessCommands();
    Walk(1);
    EXPECT_EQ(HeldCrowdParams(agent).Height, 1.5f);

    agent.GetForWrite<Components::NavigationAgent>()->AvoidanceQuality = 1;
    world->ProcessCommands();
    Walk(1);
    EXPECT_EQ(HeldCrowdParams(agent).AvoidanceQuality, Pathfinding::ObstacleAvoidanceQuality::Medium);

    agent.GetForWrite<Components::NavigationAgent>()->SeparationWeight = 0.5f;
    world->ProcessCommands();
    Walk(1);
    EXPECT_EQ(HeldCrowdParams(agent).SeparationWeight, 0.5f);

    agent.GetForWrite<Components::NavigationAgent>()->Speed = 1.0f;
    world->ProcessCommands();
    Walk(1);
    EXPECT_EQ(HeldCrowdParams(agent).MaxSpeed, 1.0f);
}

// An arrived crowd member that the crowd does not move keeps its exact place: the crowd holds a 32-bit chart-local
// position, and a place that a float cannot hold keeps its bits while the crowd stands still.
TEST_F(NavigationAgentTest, AnIdleCrowdMemberAtAPlaceAFloatCannotHoldKeepsItsBits)
{
    CreateMeshSurface(16.0f);
    Testing::BakeSurfaces(*world);
    auto agent = CreateAgent(0.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {6.0f, 0.0f, 0.0f}));
    Walk(600);
    ASSERT_EQ(Navigation::GetStatus(*world, agent.GetHandle()).State, AgentState::Arrived);
    ASSERT_GE(StateOf(agent).CrowdAgentHandle, 0);

    // Less than one 32-bit step from where the crowd holds the agent, so its chart-local value is the same.
    const Mathematics::WorldPosition held = StateOf(agent).StepPosition;
    const Mathematics::WorldPosition exact{held.X + 1.0e-9, held.Y, held.Z + 1.0e-9};
    ASSERT_NE(exact, held);
    PlaceAt(agent, exact.X, exact.Y, exact.Z);
    Walk(10);

    EXPECT_EQ(StateOf(agent).StepPosition, exact) << "the step position took the crowd's 32-bit place";
}

// A crowd member with a destination and no speed walks in place: the crowd does not move it, so it keeps the exact
// place it was put at, as an idle member does.
TEST_F(NavigationAgentTest, AWalkingCrowdMemberTheCrowdHoldsStillKeepsItsBits)
{
    CreateMeshSurface(16.0f);
    Testing::BakeSurfaces(*world);
    auto agent = CreateAgent(0.0f, 0.0f);
    Components::NavigationAgent still = *agent.Get<Components::NavigationAgent>();
    still.Speed = 0.0f;
    agent.Set(still);
    world->ProcessCommands();
    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {6.0f, 0.0f, 0.0f}));
    Walk(10);
    ASSERT_TRUE(StateOf(agent).HasDestination);
    ASSERT_GE(StateOf(agent).CrowdAgentHandle, 0);

    // Less than one 32-bit step from where the crowd holds the agent, so its chart-local value is the same.
    const Mathematics::WorldPosition held = StateOf(agent).StepPosition;
    const Mathematics::WorldPosition exact{held.X + 1.0e-9, held.Y, held.Z + 1.0e-9};
    ASSERT_NE(exact, held);
    PlaceAt(agent, exact.X, exact.Y, exact.Z);
    Walk(10);

    ASSERT_TRUE(StateOf(agent).HasDestination);
    EXPECT_EQ(StateOf(agent).StepPosition, exact) << "the step position took the crowd's 32-bit place";
}

// Two default-settings walkers ordered to one goal beside a wall both arrive across fine and
// coarse cell sizes, including when avoidance holds the second past the contact stand-off.
TEST_F(NavigationAgentTest, AWalkerHeldBesideAnArrivedWalkerNextToAWallArrives)
{
    struct WallCase
    {
        float32 CellSize;
        float32 GoalX;
        float32 FirstX;
        float32 FirstZ;
        float32 SecondX;
        float32 SecondZ;
        bool Simultaneous;
    };
    constexpr WallCase kCases[] = {
        {0.5f, 1.0f, 1.5f, -3.0f, 1.5f, -6.0f, false},
        {0.5f, 1.0f, 4.0f, 0.0f, -4.0f, 0.0f, true},
        {0.25f, 1.0f, 1.5f, -3.0f, 1.5f, -6.0f, false},
        {1.0f, 2.0f, 2.5f, -3.0f, 2.5f, -6.0f, false},
    };

    for (const WallCase& wallCase : kCases)
    {
        TearDown();
        SetUp();
        CreateWallMeshSurface(wallCase.CellSize);

        auto first = CreateAgent(wallCase.FirstX, wallCase.FirstZ);
        auto second = CreateAgent(wallCase.SecondX, wallCase.SecondZ);
        const Mathematics::WorldPosition goal{wallCase.GoalX, 0.0, 0.0};
        ASSERT_TRUE(Navigation::SetDestination(*world, first.GetHandle(), goal));
        if (wallCase.Simultaneous)
        {
            ASSERT_TRUE(Navigation::SetDestination(*world, second.GetHandle(), goal));
            Walk(900);
        }
        else
        {
            Walk(600);
            ASSERT_EQ(Navigation::GetStatus(*world, first.GetHandle()).State, AgentState::Arrived)
                << "cellSize=" << wallCase.CellSize;
            ASSERT_TRUE(Navigation::SetDestination(*world, second.GetHandle(), goal));
            Walk(900);
        }

        EXPECT_EQ(Navigation::GetStatus(*world, first.GetHandle()).State, AgentState::Arrived)
            << "cellSize=" << wallCase.CellSize << " simultaneous=" << wallCase.Simultaneous;
        EXPECT_EQ(Navigation::GetStatus(*world, second.GetHandle()).State, AgentState::Arrived)
            << "cellSize=" << wallCase.CellSize << " simultaneous=" << wallCase.Simultaneous;
    }
}

// Avoidance quality, separation weight and speed change how far Detour holds a second walker from
// an arrived walker; the second walker still arrives once held at rest against the occupied goal.
TEST_F(NavigationAgentTest, AWalkerHeldAtStandOffByAvoidanceSettingsArrives)
{
    struct AvoidanceCase
    {
        const char* Label;
        float32 Speed;
        float32 SeparationWeight;
        uint8 AvoidanceQuality;
    };
    constexpr AvoidanceCase kCases[] = {
        {"LowQuality", 3.5f, 2.0f, 0},
        {"HighSeparation", 3.5f, 4.0f, 3},
        {"SlowSpeed", 1.5f, 2.0f, 3},
    };

    for (const AvoidanceCase& avoidanceCase : kCases)
    {
        TearDown();
        SetUp();
        CreateMeshSurface(16.0f);
        Testing::BakeSurfaces(*world);

        auto first = CreateAgent(4.0f, 0.0f);
        auto second = CreateAgent(8.0f, 0.0f);
        for (ECS::Entity* walker : {&first, &second})
        {
            auto* config = walker->GetForWrite<Components::NavigationAgent>();
            config->Speed = avoidanceCase.Speed;
            config->SeparationWeight = avoidanceCase.SeparationWeight;
            config->AvoidanceQuality = avoidanceCase.AvoidanceQuality;
        }
        world->ProcessCommands();

        const Mathematics::WorldPosition goal{1.5, 0.0, 0.0};
        ASSERT_TRUE(Navigation::SetDestination(*world, first.GetHandle(), goal));
        Walk(600);
        ASSERT_EQ(Navigation::GetStatus(*world, first.GetHandle()).State, AgentState::Arrived) << avoidanceCase.Label;

        ASSERT_TRUE(Navigation::SetDestination(*world, second.GetHandle(), goal));
        Walk(900);
        EXPECT_EQ(Navigation::GetStatus(*world, second.GetHandle()).State, AgentState::Arrived) << avoidanceCase.Label;
    }
}

// A walker on the far side of a wall from an arrived walker never reads Arrived through the wall:
// it walks around an open wall and stays Walking when blocked on the wrong side.
TEST_F(NavigationAgentTest, AWalkerSeparatedByAWallFromAnArrivedWalkerDoesNotArriveAcrossIt)
{
    // Open detour around a thin wall: arrives only after rounding the wall onto the +X side.
    CreateWallMeshSurface(0.25f, 0.1f);
    auto arrived = CreateAgent(0.8f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, arrived.GetHandle(), {0.8f, 0.0f, 0.0f}));
    Walk(30);
    ASSERT_EQ(Navigation::GetStatus(*world, arrived.GetHandle()).State, AgentState::Arrived);

    auto walker = CreateAgent(-0.8f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {0.8f, 0.0f, 0.0f}));
    for (int32 frame = 1; frame <= 900; ++frame)
    {
        Walk(1);
        if (Navigation::GetStatus(*world, walker.GetHandle()).State == AgentState::Arrived)
        {
            EXPECT_GT(Testing::SimulatedPosition(walker).X, 0.0)
                << "walker read Arrived on the wrong side of the wall at frame " << frame;
            break;
        }
    }
    EXPECT_EQ(Navigation::GetStatus(*world, walker.GetHandle()).State, AgentState::Arrived);

    // Trapped on the -X side of a thin wall across from the arrived walker: never reads Arrived.
    TearDown();
    SetUp();
    Testing::CreateGroundPlane(*world);
    CreateStaticBox(0.0f, 0.0f, 0.05f, 2.0f, 2.0f);
    auto surface = world->Create();
    Components::NavigationSurface navigation{};
    navigation.FitBounds = false;
    navigation.Extent = {16.0f, 10.0f, 16.0f};
    navigation.CellSize = 0.25f;
    navigation.AgentRadius = 0.25f;
    surface.Set(navigation);
    world->ProcessCommands();
    Testing::BakeSurfaces(*world);

    // `across` stands just past the wall tip while `trapped` is blocked behind the wall corner
    // within touch (2.125 m); the 1-corner detour keeps the goal in Detour's lookahead.
    auto across = CreateAgent(0.45f, 2.35f);
    across.GetForWrite<Components::NavigationAgent>()->Radius = 0.85f;
    world->ProcessCommands();
    ASSERT_TRUE(Navigation::SetDestination(*world, across.GetHandle(), {0.45f, 0.0f, 2.35f}));
    Walk(30);
    ASSERT_EQ(Navigation::GetStatus(*world, across.GetHandle()).State, AgentState::Arrived);

    // Four stationary blockers hold `trapped` on the -X side of the wall, each farther than touch
    // (1.725 m) from the goal so only `across` (on the far side of the wall) qualifies.
    for (const Mathematics::Vector3& blockerPosition : {Mathematics::Vector3{-1.35f, 0.0f, 2.05f},
                                                        Mathematics::Vector3{-2.05f, 0.0f, 1.35f},
                                                        Mathematics::Vector3{-2.05f, 0.0f, 0.35f},
                                                        Mathematics::Vector3{-0.85f, 0.0f, -0.45f}})
    {
        auto blocker = CreateAgent(blockerPosition.x, blockerPosition.z);
        auto* blockerConfig = blocker.GetForWrite<Components::NavigationAgent>();
        blockerConfig->Speed = 0.0f;
        blockerConfig->Radius = 0.45f;
        world->ProcessCommands();
        ASSERT_TRUE(Navigation::SetDestination(*world, blocker.GetHandle(), {-8.0f, 0.0f, 0.85f}));
    }

    auto trapped = CreateAgent(-0.85f, 0.85f);
    trapped.GetForWrite<Components::NavigationAgent>()->Radius = 0.85f;
    world->ProcessCommands();
    ASSERT_TRUE(Navigation::SetDestination(*world, trapped.GetHandle(), {0.45f, 0.0f, 2.35f}));
    Walk(120);

    EXPECT_EQ(Navigation::GetStatus(*world, trapped.GetHandle()).State, AgentState::Walking);
    EXPECT_TRUE(StateOf(trapped).HasDestination);
    const Mathematics::WorldPosition trappedPosition = Testing::SimulatedPosition(trapped);
    const Mathematics::WorldPosition acrossPosition = Testing::SimulatedPosition(across);
    EXPECT_LT(trappedPosition.X, 0.0);
    EXPECT_LE(std::hypot(trappedPosition.X - acrossPosition.X, trappedPosition.Z - acrossPosition.Z), 2.125)
        << "trapped=(" << trappedPosition.X << ", " << trappedPosition.Z << ") across=(" << acrossPosition.X << ", "
        << acrossPosition.Z << ")";
}

// A walker held up far from an arrived goal by non-arrived units in front of it, or one with
// Speed 0 beside an arrived walker, does not falsely read Arrived behind them.
TEST_F(NavigationAgentTest, AWalkerBlockedFarFromAnArrivedGoalByTrafficOrZeroSpeedKeepsWalking)
{
    // A row of non-arrived walkers stands 2.5 m short of the arrived goal in clear line of sight.
    // The walker behind them must not read Arrived while stalled behind them at x < 2.0.
    CreateMeshSurface(16.0f);
    Testing::BakeSurfaces(*world);
    auto arrived = CreateAgent(4.5f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, arrived.GetHandle(), {4.5f, 0.0f, 0.0f}));
    Walk(30);
    ASSERT_EQ(Navigation::GetStatus(*world, arrived.GetHandle()).State, AgentState::Arrived);

    for (const float32 blockerZ : {-1.1f, 0.0f, 1.1f})
    {
        auto blocker = CreateAgent(2.0f, blockerZ);
        blocker.GetForWrite<Components::NavigationAgent>()->Speed = 0.0f;
        world->ProcessCommands();
        ASSERT_TRUE(Navigation::SetDestination(*world, blocker.GetHandle(), {10.0f, 0.0f, blockerZ}));
    }

    auto walker = CreateAgent(0.5f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {4.5f, 0.0f, 0.0f}));
    Walk(180);

    EXPECT_EQ(Navigation::GetStatus(*world, walker.GetHandle()).State, AgentState::Walking);
    EXPECT_TRUE(StateOf(walker).HasDestination);
    EXPECT_LT(Testing::SimulatedPosition(walker).X, 2.0);

    // Speed 0 standing 1.1 m beside an arrived walker at the same goal: keeps its order.
    TearDown();
    SetUp();
    CreateMeshSurface(16.0f);
    Testing::BakeSurfaces(*world);
    auto atGoal = CreateAgent(6.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, atGoal.GetHandle(), {6.0f, 0.0f, 0.0f}));
    Walk(30);
    ASSERT_EQ(Navigation::GetStatus(*world, atGoal.GetHandle()).State, AgentState::Arrived);

    auto zeroSpeed = CreateAgent(4.9f, 0.0f);
    zeroSpeed.GetForWrite<Components::NavigationAgent>()->Speed = 0.0f;
    world->ProcessCommands();
    ASSERT_TRUE(Navigation::SetDestination(*world, zeroSpeed.GetHandle(), {6.0f, 0.0f, 0.0f}));
    Walk(60);

    EXPECT_EQ(Navigation::GetStatus(*world, zeroSpeed.GetHandle()).State, AgentState::Walking);
    EXPECT_TRUE(StateOf(zeroSpeed).HasDestination);
}

// More agents than the crowd holds: 200 stand arrived in a pocket, so a late walker has no crowd
// slot and follows its path itself. Its route along a lattice of posts crosses more than 256
// polygons; it reads Arrived at its destination, not where the first 256 polygons end.
TEST_F(NavigationAgentTest, AnAgentWithoutACrowdSlotArrivesAtItsDestinationAcrossHundredsOfPolygons)
{
    Testing::CreateGroundPlane(*world);
    constexpr float32 kLength = 256.0f;
    constexpr float32 kWidth = 25.0f;
    constexpr float32 kPostSpacing = 1.1f;
    constexpr float32 kPocketX = 42.0f;
    constexpr float32 kPocketZ = 15.0f;
    int32 row = 0;
    for (float32 z = 1.0f; z < kWidth - 1.0f; z += kPostSpacing, ++row)
        for (float32 x = 2.0f + static_cast<float32>(row % 2) * 0.5f * kPostSpacing; x < kLength - 2.0f; x += kPostSpacing)
            if (z < kPocketZ || x > kPocketX)
                CreateStaticBox(x, z, 0.15f, 0.5f, 0.15f);
    auto surface = world->Create();
    Components::NavigationSurface navigation{};
    navigation.FitBounds = false;
    navigation.Center = {0.5f * kLength, 0.0f, 0.5f * kWidth};
    navigation.Extent = {0.5f * kLength + 1.0f, 10.0f, 0.5f * kWidth + 1.0f};
    navigation.CellSize = 0.2f;
    navigation.AgentRadius = 0.2f;
    surface.Set(navigation);
    world->ProcessCommands();
    Testing::BakeSurfaces(*world);
    ASSERT_EQ(surface.Get<Components::NavigationSurface>()->BakePhase, Components::NavigationBakePhase::Baked);

    for (int32 parkedIndex = 0; parkedIndex < 200; ++parkedIndex)
    {
        auto parked = CreateAgent(3.0f + 1.2f * static_cast<float32>(parkedIndex % 25),
                                  15.5f + 0.6f * static_cast<float32>(parkedIndex / 25));
        parked.GetForWrite<Components::NavigationAgent>()->Radius = 0.2f;
        world->ProcessCommands();
        ASSERT_TRUE(Navigation::SetDestination(*world, parked.GetHandle(), Testing::SimulatedPosition(parked)));
    }
    Walk(5);

    auto walker = CreateAgent(0.8f, 6.4f);
    auto* config = walker.GetForWrite<Components::NavigationAgent>();
    config->Radius = 0.2f;
    config->Speed = 12.0f;
    world->ProcessCommands();
    const Mathematics::WorldPosition goal{kLength - 0.8f, 0.0, 6.4f};
    ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), goal));
    for (int32 frame = 0; frame < 1800 && Navigation::GetStatus(*world, walker.GetHandle()).State != AgentState::Arrived;
         ++frame)
        Walk(1);

    ASSERT_LT(StateOf(walker).CrowdAgentHandle, 0) << "the walker holds a crowd slot: the case is not tested";
    const Navigation::AgentStatus status = Navigation::GetStatus(*world, walker.GetHandle());
    EXPECT_EQ(status.State, AgentState::Arrived);
    EXPECT_FALSE(status.PartialPath);
    const Mathematics::WorldPosition position = Testing::SimulatedPosition(walker);
    EXPECT_LE(std::hypot(position.X - goal.X, position.Z - goal.Z), 0.5)
        << "the walker stands at (" << position.X << ", " << position.Z << ")";
}

namespace
{
// A mesh surface 40 m square centred at (centerX, 0, 0), not baked yet.
ECS::Entity CreateMeshSurfaceAt(ECS::World& world, float32 centerX)
{
    auto entity = world.Create();
    Components::NavigationSurface surface{};
    surface.FitBounds = false;
    surface.Center = {centerX, 0.0f, 0.0f};
    surface.Extent = {20.0f, 10.0f, 20.0f};
    entity.Set(surface);
    world.ProcessCommands();
    return entity;
}

// The crowd of the map the agent's crowd agent was added to, or null when that map is gone or its
// crowd is shut down.
const Pathfinding::CrowdManager* CrowdOfTheAgentsCrowdAgent(const Components::NavigationAgentState& state)
{
    return NavigationService::Get().GetCrowd(state.CrowdMap);
}

// The started crowd of the surface's map, or null.
const Pathfinding::CrowdManager* CrowdOfSurface(const ECS::World& world, ECS::Entity& surface)
{
    return NavigationService::Get().GetCrowd(
        ResolveNavigationSurfaceMap(world, *surface.Get<Components::NavigationSurface>()));
}
} // namespace

// Two mesh surfaces apart, one agent on each: each surface steers its agent with its own crowd, so
// the agent on the second surface walks to its point as the one on the first does.
TEST_F(NavigationAgentTest, AnAgentOnASecondMeshSurfaceWalksToItsPoint)
{
    Testing::CreateGroundPlane(*world);
    auto west = CreateMeshSurfaceAt(*world, -40.0f);
    auto east = CreateMeshSurfaceAt(*world, 40.0f);
    for (int32 step = 0; step < 200; ++step)
        Testing::BakeSurfaces(*world);
    ASSERT_EQ(west.Get<Components::NavigationSurface>()->BakePhase, Components::NavigationBakePhase::Baked);
    ASSERT_EQ(east.Get<Components::NavigationSurface>()->BakePhase, Components::NavigationBakePhase::Baked);

    auto first = CreateAgent(-45.0f, 0.0f, west.GetHandle());
    auto second = CreateAgent(35.0f, 0.0f, east.GetHandle());
    ASSERT_TRUE(Navigation::SetDestination(*world, first.GetHandle(), {-35.0f, 0.0f, 0.0f}));
    ASSERT_TRUE(Navigation::SetDestination(*world, second.GetHandle(), {45.0f, 0.0f, 0.0f}));
    Walk(600);

    EXPECT_EQ(Navigation::GetStatus(*world, first.GetHandle()).State, AgentState::Arrived);
    EXPECT_EQ(Navigation::GetStatus(*world, second.GetHandle()).State, AgentState::Arrived);
    EXPECT_NEAR(Testing::SimulatedPosition(first).X, -35.0, 0.5);
    EXPECT_NEAR(Testing::SimulatedPosition(second).X, 45.0, 0.5) << "the agent on the second surface did not walk";
    EXPECT_NE(CrowdOfTheAgentsCrowdAgent(StateOf(first)), CrowdOfTheAgentsCrowdAgent(StateOf(second)));
}

// A surface released while its agent walks takes its crowd with it. A new surface takes the freed map
// slot: the old agent's handle addresses nothing in the new crowd, and the new surface's agent walks.
TEST_F(NavigationAgentTest, AnAgentOfAReleasedSurfaceHoldsNoAgentOfTheSurfaceThatTakesItsPlace)
{
    Testing::CreateGroundPlane(*world);
    auto released = CreateMeshSurfaceAt(*world, -40.0f);
    for (int32 step = 0; step < 200; ++step)
        Testing::BakeSurfaces(*world);
    auto walker = CreateAgent(-45.0f, 0.0f, released.GetHandle());
    ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {-25.0f, 0.0f, 0.0f}));
    Walk(30);
    ASSERT_GE(StateOf(walker).CrowdAgentHandle, 0);
    const uint32 releasedMapIndex = StateOf(walker).CrowdMap.Index;

    released.Destroy();
    world->ProcessCommands();
    auto replacement = CreateMeshSurfaceAt(*world, 40.0f);
    for (int32 step = 0; step < 200; ++step)
        Testing::BakeSurfaces(*world);
    const Pathfinding::NavMapHandle replacementMap =
        ResolveNavigationSurfaceMap(*world, *replacement.Get<Components::NavigationSurface>());
    ASSERT_EQ(replacementMap.Index, releasedMapIndex) << "the new surface did not take the freed map slot";
    auto newcomer = CreateAgent(35.0f, 0.0f, replacement.GetHandle());
    ASSERT_TRUE(Navigation::SetDestination(*world, newcomer.GetHandle(), {45.0f, 0.0f, 0.0f}));
    Walk(600);

    EXPECT_LT(StateOf(walker).CrowdAgentHandle, 0) << "the agent kept a handle into the released surface's crowd";
    EXPECT_EQ(Navigation::GetStatus(*world, newcomer.GetHandle()).State, AgentState::Arrived);
    EXPECT_NEAR(Testing::SimulatedPosition(newcomer).X, 45.0, 0.5);
}

// An agent moved onto another surface leaves the crowd of the first and walks in the crowd of the
// second with a fresh handle.
TEST_F(NavigationAgentTest, AnAgentMovedToAnotherSurfaceLeavesTheFirstCrowdAndWalksInTheSecond)
{
    Testing::CreateGroundPlane(*world);
    auto west = CreateMeshSurfaceAt(*world, -40.0f);
    auto east = CreateMeshSurfaceAt(*world, 40.0f);
    for (int32 step = 0; step < 200; ++step)
        Testing::BakeSurfaces(*world);
    auto mover = CreateAgent(-45.0f, 0.0f, west.GetHandle());
    ASSERT_TRUE(Navigation::SetDestination(*world, mover.GetHandle(), {-25.0f, 0.0f, 0.0f}));
    Walk(30);
    const Components::NavigationAgentState before = StateOf(mover);
    ASSERT_GE(before.CrowdAgentHandle, 0);
    const Pathfinding::CrowdManager* westCrowd = CrowdOfTheAgentsCrowdAgent(before);
    ASSERT_NE(westCrowd, nullptr);

    mover.GetForWrite<Components::NavigationAgent>()->Surface = east.GetHandle();
    Components::Transform placed{};
    placed.Position = Mathematics::WorldPosition{35.0, 0.0, 0.0};
    mover.Set(placed);
    world->ProcessCommands();
    ASSERT_TRUE(Navigation::SetDestination(*world, mover.GetHandle(), {45.0f, 0.0f, 0.0f}));
    Walk(600);

    EXPECT_FALSE(westCrowd->IsAgentActive(before.CrowdAgentHandle)) << "the agent stayed in the first crowd";
    const Components::NavigationAgentState& after = StateOf(mover);
    EXPECT_NE(CrowdOfTheAgentsCrowdAgent(after), westCrowd);
    EXPECT_EQ(Navigation::GetStatus(*world, mover.GetHandle()).State, AgentState::Arrived);
    EXPECT_NEAR(Testing::SimulatedPosition(mover).X, 45.0, 0.5);
}

// A baked mesh surface on which no walker walks holds no crowd, so it costs no crowd memory and no
// crowd step.
TEST_F(NavigationAgentTest, ABakedMeshSurfaceWithoutAWalkerHoldsNoCrowd)
{
    auto surface = CreateMeshSurface(16.0f);
    Testing::BakeSurfaces(*world);
    ASSERT_EQ(surface.Get<Components::NavigationSurface>()->BakePhase, Components::NavigationBakePhase::Baked);
    CreateAgent(0.0f, 0.0f);
    Walk(10);

    EXPECT_EQ(CrowdOfSurface(*world, surface), nullptr) << "a surface with no walking walker holds a crowd";
}

// The first walker that walks on a surface starts the surface's crowd and joins it.
TEST_F(NavigationAgentTest, TheFirstWalkerOrderedOnASurfaceStartsItsCrowd)
{
    auto surface = CreateMeshSurface(16.0f);
    Testing::BakeSurfaces(*world);
    auto walker = CreateAgent(0.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {6.0f, 0.0f, 0.0f}));
    Walk(1);

    const Pathfinding::CrowdManager* crowd = CrowdOfSurface(*world, surface);
    ASSERT_NE(crowd, nullptr) << "the walker did not start the surface's crowd";
    EXPECT_TRUE(crowd->IsAgentActive(StateOf(walker).CrowdAgentHandle));
    EXPECT_EQ(crowd->GetAgentCount(), 1u);
}

// The crowd is shut down in the step in which its last walker leaves it.
TEST_F(NavigationAgentTest, ACrowdIsShutDownInTheStepItsLastWalkerLeaves)
{
    auto surface = CreateMeshSurface(16.0f);
    Testing::BakeSurfaces(*world);
    auto walker = CreateAgent(0.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {6.0f, 0.0f, 0.0f}));
    Walk(30);
    ASSERT_NE(CrowdOfSurface(*world, surface), nullptr);

    Navigation::ClearDestination(*world, walker.GetHandle());
    Walk(1);

    EXPECT_LT(StateOf(walker).CrowdAgentHandle, 0);
    EXPECT_EQ(CrowdOfSurface(*world, surface), nullptr) << "the empty crowd is still started";
}

// Each way in which a walker takes no part. A parent that is off gives DisabledInHierarchy to what is below it.
enum class WayToBeOff
{
    Entity,
    Parent,
    Component,
    RemovedComponent
};

class NavigationAgentOffTest : public NavigationAgentTest, public ::testing::WithParamInterface<WayToBeOff>
{
protected:
    void Switch(ECS::Entity& walker, bool isOn)
    {
        if (GetParam() == WayToBeOff::Entity)
            walker.SetEnabled(isOn);
        else if (GetParam() == WayToBeOff::Component)
            walker.SetEnabled<Components::NavigationAgent>(isOn);
        else if (GetParam() == WayToBeOff::RemovedComponent)
            SetHasAgent(walker, isOn);
        else if (isOn)
            world->RemoveComponentImmediate<ECS::DisabledInHierarchy>(walker.GetHandle());
        else
            world->AddComponentImmediate(walker.GetHandle(), ECS::DisabledInHierarchy{});
        world->ProcessCommands();
    }

private:
    void SetHasAgent(ECS::Entity& walker, bool hasAgent)
    {
        if (hasAgent)
            return void(world->AddComponentImmediate(walker.GetHandle(), m_Removed));
        m_Removed = *walker.Get<Components::NavigationAgent>();
        world->RemoveComponentImmediate<Components::NavigationAgent>(walker.GetHandle());
    }

    Components::NavigationAgent m_Removed{};
};

INSTANTIATE_TEST_SUITE_P(EachWay, NavigationAgentOffTest,
                         ::testing::Values(WayToBeOff::Entity, WayToBeOff::Parent, WayToBeOff::Component,
                                           WayToBeOff::RemovedComponent));

// A walker that takes no part is no body, so the others do not go around it, and no crowd walks it on.
TEST_P(NavigationAgentOffTest, AWalkerThatGoesOffLeavesItsCrowdAndWalksOnFromItsPlace)
{
    auto surface = CreateMeshSurface(16.0f);
    Testing::BakeSurfaces(*world);
    auto other = CreateAgent(0.0f, 5.0f);
    auto walker = CreateAgent(0.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, other.GetHandle(), {8.0f, 0.0f, 5.0f}));
    ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {8.0f, 0.0f, 0.0f}));
    Walk(30);
    ASSERT_NE(CrowdOfSurface(*world, surface), nullptr);
    ASSERT_EQ(CrowdOfSurface(*world, surface)->GetAgentCount(), 2u);
    const float64 whereItWentOff = Testing::SimulatedPosition(walker).X;

    Switch(walker, false);
    Walk(1);
    EXPECT_EQ(CrowdOfSurface(*world, surface)->GetAgentCount(), 1u) << "a walker that is off is still in the crowd";
    Walk(60);
    EXPECT_DOUBLE_EQ(Testing::SimulatedPosition(walker).X, whereItWentOff);

    Switch(walker, true);
    Walk(1);
    EXPECT_NEAR(Testing::SimulatedPosition(walker).X, whereItWentOff, 0.2) << "it jumps when it is on again";
    Walk(600);
    EXPECT_NEAR(Testing::SimulatedPosition(walker).X, 8.0, 0.5) << "it has lost its order";
    EXPECT_NEAR(Testing::SimulatedPosition(other).X, 8.0, 0.5);
}

// A carriage takes a walker along, and its driver tells it where to go next.
TEST_F(NavigationAgentTest, AnOrderAndAPlaceThatAWalkerGetsWhileItIsOffHold)
{
    CreateMeshSurface(16.0f);
    Testing::BakeSurfaces(*world);
    auto walker = CreateAgent(0.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {8.0f, 0.0f, 0.0f}));
    Walk(30);
    walker.SetEnabled(false);
    const Mathematics::WorldPosition whereItWentOff = Testing::SimulatedPosition(walker);

    PlaceAt(walker, -10.0, 0.0, -10.0);
    ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {-10.0f, 0.0f, 0.0f}));
    Walk(10);
    EXPECT_EQ(Testing::SimulatedPosition(walker), whereItWentOff) << "it walks while it is off";

    walker.SetEnabled(true);
    Walk(1);
    EXPECT_NEAR(Testing::SimulatedPosition(walker).X, -10.0, 0.2) << "it does not begin at the place that it got";
    EXPECT_NEAR(Testing::SimulatedPosition(walker).Z, -10.0, 0.2);
    Walk(600);
    EXPECT_NEAR(Testing::SimulatedPosition(walker).X, -10.0, 0.5) << "it goes to the older destination";
    EXPECT_NEAR(Testing::SimulatedPosition(walker).Z, 0.0, 0.5);
}

// A crowd gives a free slot to the next walker, so a walker must not free one twice.
TEST_F(NavigationAgentTest, AWalkerDestroyedWhileItIsOffLeavesNothingInTheCrowdAndTakesNobodyOut)
{
    auto surface = CreateMeshSurface(16.0f);
    Testing::BakeSurfaces(*world);
    auto other = CreateAgent(0.0f, 5.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, other.GetHandle(), {12.0f, 0.0f, 5.0f}));
    for (const uint32 stepsWhileOff : {0u, 5u})
    {
        SCOPED_TRACE(stepsWhileOff);
        auto walker = CreateAgent(0.0f, 0.0f);
        ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {12.0f, 0.0f, 0.0f}));
        Walk(10);
        ASSERT_EQ(CrowdOfSurface(*world, surface)->GetAgentCount(), 2u);

        walker.SetEnabled(false);
        Walk(stepsWhileOff);
        // It gets the slot that a walker gave back.
        auto next = CreateAgent(0.0f, -5.0f);
        ASSERT_TRUE(Navigation::SetDestination(*world, next.GetHandle(), {12.0f, 0.0f, -5.0f}));
        Walk(stepsWhileOff);
        walker.Destroy();
        world->ProcessCommands();
        Walk(1);
        EXPECT_EQ(CrowdOfSurface(*world, surface)->GetAgentCount(), 2u) << "the other one and the next one";
        next.Destroy();
        world->ProcessCommands();
        Walk(1);
        EXPECT_EQ(CrowdOfSurface(*world, surface)->GetAgentCount(), 1u);
    }
}

TEST_F(NavigationAgentTest, AWalkerThatGoesOffFreesItsCellsOnAGrid)
{
    auto surface = Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
    auto walker = CreateAgent(1.5f, 1.5f);
    Walk(2);
    const auto* grid = NavigationService::Get().GetGridMap(Testing::SurfaceMap(*world, surface));
    ASSERT_NE(grid, nullptr);
    ASSERT_EQ(grid->GetCellReservation(1, 1).AgentId, NavigationAgentId(walker.GetHandle()));

    walker.SetEnabled(false);
    Walk(1);
    EXPECT_FALSE(grid->GetCellReservation(1, 1).IsActive(0.0f)) << "nobody can walk over the cell of a walker that is off";

    walker.SetEnabled(true);
    Walk(1);
    EXPECT_EQ(grid->GetCellReservation(1, 1).AgentId, NavigationAgentId(walker.GetHandle()));
}

// A walker that joins a crowd again after it was shut down holds a handle of the new start, not of
// the old one, and walks to its point.
TEST_F(NavigationAgentTest, AWalkerThatJoinsAShutDownCrowdAgainGetsAFreshHandle)
{
    auto surface = CreateMeshSurface(16.0f);
    Testing::BakeSurfaces(*world);
    auto walker = CreateAgent(0.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {6.0f, 0.0f, 0.0f}));
    Walk(30);
    const uint32 firstStart = StateOf(walker).CrowdGeneration;
    Navigation::ClearDestination(*world, walker.GetHandle());
    Walk(1);

    ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {-6.0f, 0.0f, 0.0f}));
    Walk(600);

    ASSERT_NE(CrowdOfSurface(*world, surface), nullptr);
    EXPECT_TRUE(CrowdOfSurface(*world, surface)->IsAgentActive(StateOf(walker).CrowdAgentHandle));
    EXPECT_NE(StateOf(walker).CrowdGeneration, firstStart) << "the handle of the old start was reused";
    EXPECT_EQ(Navigation::GetStatus(*world, walker.GetHandle()).State, AgentState::Arrived);
    EXPECT_NEAR(Testing::SimulatedPosition(walker).X, -6.0, 0.5);
}

// A walker moved to another surface and destroyed before the next movement step frees its slot in
// the crowd of the first surface: the teardown looks up the crowd that holds the slot, not the crowd
// of the walker's current surface.
TEST_F(NavigationAgentTest, AWalkerDestroyedAfterItChangedSurfaceLeavesTheCrowdOfTheFirst)
{
    Testing::CreateGroundPlane(*world);
    auto west = CreateMeshSurfaceAt(*world, -40.0f);
    auto east = CreateMeshSurfaceAt(*world, 40.0f);
    for (int32 step = 0; step < 200; ++step)
        Testing::BakeSurfaces(*world);
    auto staying = CreateAgent(-45.0f, 5.0f, west.GetHandle());
    auto mover = CreateAgent(-45.0f, 0.0f, west.GetHandle());
    ASSERT_TRUE(Navigation::SetDestination(*world, staying.GetHandle(), {-25.0f, 0.0f, 5.0f}));
    ASSERT_TRUE(Navigation::SetDestination(*world, mover.GetHandle(), {-25.0f, 0.0f, 0.0f}));
    Walk(30);
    const Pathfinding::CrowdManager* westCrowd = CrowdOfSurface(*world, west);
    ASSERT_NE(westCrowd, nullptr);
    ASSERT_EQ(westCrowd->GetAgentCount(), 2u);
    const int32 moverHandle = StateOf(mover).CrowdAgentHandle;

    mover.GetForWrite<Components::NavigationAgent>()->Surface = east.GetHandle();
    world->ProcessCommands();
    Solve();
    const Components::NavigationAgentState& moved = StateOf(mover);
    ASSERT_NE((Pathfinding::NavMapHandle{moved.NavMapIndex, moved.NavMapGeneration}), moved.CrowdMap)
        << "the binding step did not move the walker to the second surface";
    mover.Destroy();
    world->ProcessCommands();

    EXPECT_FALSE(westCrowd->IsAgentActive(moverHandle)) << "the destroyed walker still holds a slot";
    EXPECT_EQ(westCrowd->GetAgentCount(), 1u);
}

// The server of a co-op world runs for hours, and its walkers die on their way.
TEST_F(NavigationAgentTest, WalkersThatGoOnTheirWayLeaveNoPathInTheStore)
{
    constexpr uint32 kWalkers = 1000;
    CreateMeshSurface(16.0f);
    Testing::BakeSurfaces(*world);
    for (const bool clearsTheWorld : {false, true})
    {
        SCOPED_TRACE(clearsTheWorld);
        std::vector<ECS::Entity> walkers;
        for (uint32 i = 0; i < kWalkers; ++i)
        {
            walkers.push_back(CreateAgent(-10.0f, -10.0f + 0.02f * static_cast<float32>(i)));
            ASSERT_TRUE(Navigation::SetDestination(*world, walkers.back().GetHandle(), {10.0f, 0.0f, 0.0f}));
        }
        Solve(kWalkers / NavigationPathfindingSystem::kDefaultMaxPathSolvesPerFrame + 1u);
        std::vector<Pathfinding::PathHandle> held;
        for (ECS::Entity& walker : walkers)
            held.push_back(PathOf(walker));
        ASSERT_EQ(CountStored(held), kWalkers) << "setup: a walker has no path";
        EXPECT_LT(std::ranges::max(held, {}, &Pathfinding::PathHandle::Index).Index, kWalkers)
            << "the store has grown since the first thousand";

        if (clearsTheWorld)
            world->Clear();
        else
            for (ECS::Entity& walker : walkers)
                walker.Destroy();
        world->ProcessCommands();
        EXPECT_EQ(CountStored(held), 0u);
    }
}

// An arrived walker keeps its path, and so does one whose NavigationAgent was removed.
TEST_F(NavigationAgentTest, AWalkerHasOnePathAtMostAndNoneWhenItIsGone)
{
    CreateMeshSurface(16.0f);
    Testing::BakeSurfaces(*world);
    auto walker = CreateAgent(0.0f, 0.0f);
    std::vector<Pathfinding::PathHandle> held;
    for (const float32 x : {4.0f, -4.0f})
    {
        SCOPED_TRACE(x);
        ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {x, 0.0f, 0.0f}));
        Walk(5);
        held.push_back(PathOf(walker));
        EXPECT_EQ(CountStored(held), 1u) << "the path of the order before";
        walker.GetForWrite<Components::NavigationAgentState>()->ReplanRequested = true;
        Walk(1);
        held.push_back(PathOf(walker));
        EXPECT_EQ(CountStored(held), 1u) << "the path before the refresh";
    }
    Navigation::ClearDestination(*world, walker.GetHandle());
    EXPECT_EQ(CountStored(held), 0u) << "the path of an order that was taken back";

    ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {2.0f, 0.0f, 0.0f}));
    Walk(600);
    ASSERT_EQ(Navigation::GetStatus(*world, walker.GetHandle()).State, AgentState::Arrived);
    held.push_back(PathOf(walker));
    world->RemoveComponentImmediate<Components::NavigationAgent>(walker.GetHandle());
    Walk(1);
    ASSERT_EQ(CountStored(held), 1u);
    walker.Destroy();
    world->ProcessCommands();
    EXPECT_EQ(CountStored(held), 0u);
}

// A new layout fills the mesh tile by tile while orders on it are held back: a walking walker does
// not start the surface's crowd on the filling mesh.
TEST_F(NavigationAgentTest, AWalkerDoesNotStartItsCrowdWhileItsSurfaceBakesANewLayout)
{
    auto surface = CreateMeshSurface(160.0f);
    NavigationSurfaceSystem surfaces;
    for (int i = 0; i < 80 && surface.Get<Components::NavigationSurface>()->BakePhase !=
                                  Components::NavigationBakePhase::Baked;
         ++i)
    {
        surfaces.Update(*world, kDt);
        world->ProcessCommands();
    }
    auto walker = CreateAgent(0.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {20.0f, 0.0f, 0.0f}));
    Walk(10);
    ASSERT_NE(CrowdOfSurface(*world, surface), nullptr);

    surface.GetForWrite<Components::NavigationSurface>()->Extent = {200.0f, 10.0f, 200.0f};
    ASSERT_TRUE(Navigation::RequestBake(*world, surface.GetHandle()));
    world->ProcessCommands();
    for (int i = 0; i < 2; ++i)
    {
        surfaces.Update(*world, kDt);
        world->ProcessCommands();
        Walk(1);
    }

    ASSERT_EQ(surface.Get<Components::NavigationSurface>()->BakePhase, Components::NavigationBakePhase::Baking);
    EXPECT_EQ(Navigation::GetStatus(*world, walker.GetHandle()).Reason, StatusReason::SurfaceNotBaked);
    EXPECT_EQ(CrowdOfSurface(*world, surface), nullptr) << "the walker started the crowd on the filling mesh";

    // Once the bake completes, the held walker starts the crowd and walks its order to the end.
    const uint32 order = StateOf(walker).Order;
    for (int i = 0; i < 200 && surface.Get<Components::NavigationSurface>()->BakePhase !=
                                   Components::NavigationBakePhase::Baked;
         ++i)
    {
        surfaces.Update(*world, kDt);
        world->ProcessCommands();
        Walk(1);
    }
    ASSERT_EQ(surface.Get<Components::NavigationSurface>()->BakePhase, Components::NavigationBakePhase::Baked);
    Walk(600);

    EXPECT_NE(CrowdOfSurface(*world, surface), nullptr) << "the walker did not start the crowd after the bake";
    EXPECT_EQ(StateOf(walker).Order, order);
    EXPECT_EQ(Navigation::GetStatus(*world, walker.GetHandle()).State, AgentState::Arrived);
    EXPECT_NEAR(Testing::SimulatedPosition(walker).X, 20.0, 0.5);
}

// An arrived walker holds a slot from before a new-layout bake. A second walker starts the crowd
// again and takes the same slot. Destroying the first walker leaves the second walker's slot alone.
TEST_F(NavigationAgentTest, AWalkerWithASlotFromAnEarlierStartLeavesTheSlotOfTheNewStartAlone)
{
    auto surface = CreateMeshSurface(16.0f);
    Testing::BakeSurfaces(*world);
    auto first = CreateAgent(0.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, first.GetHandle(), {6.0f, 0.0f, 0.0f}));
    Walk(600);
    ASSERT_EQ(Navigation::GetStatus(*world, first.GetHandle()).State, AgentState::Arrived);
    const int32 firstHandle = StateOf(first).CrowdAgentHandle;

    surface.GetForWrite<Components::NavigationSurface>()->CellSize = 0.25f;
    ASSERT_TRUE(Navigation::RequestBake(*world, surface.GetHandle()));
    world->ProcessCommands();
    for (int i = 0; i < 64; ++i)
        Testing::BakeSurfaces(*world);
    ASSERT_EQ(CrowdOfSurface(*world, surface), nullptr);
    auto second = CreateAgent(-6.0f, -6.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, second.GetHandle(), {-6.0f, 0.0f, 6.0f}));
    Walk(1);
    ASSERT_EQ(StateOf(second).CrowdAgentHandle, firstHandle) << "the second walker took another slot";
    ASSERT_NE(StateOf(second).CrowdGeneration, StateOf(first).CrowdGeneration);

    first.Destroy();
    world->ProcessCommands();

    const Pathfinding::CrowdManager* crowd = CrowdOfSurface(*world, surface);
    ASSERT_NE(crowd, nullptr) << "the crowd was shut down";
    EXPECT_TRUE(crowd->IsAgentActive(StateOf(second).CrowdAgentHandle)) << "the second walker lost its slot";
    EXPECT_EQ(crowd->GetAgentCount(), 1u);
}
