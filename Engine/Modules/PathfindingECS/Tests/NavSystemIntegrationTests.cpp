#include "PathfindingECS/NavigationService.h"
#include "PathfindingECS/Navigation.h"
#include "Components/Navigation/NavigationAgent.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "Components/Navigation/NavigationSurface.h"
#include "NavigationTestSurfaces.h"
#include "PathfindingECS/Components/NavigationDebugSettings.h"
#include "PathfindingECS/Systems/NavigationSurfaceSystem.h"
#include "PathfindingECS/Systems/NavigationPathfindingSystem.h"
#include "PathfindingECS/Systems/NavigationMovementSystem.h"
#include "PathfindingECS/Systems/NavigationDebugSystem.h"
#include "PathfindingECS/Systems/NavigationWorldHooks.h"
#include "Systems/Navigation/NavigationAgentReservations.h"
#include "Systems/Navigation/NavigationMakeWay.h"
#include "Memory/AllocationCountScope.h"
#include "Mathematics/Angle.h"
#include "Components/Transform.h"
#include "ECS/World.h"
#include "ECS/Entity.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Systems.h"
#include "ECS/Component/ComponentRegistry.h"
#include "Pathfinding/DetourNavMap.h"
#include "Pathfinding/NavigationWorld.h"
#include "Pathfinding/GridMap.h"
#include "Pathfinding/PathfindingTypes.h"
#include "Pathfinding/PathBuffer.h"

#include <gtest/gtest.h>
#include <cmath>

using namespace GameEngine;
using namespace GameEngine::PathfindingECS;

namespace
{

constexpr float32 kDeltaTime = 1.0f / 60.0f;

// Small grid for tests to keep them fast
constexpr uint32 kTestGridWidth = 16;
constexpr uint32 kTestGridDepth = 16;
constexpr float32 kTestCellSize = 1.0f;

} // namespace

class NavSystemIntegrationTest : public ::testing::Test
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

    // Helper: create a grid source entity and run init system so it gets baked
    ECS::Entity CreateGridSource(float32 cellSize = kTestCellSize)
    {
        return Testing::CreateFlatGridSurface(*world, kTestGridWidth, kTestGridDepth, cellSize);
    }

    // Helper: create an agent entity at a given position with a destination
    ECS::Entity CreateAgent(float32 posX, float32 posZ,
                            float32 destX, float32 destZ,
                            uint32 navMapIndex, uint32 navMapGeneration)
    {
        return AddAgentComponents(world->Create(), posX, posZ, destX, destZ, navMapIndex, navMapGeneration);
    }

    // Adds the components of an agent at a given position with a destination to `entity`.
    ECS::Entity AddAgentComponents(ECS::Entity entity, float32 posX, float32 posZ, float32 destX, float32 destZ,
                                   uint32 navMapIndex, uint32 navMapGeneration)
    {
        Components::NavigationAgent agent{};
        agent.Speed = 3.5f;
        agent.Acceleration = 100.0f; // High acceleration so velocity converges quickly in tests
        agent.StoppingDistance = 0.3f;
        agent.Radius = 0.25f;
        entity.Set(agent);

        Components::NavigationAgentState state{};
        state.NavMapIndex = navMapIndex;
        state.NavMapGeneration = navMapGeneration;
        state.Destination.X = destX;
        state.Destination.Y = 0.0f;
        state.Destination.Z = destZ;
        state.HasDestination = true;
        state.PathDirty = true;
        entity.Set(state);

        Components::Transform xf{};
        xf.Position = Mathematics::WorldPosition{posX, 0.0, posZ};
        entity.Set(xf);

        Components::WorldTransform wt{};
        wt.Position = xf.Position;
        entity.Set(wt);

        world->ProcessCommands();
        return entity;
    }

    // Helper: read the NavigationSurface back from its entity
    Components::NavigationSurface GetGridSource(ECS::Entity& entity)
    {
        auto* ptr = entity.Get<Components::NavigationSurface>();
        EXPECT_NE(ptr, nullptr);
        return *ptr;
    }

    // Helper: read NavigationAgent back from entity
    Components::NavigationAgent GetAgent(ECS::Entity& entity)
    {
        auto* ptr = entity.Get<Components::NavigationAgent>();
        EXPECT_NE(ptr, nullptr);
        return *ptr;
    }

    // The id that navigation gives the agent: its cells' stamps and the make-way fields name it by this id.
    static uint32 AgentIdOf(const ECS::Entity& entity)
    {
        return NavigationAgentId(entity.GetHandle());
    }

    // Helper: read NavigationAgentState back from entity
    Components::NavigationAgentState GetAgentState(ECS::Entity& entity)
    {
        auto* ptr = entity.Get<Components::NavigationAgentState>();
        EXPECT_NE(ptr, nullptr);
        return *ptr;
    }

    // The agent's WorldTransform at its place in the simulation (Testing::SimulatedPosition): these
    // tests update the movement system without the blend that draws the agent.
    Components::WorldTransform SimulatedTransform(ECS::Entity& entity)
    {
        const auto* stored = entity.Get<Components::WorldTransform>();
        EXPECT_NE(stored, nullptr);
        Components::WorldTransform transform = *stored;
        transform.Position = Testing::SimulatedPosition(entity);
        return transform;
    }

    // The grid takes float32 meters. The test worlds stay near the origin.
    static Mathematics::Vector3 PositionOf(const Components::WorldTransform& wt)
    {
        return wt.GetPosition() - Mathematics::WorldPosition{};
    }

    static bool GridHasReservationFor(const Pathfinding::GridMap& grid, uint32 agentId)
    {
        for (uint32 z = 0; z < kTestGridDepth; ++z)
        {
            for (uint32 x = 0; x < kTestGridWidth; ++x)
            {
                if (grid.GetCellReservation(x, z).AgentId == agentId)
                    return true;
            }
        }
        return false;
    }

    static bool GridHasAnyReservation(const Pathfinding::GridMap& grid)
    {
        for (uint32 z = 0; z < kTestGridDepth; ++z)
        {
            for (uint32 x = 0; x < kTestGridWidth; ++x)
            {
                if (grid.GetCellReservation(x, z).AgentId != 0)
                    return true;
            }
        }
        return false;
    }

    struct Leg
    {
        float32 X, Z, DestX, DestZ;
    };

    // One agent a leg. The entities are created in leg order, so the agent ids rise in leg order. The
    // components are added in leg order or, when `reversed`, in reverse order, so that the movement
    // visits the agents in the other order. Returns them in leg order.
    std::vector<ECS::Entity> CreateLegs(const std::vector<Leg>& legs, bool reversed, uint32 navMapIndex,
                                        uint32 navMapGeneration)
    {
        std::vector<ECS::Entity> agents;
        for (std::size_t k = 0; k < legs.size(); ++k)
            agents.push_back(world->Create());
        for (std::size_t n = 0; n < legs.size(); ++n)
        {
            const std::size_t k = reversed ? legs.size() - 1 - n : n;
            AddAgentComponents(agents[k], legs[k].X, legs[k].Z, legs[k].DestX, legs[k].DestZ, navMapIndex,
                               navMapGeneration);
        }
        return agents;
    }

    // Appends each make-way that starts this step: the agent id that makes way, then the one it makes
    // way for. `wasFor` holds each agent's MakeWayFor of the step before.
    void RecordMakeWays(std::vector<ECS::Entity>& agents, std::vector<uint32>& wasFor, std::vector<uint32>& starts)
    {
        wasFor.resize(agents.size(), 0);
        for (std::size_t a = 0; a < agents.size(); ++a)
        {
            const uint32 makeWayFor = GetAgentState(agents[a]).MakeWayFor;
            if (makeWayFor != 0 && makeWayFor != wasFor[a])
            {
                starts.push_back(AgentIdOf(agents[a]));
                starts.push_back(makeWayFor);
            }
            wasFor[a] = makeWayFor;
        }
    }

    // A ring in the 2x2 block of cells x 7..8, z 7..8: the first step of each agent is into the next
    // one's cell. No two refuse each other, and every destination lies beyond the block.
    static std::vector<Leg> RingOfFour()
    {
        return {{7.5f, 7.5f, 13.5f, 7.5f}, {8.5f, 7.5f, 8.5f, 13.5f}, {8.5f, 8.5f, 2.5f, 8.5f}, {7.5f, 8.5f, 7.5f, 2.5f}};
    }

    // The make-ways of `legs` in 30 s, as RecordMakeWays lists them; `door` walls x=8 but for z=8.
    std::vector<uint32> MakeWaysOf(const std::vector<Leg>& legs, bool door, bool reversed);

    // Two groups of three in opposite traffic along z=8 (`door` walls x=8 but for z=8), created in leg order,
    // or in reverse when `reversed`. All arrive within half a cell in 30 s, no two share a cell, none solves
    // over 30 times; the largest count of make-ways of one agent for the same other is recorded.
    void RunTwoGroupsOfThree(bool door, bool reversed);

    // Eight agents in opposite traffic through two lanes one cell wide (x=10; x 14..15 at z 8..9) that lead
    // through a block z 6..13 into a row z 3..5 beside a wall along z=2 with a gap at x 0..8. Each arrives
    // within 30 s and no two bodies share a cell.
    void RunLanesIntoARowBesideAGap(bool reversed);

    // A door at z=8 in a wall along x=8 makes one of two agents make way. Once it does (on `secondLeg`: once
    // it stands on its via cell's center), it is moved beside the wall on the far side. In the next 3 s it
    // never stands in a wall cell.
    void RunAMakeWayMovedBehindTheWall(bool secondLeg);

    // Two walkers that a scene load adds stand at the two end cells of a corridor one cell wide, x 4..11 at z=8,
    // between a west room (x 0..3) and an east room (x 12..15). Each is ordered to (destX, 8.5), the left one first.
    // Expects that one makes way, that no two share a cell, and that both arrive within 30 s.
    void RunHeadOnThroughACorridorBetweenRooms(float32 leftDestX, float32 rightDestX);

    // The agent stands within half a cell of (x, z): an agent that only stopped, aside or short of its
    // destination, fails.
    void ExpectStandsAt(ECS::Entity& agent, float32 x, float32 z)
    {
        const Mathematics::Vector3 at = PositionOf(SimulatedTransform(agent));
        EXPECT_LT(std::hypot(at.x - x, at.z - z), 0.5f * kTestCellSize)
            << "stands at x=" << at.x << " z=" << at.z << ", destination x=" << x << " z=" << z;
    }

    std::unique_ptr<ECS::World> world;
};

// ---------------------------------------------------------------------------
// GridSourceInit
// ---------------------------------------------------------------------------

TEST_F(NavSystemIntegrationTest, GridSourceInit)
{
    Testing::CreateGroundPlane(*world);
    auto gridEntity = world->Create();
    Components::NavigationSurface source{};
    source.Mode = Components::NavigationSurfaceMode::Grid;
    source.CellSize = kTestCellSize;
    source.FitBounds = false;
    source.Center = {8.0f, 0.0f, 8.0f};
    source.Extent = {8.0f, 1.0f, 8.0f};
    gridEntity.Set(source);
    world->ProcessCommands();

    EXPECT_FALSE(ResolveNavigationSurfaceMap(*world, GetGridSource(gridEntity)).IsValid());

    Testing::BakeSurfaces(*world);

    auto updatedSource = GetGridSource(gridEntity);
    EXPECT_EQ(updatedSource.BakePhase, Components::NavigationBakePhase::Baked);
    EXPECT_NE(updatedSource.NavMapGeneration, 0u);
}

// ---------------------------------------------------------------------------
// BakeSurfacesCompletesMultiBatchMeshSurface
// ---------------------------------------------------------------------------

// A 288 m flat mesh surface at the default 0.5 m cell size (32 m tiles) has 9 x 9 = 81 tiles,
// more than NavigationSurfaceSystem::kTileSnapshotsPerUpdate (64). BakeSurfaces must step one
// NavigationSurfaceSystem across all batches until the surface reaches Baked.
TEST_F(NavSystemIntegrationTest, BakeSurfacesCompletesMultiBatchMeshSurface)
{
    auto surfaceEntity = Testing::CreateFlatMeshSurface(*world, 144.0f);
    const auto* surface = surfaceEntity.Get<Components::NavigationSurface>();
    ASSERT_NE(surface, nullptr);

    EXPECT_EQ(surface->BakePhase, Components::NavigationBakePhase::Baked);
    EXPECT_GT(surface->BakeTotal, NavigationSurfaceSystem::kTileSnapshotsPerUpdate);
    EXPECT_EQ(surface->BakeDone, surface->BakeTotal);

    const Pathfinding::NavMapHandle map = ResolveNavigationSurfaceMap(*world, *surface);
    ASSERT_TRUE(map.IsValid());
    auto& navWorld = NavigationService::Get();
    const Pathfinding::DetourNavMap* mesh = navWorld.GetDetourNavMap(map);
    ASSERT_NE(mesh, nullptr);
    EXPECT_EQ(mesh->GetTileCount(), surface->BakeTotal);

    // Tile (8, 8) covers [112, 144) x [112, 144), past the first 64 row-major tiles.
    const Mathematics::WorldPosition farCorner{128.0, 0.0, 128.0};
    EXPECT_TRUE(mesh->IsPointNavigable(farCorner, surface->AgentRadius));

    Pathfinding::PathRequest request;
    request.Start = {-128.0, 0.0, -128.0};
    request.End = farCorner;
    request.AgentRadius = surface->AgentRadius;
    request.AgentHeight = surface->AgentHeight;
    Pathfinding::PathHandle path;
    EXPECT_EQ(navWorld.FindPath(map, request, path), Pathfinding::PathStatus::Complete);
    if (path.IsValid())
        navWorld.GetPathBuffer().FreePath(path);
}

// ---------------------------------------------------------------------------
// PathfindingOnGrid
// ---------------------------------------------------------------------------

TEST_F(NavSystemIntegrationTest, PathfindingOnGrid)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);

    // Agent at cell (2,2) heading to cell (10,10)
    auto agentEntity = CreateAgent(2.5f, 2.5f, 10.5f, 10.5f,
                                   src.NavMapIndex, src.NavMapGeneration);

    NavigationPathfindingSystem pathSystem;
    pathSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();

    auto state = GetAgentState(agentEntity);
    auto status = state.Status;
    EXPECT_EQ(status, Pathfinding::PathStatus::Complete);
    EXPECT_FALSE(state.PathDirty);
}

// ---------------------------------------------------------------------------
// MovementAlongPath
// ---------------------------------------------------------------------------

TEST_F(NavSystemIntegrationTest, MovementAlongPath)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);

    auto agentEntity = CreateAgent(2.5f, 2.5f, 10.5f, 10.5f,
                                   src.NavMapIndex, src.NavMapGeneration);

    NavigationPathfindingSystem pathSystem;
    pathSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();

    const float64 startX = SimulatedTransform(agentEntity).GetPosition().X;
    const float64 startZ = SimulatedTransform(agentEntity).GetPosition().Z;

    NavigationMovementSystem moveSystem;
    for (int i = 0; i < 10; ++i)
    {
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
    }

    const float64 newX = SimulatedTransform(agentEntity).GetPosition().X;
    const float64 newZ = SimulatedTransform(agentEntity).GetPosition().Z;

    // Agent should have moved from start position
    const float64 distMoved = std::sqrt((newX - startX) * (newX - startX) +
                                  (newZ - startZ) * (newZ - startZ));
    EXPECT_GT(distMoved, 0.1f);
}

// ---------------------------------------------------------------------------
// AgentReachesDestination
// ---------------------------------------------------------------------------

TEST_F(NavSystemIntegrationTest, AgentReachesDestination)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);

    // Short path: (2,2) -> (4,4) so agent can reach it in a reasonable number of ticks
    auto agentEntity = CreateAgent(2.5f, 2.5f, 4.5f, 4.5f,
                                   src.NavMapIndex, src.NavMapGeneration);

    NavigationPathfindingSystem pathSystem;
    pathSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();

    NavigationMovementSystem moveSystem;
    constexpr int kMaxIterations = 600; // ~10 seconds at 60fps, more than enough
    bool reached = false;

    for (int i = 0; i < kMaxIterations; ++i)
    {
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();

        auto agentState = GetAgentState(agentEntity);
        if (!agentState.HasDestination)
        {
            reached = true;
            break;
        }
    }

    EXPECT_TRUE(reached) << "Agent should have reached its destination";
}

// The point is near a corner of cell (4,4), 0.68 m from the cell's center: the agent stops within
// StoppingDistance of the point, not of the center.
TEST_F(NavSystemIntegrationTest, AgentStopsWithinStoppingDistanceOfItsDestinationPoint)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);

    constexpr float32 kDestX = 4.02f;
    constexpr float32 kDestZ = 4.02f;
    auto agentEntity = CreateAgent(8.5f, 8.5f, kDestX, kDestZ, src.NavMapIndex, src.NavMapGeneration);

    NavigationPathfindingSystem pathSystem;
    pathSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();

    NavigationMovementSystem moveSystem;
    constexpr int kMaxIterations = 600;
    for (int i = 0; i < kMaxIterations && GetAgentState(agentEntity).HasDestination; ++i)
    {
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
    }

    ASSERT_FALSE(GetAgentState(agentEntity).HasDestination) << "the agent did not arrive";
    const auto wt = SimulatedTransform(agentEntity);
    const float64 dx = wt.GetPosition().X - kDestX;
    const float64 dz = wt.GetPosition().Z - kDestZ;
    EXPECT_LE(std::sqrt(dx * dx + dz * dz), GetAgent(agentEntity).StoppingDistance);
}

// The point is 0.16 m inside the grid's far edge, then 0.16 m inside its near edge, and the
// agent's radius is 0.45 m: the agent arrives at the point and does not solve its path again
// on every tick.
TEST_F(NavSystemIntegrationTest, AgentArrivesAtADestinationWithinItsRadiusOfTheGridEdge)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);

    struct EdgeTrip
    {
        float32 StartZ;
        float32 DestZ;
    };
    constexpr float32 kDestX = 8.5f;
    constexpr EdgeTrip kTrips[] = {
        {4.5f, static_cast<float32>(kTestGridDepth) * kTestCellSize - 0.16f},
        {11.5f, 0.16f},
    };

    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    for (const EdgeTrip& trip : kTrips)
    {
        SCOPED_TRACE(::testing::Message() << "destination z " << trip.DestZ);
        auto agentEntity =
            CreateAgent(kDestX, trip.StartZ, kDestX, trip.DestZ, src.NavMapIndex, src.NavMapGeneration);
        Components::NavigationAgent agent = GetAgent(agentEntity);
        agent.Radius = 0.45f;
        agentEntity.Set(agent);
        world->ProcessCommands();

        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        const uint32 firstGeneration = GetAgentState(agentEntity).PathGeneration;

        constexpr int kMaxIterations = 600;
        for (int i = 0; i < kMaxIterations && GetAgentState(agentEntity).HasDestination; ++i)
        {
            moveSystem.Update(*world, kDeltaTime);
            world->ProcessCommands();
            pathSystem.Update(*world, kDeltaTime);
            world->ProcessCommands();
        }

        const auto wt = SimulatedTransform(agentEntity);
        const float64 dx = wt.GetPosition().X - kDestX;
        const float64 dz = wt.GetPosition().Z - trip.DestZ;
        const uint32 solves = GetAgentState(agentEntity).PathGeneration - firstGeneration;
        ASSERT_FALSE(GetAgentState(agentEntity).HasDestination)
            << "the agent did not arrive: it stands at (" << wt.GetPosition().X << ", " << wt.GetPosition().Z
            << ") and PathGeneration rose by " << solves;
        EXPECT_LE(std::sqrt(dx * dx + dz * dz), GetAgent(agentEntity).StoppingDistance);
        EXPECT_LE(solves, 3u) << "the path was solved again " << solves << " times on the way";
    }
}

// ---------------------------------------------------------------------------
// BlockedPathFails
// ---------------------------------------------------------------------------

TEST_F(NavSystemIntegrationTest, BlockedPathFails)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);

    auto* navWorld = NavigationService::TryGet();
    ASSERT_NE(navWorld, nullptr);

    Pathfinding::NavMapHandle mapHandle{src.NavMapIndex, src.NavMapGeneration};
    auto* gridMap = navWorld->GetGridMap(mapHandle);
    ASSERT_NE(gridMap, nullptr);

    // Block a wall across the entire grid at column x=5, preventing any path from
    // the left side (x<5) to the right side (x>5)
    for (uint32 z = 0; z < kTestGridDepth; ++z)
    {
        gridMap->SetCellBlocked(5, z, true);
    }

    // Agent at (2,2) trying to reach (10,10) -- wall at x=5 blocks all routes
    auto agentEntity = CreateAgent(2.5f, 2.5f, 10.5f, 10.5f,
                                   src.NavMapIndex, src.NavMapGeneration);

    NavigationPathfindingSystem pathSystem;
    pathSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();

    auto agentState = GetAgentState(agentEntity);
    auto status = agentState.Status;
    EXPECT_EQ(status, Pathfinding::PathStatus::Failed);
}

// ---------------------------------------------------------------------------
// DebugDataGenerated
// ---------------------------------------------------------------------------

TEST_F(NavSystemIntegrationTest, DebugDataGenerated)
{
    auto gridEntity = CreateGridSource();

    // Add debug settings entity with ShowGrid enabled
    auto debugEntity = world->Create();
    Components::NavigationDebugSettings debugSettings{};
    debugSettings.ShowGrid = true;
    debugEntity.Set(debugSettings);
    world->ProcessCommands();

    NavigationDebugSystem debugSystem;
    debugSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();

    const auto& debugData = NavigationService::GetDebugData();
    EXPECT_FALSE(debugData.Lines.empty())
        << "Debug data should contain grid lines when ShowGrid is enabled";
}

// An agent 300 km out, with no axis a 32-bit value: each point of its radius circle is the radius
// from the agent and 0.05 m above it. A 32-bit world position rounds each far axis by 12 mm here.
TEST_F(NavSystemIntegrationTest, AgentRadiusCircleIsExact300KmOut)
{
    auto debugEntity = world->Create();
    Components::NavigationDebugSettings debugSettings{};
    debugSettings.ShowAgentRadii = true;
    debugEntity.Set(debugSettings);

    constexpr float32 kRadius = 0.25f;
    const Mathematics::WorldPosition position{300000.012, 2.0, 300000.012};
    auto agent = world->Create();
    Components::NavigationAgent navigationAgent{};
    navigationAgent.Radius = kRadius;
    agent.Set(navigationAgent);
    agent.Set(Components::NavigationAgentState{});
    Components::WorldTransform wt{};
    wt.Position = position;
    agent.Set(wt);
    world->ProcessCommands();

    NavigationDebugSystem debugSystem;
    debugSystem.Update(*world, kDeltaTime);

    // Meters: the 32-bit offsets of the circle round by far less.
    constexpr double kTolerance = 1.0e-6;
    const auto& lines = NavigationService::GetDebugData().Lines;
    ASSERT_FALSE(lines.empty());
    double sumX = 0.0;
    double sumZ = 0.0;
    for (const auto& line : lines)
    {
        for (const Mathematics::WorldPosition& point : {line.From, line.To})
        {
            const Mathematics::Vector3F64 offset = point.ExactOffsetFrom(position);
            EXPECT_NEAR(std::sqrt(offset.X * offset.X + offset.Z * offset.Z), kRadius, kTolerance);
            EXPECT_NEAR(offset.Y, 0.05, kTolerance);
            sumX += offset.X;
            sumZ += offset.Z;
        }
    }
    // The circle's points are spaced evenly, so their mean is its center: the agent.
    const double pointCount = 2.0 * static_cast<double>(lines.size());
    EXPECT_NEAR(sumX / pointCount, 0.0, kTolerance);
    EXPECT_NEAR(sumZ / pointCount, 0.0, kTolerance);
}

// A path 300 km out, with no axis a 32-bit value: its debug line joins the exact path points, 0.05 m above them.
TEST_F(NavSystemIntegrationTest, PathLineIsExact300KmOut)
{
    Components::NavigationDebugSettings debugSettings{};
    debugSettings.ShowPaths = true;
    world->Create().Set(debugSettings);

    const Mathematics::WorldPosition points[2] = {{300000.012, 2.0, 300000.012}, {300003.012, 2.0, 300000.012}};
    const Pathfinding::PathHandle path = NavigationService::Get().GetPathBuffer().AllocatePath(points, 2);
    auto agent = world->Create();
    agent.Set(Components::NavigationAgent{});
    Components::NavigationAgentState state{};
    state.PathIndex = path.Index;
    state.PathGeneration = path.Generation;
    state.Status = Pathfinding::PathStatus::Complete;
    agent.Set(state);
    agent.Set(Components::WorldTransform{});
    world->ProcessCommands();

    NavigationDebugSystem debugSystem;
    debugSystem.Update(*world, kDeltaTime);

    const auto& lines = NavigationService::GetDebugData().Lines;
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(lines[0].From, points[0] + Mathematics::Vector3(0.0f, 0.05f, 0.0f));
    EXPECT_EQ(lines[0].To, points[1] + Mathematics::Vector3(0.0f, 0.05f, 0.0f));
}

// A grid 300 km out, with no axis a 32-bit value: a grid line and a reservation line join the exact
// corners of a cell, 0.01 m above the cell. A 32-bit world position rounds each far axis by 12 mm here.
TEST_F(NavSystemIntegrationTest, GridAndReservationLinesAreExact300KmOut)
{
    const Mathematics::WorldPosition origin{300000.012, 0.0, 300000.012};
    Components::Transform transform{};
    transform.Position = origin;
    Components::WorldTransform placed{};
    placed.Position = origin;
    placed.Version = 1u;
    auto ground = Testing::CreateGroundPlane(*world);
    ground.Set(transform);
    ground.Set(placed);
    auto surfaceEntity = world->Create();
    Components::NavigationSurface surface{};
    surface.Mode = Components::NavigationSurfaceMode::Grid;
    surface.CellSize = 1.0f;
    surface.FitBounds = false;
    surface.Center = {2.0f, 0.0f, 2.0f};
    surface.Extent = {2.0f, 1.0f, 2.0f};
    surfaceEntity.Set(surface);
    surfaceEntity.Set(transform);
    surfaceEntity.Set(placed);
    world->ProcessCommands();
    Testing::BakeSurfaces(*world);
    Pathfinding::GridMap* gridMap = ResolveNavigationSurfaceGrid(*world, GetGridSource(surfaceEntity));
    ASSERT_NE(gridMap, nullptr);
    constexpr uint32 kReservedX = 1;
    constexpr uint32 kReservedZ = 2;
    gridMap->ReserveCell(kReservedX, kReservedZ, 7u, Pathfinding::CellStamp::MovingBody, 0.0f, 10.0f);

    Components::NavigationDebugSettings debugSettings{};
    debugSettings.ShowGrid = true;
    debugSettings.ShowReservations = true;
    world->Create().Set(debugSettings);
    world->ProcessCommands();

    NavigationDebugSystem debugSystem;
    debugSystem.Update(*world, kDeltaTime);

    const float32 half = 0.5f * gridMap->GetSettings().CellSize;
    const Mathematics::WorldPosition firstCenter = gridMap->GetSettings().ToWorld(gridMap->CellCenter(0, 0));
    const Mathematics::WorldPosition reservedCenter =
        gridMap->GetSettings().ToWorld(gridMap->CellCenter(kReservedX, kReservedZ));
    // The grid itself keeps the far position: cell (0, 0) has its center half a cell in from the placement.
    ASSERT_NEAR(firstCenter.X, origin.X + 0.5, 1.0e-6);
    ASSERT_NEAR(firstCenter.Z, origin.Z + 0.5, 1.0e-6);
    const auto& lines = NavigationService::GetDebugData().Lines;
    ASSERT_GE(lines.size(), 5u);
    // The first grid line is the minimum-z edge of cell (0, 0).
    EXPECT_EQ(lines.front().From, firstCenter + Mathematics::Vector3(-half, 0.01f, -half));
    EXPECT_EQ(lines.front().To, firstCenter + Mathematics::Vector3(half, 0.01f, -half));
    // The last four lines outline the reserved cell, from its minimum corner around.
    const size_t outline = lines.size() - 4;
    EXPECT_EQ(lines[outline].From, reservedCenter + Mathematics::Vector3(-half, 0.01f, -half));
    EXPECT_EQ(lines[outline + 1].From, reservedCenter + Mathematics::Vector3(half, 0.01f, -half));
    EXPECT_EQ(lines[outline + 2].From, reservedCenter + Mathematics::Vector3(half, 0.01f, half));
    EXPECT_EQ(lines[outline + 3].From, reservedCenter + Mathematics::Vector3(-half, 0.01f, half));
}

// ---------------------------------------------------------------------------
// Reservations drop on cancel, retarget, and destroy — not only after TTL.
// ---------------------------------------------------------------------------

TEST_F(NavSystemIntegrationTest, StandingOccupancyRemainsWhenDestinationCancelled)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);

    auto* navWorld = NavigationService::TryGet();
    ASSERT_NE(navWorld, nullptr);

    Pathfinding::NavMapHandle mapHandle{src.NavMapIndex, src.NavMapGeneration};
    auto* gridMap = navWorld->GetGridMap(mapHandle);
    ASSERT_NE(gridMap, nullptr);

    auto agentEntity = CreateAgent(2.5f, 2.5f, 5.5f, 5.5f,
                                   src.NavMapIndex, src.NavMapGeneration);
    const uint32 agentId = AgentIdOf(agentEntity);

    NavigationPathfindingSystem pathSystem;
    pathSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();

    NavigationMovementSystem moveSystem;
    for (int i = 0; i < 5; ++i)
    {
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
    }

    EXPECT_TRUE(GridHasReservationFor(*gridMap, agentId));

    auto* statePtr = agentEntity.GetForWrite<Components::NavigationAgentState>();
    ASSERT_NE(statePtr, nullptr);
    statePtr->HasDestination = false;
    statePtr->PathDirty = false;

    // One movement tick, not a 1.5 s TTL wait.
    moveSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();

    const auto wt = SimulatedTransform(agentEntity);
    uint32 hereX = 0;
    uint32 hereZ = 0;
    ASSERT_TRUE(gridMap->LocalToCell(PositionOf(wt), hereX, hereZ));
    EXPECT_EQ(gridMap->GetCellReservation(hereX, hereZ).AgentId, agentId);
    EXPECT_NE(gridMap->GetCellReservation(hereX, hereZ).Occupancy, 0u);
    EXPECT_TRUE(GetAgentState(agentEntity).CellReservationOwner != 0u);
}

TEST_F(NavSystemIntegrationTest, BodyStampRemainsOnPathDirtyRetarget)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);

    auto* navWorld = NavigationService::TryGet();
    ASSERT_NE(navWorld, nullptr);

    Pathfinding::NavMapHandle mapHandle{src.NavMapIndex, src.NavMapGeneration};
    auto* gridMap = navWorld->GetGridMap(mapHandle);
    ASSERT_NE(gridMap, nullptr);

    auto agentEntity = CreateAgent(2.5f, 2.5f, 5.5f, 5.5f,
                                   src.NavMapIndex, src.NavMapGeneration);
    const uint32 agentId = AgentIdOf(agentEntity);

    NavigationPathfindingSystem pathSystem;
    pathSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();

    NavigationMovementSystem moveSystem;
    for (int i = 0; i < 5; ++i)
    {
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
    }

    EXPECT_TRUE(GridHasReservationFor(*gridMap, agentId));

    auto* statePtr = agentEntity.GetForWrite<Components::NavigationAgentState>();
    ASSERT_NE(statePtr, nullptr);
    statePtr->Destination.X = 10.5f;
    statePtr->Destination.Z = 10.5f;
    statePtr->HasDestination = true;
    statePtr->PathDirty = true;

    const auto wt = SimulatedTransform(agentEntity);
    uint32 hereX = 0;
    uint32 hereZ = 0;
    ASSERT_TRUE(gridMap->LocalToCell(PositionOf(wt), hereX, hereZ));

    pathSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();

    EXPECT_EQ(gridMap->GetCellReservation(hereX, hereZ).AgentId, agentId)
        << "Retarget must keep a body stamp so a neighbour cannot step through";
    EXPECT_NE(gridMap->GetCellReservation(hereX, hereZ).Occupancy, 0u);
    EXPECT_TRUE(GetAgentState(agentEntity).CellReservationOwner != 0u);
}

TEST_F(NavSystemIntegrationTest, ReservationsClearedWhenAgentDestroyed)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);

    auto* navWorld = NavigationService::TryGet();
    ASSERT_NE(navWorld, nullptr);

    Pathfinding::NavMapHandle mapHandle{src.NavMapIndex, src.NavMapGeneration};
    auto* gridMap = navWorld->GetGridMap(mapHandle);
    ASSERT_NE(gridMap, nullptr);

    auto agentEntity = CreateAgent(2.5f, 2.5f, 5.5f, 5.5f,
                                   src.NavMapIndex, src.NavMapGeneration);
    const uint32 agentId = AgentIdOf(agentEntity);

    NavigationPathfindingSystem pathSystem;
    pathSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();

    NavigationMovementSystem moveSystem;
    for (int i = 0; i < 5; ++i)
    {
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
    }

    EXPECT_TRUE(GridHasReservationFor(*gridMap, agentId));

    agentEntity.Destroy();
    world->ProcessCommands();

    EXPECT_FALSE(GridHasReservationFor(*gridMap, agentId));
    EXPECT_FALSE(GridHasAnyReservation(*gridMap));
}

TEST_F(NavSystemIntegrationTest, ReservationsDroppedFromCellsTheAgentLeft)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);

    auto* navWorld = NavigationService::TryGet();
    ASSERT_NE(navWorld, nullptr);

    Pathfinding::NavMapHandle mapHandle{src.NavMapIndex, src.NavMapGeneration};
    auto* gridMap = navWorld->GetGridMap(mapHandle);
    ASSERT_NE(gridMap, nullptr);

    auto agentEntity = CreateAgent(1.5f, 1.5f, 14.5f, 1.5f,
                                   src.NavMapIndex, src.NavMapGeneration);
    const uint32 agentId = AgentIdOf(agentEntity);

    uint32 startX = 0;
    uint32 startZ = 0;
    ASSERT_TRUE(gridMap->LocalToCell({1.5f, 0.0f, 1.5f}, startX, startZ));

    NavigationPathfindingSystem pathSystem;
    pathSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();

    NavigationMovementSystem moveSystem;
    for (int i = 0; i < 40; ++i)
    {
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
    }

    const auto wt = SimulatedTransform(agentEntity);
    uint32 hereX = 0;
    uint32 hereZ = 0;
    ASSERT_TRUE(gridMap->LocalToCell(PositionOf(wt), hereX, hereZ));
    ASSERT_NE(hereX, startX) << "Agent should have left the start cell";

    EXPECT_NE(gridMap->GetCellReservation(startX, startZ).AgentId, agentId)
        << "Start cell must not stay reserved after the agent has left";
    EXPECT_EQ(gridMap->GetCellReservation(hereX, hereZ).AgentId, agentId);
}

TEST_F(NavSystemIntegrationTest, ReservationsDroppedWhenPathDirtyWithoutReplan)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);

    auto* navWorld = NavigationService::TryGet();
    ASSERT_NE(navWorld, nullptr);

    Pathfinding::NavMapHandle mapHandle{src.NavMapIndex, src.NavMapGeneration};
    auto* gridMap = navWorld->GetGridMap(mapHandle);
    ASSERT_NE(gridMap, nullptr);

    auto agentEntity = CreateAgent(2.5f, 2.5f, 12.5f, 2.5f,
                                   src.NavMapIndex, src.NavMapGeneration);
    const uint32 agentId = AgentIdOf(agentEntity);
    uint32 startX = 0;
    uint32 startZ = 0;
    ASSERT_TRUE(gridMap->LocalToCell({2.5f, 0.0f, 2.5f}, startX, startZ));

    NavigationPathfindingSystem pathSystem;
    pathSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();

    NavigationMovementSystem moveSystem;
    for (int i = 0; i < 8; ++i)
    {
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
    }

    EXPECT_TRUE(GridHasReservationFor(*gridMap, agentId));

    auto* statePtr = agentEntity.GetForWrite<Components::NavigationAgentState>();
    ASSERT_NE(statePtr, nullptr);
    statePtr->Destination.X = 2.5f;
    statePtr->Destination.Z = 12.5f;
    statePtr->HasDestination = true;
    statePtr->PathDirty = true;

    moveSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();

    const auto wt = SimulatedTransform(agentEntity);
    uint32 hereX = 0;
    uint32 hereZ = 0;
    ASSERT_TRUE(gridMap->LocalToCell(PositionOf(wt), hereX, hereZ));
    EXPECT_NE(gridMap->GetCellReservation(startX, startZ).AgentId, agentId)
        << "A following command must drop cells behind the agent";
    EXPECT_EQ(gridMap->GetCellReservation(hereX, hereZ).AgentId, agentId)
        << "PathDirty drops the corridor but keeps a body stamp";
    EXPECT_NE(gridMap->GetCellReservation(hereX, hereZ).Occupancy, 0u);
}

TEST_F(NavSystemIntegrationTest, IdleAgentKeepsOccupancyOnCurrentCell)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);

    auto* navWorld = NavigationService::TryGet();
    ASSERT_NE(navWorld, nullptr);

    Pathfinding::NavMapHandle mapHandle{src.NavMapIndex, src.NavMapGeneration};
    auto* gridMap = navWorld->GetGridMap(mapHandle);
    ASSERT_NE(gridMap, nullptr);

    auto walker = CreateAgent(1.5f, 8.5f, 14.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    auto blocker = CreateAgent(8.5f, 8.5f, 8.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    const uint32 blockerId = AgentIdOf(blocker);

    NavigationPathfindingSystem pathSystem;
    pathSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();

    NavigationMovementSystem moveSystem;
    for (int i = 0; i < 4; ++i)
    {
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
    }

    auto* blockerState = blocker.GetForWrite<Components::NavigationAgentState>();
    ASSERT_NE(blockerState, nullptr);
    blockerState->HasDestination = false;

    moveSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();

    uint32 blockX = 0;
    uint32 blockZ = 0;
    ASSERT_TRUE(gridMap->LocalToCell({8.5f, 0.0f, 8.5f}, blockX, blockZ));
    EXPECT_EQ(gridMap->GetCellReservation(blockX, blockZ).AgentId, blockerId);
    EXPECT_NE(gridMap->GetCellReservation(blockX, blockZ).Occupancy, 0u);

    pathSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();
    for (int i = 0; i < 80; ++i)
    {
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
    }

    const auto walkerWt = SimulatedTransform(walker);
    uint32 walkerX = 0;
    uint32 walkerZ = 0;
    ASSERT_TRUE(gridMap->LocalToCell(PositionOf(walkerWt), walkerX, walkerZ));
    EXPECT_FALSE(walkerX == blockX && walkerZ == blockZ)
        << "Walker must not occupy the blocker's cell";
}

TEST_F(NavSystemIntegrationTest, FailedOccupancyReplansAfterBodyLeaves)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);

    auto* navWorld = NavigationService::TryGet();
    ASSERT_NE(navWorld, nullptr);

    Pathfinding::NavMapHandle mapHandle{src.NavMapIndex, src.NavMapGeneration};
    auto* gridMap = navWorld->GetGridMap(mapHandle);
    ASSERT_NE(gridMap, nullptr);

    for (uint32 z = 0; z < kTestGridDepth; ++z)
    {
        if (z == 8)
            continue;
        gridMap->SetCellBlocked(8, z, true);
    }

    auto blocker = CreateAgent(8.5f, 8.5f, 8.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    auto walker = CreateAgent(1.5f, 8.5f, 14.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    if (auto* nav = walker.GetForWrite<Components::NavigationAgent>())
        nav->ReplanInterval = 0.0f;

    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    pathSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();
    for (int i = 0; i < 4; ++i)
    {
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
    }

    auto* blockerState = blocker.GetForWrite<Components::NavigationAgentState>();
    ASSERT_NE(blockerState, nullptr);
    blockerState->HasDestination = false;
    moveSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();

    uint32 gapX = 0;
    uint32 gapZ = 0;
    ASSERT_TRUE(gridMap->LocalToCell({8.5f, 0.0f, 8.5f}, gapX, gapZ));
    EXPECT_NE(gridMap->GetCellReservation(gapX, gapZ).Occupancy, 0u);

    auto* walkerState = walker.GetForWrite<Components::NavigationAgentState>();
    ASSERT_NE(walkerState, nullptr);
    walkerState->PathDirty = true;
    pathSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();

    const auto occupiedStatus = GetAgentState(walker).Status;
    EXPECT_TRUE(occupiedStatus == Pathfinding::PathStatus::Complete ||
                occupiedStatus == Pathfinding::PathStatus::Partial)
        << "Occupancy on the only corridor cell is a tax, not Failed when dest is walkable";
    {
        const auto walkerWt = SimulatedTransform(walker);
        uint32 walkerX = 0;
        uint32 walkerZ = 0;
        ASSERT_TRUE(gridMap->LocalToCell(PositionOf(walkerWt), walkerX, walkerZ));
        EXPECT_FALSE(walkerX == gapX && walkerZ == gapZ)
            << "Movement must still refuse another agent's body cell";
    }

    blocker.Destroy();
    world->ProcessCommands();

    for (int i = 0; i < 120; ++i)
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
    }

    const auto status = GetAgentState(walker).Status;
    EXPECT_TRUE(status == Pathfinding::PathStatus::Complete ||
                status == Pathfinding::PathStatus::Partial)
        << "Walker must recover after the occupying body leaves";
    EXPECT_GT(SimulatedTransform(walker).GetPosition().X, 8.0f);
}

// The agent in the destination cell has a destination of its own behind a wall (its order Failed), so it
// never leaves: the arriving agent waits for it a bounded time, solving at most once a retry period, then
// ends its move one cell short.
TEST_F(NavSystemIntegrationTest, AnAgentWhoseDestinationCellHoldsAnAgentThatNeverLeavesStopsOneCellShort)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    for (uint32 z = 0; z < kTestGridDepth; ++z)
        gridMap->SetCellBlocked(12, z, true);
    auto holder = CreateAgent(8.5f, 8.5f, 14.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    auto arriving = CreateAgent(2.5f, 8.5f, 8.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    // No timed replans: every solve after the first is a retry of the wait.
    arriving.GetForWrite<Components::NavigationAgent>()->ReplanInterval = 0.0f;
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    uint32 path = 0;
    uint32 solves = 0;
    int frames = 0;
    for (; frames < 600 && GetAgentState(arriving).HasDestination; ++frames) // 10 s; the walk is about 2 s
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        const uint32 now = GetAgentState(arriving).PathGeneration;
        solves += (now != 0 && now != path) ? 1 : 0;
        path = now;
    }
    RecordProperty("frames", frames);
    RecordProperty("solves", static_cast<int>(solves));
    ASSERT_EQ(GetAgentState(holder).Status, Pathfinding::PathStatus::Failed);
    ASSERT_TRUE(GetAgentState(holder).HasDestination);
    ASSERT_NEAR(PositionOf(SimulatedTransform(holder)).x, 8.5f, 0.01f) << "the holder must never move";
    EXPECT_FALSE(GetAgentState(arriving).HasDestination) << "still waiting after 10 s, " << solves << " solves";
    // The walk (about 2 s) and three retry periods: under 6 s. The first solve and one a period: at most 5.
    EXPECT_LT(frames, 360);
    EXPECT_LE(solves, 5u);
    const Mathematics::Vector3 at = PositionOf(SimulatedTransform(arriving));
    EXPECT_LT(at.x, 8.0f) << "it must not enter the holder's cell";
    EXPECT_GT(at.x, 7.0f) << "it stops one cell short";
}

// An agent that has arrived in a cell stops an agent ordered to that cell one cell short, at once.
TEST_F(NavSystemIntegrationTest, AnAgentOrderedToTheCellOfAnAgentThatArrivedStopsOneCellShort)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    const auto walk = [&](ECS::Entity& agent)
    {
        int frames = 0;
        for (; frames < 300 && GetAgentState(agent).HasDestination; ++frames)
        {
            pathSystem.Update(*world, kDeltaTime);
            world->ProcessCommands();
            moveSystem.Update(*world, kDeltaTime);
            world->ProcessCommands();
        }
        return frames;
    };
    auto first = CreateAgent(2.5f, 8.5f, 8.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    walk(first);
    ASSERT_FALSE(GetAgentState(first).HasDestination);
    auto second = CreateAgent(2.5f, 8.5f, 8.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    const int frames = walk(second);
    RecordProperty("frames", frames);
    EXPECT_FALSE(GetAgentState(second).HasDestination);
    // The free walk of about 1.7 s, with no wait for the agent that stands there.
    EXPECT_LT(frames, 150);
    const Mathematics::Vector3 at = PositionOf(SimulatedTransform(second));
    EXPECT_LT(at.x, 8.0f) << "it must not enter the cell of the agent that arrived";
    EXPECT_GT(at.x, 7.0f) << "it stops one cell short";
    ExpectStandsAt(first, 8.5f, 8.5f);
}

TEST_F(NavSystemIntegrationTest, HeadOnCorridorDoesNotShareACell)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);

    auto* navWorld = NavigationService::TryGet();
    ASSERT_NE(navWorld, nullptr);

    Pathfinding::NavMapHandle mapHandle{src.NavMapIndex, src.NavMapGeneration};
    auto* gridMap = navWorld->GetGridMap(mapHandle);
    ASSERT_NE(gridMap, nullptr);

    for (uint32 z = 0; z < kTestGridDepth; ++z)
    {
        if (z == 8)
            continue;
        gridMap->SetCellBlocked(8, z, true);
    }

    auto left = CreateAgent(1.5f, 8.5f, 14.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    auto right = CreateAgent(14.5f, 8.5f, 1.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    if (auto* nav = left.GetForWrite<Components::NavigationAgent>())
        nav->ReplanInterval = 0.0f;
    if (auto* nav = right.GetForWrite<Components::NavigationAgent>())
        nav->ReplanInterval = 0.0f;

    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    int shared = 0;
    // 30 s; the free walk is about 4 s.
    for (int i = 0; i < 1800 && (GetAgentState(left).HasDestination || GetAgentState(right).HasDestination); ++i)
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();

        const auto l = SimulatedTransform(left);
        const auto r = SimulatedTransform(right);
        uint32 lx = 0, lz = 0, rx = 0, rz = 0;
        ASSERT_TRUE(gridMap->LocalToCell(PositionOf(l), lx, lz));
        ASSERT_TRUE(gridMap->LocalToCell(PositionOf(r), rx, rz));
        if (lx == rx && lz == rz)
            ++shared;
    }
    EXPECT_EQ(shared, 0) << "Occupancy refuse must keep a body stamp so the other agent cannot step in";
    EXPECT_FALSE(GetAgentState(left).HasDestination || GetAgentState(right).HasDestination)
        << "Both must arrive; a stand-off at the door is not a pass. L x=" << SimulatedTransform(left).GetPosition().X
        << " R x=" << SimulatedTransform(right).GetPosition().X;
    ExpectStandsAt(left, 14.5f, 8.5f);
    ExpectStandsAt(right, 1.5f, 8.5f);
}

TEST_F(NavSystemIntegrationTest, HeadOnThroughOneCellDoorBothArrive)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    // A wall at x=8 with one door at z=8; the open ground on each side is room to stand aside.
    for (uint32 z = 0; z < kTestGridDepth; ++z)
        if (z != 8)
            gridMap->SetCellBlocked(8, z, true);

    auto left = CreateAgent(1.5f, 8.5f, 14.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    auto right = CreateAgent(14.5f, 8.5f, 1.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    bool leftArrived = false, rightArrived = false;
    int dirtyFrames = 0;
    for (int i = 0; i < 1800 && !(leftArrived && rightArrived); ++i) // 30 s; the free walk is about 4 s
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        dirtyFrames += (GetAgentState(left).PathDirty ? 1 : 0) + (GetAgentState(right).PathDirty ? 1 : 0);
        leftArrived = leftArrived || !GetAgentState(left).HasDestination;
        rightArrived = rightArrived || !GetAgentState(right).HasDestination;
    }
    EXPECT_TRUE(leftArrived && rightArrived)
        << "Opposite traffic through a one-cell door must not stand forever: one agent must yield. L x="
        << SimulatedTransform(left).GetPosition().X << " R x=" << SimulatedTransform(right).GetPosition().X
        << " leftArrived=" << leftArrived << " rightArrived=" << rightArrived << " dirty frames=" << dirtyFrames;
    ExpectStandsAt(left, 14.5f, 8.5f);
    ExpectStandsAt(right, 1.5f, 8.5f);
}

TEST_F(NavSystemIntegrationTest, TwoGroupsOfThreeInOppositeTrafficAlongOneRowAllArrive)
{
    RunTwoGroupsOfThree(false, false);
}

TEST_F(NavSystemIntegrationTest, TwoGroupsOfThreeAlongOneRowCreatedInReverseOrderAllArrive)
{
    RunTwoGroupsOfThree(false, true);
}

TEST_F(NavSystemIntegrationTest, TwoGroupsOfThreeInOppositeTrafficThroughOneCellDoorAllArrive)
{
    RunTwoGroupsOfThree(true, false);
}

TEST_F(NavSystemIntegrationTest, TwoGroupsOfThreeThroughOneCellDoorCreatedInReverseOrderAllArrive)
{
    RunTwoGroupsOfThree(true, true);
}

void NavSystemIntegrationTest::RunTwoGroupsOfThree(bool door, bool reversed)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    for (uint32 z = 0; door && z < kTestGridDepth; ++z)
        if (z != 8)
            gridMap->SetCellBlocked(8, z, true);
    // Leg k: even k walks right from x 1.5 + k/2, odd k walks left from x 14.5 - k/2.
    std::vector<Leg> legs;
    for (int i = 0; i < 3; ++i)
    {
        const float32 offset = static_cast<float32>(i);
        legs.push_back({1.5f + offset, 8.5f, 12.5f + offset, 8.5f});
        legs.push_back({14.5f - offset, 8.5f, 3.5f - offset, 8.5f});
    }
    std::vector<ECS::Entity> agents = CreateLegs(legs, reversed, src.NavMapIndex, src.NavMapGeneration);
    std::vector<uint32> wasFor;
    std::vector<uint32> makeWays;
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    const auto anyWalking = [&] {
        return std::any_of(agents.begin(), agents.end(),
                           [&](ECS::Entity& agent) { return GetAgentState(agent).HasDestination; });
    };
    int sharedFrames = 0;
    std::vector<uint32> cells(agents.size());
    // The path buffer numbers the paths of all agents in one sequence: a solve shows as a new number.
    std::vector<uint32> paths(agents.size(), 0);
    std::vector<uint32> solves(agents.size(), 0);
    for (int i = 0; i < 1800 && anyWalking(); ++i) // 30 s; the free walk is about 4 s
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        bool shared = false;
        for (std::size_t a = 0; a < agents.size(); ++a)
        {
            uint32 x = 0, z = 0;
            ASSERT_TRUE(gridMap->LocalToCell(PositionOf(SimulatedTransform(agents[a])), x, z));
            cells[a] = gridMap->CellIndex(x, z);
            shared = shared || std::count(cells.begin(), cells.begin() + static_cast<std::ptrdiff_t>(a), cells[a]) > 0;
            const uint32 path = GetAgentState(agents[a]).PathGeneration;
            solves[a] += (path != 0 && path != paths[a]) ? 1 : 0;
            paths[a] = path;
        }
        sharedFrames += shared ? 1 : 0;
        RecordMakeWays(agents, wasFor, makeWays);
    }
    // The make-ways of one agent for the same other are counted, not judged: a hold that ends before
    // the other passed makes the pair refuse each other again, and the crossing can still complete.
    int largestRepeat = 0;
    for (std::size_t m = 0; m < makeWays.size(); m += 2)
    {
        int times = 0;
        for (std::size_t n = 0; n < makeWays.size(); n += 2)
            times += (makeWays[n] == makeWays[m] && makeWays[n + 1] == makeWays[m + 1]) ? 1 : 0;
        largestRepeat = std::max(largestRepeat, times);
    }
    int arrived = 0;
    uint32 largestSolves = 0;
    for (std::size_t a = 0; a < agents.size(); ++a)
    {
        arrived += GetAgentState(agents[a]).HasDestination ? 0 : 1;
        largestSolves = std::max(largestSolves, solves[a]);
    }
    RecordProperty("arrived", arrived);
    RecordProperty("frames_with_a_shared_cell", sharedFrames);
    RecordProperty("largest_solves", static_cast<int>(largestSolves));
    RecordProperty("largest_make_ways_for_one_other", largestRepeat);
    EXPECT_EQ(sharedFrames, 0) << "frames in which two bodies share a cell";
    for (std::size_t a = 0; a < agents.size(); ++a)
    {
        EXPECT_FALSE(GetAgentState(agents[a]).HasDestination)
            << "agent " << a << " stands at x=" << SimulatedTransform(agents[a]).GetPosition().X
            << " z=" << SimulatedTransform(agents[a]).GetPosition().Z << "; " << arrived << " of " << agents.size()
            << " arrived, largest make-ways of one agent for the same other " << largestRepeat;
        // A blocked agent solves again at most once a second (kBlockedRetrySeconds), not every step.
        EXPECT_LE(solves[a], 30u) << "agent " << a;
        const float32 offset = static_cast<float32>(a / 2);
        ExpectStandsAt(agents[a], a % 2 == 0 ? 12.5f + offset : 3.5f - offset, 8.5f);
    }
}

// Three agents walk the same way along z=8.5, one cell apart, at the default speed with nothing in their
// way: from x 1.5, 2.5 and 3.5 to x 12.5, 13.5 and 14.5, created in that order. None leaves the row by
// more than 0.05 m; the step at which each arrives is a recorded property.
TEST_F(NavSystemIntegrationTest, AMovingFileOfThreeStaysOnItsRow)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    const std::vector<Leg> legs = {{1.5f, 8.5f, 12.5f, 8.5f}, {2.5f, 8.5f, 13.5f, 8.5f}, {3.5f, 8.5f, 14.5f, 8.5f}};
    std::vector<ECS::Entity> agents = CreateLegs(legs, false, src.NavMapIndex, src.NavMapGeneration);
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    std::vector<int> arrivals(agents.size(), -1);
    float32 largestOff = 0.0f;
    for (int i = 0; i < 1800 && std::count(arrivals.begin(), arrivals.end(), -1) > 0; ++i) // 30 s
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        for (std::size_t a = 0; a < agents.size(); ++a)
        {
            largestOff = std::max(largestOff, std::abs(PositionOf(SimulatedTransform(agents[a])).z - 8.5f));
            if (arrivals[a] < 0 && !GetAgentState(agents[a]).HasDestination)
                arrivals[a] = i;
        }
    }
    for (std::size_t a = 0; a < agents.size(); ++a)
    {
        RecordProperty("arrival_step_" + std::to_string(a), arrivals[a]);
        EXPECT_GE(arrivals[a], 0) << "agent " << a << " did not arrive";
    }
    RecordProperty("largest_off_row_mm", static_cast<int>(largestOff * 1000.0f));
    EXPECT_LE(largestOff, 0.05f) << "an agent of the file left its row";
}

TEST_F(NavSystemIntegrationTest, EightAgentsThroughTwoLanesAndARowBesideAWallGapAllArrive)
{
    RunLanesIntoARowBesideAGap(false);
}

TEST_F(NavSystemIntegrationTest, EightAgentsThroughTwoLanesAndARowBesideAWallGapCreatedInReverseOrderAllArrive)
{
    RunLanesIntoARowBesideAGap(true);
}

void NavSystemIntegrationTest::RunLanesIntoARowBesideAGap(bool reversed)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    const auto block = [&](uint32 x0, uint32 x1, uint32 z0, uint32 z1) {
        for (uint32 z = z0; z <= z1; ++z)
            for (uint32 x = x0; x <= x1; ++x)
                gridMap->SetCellBlocked(x, z, true);
    };
    block(9, 15, 2, 2);   // the wall south of the row; the gap is x 0..8
    block(4, 9, 6, 13);   // the block west of the middle lane x=10
    block(11, 13, 6, 15); // the block between the lanes; it also closes the yard x 14..15 to the north
    block(15, 15, 8, 9);  // the east lane narrows to x=14 here
    // Legs 0 and 1 go from the west along the row and up the east lane to the yard; legs 3, 6 and 7
    // come down from the yard and leave by the gap; legs 2 and 4 come down the middle lane; leg 5 walks
    // the west side only.
    const std::vector<Leg> legs = {{0.5f, 8.5f, 14.5f, 12.5f},  {0.5f, 11.5f, 15.5f, 13.5f}, {9.5f, 15.5f, 4.5f, 0.5f},
                                   {15.5f, 10.5f, 12.5f, 0.5f}, {8.5f, 14.5f, 6.5f, 1.5f},   {5.5f, 15.5f, 1.5f, 6.5f},
                                   {15.5f, 12.5f, 14.5f, 0.5f}, {14.5f, 14.5f, 15.5f, 1.5f}};
    std::vector<ECS::Entity> agents = CreateLegs(legs, reversed, src.NavMapIndex, src.NavMapGeneration);
    std::vector<uint32> wasFor;
    std::vector<uint32> makeWays;
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    const auto anyWalking = [&] {
        return std::any_of(agents.begin(), agents.end(),
                           [&](ECS::Entity& agent) { return GetAgentState(agent).HasDestination; });
    };
    int sharedFrames = 0;
    std::vector<uint32> cells(agents.size());
    // The path buffer numbers the paths of all agents in one sequence: a solve shows as a new number.
    std::vector<uint32> paths(agents.size(), 0);
    std::vector<uint32> solves(agents.size(), 0);
    for (int i = 0; i < 1800 && anyWalking(); ++i) // 30 s; the longest free walk is about 8 s
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        bool shared = false;
        for (std::size_t a = 0; a < agents.size(); ++a)
        {
            uint32 x = 0, z = 0;
            ASSERT_TRUE(gridMap->LocalToCell(PositionOf(SimulatedTransform(agents[a])), x, z));
            cells[a] = gridMap->CellIndex(x, z);
            shared = shared || std::count(cells.begin(), cells.begin() + static_cast<std::ptrdiff_t>(a), cells[a]) > 0;
            const uint32 path = GetAgentState(agents[a]).PathGeneration;
            solves[a] += (path != 0 && path != paths[a]) ? 1 : 0;
            paths[a] = path;
        }
        sharedFrames += shared ? 1 : 0;
        RecordMakeWays(agents, wasFor, makeWays);
    }
    // The make-ways of one agent for the same other are counted, not judged, as for the two groups of three.
    int largestRepeat = 0;
    for (std::size_t m = 0; m < makeWays.size(); m += 2)
    {
        int times = 0;
        for (std::size_t n = 0; n < makeWays.size(); n += 2)
            times += (makeWays[n] == makeWays[m] && makeWays[n + 1] == makeWays[m + 1]) ? 1 : 0;
        largestRepeat = std::max(largestRepeat, times);
    }
    int arrived = 0;
    uint32 largestSolves = 0;
    for (std::size_t a = 0; a < agents.size(); ++a)
    {
        arrived += GetAgentState(agents[a]).HasDestination ? 0 : 1;
        largestSolves = std::max(largestSolves, solves[a]);
    }
    RecordProperty("arrived", arrived);
    RecordProperty("frames_with_a_shared_cell", sharedFrames);
    RecordProperty("largest_solves", static_cast<int>(largestSolves));
    RecordProperty("largest_make_ways_for_one_other", largestRepeat);
    EXPECT_EQ(sharedFrames, 0) << "frames in which two bodies share a cell";
    for (std::size_t a = 0; a < agents.size(); ++a)
    {
        EXPECT_FALSE(GetAgentState(agents[a]).HasDestination)
            << "agent " << a << " stands at x=" << SimulatedTransform(agents[a]).GetPosition().X
            << " z=" << SimulatedTransform(agents[a]).GetPosition().Z << "; " << arrived << " of " << agents.size()
            << " arrived, largest make-ways of one agent for the same other " << largestRepeat;
        // A blocked agent solves again at most once a second (kBlockedRetrySeconds), not every step.
        EXPECT_LE(solves[a], 30u) << "agent " << a;
        ExpectStandsAt(agents[a], legs[a].DestX, legs[a].DestZ);
    }
}

TEST_F(NavSystemIntegrationTest, FourAgentsThatEachWantTheNextOnesCellAllArrive)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    const std::vector<Leg> legs = RingOfFour();
    std::vector<ECS::Entity> agents = CreateLegs(legs, false, src.NavMapIndex, src.NavMapGeneration);
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    const auto anyWalking = [&] {
        return std::any_of(agents.begin(), agents.end(),
                           [&](ECS::Entity& agent) { return GetAgentState(agent).HasDestination; });
    };
    int shared = 0;
    std::vector<uint32> cells(agents.size());
    for (int i = 0; i < 1800 && anyWalking(); ++i) // 30 s; the free walk is about 2 s
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        for (std::size_t a = 0; a < agents.size(); ++a)
        {
            uint32 x = 0, z = 0;
            ASSERT_TRUE(gridMap->LocalToCell(PositionOf(SimulatedTransform(agents[a])), x, z));
            cells[a] = gridMap->CellIndex(x, z);
            shared += static_cast<int>(std::count(cells.begin(), cells.begin() + static_cast<std::ptrdiff_t>(a), cells[a]));
        }
    }
    EXPECT_EQ(shared, 0) << "agent-frames that share a cell";
    for (std::size_t a = 0; a < agents.size(); ++a)
    {
        EXPECT_FALSE(GetAgentState(agents[a]).HasDestination) << "agent " << a;
        ExpectStandsAt(agents[a], legs[a].DestX, legs[a].DestZ);
    }
}

std::vector<uint32> NavSystemIntegrationTest::MakeWaysOf(const std::vector<Leg>& legs, bool door, bool reversed)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    EXPECT_NE(gridMap, nullptr);
    if (!gridMap)
        return {};
    for (uint32 z = 0; door && z < kTestGridDepth; ++z)
        if (z != 8)
            gridMap->SetCellBlocked(8, z, true);
    std::vector<ECS::Entity> agents = CreateLegs(legs, reversed, src.NavMapIndex, src.NavMapGeneration);
    ECS::EntityHandle firstVisited;
    world->Query<ECS::Read<Components::NavigationAgent>>().Each(
        [&](ECS::EntityHandle entity, const Components::NavigationAgent&) {
            if (!firstVisited)
                firstVisited = entity;
        });
    EXPECT_EQ(firstVisited, (reversed ? agents.back() : agents.front()).GetHandle()) << "the movement's visit order";
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    std::vector<uint32> wasFor;
    std::vector<uint32> makeWays;
    for (int i = 0; i < 1800; ++i) // 30 s
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        RecordMakeWays(agents, wasFor, makeWays);
    }
    return makeWays;
}

// Who makes way is decided by distance and agent id, never by the order the movement visits the agents
// in. Both scenes form the same refusal cycle in both orders; a scene whose steps differ by order before
// any refusal (three a side) cannot compare decisions and is an arrival test in both orders instead.
TEST_F(NavSystemIntegrationTest, HeadOnThroughOneCellDoorMakesWayByTheSameAgentWhateverTheVisitOrder)
{
    const std::vector<Leg> legs = {{1.5f, 8.5f, 14.5f, 8.5f}, {14.5f, 8.5f, 1.5f, 8.5f}};
    const std::vector<uint32> forward = MakeWaysOf(legs, true, false);
    TearDown();
    SetUp();
    const std::vector<uint32> reversed = MakeWaysOf(legs, true, true);
    ASSERT_FALSE(forward.empty()) << "the door must make an agent make way";
    EXPECT_EQ(forward, reversed) << "pairs (makes way, for) in the order they start";
}

TEST_F(NavSystemIntegrationTest, FourAgentsInARingMakeWayByTheSameAgentWhateverTheVisitOrder)
{
    const std::vector<uint32> forward = MakeWaysOf(RingOfFour(), false, false);
    TearDown();
    SetUp();
    const std::vector<uint32> reversed = MakeWaysOf(RingOfFour(), false, true);
    ASSERT_FALSE(forward.empty()) << "the ring must make an agent make way";
    EXPECT_EQ(forward, reversed) << "pairs (makes way, for) in the order they start";
}

TEST_F(NavSystemIntegrationTest, LookaheadStampDoesNotFreeTheCellOfAnotherAgentsBody)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    // The movement system visits the agents in the order of creation: the stamper, whose path ends in the
    // body's cell (its lookahead stamps that cell each step), then the walker, whose row goes through the
    // body, then the body, which stands where its order put it.
    auto stamper = CreateAgent(8.5f, 0.5f, 8.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    stamper.GetForWrite<Components::NavigationAgent>()->Speed = 0.5f;
    auto walker = CreateAgent(2.5f, 8.5f, 14.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    auto body = CreateAgent(8.5f, 8.5f, 8.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    int shared = 0;
    for (int i = 0; i < 600; ++i) // 10 s: the stamper stays more than 3 m short of the body
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        uint32 wx = 0, wz = 0, bx = 0, bz = 0;
        ASSERT_TRUE(gridMap->LocalToCell(PositionOf(SimulatedTransform(walker)), wx, wz));
        ASSERT_TRUE(gridMap->LocalToCell(PositionOf(SimulatedTransform(body)), bx, bz));
        shared += (wx == bx && wz == bz) ? 1 : 0;
    }
    EXPECT_EQ(shared, 0) << "frames in which the walker stands in the body's cell; walker x="
                         << SimulatedTransform(walker).GetPosition().X;
}

TEST_F(NavSystemIntegrationTest, HeadOnInACorridorWithNoPassingPlaceStandsWithoutReplanningEveryStep)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    // Only the row z=8 is open: neither agent can step aside or pass.
    for (uint32 z = 0; z < kTestGridDepth; ++z)
        for (uint32 x = 0; x < kTestGridWidth; ++x)
            if (z != 8)
                gridMap->SetCellBlocked(x, z, true);

    auto left = CreateAgent(1.5f, 8.5f, 14.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    auto right = CreateAgent(14.5f, 8.5f, 1.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    for (ECS::Entity* agent : {&left, &right})
        agent->GetForWrite<Components::NavigationAgent>()->ReplanInterval = 0.0f;
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    // Run once so that each agent has its first path.
    pathSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();
    // The path buffer numbers the paths of all agents in one sequence: a solve shows as a new number.
    uint32 leftPath = GetAgentState(left).PathGeneration;
    uint32 rightPath = GetAgentState(right).PathGeneration;
    uint32 leftSolves = 0;
    uint32 rightSolves = 0;
    int shared = 0;
    for (int i = 0; i < 1800; ++i) // 30 s
    {
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        const uint32 leftNow = GetAgentState(left).PathGeneration;
        const uint32 rightNow = GetAgentState(right).PathGeneration;
        leftSolves += (leftNow != 0 && leftNow != leftPath) ? 1 : 0;
        rightSolves += (rightNow != 0 && rightNow != rightPath) ? 1 : 0;
        leftPath = leftNow;
        rightPath = rightNow;
        uint32 lx = 0, lz = 0, rx = 0, rz = 0;
        ASSERT_TRUE(gridMap->LocalToCell(PositionOf(SimulatedTransform(left)), lx, lz));
        ASSERT_TRUE(gridMap->LocalToCell(PositionOf(SimulatedTransform(right)), rx, rz));
        shared += (lx == rx && lz == rz) ? 1 : 0;
    }
    EXPECT_EQ(shared, 0);
    // A stand-off with no way round waits: at most one solve a second each, not one every few steps.
    EXPECT_LE(leftSolves, 30u) << "L x=" << SimulatedTransform(left).GetPosition().X;
    EXPECT_LE(rightSolves, 30u) << "R x=" << SimulatedTransform(right).GetPosition().X;
}

TEST_F(NavSystemIntegrationTest, DestAllowedPairDoesNotShareACell)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);

    auto* navWorld = NavigationService::TryGet();
    ASSERT_NE(navWorld, nullptr);

    Pathfinding::NavMapHandle mapHandle{src.NavMapIndex, src.NavMapGeneration};
    auto* gridMap = navWorld->GetGridMap(mapHandle);
    ASSERT_NE(gridMap, nullptr);

    // Door at x=8. Dests sit on each other's spawn so A* dest-occupancy
    // is the only legal close. A spawn freeze with shared==0 is a false pass.
    for (uint32 z = 0; z < kTestGridDepth; ++z)
    {
        if (z == 8)
            continue;
        gridMap->SetCellBlocked(8, z, true);
    }

    auto left = CreateAgent(2.5f, 8.5f, 9.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    auto right = CreateAgent(9.5f, 8.5f, 2.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    if (auto* nav = left.GetForWrite<Components::NavigationAgent>())
        nav->ReplanInterval = 0.0f;
    if (auto* nav = right.GetForWrite<Components::NavigationAgent>())
        nav->ReplanInterval = 0.0f;

    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    int shared = 0;
    for (int i = 0; i < 300; ++i)
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();

        const auto l = SimulatedTransform(left);
        const auto r = SimulatedTransform(right);
        uint32 lx = 0, lz = 0, rx = 0, rz = 0;
        ASSERT_TRUE(gridMap->LocalToCell(PositionOf(l), lx, lz));
        ASSERT_TRUE(gridMap->LocalToCell(PositionOf(r), rx, rz));
        if (lx == rx && lz == rz)
            ++shared;
    }
    EXPECT_EQ(shared, 0)
        << "Dest-allowed occupancy must not let a PathDirty replan drop the body stamp";

    const auto leftEnd = SimulatedTransform(left);
    const auto rightEnd = SimulatedTransform(right);
    const bool leftMoved = leftEnd.GetPosition().X > 3.5f;
    const bool rightMoved = rightEnd.GetPosition().X < 8.5f;
    const bool leftArrived = !GetAgentState(left).HasDestination;
    const bool rightArrived = !GetAgentState(right).HasDestination;
    EXPECT_TRUE((leftMoved && rightMoved) || (leftArrived && rightArrived))
        << "Dest-allowed pair must close, not freeze on dest occupancy. "
        << "L=" << leftEnd.GetPosition().X << " R=" << rightEnd.GetPosition().X
        << " leftDest=" << GetAgentState(left).HasDestination
        << " rightDest=" << GetAgentState(right).HasDestination;
}

TEST_F(NavSystemIntegrationTest, CrossingPathsNeverShareACellAndBothArrive)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);

    auto* navWorld = NavigationService::TryGet();
    ASSERT_NE(navWorld, nullptr);

    Pathfinding::NavMapHandle mapHandle{src.NavMapIndex, src.NavMapGeneration};
    auto* gridMap = navWorld->GetGridMap(mapHandle);
    ASSERT_NE(gridMap, nullptr);

    // Open field, perpendicular routes meeting at (8,8) with equal travel
    // distance, so both agents contend for the crossing cell on the same tick.
    // The two halves of the occupancy contract are asserted together: A* taxes
    // the crossing rather than refusing it, so neither agent may end Failed and
    // stall; movement refuses another agent's body cell, so no tick may ever
    // find them in the same cell.
    auto westEast = CreateAgent(2.5f, 8.5f, 13.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    auto northSouth = CreateAgent(8.5f, 2.5f, 8.5f, 13.5f, src.NavMapIndex, src.NavMapGeneration);
    if (auto* nav = westEast.GetForWrite<Components::NavigationAgent>())
        nav->ReplanInterval = 0.0f;
    if (auto* nav = northSouth.GetForWrite<Components::NavigationAgent>())
        nav->ReplanInterval = 0.0f;

    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;

    int shared = 0;
    bool westEastArrived = false;
    bool northSouthArrived = false;
    constexpr int kMaxIterations = 900; // 15s at 60fps; the direct route is ~3s

    for (int i = 0; i < kMaxIterations; ++i)
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();

        const auto we = SimulatedTransform(westEast);
        const auto ns = SimulatedTransform(northSouth);
        uint32 wx = 0, wz = 0, nx = 0, nz = 0;
        ASSERT_TRUE(gridMap->LocalToCell(PositionOf(we), wx, wz));
        ASSERT_TRUE(gridMap->LocalToCell(PositionOf(ns), nx, nz));
        if (wx == nx && wz == nz)
            ++shared;

        westEastArrived = westEastArrived || !GetAgentState(westEast).HasDestination;
        northSouthArrived = northSouthArrived || !GetAgentState(northSouth).HasDestination;
        if (westEastArrived && northSouthArrived)
            break;
    }

    EXPECT_EQ(shared, 0) << "Crossing agents must never occupy the same cell on any tick";
    EXPECT_TRUE(westEastArrived)
        << "West-east agent must finish; a taxed crossing must not become a permanent stall. "
        << "x=" << SimulatedTransform(westEast).GetPosition().X
        << " status=" << static_cast<int>(GetAgentState(westEast).Status);
    EXPECT_TRUE(northSouthArrived)
        << "North-south agent must finish; a taxed crossing must not become a permanent stall. "
        << "z=" << SimulatedTransform(northSouth).GetPosition().Z
        << " status=" << static_cast<int>(GetAgentState(northSouth).Status);
}

namespace
{
// The agent stands at (x, z) with a clean path straight to its destination, refused by `blockedBy` (0: none),
// and makes way for `makeWayFor` (0: none) in cell `aside` until a time that no test reaches.
void SetContention(ECS::Entity& agent, float32 x, float32 z, uint32 blockedBy, uint32 makeWayFor, uint32 aside)
{
    auto* state = agent.GetForWrite<Components::NavigationAgentState>();
    state->StepPosition = Mathematics::WorldPosition{x, 0.0, z};
    state->HasStepPosition = true;
    state->CurrentWaypoint = state->Destination;
    state->NextWaypoint = state->Destination;
    state->PathDirty = false;
    state->BlockedBy = blockedBy;
    state->MakeWayFor = makeWayFor;
    state->MakeWayVia = aside;
    state->MakeWayCell = aside;
    state->MakeWayLeg = aside;
    state->MakeWayUntil = 1.0e6f;
    state->MakeWayStage = Components::NavigationMakeWayStage::ToAsideCell;
}
} // namespace

// The first contended step sizes the refusal pass's memory; each later one allocates nothing. The step
// holds a cycle of two at a one-cell door, an agent behind one of them and one that makes way.
TEST_F(NavSystemIntegrationTest, ResolvingRefusalsAllocatesNothingAfterTheFirstContendedStep)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* navWorld = NavigationService::TryGet();
    ASSERT_NE(navWorld, nullptr);
    auto* gridMap = navWorld->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    for (uint32 z = 0; z < kTestGridDepth; ++z)
        if (z != 8)
            gridMap->SetCellBlocked(8, z, true);
    auto left = CreateAgent(7.5f, 8.5f, 14.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    auto right = CreateAgent(8.5f, 8.5f, 1.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    auto behind = CreateAgent(6.5f, 8.5f, 14.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    auto aside = CreateAgent(10.5f, 10.5f, 1.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    const uint32 leftId = AgentIdOf(left);
    const uint32 rightId = AgentIdOf(right);
    const uint32 asideCell = gridMap->CellIndex(10, 10);
    constexpr int kSteps = 8;
    std::uint64_t allocations = 0;
    for (int step = 0; step <= kSteps; ++step)
    {
        SetContention(left, 7.5f, 8.5f, rightId, 0, 0);
        SetContention(right, 8.5f, 8.5f, leftId, 0, 0);
        SetContention(behind, 6.5f, 8.5f, leftId, 0, 0);
        SetContention(aside, 10.5f, 10.5f, 0, leftId, asideCell);
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        ResolveRefusals(*world, *navWorld, kDeltaTime, static_cast<float32>(step) * kDeltaTime);
        if (step > 0)
            allocations += scope.Count();
    }
    EXPECT_NE(GetAgentState(left).MakeWayFor + GetAgentState(right).MakeWayFor, 0u)
        << "the cycle at the door must make one agent make way";
    EXPECT_EQ(allocations, 0u) << allocations << " allocations in " << kSteps << " contended steps after the first";
}

// A file of two behind an agent of a refusal cycle at a one-cell door waits while the cycle makes way:
// it keeps its path and asks no solve.
TEST_F(NavSystemIntegrationTest, ResolvingRefusalsKeepsTheFileBehindACycleThatMakesWayOnItsPath)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* navWorld = NavigationService::TryGet();
    ASSERT_NE(navWorld, nullptr);
    auto* gridMap = navWorld->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    for (uint32 z = 0; z < kTestGridDepth; ++z)
        if (z != 8)
            gridMap->SetCellBlocked(8, z, true);
    auto left = CreateAgent(7.5f, 8.5f, 14.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    auto right = CreateAgent(8.5f, 8.5f, 1.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    auto second = CreateAgent(6.5f, 8.5f, 14.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    auto third = CreateAgent(5.5f, 8.5f, 14.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    SetContention(left, 7.5f, 8.5f, AgentIdOf(right), 0, 0);
    SetContention(right, 8.5f, 8.5f, AgentIdOf(left), 0, 0);
    SetContention(second, 6.5f, 8.5f, AgentIdOf(left), 0, 0);
    SetContention(third, 5.5f, 8.5f, AgentIdOf(second), 0, 0);
    ResolveRefusals(*world, *navWorld, kDeltaTime, 0.0f);
    ASSERT_NE(GetAgentState(left).MakeWayFor + GetAgentState(right).MakeWayFor, 0u)
        << "the cycle at the door must make one agent make way";
    EXPECT_FALSE(GetAgentState(second).PathDirty) << "the agent behind the cycle must wait, not solve";
    EXPECT_FALSE(GetAgentState(third).PathDirty) << "the agent behind it must wait, not solve";
}

// An agent that stands aside holds until the agent it makes way for has gone through the cell it left:
// while that agent has not moved and while it stands in the cell. Here that agent is 7.3 from its goal and
// the aside cell is 8.5 from it, so a distance to the goal says nothing about where the agent is.
TEST_F(NavSystemIntegrationTest, ResolvingRefusalsHoldsAMakeWayUntilTheOtherAgentHasGoneThroughTheCellTheYielderLeft)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* navWorld = NavigationService::TryGet();
    ASSERT_NE(navWorld, nullptr);
    auto* gridMap = navWorld->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    auto passer = CreateAgent(5.5f, 8.5f, 7.5f, 1.5f, src.NavMapIndex, src.NavMapGeneration);
    auto yielder = CreateAgent(4.5f, 9.5f, 13.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    const uint32 passerId = AgentIdOf(passer);
    // The yielder left cell (4, 8) and stands in its aside cell (4, 9).
    SetContention(yielder, 4.5f, 9.5f, 0, passerId, gridMap->CellIndex(4, 9));
    yielder.GetForWrite<Components::NavigationAgentState>()->MakeWayVia = gridMap->CellIndex(4, 8);

    SetContention(passer, 5.5f, 8.5f, 0, 0, 0);
    ResolveRefusals(*world, *navWorld, kDeltaTime, 0.0f);
    EXPECT_EQ(GetAgentState(yielder).MakeWayFor, passerId) << "the other agent has not moved";
    SetContention(passer, 4.5f, 8.5f, 0, 0, 0);
    ResolveRefusals(*world, *navWorld, kDeltaTime, kDeltaTime);
    EXPECT_EQ(GetAgentState(yielder).MakeWayFor, passerId) << "the other agent stands in the cell the yielder left";
    SetContention(passer, 3.5f, 8.5f, 0, 0, 0);
    ResolveRefusals(*world, *navWorld, kDeltaTime, 2.0f * kDeltaTime);
    EXPECT_EQ(GetAgentState(yielder).MakeWayFor, 0u) << "the other agent has gone through the cell";
    EXPECT_TRUE(GetAgentState(yielder).PathDirty) << "the yielder solves its way back";
}

// Two agents meet head-on at the end of a corridor one cell wide with one pocket beside it. The goal of
// the agent that goes through lies back past the pocket, so it is nearer its goal than the pocket is by
// more than a cell before it moves. The other stands in the pocket until it is through, and both arrive.
TEST_F(NavSystemIntegrationTest, HeadOnBesideAPocketBothArriveWhenTheAgentThatGoesThroughIsNearerItsGoalThanThePocket)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    // Open: the corridor z=8 for x 1..14, the pocket (4, 9), and the way round to the second agent's goal:
    // the column x=2 for z 1..8 and the row z=1 for x 2..7.
    for (uint32 z = 0; z < kTestGridDepth; ++z)
    {
        for (uint32 x = 0; x < kTestGridWidth; ++x)
        {
            const bool open = (z == 8 && x >= 1 && x <= 14) || (x == 4 && z == 9) || (x == 2 && z >= 1 && z <= 8) ||
                              (z == 1 && x >= 2 && x <= 7);
            gridMap->SetCellBlocked(x, z, !open);
        }
    }
    std::vector<ECS::Entity> agents;
    agents.push_back(CreateAgent(4.5f, 8.5f, 13.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration));
    agents.push_back(CreateAgent(5.5f, 8.5f, 7.5f, 1.5f, src.NavMapIndex, src.NavMapGeneration));
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    std::vector<uint32> wasFor;
    std::vector<uint32> makeWays;
    bool arrived = false;
    for (int i = 0; i < 1800 && !arrived; ++i) // 30 s; the free walks are under 5 s
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        RecordMakeWays(agents, wasFor, makeWays);
        arrived = !GetAgentState(agents[0]).HasDestination && !GetAgentState(agents[1]).HasDestination;
    }
    RecordProperty("make_ways", static_cast<int>(makeWays.size() / 2));
    EXPECT_TRUE(arrived) << "first x=" << SimulatedTransform(agents[0]).GetPosition().X
                         << " second x=" << SimulatedTransform(agents[1]).GetPosition().X
                         << " z=" << SimulatedTransform(agents[1]).GetPosition().Z << " make-ways=" << makeWays.size() / 2;
    EXPECT_EQ(makeWays.size() / 2, 1u) << "one make-way lets the second agent through";
    ExpectStandsAt(agents[0], 13.5f, 8.5f);
    ExpectStandsAt(agents[1], 7.5f, 1.5f);
}

// A refusal cycle with no aside cell: agents meet head-on where no member has a free cell off the other's
// route within the make-way rings. Unless a shape says otherwise, a wall block x 3..12 leaves one corridor,
// z=8, between the west ground (x 0..2) and the east ground (x 13..15).
class NavCorridorTest : public NavSystemIntegrationTest
{
protected:
    enum class Shape : uint8
    {
        OpenEnds,
        // The east ground is walled.
        DeadEnd,
        // A second corridor from (4, 8): x=4 for z 2..7, into a room z=1, x 4..6.
        SharedMouth,
        // The corridor z=8 for x 3..8, then x=8 for z 9..13, into a north ground z 14..15.
        Bend,
        // One pocket cell, (5, 9), north of the corridor.
        Pocket,
    };

    struct Outcome
    {
        // The step at which each agent arrived; 0 for one that did not arrive in 30 s.
        std::vector<int> ArrivedAt;
        // For each step in which a make-way starts while its agent stands inside the corridor, the agent ids
        // of those agents, in agent id order.
        std::vector<std::vector<uint32>> BackOutSteps;
        int MakeWays = 0;
        int SharedFrames = 0;
        int WallFrames = 0;
    };

    static bool IsOpen(Shape shape, uint32 x, uint32 z)
    {
        // The two grounds do not meet: the corridor is the only way between them.
        if (shape == Shape::Bend)
            return (x <= 2 && z <= 12) || (z >= 14 && x >= 5) || (z == 8 && x <= 8) || (x == 8 && z >= 8);
        const bool ground = x <= 2 || (x >= 13 && shape != Shape::DeadEnd);
        const bool corridor = z == 8;
        const bool second = shape == Shape::SharedMouth && ((x == 4 && z >= 2 && z <= 7) || (z == 1 && x >= 4 && x <= 6));
        const bool pocket = shape == Shape::Pocket && x == 5 && z == 9;
        return ground || corridor || second || pocket;
    }

    // A cell of the corridor at least one cell from its mouths, where a make-way can only be a back-out.
    static bool InCorridor(Shape shape, uint32 x, uint32 z)
    {
        if (shape == Shape::Bend)
            return (z == 8 && x >= 4 && x <= 8) || (x == 8 && z >= 8 && z <= 12);
        return x >= 4 && x <= 11 && z == 8;
    }

    // Writes the defaults into the agent's make-way fields, its hold (WaitFor, LastBlockedBy) and its retry time, as a
    // load leaves them. BlockedBy, DestinationHolder and DestinationWaitUntil keep their values: a test sets the
    // refusal before it clears.
    static void ClearMakeWay(ECS::Entity& agent)
    {
        const Components::NavigationAgentState loaded;
        auto* state = agent.GetForWrite<Components::NavigationAgentState>();
        state->MakeWayFor = loaded.MakeWayFor;
        state->MakeWayVia = loaded.MakeWayVia;
        state->MakeWayCell = loaded.MakeWayCell;
        state->MakeWayLeg = loaded.MakeWayLeg;
        state->MakeWayUntil = loaded.MakeWayUntil;
        state->MakeWayStage = loaded.MakeWayStage;
        state->WaitFor = loaded.WaitFor;
        state->LastBlockedBy = loaded.LastBlockedBy;
        state->BlockedRetryTime = loaded.BlockedRetryTime;
    }

    // Stands `body` with no destination at (x, z), stamped in cell (cellX, cellZ) alone.
    void StandBodyAt(Pathfinding::GridMap& gridMap, ECS::Entity& body, float32 x, float32 z, uint32 cellX, uint32 cellZ)
    {
        const uint32 id = AgentIdOf(body);
        gridMap.ClearReservationsForAgent(id);
        gridMap.ReserveCell(cellX, cellZ, id, Pathfinding::CellStamp::StandingBody, 0.0f, 1.0e6f);
        SetContention(body, x, z, 0, 0, 0);
        body.GetForWrite<Components::NavigationAgentState>()->HasDestination = false;
    }

    // Sets `walker` refused by the body `body` at `at`, its way out of its cell leading to `wayOut` (world places).
    static void RefuseWalker(ECS::Entity& walker, uint32 body, const Mathematics::Vector3& at,
                             const Mathematics::Vector3& wayOut)
    {
        SetContention(walker, at.x, at.z, body, 0, 0);
        auto* state = walker.GetForWrite<Components::NavigationAgentState>();
        state->CurrentWaypoint = Mathematics::WorldPosition{at.x, 0.0, at.z};
        state->NextWaypoint = Mathematics::WorldPosition{wayOut.x, 0.0, wayOut.z};
    }

    // A walker of radius 0.45 cells at the center of cell (WalkerX, WalkerZ), refused by a body with no destination
    // that stamps the cells [StampMinX, StampMaxX] x [StampMinZ, StampMaxZ]; the walker's way out of its cell leads to
    // the center of cell (WayX, WayZ), moved WayEndOffsetX cells in X. Places and radii are in cells of size CellSize.
    struct OneRefusal
    {
        uint32 WalkerX, WalkerZ, WayX, WayZ;
        float32 BodyX, BodyZ, BodyRadius;
        uint32 StampMinX, StampMaxX, StampMinZ, StampMaxZ;
        float32 CellSize = kTestCellSize;
        // Cells added in X to the end of the way out, for a way out that ends off a cell's center.
        float32 WayEndOffsetX = 0.0f;
    };

    // True when one resolve of the refusals holds the walker of `refusal` at its cell's center for the body (WaitFor).
    bool HeldAfterOneResolve(const OneRefusal& refusal)
    {
        auto gridEntity = CreateGridSource(refusal.CellSize);
        auto src = GetGridSource(gridEntity);
        auto* navWorld = NavigationService::TryGet();
        auto* gridMap = navWorld ? navWorld->GetGridMap({src.NavMapIndex, src.NavMapGeneration}) : nullptr;
        EXPECT_NE(gridMap, nullptr);
        if (!gridMap)
            return false;
        const Mathematics::Vector3 walkerAt = gridMap->CellCenter(refusal.WalkerX, refusal.WalkerZ);
        const Mathematics::Vector3 goal = gridMap->CellCenter(kTestGridWidth - 2, refusal.WalkerZ);
        const float32 bodyX = refusal.BodyX * refusal.CellSize;
        const float32 bodyZ = refusal.BodyZ * refusal.CellSize;
        std::vector<ECS::Entity> agents = CreateLegs({{walkerAt.x, walkerAt.z, goal.x, goal.z}, {bodyX, bodyZ, bodyX, bodyZ}},
                                                     false, src.NavMapIndex, src.NavMapGeneration);
        agents[0].GetForWrite<Components::NavigationAgent>()->Radius = 0.45f * refusal.CellSize;
        agents[1].GetForWrite<Components::NavigationAgent>()->Radius = refusal.BodyRadius * refusal.CellSize;
        const uint32 body = AgentIdOf(agents[1]);
        for (uint32 z = refusal.StampMinZ; z <= refusal.StampMaxZ; ++z)
        {
            for (uint32 x = refusal.StampMinX; x <= refusal.StampMaxX; ++x)
                gridMap->ReserveCell(x, z, body, Pathfinding::CellStamp::StandingBody, 0.0f, 1.0e6f);
        }
        // The grid's origin is 0 in X and Z: a cell center is its own world place, as the solver's waypoints are.
        Mathematics::Vector3 wayEnd = gridMap->CellCenter(refusal.WayX, refusal.WayZ);
        wayEnd.x += refusal.WayEndOffsetX * refusal.CellSize;
        RefuseWalker(agents[0], body, walkerAt, wayEnd);
        SetContention(agents[1], bodyX, bodyZ, 0, 0, 0);
        ClearMakeWay(agents[0]);
        ClearMakeWay(agents[1]);
        agents[1].GetForWrite<Components::NavigationAgentState>()->HasDestination = false;
        ResolveRefusals(*world, *navWorld, kDeltaTime, 0.0f);
        return GetAgentState(agents[0]).WaitFor == body;
    }

    // Runs one agent a leg (created in reverse when `reversed`) of `radius` for 30 s, and expects each to
    // arrive. With `clearAtFirstBackOut`, every agent's make-way is cleared (ClearMakeWay) after the first
    // step in which a back-out starts.
    Outcome Run(Shape shape, const std::vector<Leg>& legs, bool reversed, float32 radius, bool clearAtFirstBackOut)
    {
        Outcome outcome;
        auto gridEntity = CreateGridSource();
        auto src = GetGridSource(gridEntity);
        auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
        EXPECT_NE(gridMap, nullptr);
        if (!gridMap)
            return outcome;
        for (uint32 z = 0; z < kTestGridDepth; ++z)
            for (uint32 x = 0; x < kTestGridWidth; ++x)
                gridMap->SetCellBlocked(x, z, !IsOpen(shape, x, z));
        std::vector<ECS::Entity> agents = CreateLegs(legs, reversed, src.NavMapIndex, src.NavMapGeneration);
        for (ECS::Entity& agent : agents)
            agent.GetForWrite<Components::NavigationAgent>()->Radius = radius;
        outcome.ArrivedAt.assign(agents.size(), 0);
        std::vector<uint32> wasFor(agents.size(), 0);
        std::vector<uint32> cells(agents.size(), 0);
        const int32 reach = static_cast<int32>(gridMap->FootprintRadiusInCells(radius));
        bool cleared = false;
        NavigationPathfindingSystem pathSystem;
        NavigationMovementSystem moveSystem;
        std::size_t arrived = 0;
        for (int i = 1; i <= 1800 && arrived < agents.size(); ++i) // 30 s
        {
            pathSystem.Update(*world, kDeltaTime);
            world->ProcessCommands();
            moveSystem.Update(*world, kDeltaTime);
            world->ProcessCommands();
            bool shared = false;
            bool inWall = false;
            std::vector<uint32> backOuts;
            for (std::size_t a = 0; a < agents.size(); ++a)
            {
                uint32 x = 0;
                uint32 z = 0;
                const bool onGrid = gridMap->LocalToCell(PositionOf(SimulatedTransform(agents[a])), x, z);
                cells[a] = onGrid ? gridMap->CellIndex(x, z) : kTestGridWidth * kTestGridDepth;
                inWall = inWall || !onGrid || !IsOpen(shape, x, z);
                // Two footprints of `reach` cells round their centers share a cell when the centers are at
                // most twice that apart on both axes.
                for (std::size_t b = 0; b < a; ++b)
                {
                    uint32 otherX = 0;
                    uint32 otherZ = 0;
                    gridMap->CellFromIndex(cells[b], otherX, otherZ);
                    shared = shared || (std::abs(static_cast<int32>(x) - static_cast<int32>(otherX)) <= 2 * reach &&
                                        std::abs(static_cast<int32>(z) - static_cast<int32>(otherZ)) <= 2 * reach);
                }
                const Components::NavigationAgentState& state = GetAgentState(agents[a]);
                if (state.MakeWayFor != 0 && state.MakeWayFor != wasFor[a])
                {
                    ++outcome.MakeWays;
                    if (onGrid && InCorridor(shape, x, z))
                        backOuts.push_back(AgentIdOf(agents[a]));
                }
                wasFor[a] = state.MakeWayFor;
                if (outcome.ArrivedAt[a] == 0 && !state.HasDestination)
                {
                    outcome.ArrivedAt[a] = i;
                    ++arrived;
                }
            }
            outcome.SharedFrames += shared ? 1 : 0;
            outcome.WallFrames += inWall ? 1 : 0;
            if (!backOuts.empty())
            {
                std::sort(backOuts.begin(), backOuts.end());
                outcome.BackOutSteps.push_back(backOuts);
            }
            if (clearAtFirstBackOut && !cleared && !outcome.BackOutSteps.empty())
            {
                cleared = true;
                for (ECS::Entity& agent : agents)
                    ClearMakeWay(agent);
                std::fill(wasFor.begin(), wasFor.end(), 0u);
            }
        }
        RecordProperty("arrived", static_cast<int>(arrived));
        RecordProperty("back_out_steps", static_cast<int>(outcome.BackOutSteps.size()));
        RecordProperty("make_ways", outcome.MakeWays);
        RecordProperty("frames_with_a_shared_cell", outcome.SharedFrames);
        RecordProperty("frames_in_a_wall", outcome.WallFrames);
        for (std::size_t a = 0; a < agents.size(); ++a)
        {
            const Components::NavigationAgentState& state = GetAgentState(agents[a]);
            EXPECT_NE(outcome.ArrivedAt[a], 0)
                << "agent " << a + 1 << " did not arrive in 30 s; it stands at x=" << SimulatedTransform(agents[a]).GetPosition().X
                << " z=" << SimulatedTransform(agents[a]).GetPosition().Z << ", path status "
                << static_cast<int>(state.Status) << ", makes way for " << state.MakeWayFor << "; " << arrived << " of "
                << agents.size() << " arrived";
            if (outcome.ArrivedAt[a] != 0)
                ExpectStandsAt(agents[a], legs[a].DestX, legs[a].DestZ);
        }
        EXPECT_EQ(outcome.SharedFrames, 0) << "frames in which two bodies share a cell";
        EXPECT_EQ(outcome.WallFrames, 0) << "frames in which a body stands in a wall cell";
        return outcome;
    }

    // Two from the west ground against four from the east ground, as in a jam seen in a game.
    static std::vector<Leg> TwoAgainstFour()
    {
        return {{2.5f, 8.5f, 14.5f, 5.5f}, {1.5f, 8.5f, 14.5f, 11.5f}, {13.5f, 8.5f, 1.5f, 5.5f},
                {14.5f, 8.5f, 1.5f, 11.5f}, {15.5f, 8.5f, 0.5f, 5.5f}, {14.5f, 7.5f, 0.5f, 11.5f}};
    }

    enum class Ground : uint8
    {
        Open,
        // A wall along x=8 but for z=8.
        Door,
        // The corridor of Shape::OpenEnds.
        Corridor,
        // One open row, z=8.
        Row
    };

    // Runs one agent of radius 0.45 m a leg on `ground` for 30 s with the test's systems. Expects that no two
    // agents with orders rest inside each other more than six steps in a row and, with `mustArrive`, that all arrive.
    void RunWalkersThatMustNotRestInsideEachOther(NavigationPathfindingSystem& pathSystem,
                                                  NavigationMovementSystem& moveSystem, const char* name, Ground ground,
                                                  const std::vector<Leg>& legs, bool mustArrive);

    // A walker at x 7.9987 (z `walkerZ`) ordered to (destX, destZ) beside an agent that has arrived at (8.46, 8.46),
    // on open ground or in the row z=8. Expects that the walker goes on or stands back, inside for at most 30 steps.
    void RunAWalkerAtTheEdgeOfAnArrivedAgentsCell(NavigationPathfindingSystem& pathSystem,
                                                  NavigationMovementSystem& moveSystem, const char* name, bool row,
                                                  float32 walkerZ, float32 destX, float32 destZ);

    // A walker with an order (Walker) and walkers with no order at their legs' starts (Standers), on the open cells
    // of IsOpen. Standers are idle, or arrived with Arrived. GridBody is the standers' Grid Body, WalkerGridBody the
    // walker's.
    struct NoOrderCase
    {
        bool (*IsOpen)(uint32 x, uint32 z) = nullptr;
        Leg Walker{};
        std::vector<Leg> Standers;
        float32 Radius = 0.0f;
        bool Arrived = false;
        Components::NavigationGridBody GridBody = Components::NavigationGridBody::StepsAside;
        Components::NavigationGridBody WalkerGridBody = Components::NavigationGridBody::StepsAside;
        // A cell no stander may stand in; -1: none.
        int32 ForbiddenX = -1;
        int32 ForbiddenZ = -1;
    };

    struct NoOrderOutcome
    {
        bool Arrived = false;
        int SharedFrames = 0;
        int WallFrames = 0;
        int ForbiddenFrames = 0;
        // Make-ways that start, of all walkers.
        int MakeWays = 0;
        int DeepestDepth = 0;
        // Steps in which a stander's status is not Idle (or Arrived).
        int StatusChanges = 0;
        // Steps in which the first stander's retry time moves on: its make-way decisions.
        int StanderSearches = 0;
        int WalkerSolves = 0;
        std::vector<float32> StanderYaws;
        // The walker's status at the end.
        Navigation::AgentStatus WalkerEnd;
    };

    // Runs `noOrderCase` until the walker arrived and every stander stood 1 s with no make-way and no home, or 30 s.
    // Expects each stander to stand on its cell at the end.
    NoOrderOutcome RunPastWalkersWithNoOrder(const NoOrderCase& noOrderCase);

    // Runs `legs` beside a one-cell door (IsOpenBesideADoor), with radius 0.45 m. The first `ordered` legs have an
    // order, the others stand with no order at their starts. The walker that makes way first is set to Grid Body No
    // Cells in that step. Expects each walker at the end of its leg with no make-way within 30 s.
    void RunAMakeWaySetToNoCells(const std::vector<Leg>& legs, std::size_t ordered);

    // A walker that walks back at `depth` is refused a second time by a walker with no order on open ground. True
    // when the pass makes that walker make way.
    bool WalkBackAtDepthMovesTheStander(uint8 depth);
};

constexpr float32 kCorridorAgentRadius = 0.25f;

// One against one from the two open ends: they meet in the middle. Both arrive.
TEST_F(NavCorridorTest, HeadOnInTheMiddleOfACorridorWithOpenEndsBothArrive)
{
    Run(Shape::OpenEnds, {{1.5f, 8.5f, 14.5f, 8.5f}, {14.5f, 8.5f, 1.5f, 8.5f}}, false, kCorridorAgentRadius, false);
}

// Two against four from the two ends. All six arrive: one agent backs out, the bodies on its walk are
// pushed, and the rest are one-cell make-ways.
TEST_F(NavCorridorTest, TwoAgainstFourInACorridorWithOpenEndsAllArrive)
{
    const Outcome outcome = Run(Shape::OpenEnds, TwoAgainstFour(), false, kCorridorAgentRadius, false);
    EXPECT_LE(outcome.BackOutSteps.size(), 3u) << "decisions that start a back-out or a push";
    EXPECT_LE(outcome.MakeWays, 7) << "make-ways of all kinds";
}

// A dead end: the agent at the inner end comes out, the other walks in to the cell beside the end. The
// one that must come out arrives first, and both arrive.
TEST_F(NavCorridorTest, InADeadEndCorridorTheAgentThatComesOutArrivesFirstAndBothArrive)
{
    const Outcome outcome =
        Run(Shape::DeadEnd, {{12.5f, 8.5f, 1.5f, 5.5f}, {1.5f, 8.5f, 11.5f, 8.5f}}, false, kCorridorAgentRadius, false);
    ASSERT_EQ(outcome.ArrivedAt.size(), 2u);
    EXPECT_TRUE(outcome.ArrivedAt[0] != 0 && outcome.ArrivedAt[1] != 0 && outcome.ArrivedAt[0] < outcome.ArrivedAt[1])
        << "steps of arrival: the one that comes out " << outcome.ArrivedAt[0] << ", the one that walks in "
        << outcome.ArrivedAt[1];
}

// Two corridors that share a mouth: two agents meet in the first corridor while a third comes out of the
// second. All three arrive.
TEST_F(NavCorridorTest, TwoCorridorsThatShareAMouthAllArrive)
{
    Run(Shape::SharedMouth, {{1.5f, 8.5f, 14.5f, 8.5f}, {14.5f, 8.5f, 1.5f, 5.5f}, {5.5f, 1.5f, 1.5f, 11.5f}}, false,
        kCorridorAgentRadius, false);
}

// One against one in a corridor with a bend; they meet past the bend. Both arrive, and no body stands in a
// wall cell or shares a cell.
TEST_F(NavCorridorTest, HeadOnPastTheBendOfACorridorBothArriveAndNoBodyEntersAWall)
{
    Run(Shape::Bend, {{2.5f, 8.5f, 13.5f, 15.5f}, {13.5f, 15.5f, 1.5f, 8.5f}}, false, kCorridorAgentRadius, false);
}

// The jam seen in a game: one pocket north of an empty corridor cell, the losing file's rear one cell
// further in and its head behind it, two against four. All six arrive.
TEST_F(NavCorridorTest, TwoAgainstFourBesideAPocketThatHoldsOneAllArrive)
{
    Run(Shape::Pocket,
        {{7.5f, 8.5f, 14.5f, 5.5f},
         {6.5f, 8.5f, 14.5f, 11.5f},
         {8.5f, 8.5f, 1.5f, 5.5f},
         {9.5f, 8.5f, 1.5f, 11.5f},
         {10.5f, 8.5f, 0.5f, 5.5f},
         {11.5f, 8.5f, 0.5f, 11.5f}},
        false, kCorridorAgentRadius, false);
}

// A load in the middle of a back-out leaves every make-way field 0: the pass decides again from the places
// alone, and the same agents back out again.
TEST_F(NavCorridorTest, AfterALoadInTheMiddleOfABackOutTheSameAgentsBackOutAndAllArrive)
{
    const Outcome outcome = Run(Shape::OpenEnds, TwoAgainstFour(), false, kCorridorAgentRadius, true);
    ASSERT_GE(outcome.BackOutSteps.size(), 2u) << "a back-out before the clear and one after it";
    EXPECT_EQ(outcome.BackOutSteps[1], outcome.BackOutSteps[0]) << "the agents that back out after the clear";
}

// The agents that back out first do not depend on the order in which the movement visits the agents. The
// steps before the first refusal do (the movement's own order), so only the first decision is compared.
TEST_F(NavCorridorTest, TwoAgainstFourBackOutByTheSameAgentsWhateverTheVisitOrder)
{
    const Outcome forward = Run(Shape::OpenEnds, TwoAgainstFour(), false, kCorridorAgentRadius, false);
    TearDown();
    SetUp();
    const Outcome reversed = Run(Shape::OpenEnds, TwoAgainstFour(), true, kCorridorAgentRadius, false);
    ASSERT_FALSE(forward.BackOutSteps.empty()) << "the corridor must make an agent back out";
    ASSERT_FALSE(reversed.BackOutSteps.empty()) << "the corridor must make an agent back out";
    EXPECT_EQ(forward.BackOutSteps[0], reversed.BackOutSteps[0]) << "the agents of the first back-out";
}

// The pass decides a cycle with no aside cell in each contended step after the first and asks no memory:
// the two agents of the corridor stand head-on, each with its path, and each step clears their make-way.
TEST_F(NavCorridorTest, ResolvingACycleWithNoAsideCellAllocatesNothingAfterTheFirstStep)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* navWorld = NavigationService::TryGet();
    ASSERT_NE(navWorld, nullptr);
    auto* gridMap = navWorld->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    for (uint32 z = 0; z < kTestGridDepth; ++z)
        for (uint32 x = 0; x < kTestGridWidth; ++x)
            gridMap->SetCellBlocked(x, z, !IsOpen(Shape::OpenEnds, x, z));
    std::vector<ECS::Entity> agents =
        CreateLegs({{1.5f, 8.5f, 14.5f, 8.5f}, {14.5f, 8.5f, 1.5f, 8.5f}}, false, src.NavMapIndex, src.NavMapGeneration);
    NavigationPathfindingSystem pathSystem;
    pathSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();
    ASSERT_NE(GetAgentState(agents[0]).PathGeneration, 0u);
    ASSERT_NE(GetAgentState(agents[1]).PathGeneration, 0u);
    // The bodies stand in their cells: a ring cell behind the other agent is out of reach.
    gridMap->ReserveCell(7, 8, AgentIdOf(agents[0]), Pathfinding::CellStamp::MovingBody, 0.0f, 1.0e6f);
    gridMap->ReserveCell(8, 8, AgentIdOf(agents[1]), Pathfinding::CellStamp::MovingBody, 0.0f, 1.0e6f);
    constexpr int kSteps = 8;
    std::uint64_t allocations = 0;
    for (int step = 0; step <= kSteps; ++step)
    {
        SetContention(agents[0], 7.5f, 8.5f, AgentIdOf(agents[1]), 0, 0);
        SetContention(agents[1], 8.5f, 8.5f, AgentIdOf(agents[0]), 0, 0);
        for (ECS::Entity& agent : agents)
            ClearMakeWay(agent);
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        ResolveRefusals(*world, *navWorld, kDeltaTime, static_cast<float32>(step) * kDeltaTime);
        if (step > 0)
            allocations += scope.Count();
    }
    // A make-way to a ring cell holds 2 s; a back-out holds 2 s and twice its walk's time.
    const float32 lastStepTime = static_cast<float32>(kSteps) * kDeltaTime;
    EXPECT_GT(std::max(GetAgentState(agents[0]).MakeWayUntil, GetAgentState(agents[1]).MakeWayUntil), lastStepTime + 2.0f)
        << "the last step must decide a back-out";
    EXPECT_EQ(allocations, 0u) << allocations << " allocations in " << kSteps << " contended steps after the first";
}

// As above, near the east mouth, with a file-mate behind the agent that backs out: each step decides the back-out
// and the push of the file-mate, and asks no memory after the first; nor does a held step that advances a leg.
TEST_F(NavCorridorTest, ResolvingABackOutThatPushesAFileMateAllocatesNothingAfterTheFirstStep)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* navWorld = NavigationService::TryGet();
    ASSERT_NE(navWorld, nullptr);
    auto* gridMap = navWorld->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    for (uint32 z = 0; z < kTestGridDepth; ++z)
        for (uint32 x = 0; x < kTestGridWidth; ++x)
            gridMap->SetCellBlocked(x, z, !IsOpen(Shape::OpenEnds, x, z));
    std::vector<ECS::Entity> agents = CreateLegs({{10.5f, 8.5f, 14.5f, 8.5f}, {11.5f, 8.5f, 1.5f, 8.5f}, {12.5f, 8.5f, 1.5f, 8.5f}},
                                                 false, src.NavMapIndex, src.NavMapGeneration);
    NavigationPathfindingSystem pathSystem;
    pathSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();
    const uint32 east = AgentIdOf(agents[0]);
    const uint32 west = AgentIdOf(agents[1]);
    for (std::size_t a = 0; a < agents.size(); ++a)
    {
        ASSERT_NE(GetAgentState(agents[a]).PathGeneration, 0u);
        gridMap->ReserveCell(10 + static_cast<uint32>(a), 8, AgentIdOf(agents[a]), Pathfinding::CellStamp::MovingBody,
                             0.0f, 1.0e6f);
    }
    constexpr int kSteps = 8;
    std::uint64_t allocations = 0;
    for (int step = 0; step <= kSteps; ++step)
    {
        SetContention(agents[0], 10.5f, 8.5f, west, 0, 0);
        SetContention(agents[1], 11.5f, 8.5f, east, 0, 0);
        SetContention(agents[2], 12.5f, 8.5f, west, 0, 0);
        for (ECS::Entity& agent : agents)
            ClearMakeWay(agent);
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        ResolveRefusals(*world, *navWorld, kDeltaTime, static_cast<float32>(step) * kDeltaTime);
        if (step > 0)
            allocations += scope.Count();
    }
    EXPECT_EQ(GetAgentState(agents[1]).MakeWayFor, east) << "the last step must decide the back-out";
    EXPECT_EQ(GetAgentState(agents[2]).MakeWayFor, east) << "the last step must push the file-mate";
    // A held step: the agent that backs out stands on its leg cell's center, so the pass searches its next leg,
    // and the file-mate, whose make-way is cleared, refuses that leg, so the pass pushes it again.
    const uint32 startLeg = gridMap->CellIndex(11, 8);
    auto* backOut = agents[1].GetForWrite<Components::NavigationAgentState>();
    ASSERT_EQ(backOut->MakeWayLeg, startLeg);
    backOut->MakeWayStage = Components::NavigationMakeWayStage::ToAsideCell;
    backOut->BlockedBy = AgentIdOf(agents[2]);
    ClearMakeWay(agents[2]);
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        ResolveRefusals(*world, *navWorld, kDeltaTime, static_cast<float32>(kSteps + 1) * kDeltaTime);
        allocations += scope.Count();
    }
    EXPECT_EQ(GetAgentState(agents[1]).MakeWayFor, east) << "the back-out holds";
    EXPECT_NE(GetAgentState(agents[1]).MakeWayLeg, startLeg) << "the held step must advance the leg";
    EXPECT_EQ(GetAgentState(agents[2]).MakeWayFor, east) << "the held step must push the body that refuses the leg";
    EXPECT_EQ(allocations, 0u) << allocations << " allocations in " << kSteps << " contended steps after the first and a held step";
}

// Two agents head-on in a row whose goals are its two ends have no free cell off the other's route on either
// side; they search for a back-out at most once a retry period each: the search takes the period, as a solve
// does.
TEST_F(NavCorridorTest, ACycleWithNoBackOutSearchesAtMostOnceARetryPeriod)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* navWorld = NavigationService::TryGet();
    ASSERT_NE(navWorld, nullptr);
    auto* gridMap = navWorld->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    for (uint32 z = 0; z < kTestGridDepth; ++z)
        for (uint32 x = 0; x < kTestGridWidth; ++x)
            gridMap->SetCellBlocked(x, z, z != 8);
    std::vector<ECS::Entity> agents =
        CreateLegs({{1.5f, 8.5f, 15.5f, 8.5f}, {14.5f, 8.5f, 0.5f, 8.5f}}, false, src.NavMapIndex, src.NavMapGeneration);
    NavigationPathfindingSystem pathSystem;
    pathSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();
    ASSERT_NE(GetAgentState(agents[0]).PathGeneration, 0u);
    ASSERT_NE(GetAgentState(agents[1]).PathGeneration, 0u);
    constexpr int kSteps = 120; // 2 s
    std::vector<int> searches(agents.size(), 0);
    std::vector<float32> retryTimes(agents.size(), 0.0f);
    for (int step = 0; step < kSteps; ++step)
    {
        const float32 currentTime = static_cast<float32>(step) * kDeltaTime;
        SetContention(agents[0], 7.5f, 8.5f, AgentIdOf(agents[1]), 0, 0);
        SetContention(agents[1], 8.5f, 8.5f, AgentIdOf(agents[0]), 0, 0);
        // The bodies stand in their cells and stamp them each step, as the movement does: a ring cell behind the
        // other agent is out of reach.
        for (ECS::Entity& agent : agents)
        {
            auto* state = agent.GetForWrite<Components::NavigationAgentState>();
            StampNavigationAgentOccupancy(agent.GetHandle(), GetAgent(agent), *state, state->StepPosition, currentTime);
        }
        ResolveRefusals(*world, *navWorld, kDeltaTime, currentTime);
        for (std::size_t a = 0; a < agents.size(); ++a)
        {
            const float32 retryTime = GetAgentState(agents[a]).BlockedRetryTime;
            searches[a] += retryTime != retryTimes[a] ? 1 : 0;
            retryTimes[a] = retryTime;
            EXPECT_EQ(GetAgentState(agents[a]).MakeWayFor, 0u) << "no free cell off the route: no back-out";
        }
    }
    for (std::size_t a = 0; a < agents.size(); ++a)
        EXPECT_LE(searches[a], 2) << "agent " << a + 1 << ": steps that took a retry period in 2 s";
}

// An agent that makes way is never a member of a refusal cycle: when the agent it makes way for and it refuse
// each other, its make-way holds as it was, and the other agent waits.
TEST_F(NavCorridorTest, AnAgentThatMakesWayIsNeverACycleMember)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* navWorld = NavigationService::TryGet();
    ASSERT_NE(navWorld, nullptr);
    auto* gridMap = navWorld->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    std::vector<ECS::Entity> agents =
        CreateLegs({{7.5f, 7.5f, 13.5f, 7.5f}, {8.5f, 7.5f, 1.5f, 7.5f}}, false, src.NavMapIndex, src.NavMapGeneration);
    const uint32 aside = gridMap->CellIndex(7, 9);
    SetContention(agents[0], 7.5f, 7.5f, AgentIdOf(agents[1]), AgentIdOf(agents[1]), aside);
    SetContention(agents[1], 8.5f, 7.5f, AgentIdOf(agents[0]), 0, 0);
    ResolveRefusals(*world, *navWorld, kDeltaTime, 0.0f);
    EXPECT_EQ(GetAgentState(agents[0]).MakeWayFor, AgentIdOf(agents[1])) << "the make-way for the second agent holds";
    EXPECT_EQ(GetAgentState(agents[0]).MakeWayCell, aside) << "the make-way keeps its cell";
    EXPECT_EQ(GetAgentState(agents[1]).MakeWayFor, 0u) << "the agent refused by one that makes way waits";
}

// A walk counts only when each body it pushes gets a free cell of its own. West of the meeting the corridor is a
// dead end with one pocket: the shorter walk, into the pocket, leaves the file-mate behind it no cell off the
// route, so the other side backs out, though its walk is longer.
TEST_F(NavCorridorTest, ABackOutWhoseFileMateHasNoFreeCellIsNotChosen)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* navWorld = NavigationService::TryGet();
    ASSERT_NE(navWorld, nullptr);
    auto* gridMap = navWorld->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    for (uint32 z = 0; z < kTestGridDepth; ++z)
        for (uint32 x = 0; x < kTestGridWidth; ++x)
            gridMap->SetCellBlocked(x, z, !IsOpen(Shape::Pocket, x, z) || x <= 2);
    std::vector<ECS::Entity> agents = CreateLegs(
        {{7.5f, 8.5f, 14.5f, 5.5f}, {6.5f, 8.5f, 14.5f, 11.5f}, {8.5f, 8.5f, 3.5f, 8.5f}, {9.5f, 8.5f, 4.5f, 8.5f}}, false,
        src.NavMapIndex, src.NavMapGeneration);
    NavigationPathfindingSystem pathSystem;
    pathSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();
    std::vector<uint32> ids;
    for (ECS::Entity& agent : agents)
    {
        ASSERT_NE(GetAgentState(agent).PathGeneration, 0u);
        ids.push_back(AgentIdOf(agent));
    }
    const float32 xs[] = {7.5f, 6.5f, 8.5f, 9.5f};
    const uint32 blockers[] = {ids[2], ids[0], ids[0], ids[2]};
    for (std::size_t a = 0; a < agents.size(); ++a)
    {
        gridMap->ReserveCell(static_cast<uint32>(xs[a]), 8, ids[a], Pathfinding::CellStamp::MovingBody, 0.0f, 1.0e6f);
        SetContention(agents[a], xs[a], 8.5f, blockers[a], 0, 0);
        ClearMakeWay(agents[a]);
    }
    ResolveRefusals(*world, *navWorld, kDeltaTime, 0.0f);
    EXPECT_EQ(GetAgentState(agents[0]).MakeWayFor, 0u) << "the walk into the pocket leaves its file-mate no cell";
    EXPECT_EQ(GetAgentState(agents[2]).MakeWayFor, ids[0]) << "the other side backs out";
    EXPECT_EQ(GetAgentState(agents[3]).MakeWayFor, ids[0]) << "and pushes its file-mate";
}

// A body that steps into the walk of an agent that backs out refuses its leg (BlockedBy); the pass pushes it
// for the same agent.
TEST_F(NavCorridorTest, ABodyThatRefusesALegOfABackOutIsPushedForTheSameAgent)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* navWorld = NavigationService::TryGet();
    ASSERT_NE(navWorld, nullptr);
    auto* gridMap = navWorld->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    for (uint32 z = 0; z < kTestGridDepth; ++z)
        for (uint32 x = 0; x < kTestGridWidth; ++x)
            gridMap->SetCellBlocked(x, z, !IsOpen(Shape::OpenEnds, x, z));
    std::vector<ECS::Entity> agents = CreateLegs({{7.5f, 8.5f, 14.5f, 5.5f}, {8.5f, 8.5f, 1.5f, 8.5f}, {9.5f, 8.5f, 1.5f, 11.5f}},
                                                 false, src.NavMapIndex, src.NavMapGeneration);
    NavigationPathfindingSystem pathSystem;
    pathSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();
    const uint32 passer = AgentIdOf(agents[0]);
    const uint32 yielder = AgentIdOf(agents[1]);
    const uint32 body = AgentIdOf(agents[2]);
    for (std::size_t a = 0; a < agents.size(); ++a)
        gridMap->ReserveCell(7 + static_cast<uint32>(a), 8, AgentIdOf(agents[a]), Pathfinding::CellStamp::MovingBody,
                             0.0f, 1.0e6f);
    SetContention(agents[0], 7.5f, 8.5f, yielder, 0, 0);
    // The yielder backs out east to (13, 9); its next leg is (9, 8), where the body stands.
    SetContention(agents[1], 8.5f, 8.5f, body, passer, gridMap->CellIndex(13, 9));
    agents[1].GetForWrite<Components::NavigationAgentState>()->MakeWayVia = gridMap->CellIndex(13, 8);
    agents[1].GetForWrite<Components::NavigationAgentState>()->MakeWayLeg = gridMap->CellIndex(9, 8);
    SetContention(agents[2], 9.5f, 8.5f, 0, 0, 0);
    ClearMakeWay(agents[2]);
    ResolveRefusals(*world, *navWorld, kDeltaTime, 0.0f);
    EXPECT_EQ(GetAgentState(agents[1]).MakeWayFor, passer) << "the back-out holds";
    EXPECT_EQ(GetAgentState(agents[2]).MakeWayFor, passer) << "the body on its leg is pushed for the same agent";
}

// A standing agent with no order in a side branch beside the meeting is not pushed, and both agents that meet
// arrive: the pass pushes only a body that the movement moves.
TEST_F(NavCorridorTest, AnAgentWithNoOrderBesideACorridorIsNotPushedAndTheAgentsThatMeetArrive)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    // The corridor z=8 between two grounds, and a branch x=7 for z 9..11.
    for (uint32 z = 0; z < kTestGridDepth; ++z)
        for (uint32 x = 0; x < kTestGridWidth; ++x)
            gridMap->SetCellBlocked(x, z, !(x <= 2 || x >= 13 || z == 8 || (x == 7 && z >= 9 && z <= 11)));
    std::vector<ECS::Entity> agents = CreateLegs({{7.5f, 8.5f, 14.5f, 8.5f}, {8.5f, 8.5f, 1.5f, 8.5f}, {7.5f, 9.5f, 7.5f, 9.5f}},
                                                 false, src.NavMapIndex, src.NavMapGeneration);
    auto* idle = agents[2].GetForWrite<Components::NavigationAgentState>();
    idle->HasDestination = false;
    idle->PathDirty = false;
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    for (int frame = 0; frame < 1800 && (GetAgentState(agents[0]).HasDestination || GetAgentState(agents[1]).HasDestination);
         ++frame)
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        EXPECT_EQ(GetAgentState(agents[2]).MakeWayFor, 0u) << "an agent with no order is not pushed";
    }
    ExpectStandsAt(agents[0], 14.5f, 8.5f);
    ExpectStandsAt(agents[1], 1.5f, 8.5f);
}

// A walker whose route crosses the cell of an agent with no destination goes round it and arrives, also when other
// agents' stamps lie beside it: on z=7, x 5..11 but (8, 7), they make that cell the cheapest way when every stamp
// costs the same. They go one step after the walker first rests beside the standing agent.
TEST_F(NavCorridorTest, AWalkerWhoseRouteCrossesAnAgentWithNoDestinationGoesRoundItAndArrives)
{
    constexpr float32 kRadius = 0.45f;
    // A step of at most this length is a rest.
    constexpr float32 kRestStep = 0.01f;
    // The most steps in a row that the walker rests within the two radii of the standing agent: a solve in the
    // step of the refusal rests about three; a solve held for a retry period rests up to sixty.
    constexpr int kMostRestSteps = 6;
    // The stamps of agents that are not in the test: a tax for the solve that refuses no step.
    constexpr uint32 kOtherAgent = 3;
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    std::vector<ECS::Entity> agents =
        CreateLegs({{8.5f, 4.5f, 8.5f, 11.5f}, {8.5f, 7.5f, 8.5f, 7.5f}}, false, src.NavMapIndex, src.NavMapGeneration);
    for (ECS::Entity& agent : agents)
        agent.GetForWrite<Components::NavigationAgent>()->Radius = kRadius;
    auto* standing = agents[1].GetForWrite<Components::NavigationAgentState>();
    standing->HasDestination = false;
    standing->PathDirty = false;
    gridMap->ReserveCell(8, 7, AgentIdOf(agents[1]), Pathfinding::CellStamp::StandingBody, 0.0f, 1.0f);
    for (uint32 x = 5; x <= 11; ++x)
        if (x != 8)
            gridMap->ReserveCell(x, 7, kOtherAgent, Pathfinding::CellStamp::Lookahead, 0.0f, 1.0e6f);
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    Mathematics::Vector3 was = PositionOf(SimulatedTransform(agents[0]));
    int restSteps = 0;
    int mostRestSteps = 0;
    int lastRestStep = 0;
    int firstRestStep = 0;
    float32 closest = 1.0e6f;
    for (int step = 1; step <= 1800 && GetAgentState(agents[0]).HasDestination; ++step) // 30 s
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        const Mathematics::Vector3 at = PositionOf(SimulatedTransform(agents[0]));
        const Mathematics::Vector3 standsAt = PositionOf(SimulatedTransform(agents[1]));
        const float32 apart = std::hypot(at.x - standsAt.x, at.z - standsAt.z);
        closest = std::min(closest, apart);
        const bool rests = std::hypot(at.x - was.x, at.z - was.z) <= kRestStep && apart < 2.0f * kRadius;
        restSteps = rests ? restSteps + 1 : 0;
        if (restSteps > mostRestSteps)
        {
            mostRestSteps = restSteps;
            lastRestStep = step;
        }
        if (rests && firstRestStep == 0)
            firstRestStep = step;
        if (firstRestStep != 0 && step == firstRestStep + 1)
            for (uint32 x = 5; x <= 11; ++x)
                if (x != 8)
                    gridMap->ClearCellReservation(x, 7);
        was = at;
    }
    RecordProperty("most_rest_steps", mostRestSteps);
    EXPECT_LE(mostRestSteps, kMostRestSteps)
        << "the walker rests beside the standing agent " << mostRestSteps << " steps in a row, to step " << lastRestStep
        << "; first rest at step " << firstRestStep << "; centers at least " << closest << " m apart";
    EXPECT_FALSE(GetAgentState(agents[0]).HasDestination) << "the walker did not arrive in 30 s";
    ExpectStandsAt(agents[0], 8.5f, 11.5f);
}

// A one-cell passage that holds an agent that holds its place is not opened: a walker whose only way it is holds at
// its cell's center (WaitFor) and solves again once a retry period. While it stands, the two discs do not overlap.
TEST_F(NavCorridorTest, AWalkerThatStandsAtAnAgentWithNoDestinationInAOneCellPassageDoesNotOverlapIt)
{
    constexpr float32 kRadius = 0.45f;
    constexpr float32 kRestStep = 0.01f;
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    // A wall along z=8 with one open cell, (7, 8).
    for (uint32 x = 0; x < kTestGridWidth; ++x)
        gridMap->SetCellBlocked(x, 8, x != 7);
    std::vector<ECS::Entity> agents =
        CreateLegs({{7.5f, 4.5f, 7.5f, 12.5f}, {7.5f, 8.5f, 7.5f, 8.5f}}, false, src.NavMapIndex, src.NavMapGeneration);
    for (ECS::Entity& agent : agents)
        agent.GetForWrite<Components::NavigationAgent>()->Radius = kRadius;
    auto* standing = agents[1].GetForWrite<Components::NavigationAgentState>();
    standing->HasDestination = false;
    standing->PathDirty = false;
    agents[1].GetForWrite<Components::NavigationAgent>()->GridBody = Components::NavigationGridBody::HoldsPlace;
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    Mathematics::Vector3 was = PositionOf(SimulatedTransform(agents[0]));
    int restSteps = 0;
    float32 closestAtRest = 1.0e6f;
    for (int step = 1; step <= 180; ++step) // 3 s
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        const Mathematics::Vector3 at = PositionOf(SimulatedTransform(agents[0]));
        const Mathematics::Vector3 standsAt = PositionOf(SimulatedTransform(agents[1]));
        if (std::hypot(at.x - was.x, at.z - was.z) <= kRestStep)
        {
            ++restSteps;
            closestAtRest = std::min(closestAtRest, std::hypot(at.x - standsAt.x, at.z - standsAt.z));
        }
        was = at;
    }
    RecordProperty("rest_steps", restSteps);
    ASSERT_GT(restSteps, 0) << "the walker never stands";
    EXPECT_GE(closestAtRest, 2.0f * kRadius) << "while the walker stands, the centers are " << closestAtRest << " m apart";
}

// A walker refused by an agent that holds its place in a one-cell passage solves again once at the first
// refusal, then again, at most once a retry period, while the refusal lasts. A refused walker has no velocity at
// the end of the step; a solve shows as a new path generation in the step after the refusal.
TEST_F(NavCorridorTest, AWalkerRefusedByAnAgentWithNoDestinationSolvesOnceAtTheFirstRefusalThenOnceAPeriod)
{
    constexpr float32 kRadius = 0.45f;
    // One retry period in steps, less one step for the rounding of the accumulated time.
    constexpr int kPeriodSteps = 59;
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    for (uint32 x = 0; x < kTestGridWidth; ++x)
        gridMap->SetCellBlocked(x, 8, x != 7);
    std::vector<ECS::Entity> agents =
        CreateLegs({{7.5f, 4.5f, 7.5f, 12.5f}, {7.5f, 8.5f, 7.5f, 8.5f}}, false, src.NavMapIndex, src.NavMapGeneration);
    for (ECS::Entity& agent : agents)
        agent.GetForWrite<Components::NavigationAgent>()->Radius = kRadius;
    // No replan interval: the test counts only the solves that the refusal asks for.
    agents[0].GetForWrite<Components::NavigationAgent>()->ReplanInterval = 0.0f;
    auto* standing = agents[1].GetForWrite<Components::NavigationAgentState>();
    standing->HasDestination = false;
    standing->PathDirty = false;
    agents[1].GetForWrite<Components::NavigationAgent>()->GridBody = Components::NavigationGridBody::HoldsPlace;
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    uint32 path = 0;
    int firstRefusal = 0;
    int solvesAtFirstRefusal = 0;
    int solvesAfter = 0;
    int lastSolve = 0;
    int smallestGap = 1000000;
    for (int step = 1; step <= 300; ++step) // 5 s
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        const Components::NavigationAgentState& walker = GetAgentState(agents[0]);
        const bool solved = path != 0 && walker.PathGeneration != path;
        path = walker.PathGeneration;
        if (firstRefusal != 0 && solved && step <= firstRefusal + 2)
            ++solvesAtFirstRefusal;
        else if (firstRefusal != 0 && solved)
        {
            ++solvesAfter;
            smallestGap = std::min(smallestGap, step - lastSolve);
        }
        if (solved)
            lastSolve = step;
        const Mathematics::Vector3 at = PositionOf(SimulatedTransform(agents[0]));
        const Mathematics::Vector3 standsAt = PositionOf(SimulatedTransform(agents[1]));
        if (firstRefusal == 0 && walker.HasDestination && walker.Velocity.LengthSquared() == 0.0f &&
            std::hypot(at.x - standsAt.x, at.z - standsAt.z) < 2.0f * kRadius + 0.2f)
            firstRefusal = step;
    }
    RecordProperty("first_refusal_step", firstRefusal);
    RecordProperty("solves_at_first_refusal", solvesAtFirstRefusal);
    RecordProperty("solves_after", solvesAfter);
    RecordProperty("smallest_gap_steps", solvesAfter > 0 ? smallestGap : 0);
    ASSERT_GT(firstRefusal, 0) << "the walker is never refused";
    EXPECT_EQ(solvesAtFirstRefusal, 1) << "solves in the two steps after the first refusal at step " << firstRefusal;
    ASSERT_GE(solvesAfter, 1) << "no solve after the first refusal at step " << firstRefusal;
    EXPECT_GE(smallestGap, kPeriodSteps) << solvesAfter << " solves after the first refusal at step " << firstRefusal;
}

void NavCorridorTest::RunWalkersThatMustNotRestInsideEachOther(NavigationPathfindingSystem& pathSystem,
                                                               NavigationMovementSystem& moveSystem, const char* name,
                                                               Ground ground, const std::vector<Leg>& legs,
                                                               bool mustArrive)
{
    constexpr float32 kRadius = 0.45f;
    // A step of at most this length is a rest.
    constexpr float32 kRestStep = 0.01f;
    // Centers closer than the two radii less this overlap.
    constexpr float32 kOverlap = 0.05f;
    // The most steps in a row that two agents rest inside each other: a decision in the step of the refusal
    // moves one of them in the next step.
    constexpr int kMostRestSteps = 6;
    SCOPED_TRACE(name);
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    for (uint32 z = 0; z < kTestGridDepth; ++z)
        for (uint32 x = 0; x < kTestGridWidth; ++x)
            gridMap->SetCellBlocked(x, z,
                                    (ground == Ground::Door && x == 8 && z != 8) ||
                                        (ground == Ground::Corridor && !IsOpen(Shape::OpenEnds, x, z)) ||
                                        (ground == Ground::Row && z != 8));
    std::vector<ECS::Entity> agents = CreateLegs(legs, false, src.NavMapIndex, src.NavMapGeneration);
    for (ECS::Entity& agent : agents)
        agent.GetForWrite<Components::NavigationAgent>()->Radius = kRadius;
    const std::size_t count = agents.size();
    std::vector<Mathematics::Vector3> was(count);
    for (std::size_t first = 0; first < count; ++first)
        was[first] = PositionOf(SimulatedTransform(agents[first]));
    std::vector<int> insideSteps(count * count, 0);
    int most = 0;
    int mostEnd = 0;
    int firstInside = 0;
    std::size_t mostFirst = 0;
    std::size_t mostSecond = 0;
    float32 closest = 1.0e6f;
    float32 closestAtRest = 1.0e6f;
    std::size_t arrived = 0;
    for (int step = 1; step <= 1800 && arrived < count; ++step) // 30 s
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        std::vector<Mathematics::Vector3> at(count);
        std::vector<bool> rests(count);
        arrived = 0;
        for (std::size_t first = 0; first < count; ++first)
        {
            at[first] = PositionOf(SimulatedTransform(agents[first]));
            rests[first] = GetAgentState(agents[first]).HasDestination &&
                           std::hypot(at[first].x - was[first].x, at[first].z - was[first].z) <= kRestStep;
            arrived += GetAgentState(agents[first]).HasDestination ? 0 : 1;
        }
        for (std::size_t first = 0; first < count; ++first)
            for (std::size_t second = first + 1; second < count; ++second)
            {
                const float32 apart = std::hypot(at[first].x - at[second].x, at[first].z - at[second].z);
                if (GetAgentState(agents[first]).HasDestination && GetAgentState(agents[second]).HasDestination)
                    closest = std::min(closest, apart);
                const bool inside = rests[first] && rests[second] && apart < 2.0f * kRadius - kOverlap;
                int& pairSteps = insideSteps[first * count + second];
                pairSteps = inside ? pairSteps + 1 : 0;
                if (inside)
                {
                    closestAtRest = std::min(closestAtRest, apart);
                    firstInside = firstInside == 0 ? step : firstInside;
                }
                if (pairSteps > most)
                {
                    most = pairSteps;
                    mostEnd = step;
                    mostFirst = first;
                    mostSecond = second;
                }
            }
        was = at;
    }
    RecordProperty(std::string(name) + "_most_rest_steps", most);
    RecordProperty(std::string(name) + "_closest_at_rest_mm", static_cast<int>(closestAtRest * 1000.0f));
    RecordProperty(std::string(name) + "_first_inside_step", firstInside);
    RecordProperty(std::string(name) + "_arrived", static_cast<int>(arrived));
    EXPECT_LE(most, kMostRestSteps) << "agents " << mostFirst + 1 << " and " << mostSecond + 1
                                    << " rest inside each other " << most << " steps in a row, to step " << mostEnd
                                    << "; closest at rest " << closestAtRest << " m";
    if (mustArrive)
        EXPECT_EQ(arrived, count) << arrived << " of " << count << " arrived in 30 s";
    for (ECS::Entity& agent : agents)
        agent.Destroy();
    gridEntity.Destroy();
    world->ProcessCommands();
}

// Two agents that both have orders never rest inside each other more than a few steps in a row: head-on and crossing
// in open ground, head-on through a one-cell door and a one-cell corridor (all arrive), and head-on in a row with no
// passing place, where the two stand and solve again once a retry period.
TEST_F(NavCorridorTest, TwoWalkersWithOrdersNeverRestInsideEachOther)
{
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    const std::vector<Leg> headOn = {{1.5f, 8.5f, 14.5f, 8.5f}, {14.5f, 8.5f, 1.5f, 8.5f}};
    RunWalkersThatMustNotRestInsideEachOther(pathSystem, moveSystem, "open-head-on", Ground::Open, headOn, true);
    RunWalkersThatMustNotRestInsideEachOther(pathSystem, moveSystem, "open-crossing", Ground::Open,
                                             {{1.5f, 8.5f, 14.5f, 8.5f}, {8.5f, 1.5f, 8.5f, 14.5f}}, true);
    RunWalkersThatMustNotRestInsideEachOther(pathSystem, moveSystem, "door-head-on", Ground::Door, headOn, true);
    RunWalkersThatMustNotRestInsideEachOther(pathSystem, moveSystem, "corridor-head-on", Ground::Corridor, headOn, true);
    RunWalkersThatMustNotRestInsideEachOther(pathSystem, moveSystem, "row-head-on", Ground::Row, headOn, false);
}

void NavCorridorTest::RunAWalkerAtTheEdgeOfAnArrivedAgentsCell(NavigationPathfindingSystem& pathSystem,
                                                               NavigationMovementSystem& moveSystem, const char* name,
                                                               bool row, float32 walkerZ, float32 destX, float32 destZ)
{
    constexpr float32 kRadius = 0.45f;
    // Centers closer than the two radii less this overlap are inside.
    constexpr float32 kOverlap = 0.05f;
    // At 3.5 m/s a step of 1/60 s is 0.058 m; a straight chord within 0.85 m of a point is at most 1.7 m = 29
    // steps, so a clean pass-by in adjacent cells stays inside for at most that many steps in a row.
    constexpr int kMostInsideSteps = 30;
    SCOPED_TRACE(name);
    const std::string key(name);
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    for (uint32 z = 0; z < kTestGridDepth; ++z)
        for (uint32 x = 0; x < kTestGridWidth; ++x)
            gridMap->SetCellBlocked(x, z, row && z != 8);
    ECS::Entity arrived = CreateAgent(8.46f, 8.46f, 8.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    arrived.GetForWrite<Components::NavigationAgent>()->Radius = kRadius;
    for (int step = 0; step < 10 && GetAgentState(arrived).HasDestination; ++step)
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
    }
    ASSERT_FALSE(GetAgentState(arrived).HasDestination) << "the second agent did not arrive";
    const Mathematics::Vector3 restsAt = PositionOf(SimulatedTransform(arrived));
    uint32 cellX = 0;
    uint32 cellZ = 0;
    ASSERT_TRUE(gridMap->LocalToCell(restsAt, cellX, cellZ));
    ASSERT_TRUE(cellX == 8 && cellZ == 8) << "the arrived agent rests in cell " << cellX << "," << cellZ;
    const Pathfinding::CellReservation body = gridMap->GetCellReservation(8, 8);
    ASSERT_TRUE(body.AgentId == AgentIdOf(arrived) && body.Standing != 0)
        << "setup: the arrived agent's cell holds its standing stamp";
    ECS::Entity walker = CreateAgent(7.9987f, walkerZ, destX, destZ, src.NavMapIndex, src.NavMapGeneration);
    walker.GetForWrite<Components::NavigationAgent>()->Radius = kRadius;
    const Mathematics::Vector3 start = PositionOf(SimulatedTransform(walker));
    ASSERT_TRUE(gridMap->LocalToCell(start, cellX, cellZ));
    ASSERT_TRUE(cellX == 7 && cellZ == 8) << "the walker starts in cell " << cellX << "," << cellZ;
    Mathematics::Vector3 was = start;
    float32 headingX = 0.0f;
    float32 headingZ = 0.0f;
    float32 closest = 1.0e6f;
    float32 apart = 1.0e6f;
    float32 travelInside = 0.0f;
    int run = 0;
    int most = 0;
    int mostEnd = 0;
    int step = 1;
    for (; step <= 1800 && GetAgentState(walker).HasDestination; ++step) // 30 s
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        const Mathematics::Vector3 waypoint = GetAgentState(walker).CurrentWaypoint - Mathematics::WorldPosition{};
        if (headingX == 0.0f && headingZ == 0.0f && GetAgentState(walker).PathGeneration != 0 &&
            gridMap->LocalToCell(waypoint, cellX, cellZ) &&
            !(cellX == 7 && cellZ == 8))
        {
            headingX = waypoint.x - start.x;
            headingZ = waypoint.z - start.z;
        }
        const Mathematics::Vector3 at = PositionOf(SimulatedTransform(walker));
        const Mathematics::Vector3 other = PositionOf(SimulatedTransform(arrived));
        apart = std::hypot(at.x - other.x, at.z - other.z);
        closest = std::min(closest, apart);
        const bool inside = apart < 2.0f * kRadius - kOverlap;
        run = inside ? run + 1 : 0;
        if (inside)
            travelInside += std::hypot(at.x - was.x, at.z - was.z);
        if (run > most)
        {
            most = run;
            mostEnd = step;
        }
        was = at;
    }
    const bool walkerArrived = !GetAgentState(walker).HasDestination;
    const Mathematics::Vector3 restsAtEnd = PositionOf(SimulatedTransform(arrived));
    const bool standsBack = walkerArrived || apart >= 2.0f * kRadius - kOverlap;
    RecordProperty(key + "_heading_x_mm", static_cast<int>(headingX * 1000.0f));
    RecordProperty(key + "_heading_z_mm", static_cast<int>(headingZ * 1000.0f));
    RecordProperty(key + "_closest_mm", static_cast<int>(closest * 1000.0f));
    RecordProperty(key + "_most_inside_steps", most);
    RecordProperty(key + "_most_inside_to_step", mostEnd);
    RecordProperty(key + "_travel_inside_mm", static_cast<int>(travelInside * 1000.0f));
    RecordProperty(key + "_walker_arrived", walkerArrived ? 1 : 0);
    RecordProperty(key + "_steps", step - 1);
    RecordProperty(key + "_end_apart_mm", static_cast<int>(apart * 1000.0f));
    RecordProperty(key + "_arrived_agent_moved_mm",
                   static_cast<int>(std::hypot(restsAtEnd.x - restsAt.x, restsAtEnd.z - restsAt.z) * 1000.0f));
    RecordProperty(key + "_red", most > kMostInsideSteps || !standsBack ? 1 : 0);
    // The row fixes the axis case's heading. The diagonal case's heading follows the route round the arrived
    // agent's corner and is a recorded property.
    const bool headingAsSet = !row || (headingX > 0.0f && std::abs(headingZ) < 0.01f);
    EXPECT_TRUE(headingAsSet) << "setup: the walker's first waypoint outside its cell is at " << headingX << ","
                              << headingZ << " from its start";
    EXPECT_LE(most, kMostInsideSteps) << "the walker stays inside the arrived agent " << most
                                      << " steps in a row, to step " << mostEnd << "; closest " << closest
                                      << " m; it moved " << travelInside << " m while inside";
    EXPECT_TRUE(standsBack) << "after " << step - 1 << " steps the walker has not arrived and stands " << apart
                            << " m from the arrived agent";
    walker.Destroy();
    arrived.Destroy();
    gridEntity.Destroy();
    world->ProcessCommands();
}

// A walker with an order at the edge of its cell, whose step enters the cell of an agent that has arrived, goes on or
// stands back; it does not stay inside that agent. "diagonal": open ground, heading +x, -z, so its way out leaves
// through the -z side. "axis": the row z=8, heading +x, through the arrived agent's cell.
TEST_F(NavCorridorTest, AWalkerWithAnOrderDoesNotStayInsideAnArrivedAgentAtTheEdgeOfItsCell)
{
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    RunAWalkerAtTheEdgeOfAnArrivedAgentsCell(pathSystem, moveSystem, "diagonal", false, 8.25f, 9.5f, 6.5f);
    RunAWalkerAtTheEdgeOfAnArrivedAgentsCell(pathSystem, moveSystem, "axis", true, 8.5f, 12.5f, 8.5f);
}

// A walker at its cell's center, whose shortest route steps diagonally past the corner of an agent with no
// destination, goes round by the free side cell: it arrives, it never stays inside the two radii, and its first
// waypoint outside its cell is not the diagonal cell.
TEST_F(NavCorridorTest, AWalkerPastTheCornerOfAnAgentWithNoDestinationGoesRoundAndArrives)
{
    constexpr float32 kRadius = 0.45f;
    constexpr float32 kOverlap = 0.05f;
    constexpr int kMostInsideSteps = 30;
    constexpr int kMostSteps = 1800; // 30 s
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    ECS::Entity standing = CreateAgent(8.46f, 8.46f, 8.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    standing.GetForWrite<Components::NavigationAgent>()->Radius = kRadius;
    for (int step = 0; step < 10 && GetAgentState(standing).HasDestination; ++step)
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
    }
    ASSERT_FALSE(GetAgentState(standing).HasDestination) << "setup: the agent did not arrive";
    const Pathfinding::CellReservation body = gridMap->GetCellReservation(8, 8);
    ASSERT_TRUE(body.AgentId == AgentIdOf(standing) && body.Standing != 0)
        << "setup: cell 8,8 holds the agent's standing stamp";
    ASSERT_EQ(gridMap->GetCellReservation(7, 7).AgentId, 0u) << "setup: the side cell 7,7 is free";
    ECS::Entity walker = CreateAgent(7.5f, 8.5f, 9.5f, 6.5f, src.NavMapIndex, src.NavMapGeneration);
    walker.GetForWrite<Components::NavigationAgent>()->Radius = kRadius;
    uint32 firstX = 0;
    uint32 firstZ = 0;
    bool firstSeen = false;
    float32 closest = 1.0e6f;
    int run = 0;
    int most = 0;
    int step = 1;
    for (; step <= kMostSteps && GetAgentState(walker).HasDestination; ++step)
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        uint32 cellX = 0;
        uint32 cellZ = 0;
        const Mathematics::Vector3 waypoint = GetAgentState(walker).CurrentWaypoint - Mathematics::WorldPosition{};
        if (!firstSeen && GetAgentState(walker).PathGeneration != 0 && gridMap->LocalToCell(waypoint, cellX, cellZ) &&
            !(cellX == 7 && cellZ == 8))
        {
            firstSeen = true;
            firstX = cellX;
            firstZ = cellZ;
        }
        const Mathematics::Vector3 at = PositionOf(SimulatedTransform(walker));
        const Mathematics::Vector3 other = PositionOf(SimulatedTransform(standing));
        const float32 apart = std::hypot(at.x - other.x, at.z - other.z);
        closest = std::min(closest, apart);
        run = apart < 2.0f * kRadius - kOverlap ? run + 1 : 0;
        most = std::max(most, run);
    }
    const bool walkerArrived = !GetAgentState(walker).HasDestination;
    RecordProperty("first_waypoint_cell", std::to_string(firstX) + "," + std::to_string(firstZ));
    RecordProperty("closest_mm", static_cast<int>(closest * 1000.0f));
    RecordProperty("most_inside_steps", most);
    RecordProperty("walker_arrived", walkerArrived ? 1 : 0);
    RecordProperty("steps", step - 1);
    EXPECT_TRUE(firstSeen && !(firstX == 8 && firstZ == 7))
        << "the route takes the diagonal past the agent's corner: first waypoint cell " << firstX << "," << firstZ;
    EXPECT_LE(most, kMostInsideSteps) << "the walker stays inside the agent " << most << " steps in a row; closest "
                                      << closest << " m";
    EXPECT_TRUE(walkerArrived) << "the walker has not arrived after " << kMostSteps << " steps";
}

// A back-out holds until the other agent has gone through the last cell of the walk on that agent's route, not
// the cell before its target: that one is off the route when the walk reaches its target through a pushed body.
// The pocket is two cells deep, (5, 9) and (5, 10); its first cell holds a body.
TEST_F(NavCorridorTest, ABackOutEndsWhenTheOtherAgentHasGoneThroughTheLastCellOfTheWalkOnItsRoute)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* navWorld = NavigationService::TryGet();
    ASSERT_NE(navWorld, nullptr);
    auto* gridMap = navWorld->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    for (uint32 z = 0; z < kTestGridDepth; ++z)
        for (uint32 x = 0; x < kTestGridWidth; ++x)
            gridMap->SetCellBlocked(x, z, !IsOpen(Shape::Pocket, x, z) && !(x == 5 && z == 10));
    std::vector<ECS::Entity> agents = CreateLegs({{7.5f, 8.5f, 1.5f, 8.5f}, {6.5f, 8.5f, 14.5f, 8.5f}, {5.5f, 9.5f, 14.5f, 11.5f}},
                                                 false, src.NavMapIndex, src.NavMapGeneration);
    NavigationPathfindingSystem pathSystem;
    pathSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();
    const uint32 passer = AgentIdOf(agents[0]);
    const uint32 yielder = AgentIdOf(agents[1]);
    ASSERT_NE(GetAgentState(agents[0]).PathGeneration, 0u);
    gridMap->ReserveCell(7, 8, passer, Pathfinding::CellStamp::MovingBody, 0.0f, 1.0e6f);
    gridMap->ReserveCell(6, 8, yielder, Pathfinding::CellStamp::MovingBody, 0.0f, 1.0e6f);
    gridMap->ReserveCell(5, 9, AgentIdOf(agents[2]), Pathfinding::CellStamp::MovingBody, 0.0f, 1.0e6f);
    agents[0].GetForWrite<Components::NavigationAgentState>()->StepPosition = Mathematics::WorldPosition{7.5, 0.0, 8.5};
    agents[0].GetForWrite<Components::NavigationAgentState>()->BlockedBy = yielder;
    SetContention(agents[1], 6.5f, 8.5f, passer, 0, 0);
    SetContention(agents[2], 5.5f, 9.5f, 0, 0, 0);
    ClearMakeWay(agents[1]);
    ClearMakeWay(agents[2]);
    ResolveRefusals(*world, *navWorld, kDeltaTime, 0.0f);
    ASSERT_EQ(GetAgentState(agents[1]).MakeWayFor, passer) << "the agent beside the pocket backs out";
    ASSERT_EQ(GetAgentState(agents[1]).MakeWayCell, gridMap->CellIndex(5, 10)) << "past the body, to the pocket's end";
    ASSERT_EQ(GetAgentState(agents[2]).MakeWayFor, passer) << "the body in the pocket is pushed";
    EXPECT_EQ(GetAgentState(agents[1]).MakeWayVia, gridMap->CellIndex(5, 8)) << "the last cell of the walk on the route";
    const float32 until = GetAgentState(agents[1]).MakeWayUntil;
    // The two have moved: the yielder holds in the pocket, the other agent walks west through (5, 8) and out of it.
    agents[1].GetForWrite<Components::NavigationAgentState>()->StepPosition = Mathematics::WorldPosition{5.5, 0.0, 10.5};
    agents[2].GetForWrite<Components::NavigationAgentState>()->StepPosition = Mathematics::WorldPosition{2.5, 0.0, 7.5};
    agents[0].GetForWrite<Components::NavigationAgentState>()->StepPosition = Mathematics::WorldPosition{5.5, 0.0, 8.5};
    ResolveRefusals(*world, *navWorld, kDeltaTime, 0.5f);
    EXPECT_EQ(GetAgentState(agents[1]).MakeWayFor, passer) << "it holds while the other agent stands in (5, 8)";
    agents[0].GetForWrite<Components::NavigationAgentState>()->StepPosition = Mathematics::WorldPosition{4.5, 0.0, 8.5};
    ResolveRefusals(*world, *navWorld, kDeltaTime, 0.6f);
    ASSERT_GT(until, 0.6f);
    EXPECT_EQ(GetAgentState(agents[1]).MakeWayFor, 0u) << "it goes back once the other agent has gone through (5, 8)";
}

// Game code may stamp a cell with an id that no agent has. Such a stamp is not a body: an agent that it refuses
// does not hold at its cell's center (WaitFor), it stands where it was refused.
TEST_F(NavCorridorTest, AWalkerRefusedByAStampOfNoAgentStandsWhereItWasRefused)
{
    constexpr float32 kRadius = 0.45f;
    constexpr uint32 kNoAgentId = 0xFFFFu;
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    // A wall along z=8 with one open cell, (7, 8), which the stamp holds.
    for (uint32 x = 0; x < kTestGridWidth; ++x)
        gridMap->SetCellBlocked(x, 8, x != 7);
    gridMap->ReserveCell(7, 8, kNoAgentId, Pathfinding::CellStamp::MovingBody, 0.0f, 1.0e6f);
    std::vector<ECS::Entity> agents = CreateLegs({{7.5f, 4.5f, 7.5f, 12.5f}}, false, src.NavMapIndex, src.NavMapGeneration);
    ASSERT_NE(AgentIdOf(agents[0]), kNoAgentId);
    agents[0].GetForWrite<Components::NavigationAgent>()->Radius = kRadius;
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    bool refused = false;
    float32 nearestCenterAfterRefusal = 1.0e6f;
    for (int step = 1; step <= 180; ++step) // 3 s
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        const float32 z = PositionOf(SimulatedTransform(agents[0])).z;
        refused = refused || z > 7.75f;
        if (refused)
            nearestCenterAfterRefusal = std::min(nearestCenterAfterRefusal, z - 7.5f);
        EXPECT_EQ(GetAgentState(agents[0]).WaitFor, 0u) << "a hold for a stamp of no agent at step " << step;
    }
    const float32 restZ = PositionOf(SimulatedTransform(agents[0])).z;
    RecordProperty("rest_z", std::to_string(restZ));
    ASSERT_TRUE(refused) << "the walker never reached the edge of its cell";
    EXPECT_GT(nearestCenterAfterRefusal, 0.25f) << "the walker went back toward its cell's center, to z " << restZ;
}

// A walker at the center of (8, 8), refused by a body with no destination in (7, 8) whose disc overlaps its own
// (centers 0.886 m apart, radius sum 0.9 m). Its way out of its cell leads north, away from the body: one resolve
// of the refusals does not hold it (WaitFor 0), it walks that way out.
TEST_F(NavCorridorTest, AWalkerBesideABodyWithNoDestinationIsNotHeldForAWayOutThatLeadsAway)
{
    constexpr float32 kRadius = 0.45f;
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* navWorld = NavigationService::TryGet();
    ASSERT_NE(navWorld, nullptr);
    auto* gridMap = navWorld->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    std::vector<ECS::Entity> agents = CreateLegs({{8.5f, 8.5f, 8.5f, 2.5f}, {7.614f, 8.5f, 7.614f, 8.5f}}, false,
                                                 src.NavMapIndex, src.NavMapGeneration);
    for (ECS::Entity& agent : agents)
        agent.GetForWrite<Components::NavigationAgent>()->Radius = kRadius;
    const uint32 body = AgentIdOf(agents[1]);
    gridMap->ReserveCell(7, 8, body, Pathfinding::CellStamp::StandingBody, 0.0f, 1.0e6f);
    SetContention(agents[0], 8.5f, 8.5f, body, 0, 0);
    SetContention(agents[1], 7.614f, 8.5f, 0, 0, 0);
    ClearMakeWay(agents[0]);
    ClearMakeWay(agents[1]);
    agents[1].GetForWrite<Components::NavigationAgentState>()->HasDestination = false;
    auto* walker = agents[0].GetForWrite<Components::NavigationAgentState>();
    walker->CurrentWaypoint = Mathematics::WorldPosition{8.5, 0.0, 8.5};
    walker->NextWaypoint = Mathematics::WorldPosition{8.5, 0.0, 7.5};
    ResolveRefusals(*world, *navWorld, kDeltaTime, 0.0f);
    EXPECT_EQ(GetAgentState(agents[0]).WaitFor, 0u) << "the walker is held for a body behind its way out";
}

// The same walker and body, with the way out of the walker's cell leading west, into the body's cell: one resolve
// of the refusals holds the walker at its cell's center for the body (WaitFor).
TEST_F(NavCorridorTest, AWalkerBesideABodyWithNoDestinationIsHeldForAWayOutIntoItsCell)
{
    constexpr float32 kRadius = 0.45f;
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* navWorld = NavigationService::TryGet();
    ASSERT_NE(navWorld, nullptr);
    auto* gridMap = navWorld->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    std::vector<ECS::Entity> agents = CreateLegs({{8.5f, 8.5f, 2.5f, 8.5f}, {7.614f, 8.5f, 7.614f, 8.5f}}, false,
                                                 src.NavMapIndex, src.NavMapGeneration);
    for (ECS::Entity& agent : agents)
        agent.GetForWrite<Components::NavigationAgent>()->Radius = kRadius;
    const uint32 body = AgentIdOf(agents[1]);
    gridMap->ReserveCell(7, 8, body, Pathfinding::CellStamp::StandingBody, 0.0f, 1.0e6f);
    SetContention(agents[0], 8.5f, 8.5f, body, 0, 0);
    SetContention(agents[1], 7.614f, 8.5f, 0, 0, 0);
    ClearMakeWay(agents[0]);
    ClearMakeWay(agents[1]);
    agents[1].GetForWrite<Components::NavigationAgentState>()->HasDestination = false;
    auto* walker = agents[0].GetForWrite<Components::NavigationAgentState>();
    walker->CurrentWaypoint = Mathematics::WorldPosition{8.5, 0.0, 8.5};
    walker->NextWaypoint = Mathematics::WorldPosition{7.5, 0.0, 8.5};
    ResolveRefusals(*world, *navWorld, kDeltaTime, 0.0f);
    EXPECT_EQ(GetAgentState(agents[0]).WaitFor, body) << "the walker is not held for the body on its way out";
}

// A body crossing a walker's row is stopped off its cell's center, as a game stops an arrival within its tolerance.
// The walker it refused goes round, past its disc but through none of its cells, and arrives. The hold ends at the
// first solve that goes round.
TEST_F(NavCorridorTest, AWalkerBesideABodyStandingOffItsCellCenterGoesRoundAndArrives)
{
    constexpr float32 kRadius = 0.45f;
    constexpr float32 kStopZ = 8.11f;
    // Steps are simulated at kDeltaTime, not wall time: the walker arrives in about 130 of them, held for at most
    // one retry period (1 s).
    constexpr int kMostSteps = 300;
    constexpr int kPeriodSteps = 60;
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    ECS::Entity body = CreateAgent(8.2f, 5.5f, 8.2f, 12.5f, src.NavMapIndex, src.NavMapGeneration);
    body.GetForWrite<Components::NavigationAgent>()->Radius = kRadius;
    ECS::Entity walker = CreateAgent(4.5f, 8.5f, 10.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    walker.GetForWrite<Components::NavigationAgent>()->Radius = kRadius;
    const uint32 bodyId = AgentIdOf(body);
    bool refusedByBody = false;
    int heldSteps = 0;
    float32 closest = 1.0e6f;
    int step = 0;
    for (; step < kMostSteps && GetAgentState(walker).HasDestination; ++step)
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        if (GetAgentState(body).HasDestination && PositionOf(SimulatedTransform(body)).z >= kStopZ)
            Navigation::ClearDestination(*world, body.GetHandle());
        refusedByBody = refusedByBody || GetAgentState(walker).LastBlockedBy == bodyId;
        heldSteps += GetAgentState(walker).WaitFor == bodyId ? 1 : 0;
        const Mathematics::Vector3 walkerNow = PositionOf(SimulatedTransform(walker));
        const Mathematics::Vector3 bodyNow = PositionOf(SimulatedTransform(body));
        closest = std::min(closest, std::hypot(walkerNow.x - bodyNow.x, walkerNow.z - bodyNow.z));
    }
    const Mathematics::Vector3 bodyAt = PositionOf(SimulatedTransform(body));
    const Mathematics::Vector3 wayOut = GetAgentState(walker).NextWaypoint - Mathematics::WorldPosition{};
    uint32 bodyX = 0;
    uint32 bodyZ = 0;
    ASSERT_TRUE(gridMap->LocalToCell(bodyAt, bodyX, bodyZ));
    RecordProperty("body_at", std::to_string(bodyAt.x) + "," + std::to_string(bodyAt.z));
    RecordProperty("refused_by_body", refusedByBody ? 1 : 0);
    RecordProperty("held_steps", heldSteps);
    RecordProperty("steps", step);
    RecordProperty("closest_center_distance", std::to_string(closest));
    ASSERT_FALSE(GetAgentState(body).HasDestination) << "setup: the body was not stopped";
    ASSERT_TRUE(bodyX == 8 && bodyZ == 8) << "setup: the body rests in cell " << bodyX << "," << bodyZ << ", not 8,8";
    ASSERT_TRUE(refusedByBody) << "setup: the body never refused the walker";
    EXPECT_FALSE(GetAgentState(walker).HasDestination)
        << "the walker has not arrived after " << kMostSteps << " steps; steps held for the body " << heldSteps
        << ", its next waypoint " << wayOut.x << "," << wayOut.z << ", the body at " << bodyAt.x << "," << bodyAt.z;
    EXPECT_LE(heldSteps, kPeriodSteps) << "the walker is held for the body for " << heldSteps << " steps";
}

// A walker whose way out enters a footprint cell of a body wider than half a cell, but not the body's own cell, is
// held: the footprint cells refuse a step as the body's own cell does.
TEST_F(NavCorridorTest, AWayOutIntoAFootprintCellOfAWideBodyHoldsTheWalker)
{
    EXPECT_TRUE(HeldAfterOneResolve({7, 8, 8, 8, 9.4f, 8.5f, 0.7f, 8, 10, 7, 9}));
}

// A diagonal way out that only touches the corner of the body's cell holds the walker: the path solver refuses a
// diagonal step past a standing body's corner, so a touch of the body's cell counts.
TEST_F(NavCorridorTest, AWayOutThatTouchesTheCornerOfTheBodysCellHoldsTheWalker)
{
    EXPECT_TRUE(HeldAfterOneResolve({7, 8, 8, 9, 8.6f, 8.4f, 0.45f, 8, 8, 8, 8}));
}

// The same corner touch on a grid of 0.7 m cells, whose borders float does not hold exactly, holds the walker.
TEST_F(NavCorridorTest, AWayOutThatTouchesTheCornerOfTheBodysCellHoldsTheWalkerAtACellSizeFloatCannotHold)
{
    EXPECT_TRUE(HeldAfterOneResolve({7, 8, 8, 9, 8.6f, 8.4f, 0.45f, 8, 8, 8, 8, 0.7f}));
}

// A way out on 0.7 m cells is held by a body in the way out's cell.
TEST_F(NavCorridorTest, AWayOutIntoTheBodysCellHoldsTheWalkerAtACellSizeFloatCannotHold)
{
    EXPECT_TRUE(HeldAfterOneResolve({8, 7, 7, 8, 7.5f, 8.5f, 0.45f, 7, 7, 8, 8, 0.7f}));
}

// A way out on 0.7 m cells that passes the body's cell half a cell off its border does not hold the walker, though
// the body's disc lies within the two radii of the way out: the way out does not touch a cell the body stamps.
TEST_F(NavCorridorTest, AWayOutThatPassesTheBodysCellAtAClearDistanceDoesNotHoldTheWalkerAtACellSizeFloatCannotHold)
{
    EXPECT_FALSE(HeldAfterOneResolve({7, 8, 8, 9, 9.05f, 8.95f, 0.45f, 9, 9, 8, 8, 0.7f}));
}

// A body within the two radii of the way out, whose cell begins past the way out's end, does not hold the walker:
// the way out is the segment to its waypoint, not the ray beyond it.
TEST_F(NavCorridorTest, ABodyWhoseCellLiesBeyondTheEndOfTheWayOutDoesNotHoldTheWalker)
{
    EXPECT_FALSE(HeldAfterOneResolve({7, 8, 8, 8, 9.2f, 8.4f, 0.45f, 9, 9, 8, 8}));
}

// A way out that ends 0.03 cells before the body's cell does not hold the walker, though the body's disc lies within
// the two radii of its end: the touch width stays a small share of the cell.
TEST_F(NavCorridorTest, AWayOutThatEndsJustBeforeTheBodysCellDoesNotHoldTheWalker)
{
    EXPECT_FALSE(HeldAfterOneResolve({7, 8, 8, 8, 9.2f, 8.4f, 0.45f, 9, 9, 8, 8, kTestCellSize, 0.47f}));
}

// A way out into the corner cell of a wide body's footprint that passes beyond the two radii of the body does not
// hold the walker: the discs cannot overlap there, so a hold needs both the disc and the cells.
TEST_F(NavCorridorTest, AWayOutIntoAWideBodysFootprintBeyondTheTwoRadiiDoesNotHoldTheWalker)
{
    EXPECT_FALSE(HeldAfterOneResolve({7, 9, 8, 9, 9.5f, 8.5f, 0.7f, 8, 10, 7, 9}));
}

// A walker held for a body is released in the pass where the body stands off its way out's cells (its disc still
// within the two radii), and held again in the pass where the body stands in the way out's cell once more.
TEST_F(NavCorridorTest, AWalkerIsReleasedWhenTheBodyMovesOffItsWayOutAndHeldAgainWhenItComesBack)
{
    constexpr float32 kRadius = 0.45f;
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* navWorld = NavigationService::TryGet();
    ASSERT_NE(navWorld, nullptr);
    auto* gridMap = navWorld->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    std::vector<ECS::Entity> agents = CreateLegs({{8.5f, 8.5f, 2.5f, 8.5f}, {7.614f, 8.5f, 7.614f, 8.5f}}, false,
                                                 src.NavMapIndex, src.NavMapGeneration);
    for (ECS::Entity& agent : agents)
        agent.GetForWrite<Components::NavigationAgent>()->Radius = kRadius;
    const uint32 body = AgentIdOf(agents[1]);
    const Mathematics::Vector3 walkerAt{8.5f, 0.0f, 8.5f};
    const Mathematics::Vector3 wayOut{7.5f, 0.0f, 8.5f};
    agents[1].GetForWrite<Components::NavigationAgent>()->GridBody = Components::NavigationGridBody::HoldsPlace;
    ClearMakeWay(agents[0]);
    ClearMakeWay(agents[1]);
    StandBodyAt(*gridMap, agents[1], 7.614f, 8.5f, 7, 8);
    RefuseWalker(agents[0], body, walkerAt, wayOut);
    ResolveRefusals(*world, *navWorld, kDeltaTime, 0.0f);
    EXPECT_EQ(GetAgentState(agents[0]).WaitFor, body) << "the walker is not held for the body in its way out's cell";
    StandBodyAt(*gridMap, agents[1], 7.614f, 9.3f, 7, 9);
    RefuseWalker(agents[0], body, walkerAt, wayOut);
    ResolveRefusals(*world, *navWorld, kDeltaTime, kDeltaTime);
    EXPECT_EQ(GetAgentState(agents[0]).WaitFor, 0u) << "the walker is held for a body off its way out's cells";
    StandBodyAt(*gridMap, agents[1], 7.614f, 8.6f, 7, 8);
    RefuseWalker(agents[0], body, walkerAt, wayOut);
    ResolveRefusals(*world, *navWorld, kDeltaTime, 2.0f * kDeltaTime);
    EXPECT_EQ(GetAgentState(agents[0]).WaitFor, body) << "the walker is not held when the body comes back";
}

// A dead end whose only way holds an agent that holds its place: the walker it refuses holds (WaitFor) and walks
// back to its cell's center from the step of the refusal on. It does not stand a step with the two discs
// overlapping, and it does not walk toward the body again when it solves its path again.
TEST_F(NavCorridorTest, AWalkerHeldByAnAgentWithNoDestinationInADeadEndNeitherStandsInItNorWalksBackToIt)
{
    constexpr float32 kRadius = 0.45f;
    constexpr float32 kRestStep = 0.01f;
    constexpr float32 kCloserMeters = 0.001f;
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    // A dead end of two cells, (7, 8) and (7, 9), behind a wall along z=8; the row z=10 is closed.
    for (uint32 x = 0; x < kTestGridWidth; ++x)
    {
        gridMap->SetCellBlocked(x, 8, x != 7);
        gridMap->SetCellBlocked(x, 9, x != 7);
        gridMap->SetCellBlocked(x, 10, true);
    }
    std::vector<ECS::Entity> agents =
        CreateLegs({{7.5f, 4.5f, 7.5f, 9.5f}, {7.5f, 8.5f, 7.5f, 8.5f}}, false, src.NavMapIndex, src.NavMapGeneration);
    for (ECS::Entity& agent : agents)
        agent.GetForWrite<Components::NavigationAgent>()->Radius = kRadius;
    auto* standing = agents[1].GetForWrite<Components::NavigationAgentState>();
    standing->HasDestination = false;
    standing->PathDirty = false;
    agents[1].GetForWrite<Components::NavigationAgent>()->GridBody = Components::NavigationGridBody::HoldsPlace;
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    Mathematics::Vector3 was = PositionOf(SimulatedTransform(agents[0]));
    float32 apartBefore = 1.0e6f;
    int refusedAt = 0;
    bool walkedBack = false;
    float32 closestAtRest = 1.0e6f;
    int closerAgainAt = 0;
    for (int step = 1; step <= 240; ++step) // 4 s: three solves after the refusal
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        const Mathematics::Vector3 at = PositionOf(SimulatedTransform(agents[0]));
        const Mathematics::Vector3 standsAt = PositionOf(SimulatedTransform(agents[1]));
        const float32 apart = std::hypot(at.x - standsAt.x, at.z - standsAt.z);
        if (refusedAt == 0 && GetAgentState(agents[0]).WaitFor != 0)
            refusedAt = step;
        if (refusedAt != 0)
        {
            if (std::hypot(at.x - was.x, at.z - was.z) <= kRestStep)
                closestAtRest = std::min(closestAtRest, apart);
            if (walkedBack && closerAgainAt == 0 && apart < apartBefore - kCloserMeters)
                closerAgainAt = step;
            walkedBack = walkedBack || apart > apartBefore;
        }
        was = at;
        apartBefore = apart;
    }
    RecordProperty("refused_at", refusedAt);
    RecordProperty("closest_at_rest", std::to_string(closestAtRest));
    RecordProperty("closer_again_at", closerAgainAt);
    ASSERT_NE(refusedAt, 0) << "the walker was never held";
    EXPECT_GE(closestAtRest, 2.0f * kRadius) << "from the refusal on, the walker stood with the centers "
                                             << closestAtRest << " m apart";
    EXPECT_EQ(closerAgainAt, 0) << "the walker walked toward the body again at step " << closerAgainAt;
}

// A walker held by an agent that holds its place in a one-cell passage gets a new order: the order ends the hold
// (WaitFor and LastBlockedBy are 0) before any system runs again.
TEST_F(NavCorridorTest, ANewOrderEndsTheHoldOfAWalker)
{
    constexpr float32 kRadius = 0.45f;
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    for (uint32 x = 0; x < kTestGridWidth; ++x)
        gridMap->SetCellBlocked(x, 8, x != 7);
    std::vector<ECS::Entity> agents =
        CreateLegs({{7.5f, 4.5f, 7.5f, 12.5f}, {7.5f, 8.5f, 7.5f, 8.5f}}, false, src.NavMapIndex, src.NavMapGeneration);
    for (ECS::Entity& agent : agents)
        agent.GetForWrite<Components::NavigationAgent>()->Radius = kRadius;
    auto* standing = agents[1].GetForWrite<Components::NavigationAgentState>();
    standing->HasDestination = false;
    standing->PathDirty = false;
    agents[1].GetForWrite<Components::NavigationAgent>()->GridBody = Components::NavigationGridBody::HoldsPlace;
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    for (int step = 1; step <= 180 && GetAgentState(agents[0]).WaitFor == 0; ++step) // 3 s
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
    }
    ASSERT_EQ(GetAgentState(agents[0]).WaitFor, AgentIdOf(agents[1])) << "setup: the walker is never held";
    ASSERT_TRUE(Navigation::SetDestination(*world, agents[0].GetHandle(), Mathematics::WorldPosition{7.5, 0.0, 2.5}));
    EXPECT_EQ(GetAgentState(agents[0]).WaitFor, 0u) << "the new order keeps the hold";
    EXPECT_EQ(GetAgentState(agents[0]).LastBlockedBy, 0u) << "the new order keeps the last blocker";
}

// A load in the middle of a hold (ClearMakeWay: WaitFor and LastBlockedBy at their defaults) in a one-cell passage
// that holds an agent that holds its place: the walker is held again and never rests with the discs overlapping.
TEST_F(NavCorridorTest, AfterALoadInTheMiddleOfAHoldTheWalkerIsHeldAgainAndDoesNotRestInsideTheBody)
{
    constexpr float32 kRadius = 0.45f;
    constexpr float32 kRestStep = 0.01f;
    // Steps the walker holds before the load.
    constexpr int kHeldSteps = 30;
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    for (uint32 x = 0; x < kTestGridWidth; ++x)
        gridMap->SetCellBlocked(x, 8, x != 7);
    std::vector<ECS::Entity> agents =
        CreateLegs({{7.5f, 4.5f, 7.5f, 12.5f}, {7.5f, 8.5f, 7.5f, 8.5f}}, false, src.NavMapIndex, src.NavMapGeneration);
    for (ECS::Entity& agent : agents)
        agent.GetForWrite<Components::NavigationAgent>()->Radius = kRadius;
    auto* standing = agents[1].GetForWrite<Components::NavigationAgentState>();
    standing->HasDestination = false;
    standing->PathDirty = false;
    agents[1].GetForWrite<Components::NavigationAgent>()->GridBody = Components::NavigationGridBody::HoldsPlace;
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    Mathematics::Vector3 was = PositionOf(SimulatedTransform(agents[0]));
    int heldAt = 0;
    int loadedAt = 0;
    int heldAgainAt = 0;
    float32 closestAtRestAfterLoad = 1.0e6f;
    for (int step = 1; step <= 240; ++step) // 4 s
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        const Mathematics::Vector3 at = PositionOf(SimulatedTransform(agents[0]));
        const Mathematics::Vector3 standsAt = PositionOf(SimulatedTransform(agents[1]));
        const uint32 waitFor = GetAgentState(agents[0]).WaitFor;
        if (heldAt == 0 && waitFor != 0)
            heldAt = step;
        if (loadedAt != 0 && heldAgainAt == 0 && waitFor != 0)
            heldAgainAt = step;
        if (loadedAt != 0 && std::hypot(at.x - was.x, at.z - was.z) <= kRestStep)
            closestAtRestAfterLoad = std::min(closestAtRestAfterLoad, std::hypot(at.x - standsAt.x, at.z - standsAt.z));
        if (heldAt != 0 && loadedAt == 0 && step == heldAt + kHeldSteps)
        {
            ClearMakeWay(agents[0]);
            loadedAt = step;
        }
        was = at;
    }
    RecordProperty("held_at", heldAt);
    RecordProperty("loaded_at", loadedAt);
    RecordProperty("held_again_at", heldAgainAt);
    RecordProperty("closest_at_rest_after_load", std::to_string(closestAtRestAfterLoad));
    ASSERT_NE(loadedAt, 0) << "setup: the walker is never held, so no load";
    EXPECT_NE(heldAgainAt, 0) << "the walker is not held again after the load at step " << loadedAt;
    EXPECT_GE(closestAtRestAfterLoad, 2.0f * kRadius)
        << "after the load, the walker stood with the centers " << closestAtRestAfterLoad << " m apart";
}

// A back-out holds 2 s and twice its walk's time: longer than the three retry periods an arriving agent waits
// for a body in its destination cell. The agent waits until that make-way ends, and arrives in its cell.
TEST_F(NavCorridorTest, AnAgentWhoseDestinationCellHoldsABackOutArrivesWhenTheBackOutEnds)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    for (uint32 z = 0; z < kTestGridDepth; ++z)
        gridMap->SetCellBlocked(12, z, true);
    // The agent made way for: its order Failed behind the wall, so it stands with a destination and never comes
    // through the via cell.
    std::vector<ECS::Entity> agents = CreateLegs({{2.5f, 2.5f, 14.5f, 2.5f}, {8.5f, 8.5f, 8.5f, 13.5f}, {5.5f, 8.5f, 8.5f, 8.5f}},
                                                 false, src.NavMapIndex, src.NavMapGeneration);
    NavigationPathfindingSystem pathSystem;
    pathSystem.Update(*world, kDeltaTime);
    world->ProcessCommands();
    // The holder backs out for that agent and holds at the end of a walk of six cells.
    const float32 holdUntil = 2.0f + 2.0f * 6.0f * gridMap->GetSettings().CellSize / GetAgent(agents[1]).Speed;
    SetContention(agents[1], 8.5f, 8.5f, 0, AgentIdOf(agents[0]), gridMap->CellIndex(8, 8));
    agents[1].GetForWrite<Components::NavigationAgentState>()->MakeWayVia = gridMap->CellIndex(9, 8);
    agents[1].GetForWrite<Components::NavigationAgentState>()->MakeWayUntil = holdUntil;
    NavigationMovementSystem moveSystem;
    int frames = 0;
    for (; frames < 600 && GetAgentState(agents[2]).HasDestination; ++frames) // 10 s
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
    }
    RecordProperty("frames", frames);
    ASSERT_EQ(GetAgentState(agents[0]).Status, Pathfinding::PathStatus::Failed);
    ASSERT_TRUE(GetAgentState(agents[0]).HasDestination);
    EXPECT_GT(static_cast<float32>(frames) * kDeltaTime, holdUntil) << "it waited for the back-out to end";
    ExpectStandsAt(agents[2], 8.5f, 8.5f);
}

// A new yielder does not pick the cell that an earlier yielder still walks to, though the cell holds no
// body yet: (7, 7) is the nearest aside cell of the cycle at the door and the earlier yielder's cell.
TEST_F(NavSystemIntegrationTest, ResolvingRefusalsSendsANewYielderOffTheCellOfAYielderThatWalksToIt)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* navWorld = NavigationService::TryGet();
    ASSERT_NE(navWorld, nullptr);
    auto* gridMap = navWorld->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    for (uint32 z = 0; z < kTestGridDepth; ++z)
        if (z != 8)
            gridMap->SetCellBlocked(8, z, true);
    auto left = CreateAgent(7.5f, 8.5f, 14.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    auto right = CreateAgent(8.5f, 8.5f, 1.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    auto passer = CreateAgent(2.5f, 2.5f, 14.5f, 2.5f, src.NavMapIndex, src.NavMapGeneration);
    auto earlier = CreateAgent(5.5f, 5.5f, 5.5f, 5.5f, src.NavMapIndex, src.NavMapGeneration);
    const uint32 taken = gridMap->CellIndex(7, 7);
    SetContention(left, 7.5f, 8.5f, AgentIdOf(right), 0, 0);
    SetContention(right, 8.5f, 8.5f, AgentIdOf(left), 0, 0);
    SetContention(passer, 2.5f, 2.5f, 0, 0, 0);
    SetContention(earlier, 5.5f, 5.5f, 0, AgentIdOf(passer), taken);
    ResolveRefusals(*world, *navWorld, kDeltaTime, 0.0f);
    const Components::NavigationAgentState leftState = GetAgentState(left);
    const Components::NavigationAgentState rightState = GetAgentState(right);
    ASSERT_NE(leftState.MakeWayFor + rightState.MakeWayFor, 0u) << "the cycle at the door must make one agent make way";
    EXPECT_NE(leftState.MakeWayFor != 0 ? leftState.MakeWayCell : rightState.MakeWayCell, taken);
    EXPECT_EQ(GetAgentState(earlier).MakeWayCell, taken) << "the earlier yielder keeps its cell";
}

// A script that moves an agent while it makes way puts it beyond a wall from its aside cell. The agent
// must not walk through the wall back to that cell.
TEST_F(NavSystemIntegrationTest, AnAgentMovedWhileItMakesWayDoesNotWalkThroughAWall)
{
    RunAMakeWayMovedBehindTheWall(false);
}

TEST_F(NavSystemIntegrationTest, AnAgentMovedAfterItReachedItsViaCellDoesNotWalkThroughAWallToItsAsideCell)
{
    RunAMakeWayMovedBehindTheWall(true);
}

void NavSystemIntegrationTest::RunAMakeWayMovedBehindTheWall(bool secondLeg)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    for (uint32 z = 0; z < kTestGridDepth; ++z)
        if (z != 8)
            gridMap->SetCellBlocked(8, z, true);
    std::vector<ECS::Entity> agents = {CreateAgent(1.5f, 8.5f, 14.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration),
                                       CreateAgent(14.5f, 8.5f, 1.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration)};
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    ECS::Entity* yielder = nullptr;
    for (int i = 0; i < 600 && !yielder; ++i) // 10 s; the door makes one agent make way within the first seconds
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        for (ECS::Entity& agent : agents)
        {
            const Components::NavigationAgentState& state = GetAgentState(agent);
            if (state.MakeWayFor != 0 && (!secondLeg || state.MakeWayStage != Components::NavigationMakeWayStage::ToViaCell))
                yielder = &agent;
        }
    }
    ASSERT_NE(yielder, nullptr) << "the door must make an agent make way";
    const bool west = PositionOf(SimulatedTransform(*yielder)).x < 8.0f;
    // Beside the wall cell (8, 7), on its far side from the yielder's cell and every aside cell; on the
    // second leg level with the aside cell, so that the straight line to it crosses the wall.
    Mathematics::WorldPosition moved{west ? 9.3 : 6.7, 0.0, 7.3};
    if (secondLeg)
    {
        uint32 asideX = 0, asideZ = 0;
        gridMap->CellFromIndex(GetAgentState(*yielder).MakeWayCell, asideX, asideZ);
        const Mathematics::Vector3 aside = gridMap->CellCenter(asideX, asideZ);
        moved.Z = gridMap->GetSettings().ToWorld(aside).Z;
        ASSERT_FALSE(gridMap->IsSegmentClear(gridMap->GetSettings().ToLocal(moved), aside, 0.0f))
            << "the straight line to the aside cell must cross the wall";
    }
    yielder->GetForWrite<Components::Transform>()->Position = moved;
    int framesInAWall = 0;
    for (int i = 0; i < 180; ++i) // 3 s: longer than the make-way hold
    {
        pathSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        moveSystem.Update(*world, kDeltaTime);
        world->ProcessCommands();
        uint32 x = 0, z = 0;
        ASSERT_TRUE(gridMap->LocalToCell(gridMap->GetSettings().ToLocal(GetAgentState(*yielder).StepPosition), x, z));
        framesInAWall += gridMap->IsCellBlocked(x, z) ? 1 : 0;
    }
    EXPECT_EQ(framesInAWall, 0) << "frames the moved agent stood in a wall cell";
}

namespace
{

// A walker as a scene load adds it: its components with their authored values in one create, no
// runtime state written by hand. A test orders it through Navigation::SetDestination.
ECS::Entity AddWalkerAsASceneLoadDoes(ECS::World& world, float32 x, float32 z)
{
    Components::NavigationAgent agent{};
    agent.Acceleration = 100.0f;
    agent.StoppingDistance = 0.3f;
    agent.Radius = 0.25f;
    Components::Transform transform{};
    transform.Position = Mathematics::WorldPosition{x, 0.0, z};
    Components::WorldTransform worldTransform{};
    worldTransform.Position = transform.Position;
    ECS::Entity walker = world.Create(agent, transform, worldTransform);
    world.ProcessCommands();
    return walker;
}

// One simulation step of the path and movement systems.
void StepNavigation(ECS::World& world, NavigationPathfindingSystem& pathSystem, NavigationMovementSystem& moveSystem)
{
    pathSystem.Update(world, kDeltaTime);
    world.ProcessCommands();
    moveSystem.Update(world, kDeltaTime);
    world.ProcessCommands();
}

} // namespace

// Two walkers that a scene load adds meet head-on at a one-cell door. Navigation gives each an id of its
// own: each stamps its cell under its id, and one makes way for the other. Both arrive. The left walker
// is the first entity of the world, so it holds slot 0.
TEST_F(NavSystemIntegrationTest, WalkersThatASceneLoadAddsStampTheirCellsUnderIdsOfTheirOwnAndOneMakesWayAtADoor)
{
    ECS::Entity left = AddWalkerAsASceneLoadDoes(*world, 1.5f, 8.5f);
    ASSERT_EQ(left.GetHandle().Index, 0u) << "setup: the left walker does not hold slot 0";
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    for (uint32 z = 0; z < kTestGridDepth; ++z)
        if (z != 8)
            gridMap->SetCellBlocked(8, z, true);
    ECS::Entity right = AddWalkerAsASceneLoadDoes(*world, 14.5f, 8.5f);
    ASSERT_TRUE(Navigation::SetDestination(*world, left.GetHandle(), Mathematics::WorldPosition{14.5, 0.0, 8.5}));
    ASSERT_TRUE(Navigation::SetDestination(*world, right.GetHandle(), Mathematics::WorldPosition{1.5, 0.0, 8.5}));
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    for (int i = 0; i < 10 && (GetAgentState(left).CellReservationOwner == 0 ||
                               GetAgentState(right).CellReservationOwner == 0); ++i)
        StepNavigation(*world, pathSystem, moveSystem);
    const uint32 leftId = GetAgentState(left).CellReservationOwner;
    const uint32 rightId = GetAgentState(right).CellReservationOwner;
    ASSERT_NE(leftId, 0u) << "the left walker stamps no cell";
    ASSERT_NE(rightId, 0u) << "the right walker stamps no cell";
    ASSERT_NE(leftId, rightId) << "the two walkers stamp their cells under one id";
    uint32 x = 0, z = 0;
    ASSERT_TRUE(gridMap->LocalToCell(PositionOf(SimulatedTransform(left)), x, z));
    EXPECT_EQ(gridMap->GetCellReservation(x, z).AgentId, leftId) << "the left walker's cell holds its stamp";
    ASSERT_TRUE(gridMap->LocalToCell(PositionOf(SimulatedTransform(right)), x, z));
    EXPECT_EQ(gridMap->GetCellReservation(x, z).AgentId, rightId) << "the right walker's cell holds its stamp";

    bool madeWay = false;
    int sharedFrames = 0;
    // 30 s; the free walk is about 4 s.
    for (int i = 0; i < 1800 && (GetAgentState(left).HasDestination || GetAgentState(right).HasDestination); ++i)
    {
        StepNavigation(*world, pathSystem, moveSystem);
        madeWay = madeWay || GetAgentState(left).MakeWayFor != 0 || GetAgentState(right).MakeWayFor != 0;
        uint32 leftX = 0, leftZ = 0, rightX = 0, rightZ = 0;
        ASSERT_TRUE(gridMap->LocalToCell(PositionOf(SimulatedTransform(left)), leftX, leftZ));
        ASSERT_TRUE(gridMap->LocalToCell(PositionOf(SimulatedTransform(right)), rightX, rightZ));
        sharedFrames += leftX == rightX && leftZ == rightZ ? 1 : 0;
    }
    EXPECT_TRUE(madeWay) << "neither walker made way for the other at the door";
    EXPECT_EQ(sharedFrames, 0) << "frames in which the two walkers share a cell";
    EXPECT_FALSE(GetAgentState(left).HasDestination) << "the left walker did not arrive in 30 s";
    EXPECT_FALSE(GetAgentState(right).HasDestination) << "the right walker did not arrive in 30 s";
    ExpectStandsAt(left, 14.5f, 8.5f);
    ExpectStandsAt(right, 1.5f, 8.5f);
}

void NavSystemIntegrationTest::RunHeadOnThroughACorridorBetweenRooms(float32 leftDestX, float32 rightDestX)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    for (uint32 z = 0; z < kTestGridDepth; ++z)
        for (uint32 x = 4; x <= 11; ++x)
            gridMap->SetCellBlocked(x, z, z != 8);
    ECS::Entity left = AddWalkerAsASceneLoadDoes(*world, 4.5f, 8.5f);
    ECS::Entity right = AddWalkerAsASceneLoadDoes(*world, 11.5f, 8.5f);
    ASSERT_TRUE(Navigation::SetDestination(*world, left.GetHandle(), Mathematics::WorldPosition{leftDestX, 0.0, 8.5}));
    ASSERT_TRUE(Navigation::SetDestination(*world, right.GetHandle(), Mathematics::WorldPosition{rightDestX, 0.0, 8.5}));
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    bool madeWay = false;
    int sharedFrames = 0;
    int steps = 0;
    // 30 s; the free walk is about 3 s.
    for (; steps < 1800 && (GetAgentState(left).HasDestination || GetAgentState(right).HasDestination); ++steps)
    {
        StepNavigation(*world, pathSystem, moveSystem);
        madeWay = madeWay || GetAgentState(left).MakeWayFor != 0 || GetAgentState(right).MakeWayFor != 0;
        uint32 leftX = 0, leftZ = 0, rightX = 0, rightZ = 0;
        ASSERT_TRUE(gridMap->LocalToCell(PositionOf(SimulatedTransform(left)), leftX, leftZ));
        ASSERT_TRUE(gridMap->LocalToCell(PositionOf(SimulatedTransform(right)), rightX, rightZ));
        sharedFrames += leftX == rightX && leftZ == rightZ ? 1 : 0;
    }
    RecordProperty("steps", steps);
    RecordProperty("made_way", madeWay ? 1 : 0);
    RecordProperty("frames_with_a_shared_cell", sharedFrames);
    const Components::NavigationAgentState leftState = GetAgentState(left);
    const Components::NavigationAgentState rightState = GetAgentState(right);
    EXPECT_TRUE(madeWay) << "neither walker made way in the corridor; the left walker waits for " << leftState.WaitFor
                         << ", the right walker for " << rightState.WaitFor;
    EXPECT_EQ(sharedFrames, 0) << "frames in which the two walkers share a cell";
    EXPECT_FALSE(leftState.HasDestination) << "the left walker did not arrive in 30 s; it stands at x="
                                           << SimulatedTransform(left).GetPosition().X;
    EXPECT_FALSE(rightState.HasDestination) << "the right walker did not arrive in 30 s; it stands at x="
                                            << SimulatedTransform(right).GetPosition().X;
    ExpectStandsAt(left, leftDestX, 8.5f);
    ExpectStandsAt(right, rightDestX, 8.5f);
}

// Two walkers at the two end cells of a corridor one cell wide between two rooms, each ordered to the other's
// cell, meet head-on. One backs out into its room and makes way. Both arrive.
TEST_F(NavSystemIntegrationTest, WalkersOrderedToTheEndCellsOfACorridorBetweenRoomsMakeWayAndBothArrive)
{
    RunHeadOnThroughACorridorBetweenRooms(11.5f, 4.5f);
}

// The same corridor with each walker ordered one cell into the far room.
TEST_F(NavSystemIntegrationTest, WalkersOrderedIntoTheRoomsBeyondACorridorMakeWayAndBothArrive)
{
    RunHeadOnThroughACorridorBetweenRooms(12.5f, 3.5f);
}

// The same corridor with each walker ordered three cells into the far room.
TEST_F(NavSystemIntegrationTest, WalkersOrderedDeepIntoTheRoomsBeyondACorridorMakeWayAndBothArrive)
{
    RunHeadOnThroughACorridorBetweenRooms(14.5f, 1.5f);
}

// A walker that a scene load adds after another walker was destroyed stamps its cell under an id that no
// live walker holds; the destroyed walker's cell is free and the live walker keeps its stamp.
TEST_F(NavSystemIntegrationTest, AWalkerAddedAfterAnotherIsDestroyedStampsUnderAnIdThatNoLiveWalkerHolds)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    ECS::Entity destroyed = AddWalkerAsASceneLoadDoes(*world, 2.5f, 2.5f);
    ECS::Entity kept = AddWalkerAsASceneLoadDoes(*world, 5.5f, 5.5f);
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    StepNavigation(*world, pathSystem, moveSystem);
    const uint32 keptId = GetAgentState(kept).CellReservationOwner;
    ASSERT_NE(keptId, 0u) << "setup: the kept walker stamps no cell";
    ASSERT_NE(GetAgentState(destroyed).CellReservationOwner, 0u) << "setup: the destroyed walker stamps no cell";

    destroyed.Destroy();
    world->ProcessCommands();
    EXPECT_EQ(gridMap->GetCellReservation(2, 2).AgentId, 0u) << "the destroyed walker's cell stays stamped";
    ECS::Entity added = AddWalkerAsASceneLoadDoes(*world, 10.5f, 10.5f);
    StepNavigation(*world, pathSystem, moveSystem);
    const uint32 addedId = GetAgentState(added).CellReservationOwner;
    EXPECT_NE(addedId, 0u) << "the added walker stamps no cell";
    EXPECT_NE(addedId, keptId) << "the added walker stamps under the id of a live walker";
    EXPECT_EQ(gridMap->GetCellReservation(10, 10).AgentId, addedId) << "the added walker's cell holds its stamp";
    EXPECT_EQ(gridMap->GetCellReservation(5, 5).AgentId, keptId) << "the live walker's cell holds its stamp";
}

// Play ends with a restore of the snapshot taken when it started. After the restore and the new bake, each
// walker stamps its cell under the id it had before, and the two ids differ.
TEST_F(NavSystemIntegrationTest, AfterAWorldSnapshotRestoreEachWalkerStampsUnderTheIdItHadBefore)
{
    auto gridEntity = CreateGridSource();
    ECS::Entity first = AddWalkerAsASceneLoadDoes(*world, 2.5f, 2.5f);
    ECS::Entity second = AddWalkerAsASceneLoadDoes(*world, 5.5f, 5.5f);
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    StepNavigation(*world, pathSystem, moveSystem);
    const uint32 firstId = GetAgentState(first).CellReservationOwner;
    const uint32 secondId = GetAgentState(second).CellReservationOwner;
    ASSERT_NE(firstId, 0u) << "setup: the first walker stamps no cell";
    ASSERT_NE(secondId, 0u) << "setup: the second walker stamps no cell";
    ASSERT_NE(firstId, secondId) << "setup: the two walkers stamp under one id";

    const auto snapshot = world->SerializeWorld();
    world->DeserializeWorld(snapshot);
    world->ProcessCommands();
    Testing::BakeSurfaces(*world);
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr) << "the restored surface did not bake again";
    StepNavigation(*world, pathSystem, moveSystem);
    EXPECT_EQ(gridMap->GetCellReservation(2, 2).AgentId, firstId) << "the first walker's id after the restore";
    EXPECT_EQ(gridMap->GetCellReservation(5, 5).AgentId, secondId) << "the second walker's id after the restore";
}

NavCorridorTest::NoOrderOutcome NavCorridorTest::RunPastWalkersWithNoOrder(const NoOrderCase& noOrderCase)
{
    NoOrderOutcome outcome;
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    EXPECT_NE(gridMap, nullptr);
    if (!gridMap)
        return outcome;
    for (uint32 z = 0; z < kTestGridDepth; ++z)
        for (uint32 x = 0; x < kTestGridWidth; ++x)
            gridMap->SetCellBlocked(x, z, !noOrderCase.IsOpen(x, z));
    std::vector<Leg> legs{noOrderCase.Walker};
    legs.insert(legs.end(), noOrderCase.Standers.begin(), noOrderCase.Standers.end());
    std::vector<ECS::Entity> agents = CreateLegs(legs, false, src.NavMapIndex, src.NavMapGeneration);
    for (ECS::Entity& agent : agents)
        agent.GetForWrite<Components::NavigationAgent>()->Radius = noOrderCase.Radius;
    agents[0].GetForWrite<Components::NavigationAgent>()->GridBody = noOrderCase.WalkerGridBody;
    for (std::size_t a = 1; a < agents.size(); ++a)
    {
        agents[a].GetForWrite<Components::NavigationAgent>()->GridBody = noOrderCase.GridBody;
        auto* state = agents[a].GetForWrite<Components::NavigationAgentState>();
        state->HasDestination = false;
        state->PathDirty = false;
        state->Status = noOrderCase.Arrived ? Pathfinding::PathStatus::Complete : Pathfinding::PathStatus::Invalid;
    }
    const Navigation::AgentState standing = noOrderCase.Arrived ? Navigation::AgentState::Arrived : Navigation::AgentState::Idle;
    std::vector<uint32> wasFor(agents.size(), 0);
    std::vector<uint32> cells(agents.size(), 0);
    float32 standerRetryTime = 0.0f;
    uint32 walkerPath = 0;
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    int settledSteps = 0;
    for (int step = 1; step <= 1800 && settledSteps < 60; ++step) // 30 s
    {
        StepNavigation(*world, pathSystem, moveSystem);
        bool settled = !GetAgentState(agents[0]).HasDestination;
        bool shared = false;
        bool inWall = false;
        bool forbidden = false;
        for (std::size_t a = 0; a < agents.size(); ++a)
        {
            uint32 x = 0;
            uint32 z = 0;
            const bool onGrid = gridMap->LocalToCell(PositionOf(SimulatedTransform(agents[a])), x, z);
            cells[a] = onGrid ? gridMap->CellIndex(x, z) : kTestGridWidth * kTestGridDepth;
            inWall = inWall || !onGrid || !noOrderCase.IsOpen(x, z);
            forbidden = forbidden || (a > 0 && static_cast<int32>(x) == noOrderCase.ForbiddenX &&
                                      static_cast<int32>(z) == noOrderCase.ForbiddenZ);
            for (std::size_t b = 0; b < a; ++b)
                shared = shared || cells[a] == cells[b];
            const Components::NavigationAgentState state = GetAgentState(agents[a]);
            if (state.MakeWayFor != 0 && state.MakeWayFor != wasFor[a])
                ++outcome.MakeWays;
            wasFor[a] = state.MakeWayFor;
            outcome.DeepestDepth = std::max(outcome.DeepestDepth, static_cast<int>(state.MakeWayDepth));
            if (a == 0)
            {
                outcome.WalkerSolves += walkerPath != 0 && state.PathGeneration != walkerPath ? 1 : 0;
                walkerPath = state.PathGeneration;
                continue;
            }
            outcome.StatusChanges += Navigation::GetStatus(*world, agents[a].GetHandle()).State != standing ? 1 : 0;
            settled = settled && state.MakeWayFor == 0 && state.MakeWayDepth == 0;
            if (a == 1)
            {
                outcome.StanderSearches += state.BlockedRetryTime != standerRetryTime ? 1 : 0;
                standerRetryTime = state.BlockedRetryTime;
            }
        }
        outcome.SharedFrames += shared ? 1 : 0;
        outcome.WallFrames += inWall ? 1 : 0;
        outcome.ForbiddenFrames += forbidden ? 1 : 0;
        settledSteps = settled ? settledSteps + 1 : 0;
    }
    outcome.Arrived = !GetAgentState(agents[0]).HasDestination;
    outcome.WalkerEnd = Navigation::GetStatus(*world, agents[0].GetHandle());
    for (std::size_t a = 1; a < agents.size(); ++a)
    {
        outcome.StanderYaws.push_back(GetAgentState(agents[a]).StepYaw);
        ExpectStandsAt(agents[a], noOrderCase.Standers[a - 1].X, noOrderCase.Standers[a - 1].Z);
    }
    RecordProperty("arrived", outcome.Arrived ? 1 : 0);
    RecordProperty("make_ways", outcome.MakeWays);
    RecordProperty("deepest_make_way_depth", outcome.DeepestDepth);
    RecordProperty("frames_with_a_shared_cell", outcome.SharedFrames);
    RecordProperty("frames_in_a_wall", outcome.WallFrames);
    RecordProperty("stander_searches", outcome.StanderSearches);
    RecordProperty("path_solves", outcome.WalkerSolves);
    RecordProperty("walker_x_mm", static_cast<int>(SimulatedTransform(agents[0]).GetPosition().X * 1000.0));
    RecordProperty("walker_z_mm", static_cast<int>(SimulatedTransform(agents[0]).GetPosition().Z * 1000.0));
    return outcome;
}

namespace
{

// A wall along z=8 with one open cell, (7, 8): a door one cell wide.
bool IsOpenBesideADoor(uint32 x, uint32 z)
{
    return z != 8 || x == 7;
}

} // namespace

// A walker with no order, idle or arrived, stands in a one-cell door. For a walker ordered through the door, it
// steps into the room off the walker's line; the walker goes through, and it walks back to its cell and its
// facing. Its status does not change.
TEST_F(NavCorridorTest, AWalkerWithNoOrderInADoorStepsAsideAndWalksBackToItsCellAndFacing)
{
    NoOrderCase door;
    door.IsOpen = IsOpenBesideADoor;
    door.Walker = {7.5f, 4.5f, 7.5f, 12.5f};
    door.Standers = {{7.5f, 8.5f, 7.5f, 8.5f}};
    door.Radius = 0.45f;
    for (const bool arrived : {false, true})
    {
        SCOPED_TRACE(arrived ? "arrived" : "idle");
        door.Arrived = arrived;
        const NoOrderOutcome outcome = RunPastWalkersWithNoOrder(door);
        EXPECT_TRUE(outcome.Arrived) << "the walker did not get through the door";
        EXPECT_GE(outcome.MakeWays, 1) << "the walker in the door did not make way";
        ASSERT_EQ(outcome.StanderYaws.size(), 1u);
        EXPECT_LE(std::abs(Mathematics::SignedAngleDifference(outcome.StanderYaws[0], 0.0f)), 1.0e-3f)
            << "the walker in the door faces yaw " << outcome.StanderYaws[0] << ", not the facing it had";
        EXPECT_EQ(outcome.StatusChanges, 0) << "steps in which the status of the walker in the door changed";
        EXPECT_EQ(outcome.SharedFrames, 0) << "frames in which the two walkers share a cell";
        TearDown();
        SetUp();
    }
}

// The same door, with Grid Body Holds Place on the walker in the door: it never moves, and the walker waits for 30 s
// and reads why.
TEST_F(NavCorridorTest, AWalkerWithNoOrderThatHoldsItsPlaceIsNeverMoved)
{
    NoOrderCase door;
    door.IsOpen = IsOpenBesideADoor;
    door.Walker = {7.5f, 4.5f, 7.5f, 12.5f};
    door.Standers = {{7.5f, 8.5f, 7.5f, 8.5f}};
    door.Radius = 0.45f;
    door.GridBody = Components::NavigationGridBody::HoldsPlace;
    const NoOrderOutcome outcome = RunPastWalkersWithNoOrder(door);
    EXPECT_FALSE(outcome.Arrived) << "the walker got through a door that a walker that holds its place stands in";
    EXPECT_EQ(outcome.WalkerEnd.State, Navigation::AgentState::Waiting);
    EXPECT_EQ(outcome.WalkerEnd.Reason, Navigation::StatusReason::BlockedByAgent);
    EXPECT_EQ(outcome.MakeWays, 0) << "make-ways at a door held by a walker that holds its place";
    EXPECT_EQ(outcome.SharedFrames, 0) << "frames in which the two walkers share a cell";
}

// The same door, with Grid Body No Cells on the walker in the door: the walker walks through it and arrives, and
// no walker makes way.
TEST_F(NavCorridorTest, AnAgentWalksThroughAnAgentWithNoCells)
{
    NoOrderCase door;
    door.IsOpen = IsOpenBesideADoor;
    door.Walker = {7.5f, 4.5f, 7.5f, 12.5f};
    door.Standers = {{7.5f, 8.5f, 7.5f, 8.5f}};
    door.Radius = 0.45f;
    door.GridBody = Components::NavigationGridBody::NoCells;
    const NoOrderOutcome outcome = RunPastWalkersWithNoOrder(door);
    EXPECT_TRUE(outcome.Arrived) << "the walker did not get through a door that a walker with no cells stands in";
    EXPECT_EQ(outcome.MakeWays, 0) << "make-ways at a door that only a walker with no cells stands in";
}

// The same door, with Grid Body No Cells on the walker with the order: the walker in the door steps aside for it as
// for any walker and walks back to its cell, and the walker arrives.
TEST_F(NavCorridorTest, AWalkerWithNoOrderInADoorStepsAsideForAWalkerWithNoCells)
{
    NoOrderCase door;
    door.IsOpen = IsOpenBesideADoor;
    door.Walker = {7.5f, 4.5f, 7.5f, 12.5f};
    door.Standers = {{7.5f, 8.5f, 7.5f, 8.5f}};
    door.Radius = 0.45f;
    door.WalkerGridBody = Components::NavigationGridBody::NoCells;
    const NoOrderOutcome outcome = RunPastWalkersWithNoOrder(door);
    EXPECT_TRUE(outcome.Arrived) << "the walker with no cells did not get through the door";
    EXPECT_GE(outcome.MakeWays, 1) << "the walker in the door did not make way";
}

void NavCorridorTest::RunAMakeWaySetToNoCells(const std::vector<Leg>& legs, std::size_t ordered)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    for (uint32 z = 0; z < kTestGridDepth; ++z)
        for (uint32 x = 0; x < kTestGridWidth; ++x)
            gridMap->SetCellBlocked(x, z, !IsOpenBesideADoor(x, z));
    std::vector<ECS::Entity> agents = CreateLegs(legs, false, src.NavMapIndex, src.NavMapGeneration);
    for (std::size_t a = 0; a < agents.size(); ++a)
    {
        agents[a].GetForWrite<Components::NavigationAgent>()->Radius = 0.45f;
        if (a < ordered)
            continue;
        auto* state = agents[a].GetForWrite<Components::NavigationAgentState>();
        state->HasDestination = false;
        state->PathDirty = false;
        state->Status = Pathfinding::PathStatus::Invalid;
    }
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    bool switched = false;
    int settledSteps = 0;
    for (int step = 1; step <= 1800 && settledSteps < 60; ++step) // 30 s
    {
        StepNavigation(*world, pathSystem, moveSystem);
        bool settled = switched;
        for (ECS::Entity& agent : agents)
        {
            const Components::NavigationAgentState state = GetAgentState(agent);
            if (!switched && state.MakeWayFor != 0)
            {
                agent.GetForWrite<Components::NavigationAgent>()->GridBody = Components::NavigationGridBody::NoCells;
                switched = true;
            }
            settled = settled && !state.HasDestination && state.MakeWayFor == 0 && state.MakeWayDepth == 0;
        }
        settledSteps = settled ? settledSteps + 1 : 0;
    }
    ASSERT_TRUE(switched) << "no walker made way";
    for (std::size_t a = 0; a < agents.size(); ++a)
    {
        SCOPED_TRACE("walker " + std::to_string(a));
        EXPECT_EQ(GetAgentState(agents[a]).MakeWayFor, 0u) << "the walker still makes way";
        ExpectStandsAt(agents[a], legs[a].DestX, legs[a].DestZ);
    }
}

// A walker that makes way at a door is set to Grid Body No Cells: it ends the make-way. With an order it goes on to
// its destination; with no order it walks back to its cell.
TEST_F(NavCorridorTest, AWalkerSetToNoCellsWhileItMakesWayEndsTheMakeWay)
{
    {
        SCOPED_TRACE("with an order");
        RunAMakeWaySetToNoCells({{7.5f, 4.5f, 7.5f, 12.5f}, {7.5f, 12.5f, 7.5f, 4.5f}}, 2);
    }
    TearDown();
    SetUp();
    {
        SCOPED_TRACE("with no order");
        RunAMakeWaySetToNoCells({{7.5f, 4.5f, 7.5f, 12.5f}, {7.5f, 8.5f, 7.5f, 8.5f}}, 1);
    }
}

// A walker that holds its place in a one-cell door holds a walker with an order (WaitFor). A game then sets it to
// Grid Body No Cells: the walker goes through the door, and the walker in the door makes no way and stays on its cell.
TEST_F(NavCorridorTest, AWalkerInADoorSetToNoCellsWhileAWalkerWaitsForItLetsThatWalkerThrough)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    for (uint32 z = 0; z < kTestGridDepth; ++z)
        for (uint32 x = 0; x < kTestGridWidth; ++x)
            gridMap->SetCellBlocked(x, z, !IsOpenBesideADoor(x, z));
    std::vector<ECS::Entity> agents =
        CreateLegs({{7.5f, 4.5f, 7.5f, 12.5f}, {7.5f, 8.5f, 7.5f, 8.5f}}, false, src.NavMapIndex, src.NavMapGeneration);
    for (ECS::Entity& agent : agents)
        agent.GetForWrite<Components::NavigationAgent>()->Radius = 0.45f;
    auto* standing = agents[1].GetForWrite<Components::NavigationAgentState>();
    standing->HasDestination = false;
    standing->PathDirty = false;
    standing->Status = Pathfinding::PathStatus::Invalid;
    agents[1].GetForWrite<Components::NavigationAgent>()->GridBody = Components::NavigationGridBody::HoldsPlace;
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    for (int step = 1; step <= 180 && GetAgentState(agents[0]).WaitFor == 0; ++step) // 3 s
        StepNavigation(*world, pathSystem, moveSystem);
    ASSERT_EQ(GetAgentState(agents[0]).WaitFor, AgentIdOf(agents[1])) << "setup: the walker is never held";

    agents[1].GetForWrite<Components::NavigationAgent>()->GridBody = Components::NavigationGridBody::NoCells;
    int makeWays = 0;
    uint32 wasFor = 0;
    for (int step = 1; step <= 600 && GetAgentState(agents[0]).HasDestination; ++step) // 10 s
    {
        StepNavigation(*world, pathSystem, moveSystem);
        const uint32 makeWayFor = GetAgentState(agents[1]).MakeWayFor;
        makeWays += makeWayFor != 0 && makeWayFor != wasFor ? 1 : 0;
        wasFor = makeWayFor;
    }
    EXPECT_FALSE(GetAgentState(agents[0]).HasDestination) << "the walker did not get through the door";
    ExpectStandsAt(agents[0], 7.5f, 12.5f);
    EXPECT_EQ(makeWays, 0) << "make-ways of the walker set to No Cells";
    ExpectStandsAt(agents[1], 7.5f, 8.5f);
}

// A walker with no order makes way at a one-cell door on the grid, and a game then sets its Surface to a mesh
// surface over the same ground: the make-way ends, and the walker stands where it was for the next 3 s.
TEST_F(NavCorridorTest, AWalkerMovedToAMeshSurfaceWhileItMakesWayEndsTheMakeWayWhereItStands)
{
    auto gridEntity = CreateGridSource();
    auto meshEntity = Testing::CreateFlatMeshSurface(*world, 16.0f);
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    for (uint32 z = 0; z < kTestGridDepth; ++z)
        for (uint32 x = 0; x < kTestGridWidth; ++x)
            gridMap->SetCellBlocked(x, z, !IsOpenBesideADoor(x, z));
    std::vector<ECS::Entity> agents =
        CreateLegs({{7.5f, 4.5f, 7.5f, 12.5f}, {7.5f, 8.5f, 7.5f, 8.5f}}, false, src.NavMapIndex, src.NavMapGeneration);
    constexpr float32 kRadius = 0.45f;
    for (ECS::Entity& agent : agents)
    {
        auto* config = agent.GetForWrite<Components::NavigationAgent>();
        config->Radius = kRadius;
        config->Surface = gridEntity.GetHandle();
    }
    auto* standing = agents[1].GetForWrite<Components::NavigationAgentState>();
    standing->HasDestination = false;
    standing->PathDirty = false;
    standing->Status = Pathfinding::PathStatus::Invalid;
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    for (int step = 1; step <= 600 && GetAgentState(agents[1]).MakeWayFor == 0; ++step) // 10 s
        StepNavigation(*world, pathSystem, moveSystem);
    ASSERT_NE(GetAgentState(agents[1]).MakeWayFor, 0u) << "setup: the walker in the door never made way";

    const Mathematics::WorldPosition place = Testing::SimulatedPosition(agents[1]);
    agents[1].GetForWrite<Components::NavigationAgent>()->Surface = meshEntity.GetHandle();
    float64 farthest = 0.0;
    for (int step = 1; step <= 180; ++step) // 3 s
    {
        StepNavigation(*world, pathSystem, moveSystem);
        farthest = std::max(farthest, Testing::DistanceAcross(Testing::SimulatedPosition(agents[1]), place));
    }
    RecordProperty("farthest_mm", static_cast<int>(farthest * 1000.0));
    EXPECT_EQ(GetAgentState(agents[1]).MakeWayFor, 0u) << "the walker still makes way";
    EXPECT_EQ(GetAgentState(agents[1]).MakeWayDepth, 0) << "the walker still has a home";
    EXPECT_LE(farthest, kRadius) << "the walker walked away from where it stood";
}

// A walker with no cells, standing or walking, holds no grid cell.
TEST_F(NavSystemIntegrationTest, AnAgentWithNoCellsStampsNothing)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    auto walking = CreateAgent(1.5f, 4.5f, 14.5f, 4.5f, src.NavMapIndex, src.NavMapGeneration);
    auto standing = CreateAgent(7.5f, 10.5f, 7.5f, 10.5f, src.NavMapIndex, src.NavMapGeneration);
    standing.GetForWrite<Components::NavigationAgentState>()->HasDestination = false;
    for (ECS::Entity* agent : {&walking, &standing})
        agent->GetForWrite<Components::NavigationAgent>()->GridBody = Components::NavigationGridBody::NoCells;

    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    for (int step = 0; step < 30; ++step)
        StepNavigation(*world, pathSystem, moveSystem);

    EXPECT_TRUE(GetAgentState(walking).HasDestination) << "the walking agent arrived before the check";
    for (ECS::Entity* agent : {&walking, &standing})
    {
        EXPECT_FALSE(GridHasReservationFor(*gridMap, AgentIdOf(*agent)));
        EXPECT_EQ(GetAgentState(*agent).CellReservationOwner, 0u);
    }
}

// A standing walker that holds its cell is set to No Cells: its cell is free after the next step.
TEST_F(NavSystemIntegrationTest, SwitchingToNoCellsFreesTheCellsAtTheNextStep)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    auto agent = CreateAgent(7.5f, 7.5f, 7.5f, 7.5f, src.NavMapIndex, src.NavMapGeneration);
    agent.GetForWrite<Components::NavigationAgentState>()->HasDestination = false;
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    StepNavigation(*world, pathSystem, moveSystem);
    ASSERT_EQ(gridMap->GetCellReservation(7, 7).AgentId, AgentIdOf(agent)) << "the walker holds no cell before the switch";

    agent.GetForWrite<Components::NavigationAgent>()->GridBody = Components::NavigationGridBody::NoCells;
    StepNavigation(*world, pathSystem, moveSystem);
    EXPECT_FALSE(GridHasReservationFor(*gridMap, AgentIdOf(agent)));
}

namespace
{

// The cells on row z=8 east of the cell `bodyX` that the agent `id` holds.
int CellsHeldEastOfBody(const Pathfinding::GridMap& grid, uint32 id, uint32 bodyX)
{
    int cells = 0;
    for (uint32 x = bodyX + 1; x < kTestGridWidth; ++x)
        cells += grid.GetCellReservation(x, 8).AgentId == id ? 1 : 0;
    return cells;
}

} // namespace

// A game retires the path of a walker that walks east along row z=8: it keeps the destination and sets PathDirty
// false and Status Invalid. At the next step the walker holds its body cell and no lookahead cell.
TEST_F(NavSystemIntegrationTest, AWalkerWhosePathAGameRetiredDropsItsLookaheadAtTheNextStep)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    auto walker = CreateAgent(1.5f, 8.5f, 14.5f, 8.5f, src.NavMapIndex, src.NavMapGeneration);
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    for (int step = 0; step < 30; ++step)
        StepNavigation(*world, pathSystem, moveSystem);
    const uint32 id = AgentIdOf(walker);
    uint32 bodyX = 0;
    uint32 bodyZ = 0;
    ASSERT_TRUE(gridMap->LocalToCell(PositionOf(SimulatedTransform(walker)), bodyX, bodyZ));
    ASSERT_GT(CellsHeldEastOfBody(*gridMap, id, bodyX), 0) << "the walker holds no lookahead cell ahead of it";

    auto* state = walker.GetForWrite<Components::NavigationAgentState>();
    state->PathDirty = false;
    state->Status = Pathfinding::PathStatus::Invalid;
    StepNavigation(*world, pathSystem, moveSystem);
    ASSERT_TRUE(gridMap->LocalToCell(PositionOf(SimulatedTransform(walker)), bodyX, bodyZ));
    EXPECT_EQ(CellsHeldEastOfBody(*gridMap, id, bodyX), 0) << "lookahead cells of the retired path";
    EXPECT_EQ(gridMap->GetCellReservation(bodyX, bodyZ).AgentId, id) << "the walker holds no body cell";
}

// Three walkers with no order stand in a row in a corridor one cell wide. A walker ordered through the corridor
// arrives: the first backs out of the corridor and pushes the other two, each to a free cell of its own, and all
// three walk back to their cells.
TEST_F(NavCorridorTest, ARowOfThreeWalkersWithNoOrderInACorridorLetsAWalkerThroughAndAllWalkBack)
{
    NoOrderCase row;
    row.IsOpen = [](uint32 x, uint32 z) { return IsOpen(Shape::OpenEnds, x, z); };
    row.Walker = {1.5f, 8.5f, 14.5f, 8.5f};
    row.Standers = {{6.5f, 8.5f, 6.5f, 8.5f}, {7.5f, 8.5f, 7.5f, 8.5f}, {8.5f, 8.5f, 8.5f, 8.5f}};
    row.Radius = kCorridorAgentRadius;
    const NoOrderOutcome outcome = RunPastWalkersWithNoOrder(row);
    EXPECT_TRUE(outcome.Arrived) << "the walker did not get through the corridor";
    EXPECT_EQ(outcome.SharedFrames, 0) << "frames in which two walkers share a cell";
    EXPECT_EQ(outcome.WallFrames, 0) << "frames in which a walker stands in a wall cell";
    EXPECT_LE(outcome.MakeWays, 6) << "make-ways of all kinds";
}

// Two arrived walkers stand on the two end cells of a corridor one cell wide between two rooms. A walker ordered
// from room to room arrives, both walk back to their end cells, and no make-way is deeper than 2.
TEST_F(NavCorridorTest, AWalkerThroughACorridorWithArrivedWalkersOnBothEndCellsArrivesAndBothWalkBack)
{
    NoOrderCase ends;
    ends.IsOpen = [](uint32 x, uint32 z) { return z == 8 || x <= 3 || x >= 12; };
    ends.Walker = {1.5f, 8.5f, 14.5f, 8.5f};
    ends.Standers = {{4.5f, 8.5f, 4.5f, 8.5f}, {11.5f, 8.5f, 11.5f, 8.5f}};
    ends.Radius = kCorridorAgentRadius;
    ends.Arrived = true;
    const NoOrderOutcome outcome = RunPastWalkersWithNoOrder(ends);
    EXPECT_TRUE(outcome.Arrived) << "the walker did not get through the corridor";
    EXPECT_EQ(outcome.SharedFrames, 0) << "frames in which two walkers share a cell";
    EXPECT_EQ(outcome.WallFrames, 0) << "frames in which a walker stands in a wall cell";
    EXPECT_LE(outcome.DeepestDepth, 2) << "the deepest make-way";
    EXPECT_EQ(outcome.StatusChanges, 0) << "steps in which an arrived walker's status changed";
}

// A dead end of three cells, x=7 for z 8..10, holds a walker with no order on its outer cell; a walker is ordered to
// the middle cell. The walker with no order never enters the middle cell: it leaves through the walker's cell
// while the walker steps aside, and the walker arrives.
TEST_F(NavCorridorTest, AWalkerWithNoOrderInADeadEndLeavesThroughTheWalkersCellNeverIntoItsDestination)
{
    NoOrderCase deadEnd;
    deadEnd.IsOpen = [](uint32 x, uint32 z) { return z <= 7 || (x == 7 && z <= 10); };
    deadEnd.Walker = {7.5f, 4.5f, 7.5f, 9.5f};
    deadEnd.Standers = {{7.5f, 8.5f, 7.5f, 8.5f}};
    deadEnd.Radius = kCorridorAgentRadius;
    deadEnd.ForbiddenX = 7;
    deadEnd.ForbiddenZ = 9;
    const NoOrderOutcome outcome = RunPastWalkersWithNoOrder(deadEnd);
    EXPECT_TRUE(outcome.Arrived) << "the walker did not reach the middle cell of the dead end";
    EXPECT_EQ(outcome.ForbiddenFrames, 0) << "frames in which the walker with no order stood in the walker's destination";
    EXPECT_EQ(outcome.SharedFrames, 0) << "frames in which the two walkers share a cell";
}

// The same dead end at the end of a tube one cell wide: the walker has no ring cell to step aside to, so the walker
// with no order cannot leave. Nothing moves; the walker holds, and the pass decides for the walker with no order
// at most once a second.
TEST_F(NavCorridorTest, AWalkerWithNoOrderAtTheEndOfATubeIsNotMovedAndIsDecidedForAtMostOnceASecond)
{
    NoOrderCase tube;
    tube.IsOpen = [](uint32 x, uint32 z) { return x == 7 && z >= 2 && z <= 10; };
    tube.Walker = {7.5f, 3.5f, 7.5f, 9.5f};
    tube.Standers = {{7.5f, 8.5f, 7.5f, 8.5f}};
    tube.Radius = kCorridorAgentRadius;
    const NoOrderOutcome outcome = RunPastWalkersWithNoOrder(tube);
    EXPECT_FALSE(outcome.Arrived) << "the walker got past a walker with no order in a tube";
    EXPECT_EQ(outcome.MakeWays, 0) << "make-ways in a tube with no ring cell";
    EXPECT_LE(outcome.StanderSearches, 31) << "decisions for the walker with no order in 30 s";
}

// A walker with no order in a door steps aside for a first walker. While it walks back, a third walker is ordered
// through the door from the room it stepped into. The third walker arrives, and the walker with no order makes way
// once more and ends on its cell.
TEST_F(NavCorridorTest, AThirdWalkerThatMeetsAWalkerOnItsWayBackArrivesAndTheOtherReachesItsCell)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    for (uint32 z = 0; z < kTestGridDepth; ++z)
        for (uint32 x = 0; x < kTestGridWidth; ++x)
            gridMap->SetCellBlocked(x, z, !IsOpenBesideADoor(x, z));
    std::vector<ECS::Entity> agents = CreateLegs({{7.5f, 4.5f, 10.5f, 12.5f}, {7.5f, 8.5f, 7.5f, 8.5f}, {5.5f, 10.5f, 5.5f, 10.5f}},
                                                 false, src.NavMapIndex, src.NavMapGeneration);
    for (ECS::Entity& agent : agents)
        agent.GetForWrite<Components::NavigationAgent>()->Radius = 0.45f;
    for (std::size_t a = 1; a < agents.size(); ++a)
    {
        auto* state = agents[a].GetForWrite<Components::NavigationAgentState>();
        state->HasDestination = false;
        state->PathDirty = false;
    }
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    std::vector<uint32> wasFor(agents.size(), 0);
    int makeWays = 0;
    int orderedAt = 0;
    int settledSteps = 0;
    for (int step = 1; step <= 1800 && settledSteps < 60; ++step) // 30 s
    {
        StepNavigation(*world, pathSystem, moveSystem);
        const Components::NavigationAgentState stander = GetAgentState(agents[1]);
        if (orderedAt == 0 && stander.MakeWayStage == Components::NavigationMakeWayStage::ToHome)
        {
            ASSERT_TRUE(Navigation::SetDestination(*world, agents[2].GetHandle(), Mathematics::WorldPosition{7.5, 0.0, 2.5}));
            orderedAt = step;
        }
        for (std::size_t a = 0; a < agents.size(); ++a)
        {
            const uint32 makeWayFor = GetAgentState(agents[a]).MakeWayFor;
            makeWays += makeWayFor != 0 && makeWayFor != wasFor[a] ? 1 : 0;
            wasFor[a] = makeWayFor;
        }
        const bool settled = orderedAt != 0 && !GetAgentState(agents[0]).HasDestination &&
                             !GetAgentState(agents[2]).HasDestination && stander.MakeWayFor == 0 && stander.MakeWayDepth == 0;
        settledSteps = settled ? settledSteps + 1 : 0;
    }
    RecordProperty("ordered_at", orderedAt);
    RecordProperty("make_ways", makeWays);
    ASSERT_NE(orderedAt, 0) << "the walker with no order never walked back";
    ExpectStandsAt(agents[0], 10.5f, 12.5f);
    ExpectStandsAt(agents[2], 7.5f, 2.5f);
    ExpectStandsAt(agents[1], 7.5f, 8.5f);
    EXPECT_LE(makeWays, 2) << "make-ways of all kinds";
}

// A walker with no order steps aside from a door; once it walks back, a walker that holds its place stands in its
// cell. The walk back is refused, and it ends where the walker stands after three retry periods with no new leg;
// the status stays Idle.
TEST_F(NavCorridorTest, AWalkBackRefusedForThreePeriodsEndsWhereTheWalkerStands)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* gridMap = NavigationService::TryGet()->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    for (uint32 z = 0; z < kTestGridDepth; ++z)
        for (uint32 x = 0; x < kTestGridWidth; ++x)
            gridMap->SetCellBlocked(x, z, !IsOpenBesideADoor(x, z));
    std::vector<ECS::Entity> agents =
        CreateLegs({{7.5f, 4.5f, 7.5f, 12.5f}, {7.5f, 8.5f, 7.5f, 8.5f}}, false, src.NavMapIndex, src.NavMapGeneration);
    for (ECS::Entity& agent : agents)
        agent.GetForWrite<Components::NavigationAgent>()->Radius = 0.45f;
    auto* standing = agents[1].GetForWrite<Components::NavigationAgentState>();
    standing->HasDestination = false;
    standing->PathDirty = false;
    NavigationPathfindingSystem pathSystem;
    NavigationMovementSystem moveSystem;
    int homeAt = 0;
    int endedAt = 0;
    int statusChanges = 0;
    std::vector<ECS::Entity> holder;
    for (int step = 1; step <= 1200 && endedAt == 0; ++step) // 20 s
    {
        StepNavigation(*world, pathSystem, moveSystem);
        const Components::NavigationAgentState stander = GetAgentState(agents[1]);
        statusChanges += Navigation::GetStatus(*world, agents[1].GetHandle()).State != Navigation::AgentState::Idle ? 1 : 0;
        if (homeAt == 0 && stander.MakeWayStage == Components::NavigationMakeWayStage::ToHome)
        {
            homeAt = step;
            holder = CreateLegs({{7.5f, 8.5f, 7.5f, 8.5f}}, false, src.NavMapIndex, src.NavMapGeneration);
            holder[0].GetForWrite<Components::NavigationAgent>()->Radius = 0.45f;
            holder[0].GetForWrite<Components::NavigationAgent>()->GridBody = Components::NavigationGridBody::HoldsPlace;
            auto* holderState = holder[0].GetForWrite<Components::NavigationAgentState>();
            holderState->HasDestination = false;
            holderState->PathDirty = false;
        }
        if (homeAt != 0 && step > homeAt && stander.MakeWayStage != Components::NavigationMakeWayStage::ToHome)
        {
            endedAt = step;
            EXPECT_EQ(stander.MakeWayDepth, 0) << "the walk back ended with a home";
            EXPECT_EQ(stander.MakeWayFor, 0u) << "the walker that holds its place was made to make way";
        }
    }
    RecordProperty("home_at", homeAt);
    RecordProperty("ended_at", endedAt);
    ASSERT_NE(homeAt, 0) << "the walker with no order never walked back";
    ASSERT_NE(endedAt, 0) << "the refused walk back never ended";
    // Three retry periods from the last new leg, which is at or after the start of the walk back.
    EXPECT_GE(endedAt - homeAt, 180) << "the walk back ended before three retry periods";
    EXPECT_LE(endedAt - homeAt, 300) << "the walk back went on long after three retry periods";
    EXPECT_EQ(statusChanges, 0) << "steps in which the status of the walker with no order was not Idle";
    ExpectStandsAt(holder[0], 7.5f, 8.5f);
}

bool NavCorridorTest::WalkBackAtDepthMovesTheStander(uint8 depth)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* navWorld = NavigationService::TryGet();
    auto* gridMap = navWorld->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    EXPECT_NE(gridMap, nullptr);
    if (!gridMap)
        return false;
    std::vector<ECS::Entity> agents =
        CreateLegs({{5.5f, 8.5f, 5.5f, 8.5f}, {6.5f, 8.5f, 6.5f, 8.5f}}, false, src.NavMapIndex, src.NavMapGeneration);
    const uint32 walker = AgentIdOf(agents[0]);
    const uint32 stander = AgentIdOf(agents[1]);
    gridMap->ReserveCell(5, 8, walker, Pathfinding::CellStamp::StandingBody, 0.0f, 1.0e6f);
    gridMap->ReserveCell(6, 8, stander, Pathfinding::CellStamp::StandingBody, 0.0f, 1.0e6f);
    ClearMakeWay(agents[0]);
    ClearMakeWay(agents[1]);
    SetContention(agents[1], 6.5f, 8.5f, 0, 0, 0);
    ClearMakeWay(agents[1]);
    agents[1].GetForWrite<Components::NavigationAgentState>()->HasDestination = false;
    SetContention(agents[0], 5.5f, 8.5f, stander, 0, 0);
    auto* state = agents[0].GetForWrite<Components::NavigationAgentState>();
    state->HasDestination = false;
    state->LastBlockedBy = stander;
    state->MakeWayStage = Components::NavigationMakeWayStage::ToHome;
    state->MakeWayDepth = depth;
    state->MakeWayHome = gridMap->CellIndex(9, 8);
    state->MakeWayLeg = gridMap->CellIndex(5, 8);
    ResolveRefusals(*world, *navWorld, kDeltaTime, 0.0f);
    return GetAgentState(agents[1]).MakeWayFor == walker;
}

// A walker that walks back at depth 1 and is refused a second time by a walker with no order makes that walker make
// way; at depth 2 it moves no other walker, so the walkers that one order moves stay bounded.
TEST_F(NavCorridorTest, AWalkerThatWalksBackAtDepthTwoNeverMovesAnother)
{
    EXPECT_TRUE(WalkBackAtDepthMovesTheStander(1)) << "a walk back at depth 1 must move the walker that refuses it";
    TearDown();
    SetUp();
    EXPECT_FALSE(WalkBackAtDepthMovesTheStander(2)) << "a walk back at depth 2 moved another walker";
}

// Two walkers walk back at depth 1, and each refuses the other a second time. The pass reads them in agent id
// order: the walker with the lower id walks on, and only the other makes way for it.
TEST_F(NavCorridorTest, OfTwoWalkersThatWalkBackAndRefuseEachOtherOnlyTheOneWithTheHigherIdMakesWay)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* navWorld = NavigationService::TryGet();
    auto* gridMap = navWorld->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    std::vector<ECS::Entity> agents =
        CreateLegs({{5.5f, 8.5f, 5.5f, 8.5f}, {6.5f, 8.5f, 6.5f, 8.5f}}, false, src.NavMapIndex, src.NavMapGeneration);
    const uint32 lower = AgentIdOf(agents[0]);
    const uint32 higher = AgentIdOf(agents[1]);
    ASSERT_LT(lower, higher);
    gridMap->ReserveCell(5, 8, lower, Pathfinding::CellStamp::StandingBody, 0.0f, 1.0e6f);
    gridMap->ReserveCell(6, 8, higher, Pathfinding::CellStamp::StandingBody, 0.0f, 1.0e6f);
    const uint32 homes[2] = {gridMap->CellIndex(9, 8), gridMap->CellIndex(2, 8)};
    const uint32 legs[2] = {gridMap->CellIndex(5, 8), gridMap->CellIndex(6, 8)};
    const uint32 refusers[2] = {higher, lower};
    const float32 xs[2] = {5.5f, 6.5f};
    for (std::size_t a = 0; a < agents.size(); ++a)
    {
        ClearMakeWay(agents[a]);
        SetContention(agents[a], xs[a], 8.5f, refusers[a], 0, 0);
        auto* state = agents[a].GetForWrite<Components::NavigationAgentState>();
        state->HasDestination = false;
        state->LastBlockedBy = refusers[a];
        state->MakeWayStage = Components::NavigationMakeWayStage::ToHome;
        state->MakeWayDepth = 1;
        state->MakeWayHome = homes[a];
        state->MakeWayLeg = legs[a];
    }
    ResolveRefusals(*world, *navWorld, kDeltaTime, 0.0f);
    EXPECT_EQ(GetAgentState(agents[0]).MakeWayFor, 0u) << "the walker with the lower id made way";
    EXPECT_EQ(GetAgentState(agents[1]).MakeWayFor, lower) << "the walker with the higher id did not make way for the other";
}

// A walker with an order is refused a second time by a walker that walks back at depth 1, which is refused a second
// time by a walker with no order. The walk back makes way for the walker with the order and moves no other walker.
TEST_F(NavCorridorTest, AWalkerThatWalksBackAndMakesWayForAWalkerWithAnOrderMovesNoOtherWalker)
{
    auto gridEntity = CreateGridSource();
    auto src = GetGridSource(gridEntity);
    auto* navWorld = NavigationService::TryGet();
    auto* gridMap = navWorld->GetGridMap({src.NavMapIndex, src.NavMapGeneration});
    ASSERT_NE(gridMap, nullptr);
    std::vector<ECS::Entity> agents =
        CreateLegs({{4.5f, 8.5f, 12.5f, 8.5f}, {5.5f, 8.5f, 5.5f, 8.5f}, {6.5f, 8.5f, 6.5f, 8.5f}}, false,
                   src.NavMapIndex, src.NavMapGeneration);
    const uint32 ids[3] = {AgentIdOf(agents[0]), AgentIdOf(agents[1]), AgentIdOf(agents[2])};
    const uint32 refusers[3] = {ids[1], ids[2], 0};
    for (std::size_t a = 0; a < agents.size(); ++a)
    {
        gridMap->ReserveCell(4 + static_cast<uint32>(a), 8, ids[a], Pathfinding::CellStamp::StandingBody, 0.0f, 1.0e6f);
        SetContention(agents[a], 4.5f + static_cast<float32>(a), 8.5f, refusers[a], 0, 0);
        ClearMakeWay(agents[a]);
        auto* state = agents[a].GetForWrite<Components::NavigationAgentState>();
        state->LastBlockedBy = refusers[a];
        state->HasDestination = a == 0;
    }
    auto* walkBack = agents[1].GetForWrite<Components::NavigationAgentState>();
    walkBack->MakeWayStage = Components::NavigationMakeWayStage::ToHome;
    walkBack->MakeWayUntil = 1.0e6f;
    walkBack->MakeWayDepth = 1;
    walkBack->MakeWayHome = gridMap->CellIndex(9, 8);
    walkBack->MakeWayLeg = gridMap->CellIndex(5, 8);
    ResolveRefusals(*world, *navWorld, kDeltaTime, 0.0f);
    EXPECT_EQ(GetAgentState(agents[1]).MakeWayFor, ids[0]) << "the walk back did not make way for the ordered walker";
    EXPECT_EQ(GetAgentState(agents[2]).MakeWayFor, 0u) << "the walk back that makes way moved the walker with no order";
}
