#include "NavigationTestSurfaces.h"

#include "Components/Hierarchy.h"
#include "Components/Navigation/NavigationAgent.h"
#include "Components/Navigation/NavigationSurface.h"
#include "Components/Transform.h"
#include "Components/TransformDirtyFeed.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/SystemScheduling.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/RegisterRenderingSystems.h"
#include "EngineLogCapture.h"
#include "Pathfinding/NavigationWorld.h"
#include "Pathfinding/ObstacleAvoidance.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "PathfindingECS/Components/NavigationObstacle.h"
#include "PathfindingECS/NavigationScriptApi.h"
#include "PathfindingECS/NavigationService.h"
#include "PathfindingECS/Systems/NavigationMovementSystem.h"
#include "PathfindingECS/Systems/NavigationPathfindingSystem.h"
#include "PathfindingECS/Systems/NavigationSurfaceSystem.h"
#include "PathfindingECS/Systems/NavigationWorldHooks.h"
#include "PathfindingECS/Systems/RegisterPathfindingSystems.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::PathfindingECS;
using Navigation::AgentState;

namespace
{

constexpr float32 kDt = 1.0f / 60.0f;
// Meters. The crowd's collision pass lets a body press this far into another for a step.
constexpr float64 kContactTolerance = 0.05;
// Meters. An agent sent to a body stops this close to the sum of the two radii.
constexpr float64 kReachTolerance = 0.03;
constexpr float32 kAgentRadius = 0.5f;
constexpr float32 kObstacleRadius = 0.4f;
// Meters. An agent that steers round an arrived agent moves it at most this far.
constexpr float64 kPushedMeters = 0.3;

// The angle, in radians, across, between the agent's velocity and the way to `destination`.
float32 HeadingError(ECS::Entity agent, const Mathematics::WorldPosition& destination)
{
    const Mathematics::Vector3 toGoal = destination - Testing::SimulatedPosition(agent);
    const Mathematics::Vector3 velocity = agent.Get<Components::NavigationAgentState>()->Velocity;
    const float32 lengths = std::hypot(velocity.x, velocity.z) * std::hypot(toGoal.x, toGoal.z);
    constexpr float32 kLeastLengths = 1.0e-6f;
    const float32 cosine = (velocity.x * toGoal.x + velocity.z * toGoal.z) / std::max(lengths, kLeastLengths);
    return std::acos(std::clamp(cosine, -1.0f, 1.0f));
}

// Takes the place of a system that the test does not need in the module's schedule.
class StandInSystem : public ECS::ISystem
{
public:
    const char* GetName() const override { return "StandIn"; }
    void Update(ECS::World&, float32) override {}
};

// Moves a body along +Z by its Transform after the hierarchy, as the physics writeback moves a
// kinematic character: kSpeed meters per second in each frame.
class BodyWalker : public ECS::ISystem
{
public:
    static constexpr float64 kSpeed = 1.4;

    explicit BodyWalker(ECS::EntityHandle body) : m_Body(body) {}

    const char* GetName() const override { return "BodyWalker"; }
    void Update(ECS::World& world, float32 deltaTime) override
    {
        auto* transform = world.GetComponentForWrite<Components::Transform>(m_Body);
        auto* worldTransform = world.GetComponentForWrite<Components::WorldTransform>(m_Body);
        if (!transform || !worldTransform)
            return;
        transform->Position.Z += kSpeed * deltaTime;
        worldTransform->Position = transform->Position;
        Components::BumpWorldTransform(world, m_Body, *worldTransform);
    }

private:
    ECS::EntityHandle m_Body;
};

class NavigationPassiveObstacleTest : public ::testing::Test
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
        systems.reset();
        world.reset();
        ECS::ComponentRegistry::Clear();
        NavigationService::Shutdown();
    }

    ECS::Entity CreateAgent(float32 x, float32 z)
    {
        auto entity = world->Create();
        Components::NavigationAgent agent{};
        agent.ReplanInterval = 0.0f;
        agent.Radius = kAgentRadius;
        entity.Set(agent);
        PlaceAt(entity, x, z);
        return entity;
    }

    // A NavigationObstacle of `radius`, as a game puts on its player character.
    ECS::Entity CreateObstacle(float32 x, float32 z, float32 radius = kObstacleRadius, bool carve = false)
    {
        auto entity = world->Create();
        entity.Set(Components::NavigationObstacle{radius, 2.0f, carve});
        PlaceAt(entity, x, z);
        return entity;
    }

    // Places `entity` at (x, 0, z) by its Transform and WorldTransform, as a game system does.
    void PlaceAt(ECS::Entity& entity, float64 x, float64 z)
    {
        Components::Transform transform{};
        transform.Position = Mathematics::WorldPosition{x, 0.0, z};
        entity.Set(transform);
        Components::WorldTransform placed{};
        placed.Position = transform.Position;
        placed.Version = 1u;
        entity.Set(placed);
        world->ProcessCommands();
    }

    // A mesh surface over level ground, 16 m on each side of the origin, baked by `surfaces`.
    ECS::Entity CreateBakedMeshSurface(float32 extent = 16.0f)
    {
        Testing::CreateGroundPlane(*world);
        auto entity = world->Create();
        Components::NavigationSurface surface{};
        surface.FitBounds = false;
        surface.Extent = {extent, 10.0f, extent};
        entity.Set(surface);
        world->ProcessCommands();
        BakeUntilDone(entity);
        return entity;
    }

    void BakeUntilDone(ECS::Entity& surface)
    {
        for (int32 step = 0; step < 200 && (surface.Get<Components::NavigationSurface>()->BakePhase !=
                                                Components::NavigationBakePhase::Baked ||
                                            surface.Get<Components::NavigationSurface>()->TilesDirty != 0);
             ++step)
        {
            surfaces->Update(*world, kDt);
            world->ProcessCommands();
        }
        ASSERT_EQ(surface.Get<Components::NavigationSurface>()->BakePhase, Components::NavigationBakePhase::Baked);
    }

    // A static box collider of half size (halfX, 1, halfZ) on the ground about (x, z).
    void CreateWall(float32 x, float32 z, float32 halfX, float32 halfZ)
    {
        Testing::CreateTurnedBox(*world, x, 1.0f, z, halfX, 1.0f, halfZ, 1.0f, 0.0f);
        world->ProcessCommands();
    }

    // One simulation step of the module, in the schedule's order: surfaces, paths, movement.
    void Step()
    {
        surfaces->Update(*world, kDt);
        paths->Update(*world, kDt);
        movement->Update(*world, kDt);
        world->ProcessCommands();
    }

    const Components::NavigationAgentState& StateOf(ECS::Entity& agent)
    {
        return *agent.Get<Components::NavigationAgentState>();
    }

    AgentState StatusOf(ECS::Entity& agent) { return Navigation::GetStatus(*world, agent.GetHandle()).State; }

    static Mathematics::WorldPosition PlaceOf(ECS::Entity& body)
    {
        return body.Get<Components::WorldTransform>()->Position;
    }

    // `count` obstacles of 0.1 m, 0.25 m apart in rows of 10, in a corner of the surface far from the
    // walkers' paths.
    std::vector<ECS::Entity> CreateObstacleField(int32 count)
    {
        constexpr float32 kSpacing = 0.25f;
        constexpr int32 kRow = 10;
        std::vector<ECS::Entity> field;
        for (int32 index = 0; index < count; ++index)
            field.push_back(CreateObstacle(-14.0f + kSpacing * static_cast<float32>(index % kRow),
                                           10.0f + kSpacing * static_cast<float32>(index / kRow), 0.1f));
        return field;
    }

    // The places of a walker ordered along +X past a body that stands 1.5 m beside its path, in a new
    // world. With `bodyWalksThere`, the body walks there along +Z at 1.4 m/s and stops 0.2 s before
    // the order; else it stands there from the start. An agent far away walks first, so the crowd that
    // reads the body is started while the body walks.
    std::vector<Mathematics::WorldPosition> WalkPastABodyBeside(bool bodyWalksThere)
    {
        world.reset();
        ECS::ComponentRegistry::Clear();
        NavigationService::Shutdown();
        NavigationService::Initialize();
        world = std::make_unique<ECS::World>();
        RegisterNavigationWorldHooks(*world);
        surfaces = std::make_unique<NavigationSurfaceSystem>();
        paths = std::make_unique<NavigationPathfindingSystem>();
        movement = std::make_unique<NavigationMovementSystem>();

        CreateBakedMeshSurface();
        constexpr float64 kBesideZ = -1.5;
        constexpr float64 kWalkSpeed = 1.4;
        constexpr int32 kWalkFrames = 60;
        constexpr int32 kOrderFrame = 72;
        auto body = CreateObstacle(0.0f, static_cast<float32>(kBesideZ));
        auto farAgent = CreateAgent(-14.0f, -14.0f);
        EXPECT_TRUE(Navigation::SetDestination(*world, farAgent.GetHandle(), {-14.0f, 0.0f, -10.0f}));
        auto walker = CreateAgent(-6.0f, 0.0f);
        std::vector<Mathematics::WorldPosition> places;
        for (int32 frame = 0; frame < kOrderFrame + 480; ++frame)
        {
            if (bodyWalksThere && frame <= kWalkFrames)
                PlaceAt(body, 0.0, kBesideZ - kWalkSpeed * kDt * static_cast<float64>(kWalkFrames - frame));
            if (frame == kOrderFrame)
                EXPECT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {6.0f, 0.0f, 0.0f}));
            Step();
            if (frame >= kOrderFrame)
                places.push_back(Testing::SimulatedPosition(walker));
        }
        EXPECT_EQ(StatusOf(walker), AgentState::Arrived);
        return places;
    }

    std::unique_ptr<ECS::World> world;
    std::unique_ptr<ECS::SystemManager> systems;
    std::unique_ptr<NavigationSurfaceSystem> surfaces = std::make_unique<NavigationSurfaceSystem>();
    std::unique_ptr<NavigationPathfindingSystem> paths = std::make_unique<NavigationPathfindingSystem>();
    std::unique_ptr<NavigationMovementSystem> movement = std::make_unique<NavigationMovementSystem>();
};

} // namespace

// A standing obstacle without Carve on the straight path: the agent steers round it, never nearer
// than the two radii, and arrives at its destination behind it.
TEST_F(NavigationPassiveObstacleTest, AnAgentWalksRoundAStandingObstacle)
{
    CreateBakedMeshSurface();
    auto obstacle = CreateObstacle(0.0f, 0.0f);
    auto agent = CreateAgent(-6.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {6.0f, 0.0f, 0.0f}));

    float64 nearest = 1.0e9;
    for (int32 frame = 0; frame < 600; ++frame)
    {
        Step();
        nearest = std::min(nearest, Testing::DistanceAcross(Testing::SimulatedPosition(agent), PlaceOf(obstacle)));
    }

    EXPECT_GE(nearest, kAgentRadius + kObstacleRadius - kContactTolerance) << "the agent walked into the obstacle";
    EXPECT_EQ(StatusOf(agent), AgentState::Arrived);
    EXPECT_LE(Testing::DistanceAcross(Testing::SimulatedPosition(agent), {6.0, 0.0, 0.0}), 0.5);
}

// An obstacle that walks across the path at 1.4 m/s, timed to meet the agent at x = 0: the agent
// keeps the two radii from it.
TEST_F(NavigationPassiveObstacleTest, AnAgentWalksRoundAnObstacleThatWalksAcrossItsPath)
{
    CreateBakedMeshSurface();
    constexpr float64 kObstacleSpeed = 1.4;
    auto obstacle = CreateObstacle(0.0f, -2.7f);
    auto agent = CreateAgent(-6.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {6.0f, 0.0f, 0.0f}));

    float64 nearest = 1.0e9;
    for (int32 frame = 0; frame < 600; ++frame)
    {
        if (frame < 240)
            PlaceAt(obstacle, 0.0, -2.7 + kObstacleSpeed * kDt * static_cast<float64>(frame));
        Step();
        nearest = std::min(nearest, Testing::DistanceAcross(Testing::SimulatedPosition(agent), PlaceOf(obstacle)));
    }

    EXPECT_GE(nearest, kAgentRadius + kObstacleRadius - kContactTolerance) << "the agent walked into the walker";
    EXPECT_EQ(StatusOf(agent), AgentState::Arrived);
}

// A corridor 4 m wide with an obstacle in its middle: two agents ordered through it from both ends
// pass the obstacle and each other, keep the radii from the obstacle and both arrive.
TEST_F(NavigationPassiveObstacleTest, TwoAgentsPassAnObstacleInACorridorFromBothEnds)
{
    CreateWall(0.0f, 2.25f, 8.0f, 0.25f);
    CreateWall(0.0f, -2.25f, 8.0f, 0.25f);
    CreateBakedMeshSurface();
    auto obstacle = CreateObstacle(0.0f, 0.0f);
    auto east = CreateAgent(-7.0f, 0.0f);
    auto west = CreateAgent(7.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, east.GetHandle(), {7.0f, 0.0f, 0.0f}));
    ASSERT_TRUE(Navigation::SetDestination(*world, west.GetHandle(), {-7.0f, 0.0f, 0.0f}));

    float64 nearest = 1.0e9;
    for (int32 frame = 0; frame < 1200; ++frame)
    {
        Step();
        nearest = std::min({nearest, Testing::DistanceAcross(Testing::SimulatedPosition(east), PlaceOf(obstacle)),
                            Testing::DistanceAcross(Testing::SimulatedPosition(west), PlaceOf(obstacle))});
    }

    EXPECT_GE(nearest, kAgentRadius + kObstacleRadius - kContactTolerance);
    EXPECT_EQ(StatusOf(east), AgentState::Arrived);
    EXPECT_EQ(StatusOf(west), AgentState::Arrived);
}

// A corridor 2 m wide across the whole surface, which an obstacle in its middle closes, so no other way leads past it:
// the agent stops at the obstacle, keeps walking its order, and arrives once the obstacle is removed.
TEST_F(NavigationPassiveObstacleTest, AnAgentWaitsAtAnObstacleThatClosesACorridorUntilItIsRemoved)
{
    CreateWall(0.0f, 1.25f, 17.0f, 0.25f);
    CreateWall(0.0f, -1.25f, 17.0f, 0.25f);
    CreateBakedMeshSurface();
    auto obstacle = CreateObstacle(0.0f, 0.0f);
    auto agent = CreateAgent(-7.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {7.0f, 0.0f, 0.0f}));
    for (int32 frame = 0; frame < 600; ++frame)
        Step();

    EXPECT_EQ(StatusOf(agent), AgentState::Walking);
    EXPECT_LT(Testing::SimulatedPosition(agent).X, 0.0) << "the agent passed the obstacle";
    EXPECT_GE(Testing::DistanceAcross(Testing::SimulatedPosition(agent), PlaceOf(obstacle)),
              kAgentRadius + kObstacleRadius - kContactTolerance);

    obstacle.Destroy();
    world->ProcessCommands();
    for (int32 frame = 0; frame < 600; ++frame)
        Step();
    EXPECT_EQ(StatusOf(agent), AgentState::Arrived);
}

// An agent ordered to the obstacle's own place walks up to it: it stops at the sum of the two
// radii, within kReachTolerance, and reads Arrived. Separation does not hold it out.
TEST_F(NavigationPassiveObstacleTest, AnAgentOrderedToAnObstaclesPlaceStopsAtItsEdgeAndArrives)
{
    CreateBakedMeshSurface();
    auto obstacle = CreateObstacle(3.0f, 1.0f);
    auto agent = CreateAgent(-6.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), PlaceOf(obstacle)));
    for (int32 frame = 0; frame < 600; ++frame)
        Step();

    EXPECT_EQ(StatusOf(agent), AgentState::Arrived);
    EXPECT_NEAR(Testing::DistanceAcross(Testing::SimulatedPosition(agent), PlaceOf(obstacle)), kAgentRadius + kObstacleRadius,
                kReachTolerance);
}

// The obstacle is the child of a body that another system moves by its Transform after the hierarchy,
// as the physics writeback moves a kinematic character. The child's local Transform stays at the
// origin; its world pose crosses the agent's path. The agent keeps the radii from the world pose.
TEST_F(NavigationPassiveObstacleTest, AnAgentWalksRoundAnObstacleWhoseParentAnotherSystemMoves)
{
    CreateBakedMeshSurface();
    auto body = world->Create();
    Components::Transform bodyTransform{};
    bodyTransform.Position = Mathematics::WorldPosition{-0.5, 0.0, -3.2};
    body.Set(bodyTransform);
    Components::WorldTransform bodyPlaced{};
    bodyPlaced.Position = bodyTransform.Position;
    body.Set(bodyPlaced);
    auto obstacle = world->Create();
    obstacle.Set(Components::NavigationObstacle{kObstacleRadius, 2.0f, false});
    obstacle.Set(Components::Transform{});
    obstacle.Set(Components::WorldTransform{});
    obstacle.Set(Components::Parent{body.GetHandle()});
    auto agent = CreateAgent(-6.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {6.0f, 0.0f, 0.0f}));

    systems = std::make_unique<ECS::SystemManager>();
    ECS::SystemScheduleBuilder builder;
    Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
    builder.Add<BodyWalker>("PhysicsWriteback", ECS::SystemPhase::Extraction, 7, {"TransformHierarchy"},
                            body.GetHandle());
    builder.Add<StandInSystem>("NavigationSurfaceSystem", ECS::SystemPhase::Early, 10,
                               {"TransformHierarchy", "PhysicsWriteback"});
    builder.Add<StandInSystem>("NavigationDebugSystem", ECS::SystemPhase::Render, 5, {});
    AddPathfindingSystemsToSchedule(builder);
    builder.BuildAndRegisterWithWaves(*systems);

    float64 nearest = 1.0e9;
    for (int32 frame = 0; frame < 600; ++frame)
    {
        systems->Update(*world, kDt);
        world->ProcessCommands();
        const Mathematics::WorldPosition obstaclePlace = PlaceOf(obstacle);
        ASSERT_EQ(obstacle.Get<Components::Transform>()->Position, Mathematics::WorldPosition{});
        nearest = std::min(nearest, Testing::DistanceAcross(Testing::SimulatedPosition(agent), obstaclePlace));
    }

    EXPECT_GT(PlaceOf(obstacle).Z, 3.0) << "the body did not walk across the path";
    EXPECT_GE(nearest, kAgentRadius + kObstacleRadius - kContactTolerance) << "the agent walked into the body";
    EXPECT_EQ(StatusOf(agent), AgentState::Arrived);
}

// While two agents walk toward it, an obstacle is added, disabled, enabled again and, as they pass
// round it, removed. No tile bakes, no agent stalls, the agents keep the radii from it while it is
// there, and in the step after the removal each one turns back toward its destination.
TEST_F(NavigationPassiveObstacleTest, AddingDisablingEnablingAndRemovingAnObstacleBakesNoTileAndStallsNoAgent)
{
    auto surface = CreateBakedMeshSurface();
    const uint32 tilesBuilt = surface.Get<Components::NavigationSurface>()->TilesBuilt;
    constexpr float32 kLane = 0.75f;
    constexpr float32 kWideObstacleRadius = 1.0f;
    std::vector<ECS::Entity> agents = {CreateAgent(-12.0f, -kLane), CreateAgent(-12.0f, kLane)};
    const std::vector<Mathematics::WorldPosition> destinations = {{12.0, 0.0, -kLane}, {12.0, 0.0, kLane}};
    for (size_t index = 0; index < agents.size(); ++index)
        ASSERT_TRUE(Navigation::SetDestination(*world, agents[index].GetHandle(), destinations[index]));
    for (int32 frame = 0; frame < 60; ++frame)
        Step();

    auto obstacle = CreateObstacle(0.0f, 0.0f, kWideObstacleRadius);
    float64 nearest = 1.0e9;
    for (int32 frame = 0; frame < 175; ++frame)
    {
        if (frame == 20)
            obstacle.SetEnabled(false);
        if (frame == 40)
            obstacle.SetEnabled(true);
        world->ProcessCommands();
        Step();
        for (auto& agent : agents)
        {
            EXPECT_GT(StateOf(agent).Velocity.Length(), 0.5f) << "an agent stalled at frame " << frame;
            nearest = std::min(nearest, Testing::DistanceAcross(Testing::SimulatedPosition(agent), PlaceOf(obstacle)));
        }
        EXPECT_EQ(surface.Get<Components::NavigationSurface>()->TilesDirty, 0u) << "frame " << frame;
    }
    EXPECT_GE(nearest, kAgentRadius + kWideObstacleRadius - kContactTolerance) << "an agent walked into the obstacle";

    std::vector<float32> errorsBefore;
    for (size_t index = 0; index < agents.size(); ++index)
        errorsBefore.push_back(HeadingError(agents[index], destinations[index]));
    obstacle.Destroy();
    world->ProcessCommands();
    Step();
    for (size_t index = 0; index < agents.size(); ++index)
        EXPECT_LT(HeadingError(agents[index], destinations[index]), errorsBefore[index])
            << "agent " << index << " did not turn back to its path";
    EXPECT_EQ(surface.Get<Components::NavigationSurface>()->TilesBuilt, tilesBuilt) << "the obstacle baked tiles";
}

// An obstacle that a game gives Carve while agents steer round it cuts its cylinder out of the
// surface, as a carving obstacle does, and the agent still keeps the radii from it.
TEST_F(NavigationPassiveObstacleTest, AnObstacleGivenCarveCutsTheSurface)
{
    auto surface = CreateBakedMeshSurface();
    auto obstacle = CreateObstacle(0.0f, 0.0f);
    auto agent = CreateAgent(-6.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {6.0f, 0.0f, 0.0f}));
    for (int32 frame = 0; frame < 3; ++frame)
        Step();
    const uint32 tilesBuilt = surface.Get<Components::NavigationSurface>()->TilesBuilt;

    obstacle.GetForWrite<Components::NavigationObstacle>()->Carve = true;
    world->ProcessCommands();
    float64 nearest = 1.0e9;
    for (int32 frame = 0; frame < 600; ++frame)
    {
        Step();
        nearest = std::min(nearest, Testing::DistanceAcross(Testing::SimulatedPosition(agent), PlaceOf(obstacle)));
    }

    EXPECT_GT(surface.Get<Components::NavigationSurface>()->TilesBuilt, tilesBuilt)
        << "the carving obstacle did not rebake its tiles";
    EXPECT_GE(nearest, kAgentRadius + kObstacleRadius - kContactTolerance);
    EXPECT_EQ(StatusOf(agent), AgentState::Arrived);
}

// A crowd holds 128 bodies. One walker and 130 obstacles: the refusal of the obstacles that find
// no place is logged once, with the counts and the fix, not on every step.
TEST_F(NavigationPassiveObstacleTest, AFullCrowdLogsTheRefusedObstacleOnceWithTheFix)
{
    CreateBakedMeshSurface();
    CreateObstacleField(130);
    auto agent = CreateAgent(-6.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {6.0f, 0.0f, 0.0f}));

    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines);
        for (int32 frame = 0; frame < 30; ++frame)
            Step();
        Logger::Log::Flush();
    }

    EXPECT_EQ(TestLog::CountLinesContaining(lines, "is full"), 1u) << TestLog::FirstLineContaining(lines, "crowd");
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "1 walking agents and 127 standing agents and obstacles"), 1u)
        << TestLog::FirstLineContaining(lines, "is full");
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Set Carve on obstacles that stand"), 1u);
}

// A crowd full of 128 walking agents and no body refuses the 129th walking agent and three standing
// agents. Over 30 steps the log has one line for the walking agent and one for the bodies, each once,
// with no advice about Carve.
TEST_F(NavigationPassiveObstacleTest, ACrowdFullOfWalkingAgentsLogsTheRefusedWalkingAgentAndTheRefusedBodiesOnce)
{
    CreateBakedMeshSurface();
    constexpr int32 kWalkers = 129;
    constexpr int32 kRow = 16;
    std::vector<ECS::Entity> walkers;
    for (int32 index = 0; index < kWalkers; ++index)
    {
        const float32 x = -12.0f + 1.2f * static_cast<float32>(index % kRow);
        const float32 z = -12.0f + 1.2f * static_cast<float32>(index / kRow);
        walkers.push_back(CreateAgent(x, z));
        ASSERT_TRUE(Navigation::SetDestination(*world, walkers.back().GetHandle(), {x, 0.0f, z + 1.0f}));
    }
    for (int32 index = 0; index < 3; ++index)
        CreateAgent(12.0f, -12.0f + 1.2f * static_cast<float32>(index));

    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines);
        for (int32 frame = 0; frame < 30; ++frame)
            Step();
        Logger::Log::Flush();
    }

    EXPECT_EQ(TestLog::CountLinesContaining(lines, "is full"), 2u) << TestLog::FirstLineContaining(lines, "is full");
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Order fewer agents at once"), 2u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "standing agents and obstacles get none"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Set Carve"), 0u) << TestLog::FirstLineContaining(lines, "Set Carve");
}

// A walking agent takes the place of a standing agent far away and is destroyed before the next
// step; an obstacle added then takes the freed place. The standing agent holds no place now: once
// places free, it joins again, and a walking agent sent through it keeps the radii from it.
TEST_F(NavigationPassiveObstacleTest, AStandingAgentWhosePlaceAnotherBodyTookJoinsAgainWhenAPlaceFrees)
{
    CreateBakedMeshSurface();
    auto first = CreateAgent(-12.0f, 8.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, first.GetHandle(), {-12.0f, 0.0f, 8.0f}));
    std::vector<ECS::Entity> field = CreateObstacleField(126);
    auto farAway = CreateAgent(14.0f, -14.0f);
    for (int32 frame = 0; frame < 10; ++frame)
        Step();

    auto late = CreateAgent(-10.0f, 6.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, late.GetHandle(), {-10.0f, 0.0f, 4.0f}));
    Step();
    ASSERT_GE(StateOf(late).CrowdAgentHandle, 0) << "the late walking agent did not join: the case is not tested";
    late.Destroy();
    world->ProcessCommands();
    CreateObstacle(-14.0f, 14.0f);
    Step();

    constexpr size_t kFreedPlaces = 10;
    for (size_t index = 0; index < kFreedPlaces; ++index)
        field[index].Destroy();
    world->ProcessCommands();
    for (int32 frame = 0; frame < 3; ++frame)
        Step();
    ASSERT_TRUE(Navigation::SetDestination(*world, first.GetHandle(), {15.3f, 0.0f, -15.1f}));
    float64 nearest = 1.0e9;
    for (int32 frame = 0; frame < 900; ++frame)
    {
        Step();
        nearest = std::min(nearest, Testing::DistanceAcross(Testing::SimulatedPosition(first), Testing::SimulatedPosition(farAway)));
    }

    EXPECT_GE(nearest, 2.0f * kAgentRadius - kContactTolerance) << "the standing agent holds no place";
}

// A walking agent takes an obstacle's place and is destroyed before the next step; in that step a new
// obstacle takes the freed place and the first obstacle is disabled. The removal of the first one
// leaves the new one's place alone: a walking agent sent through the new obstacle keeps the radii.
TEST_F(NavigationPassiveObstacleTest, ARemovedObstacleLeavesThePlaceThatAnotherBodyTookAlone)
{
    CreateBakedMeshSurface();
    auto first = CreateAgent(-12.0f, 8.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, first.GetHandle(), {-12.0f, 0.0f, 8.0f}));
    CreateObstacleField(126);
    auto farObstacle = CreateObstacle(14.0f, -14.0f);
    for (int32 frame = 0; frame < 10; ++frame)
        Step();
    // A standing agent with no place, which would take a place that a removal frees by mistake.
    CreateAgent(14.0f, 14.0f);
    Step();

    auto late = CreateAgent(-10.0f, 6.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, late.GetHandle(), {-10.0f, 0.0f, 4.0f}));
    Step();
    ASSERT_GE(StateOf(late).CrowdAgentHandle, 0) << "the late walking agent did not join: the case is not tested";
    late.Destroy();
    auto onPath = CreateObstacle(0.0f, 0.0f);
    farObstacle.SetEnabled(false);
    world->ProcessCommands();
    Step();

    ASSERT_TRUE(Navigation::SetDestination(*world, first.GetHandle(), {12.0f, 0.0f, -8.0f}));
    float64 nearest = 1.0e9;
    for (int32 frame = 0; frame < 900; ++frame)
    {
        Step();
        nearest = std::min(nearest, Testing::DistanceAcross(Testing::SimulatedPosition(first), PlaceOf(onPath)));
    }

    EXPECT_GE(nearest, kAgentRadius + kObstacleRadius - kContactTolerance) << "the new obstacle lost its place";
}

// Walkers come first. The crowd is full of one walker and 127 obstacles when a second walker is
// ordered: an obstacle far from the walkers gives its place up, and the walker joins and walks round
// an obstacle on its path.
TEST_F(NavigationPassiveObstacleTest, AWalkerOrderedIntoACrowdFullOfObstaclesJoinsAndWalksRoundThem)
{
    CreateBakedMeshSurface();
    auto onPath = CreateObstacle(0.0f, 0.0f);
    CreateObstacleField(130);
    auto first = CreateAgent(-6.0f, -6.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, first.GetHandle(), {6.0f, 0.0f, -6.0f}));
    for (int32 frame = 0; frame < 10; ++frame)
        Step();

    auto second = CreateAgent(-6.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, second.GetHandle(), {6.0f, 0.0f, 0.0f}));
    float64 nearest = 1.0e9;
    for (int32 frame = 0; frame < 600; ++frame)
    {
        Step();
        nearest = std::min(nearest, Testing::DistanceAcross(Testing::SimulatedPosition(second), PlaceOf(onPath)));
    }

    EXPECT_GE(StateOf(second).CrowdAgentHandle, 0) << "the crowd refused the second walker";
    EXPECT_GE(nearest, kAgentRadius + kObstacleRadius - kContactTolerance) << "the second walker did not avoid";
    EXPECT_EQ(StatusOf(second), AgentState::Arrived);
}

// 128 obstacles 700 m outside a 32 m surface take no place in its crowd: no full-crowd line is
// written, and a second walker joins.
TEST_F(NavigationPassiveObstacleTest, ObstaclesFarOutsideASurfaceTakeNoPlaceInItsCrowd)
{
    CreateBakedMeshSurface();
    for (int32 index = 0; index < 128; ++index)
        CreateObstacle(700.0f + 0.5f * static_cast<float32>(index % 16), 0.5f * static_cast<float32>(index / 16), 0.1f);
    auto first = CreateAgent(-6.0f, -6.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, first.GetHandle(), {6.0f, 0.0f, -6.0f}));
    auto second = CreateAgent(-6.0f, 6.0f);

    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines);
        for (int32 frame = 0; frame < 10; ++frame)
            Step();
        ASSERT_TRUE(Navigation::SetDestination(*world, second.GetHandle(), {6.0f, 0.0f, 6.0f}));
        for (int32 frame = 0; frame < 10; ++frame)
            Step();
        Logger::Log::Flush();
    }

    EXPECT_GE(StateOf(second).CrowdAgentHandle, 0) << "the crowd refused the second walker";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "is full"), 0u) << TestLog::FirstLineContaining(lines, "is full");
}

// A standing agent that carries an obstacle in a full crowd joins as a walker when it is ordered:
// its own place as a body leaves first.
TEST_F(NavigationPassiveObstacleTest, AStandingAgentWithAnObstacleInAFullCrowdJoinsWhenOrdered)
{
    CreateBakedMeshSurface();
    CreateObstacleField(126);
    auto first = CreateAgent(-6.0f, -6.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, first.GetHandle(), {6.0f, 0.0f, -6.0f}));
    auto standing = CreateAgent(-6.0f, 0.0f);
    standing.Set(Components::NavigationObstacle{kAgentRadius, 2.0f, false});
    world->ProcessCommands();
    for (int32 frame = 0; frame < 10; ++frame)
        Step();

    ASSERT_TRUE(Navigation::SetDestination(*world, standing.GetHandle(), {6.0f, 0.0f, 0.0f}));
    for (int32 frame = 0; frame < 600; ++frame)
        Step();

    EXPECT_GE(StateOf(standing).CrowdAgentHandle, 0) << "the crowd refused the ordered agent";
    EXPECT_EQ(StatusOf(standing), AgentState::Arrived);
    EXPECT_LE(Testing::DistanceAcross(Testing::SimulatedPosition(standing), {6.0, 0.0, 0.0}), 0.5);
}

// An agent with no order stands in the way: a walker steers round it, and it is not pushed.
TEST_F(NavigationPassiveObstacleTest, AWalkerWalksRoundAnAgentThatStandsWithNoOrder)
{
    CreateBakedMeshSurface();
    auto standing = CreateAgent(0.0f, 0.0f);
    auto walker = CreateAgent(-6.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {6.0f, 0.0f, 0.0f}));

    float64 nearest = 1.0e9;
    for (int32 frame = 0; frame < 600; ++frame)
    {
        Step();
        nearest = std::min(nearest, Testing::DistanceAcross(Testing::SimulatedPosition(walker), Testing::SimulatedPosition(standing)));
    }

    EXPECT_GE(nearest, 2.0f * kAgentRadius - kContactTolerance);
    EXPECT_EQ(StatusOf(walker), AgentState::Arrived);
    EXPECT_EQ(StatusOf(standing), AgentState::Idle);
    EXPECT_LE(Testing::DistanceAcross(Testing::SimulatedPosition(standing), {}), 1.0e-6) << "the standing agent was pushed";
}

// A body that walks to 1.5 m beside a walker's path and stops there is, 0.1 s after it stopped, a
// body that stands: the walker takes the same path past it as past a body that stood there all along.
TEST_F(NavigationPassiveObstacleTest, AWalkerPassesABodyThatStoppedAsItPassesABodyThatStood)
{
    const std::vector<Mathematics::WorldPosition> pastAStoppedBody = WalkPastABodyBeside(true);
    const std::vector<Mathematics::WorldPosition> pastAStandingBody = WalkPastABodyBeside(false);
    ASSERT_EQ(pastAStoppedBody.size(), pastAStandingBody.size());
    constexpr float64 kMicrometer = 1.0e-6;
    for (size_t frame = 0; frame < pastAStoppedBody.size(); ++frame)
        ASSERT_LE(Testing::DistanceAcross(pastAStoppedBody[frame], pastAStandingBody[frame]), kMicrometer)
            << "the walker steered round a body that stood still as round a walking one, frame " << frame;
}

// An agent ordered to a body walks without avoidance near it. When the body is removed on the way,
// the agent steers with avoidance again: it goes round an arrived agent on its line and moves it
// little.
TEST_F(NavigationPassiveObstacleTest, AnAgentWhoseBodyIsRemovedOnTheWaySteersRoundOthersAgain)
{
    CreateBakedMeshSurface();
    auto arrived = CreateAgent(1.5f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, arrived.GetHandle(), {1.5f, 0.0f, 0.0f}));
    for (int32 frame = 0; frame < 30; ++frame)
        Step();
    ASSERT_EQ(StatusOf(arrived), AgentState::Arrived);
    const Mathematics::WorldPosition rest = Testing::SimulatedPosition(arrived);
    // Meters along X: 5 m before the body, inside the agent's 6 m query range, where it steers without avoidance.
    constexpr float64 kApproachX = -1.0;

    auto body = CreateObstacle(4.0f, 0.0f);
    auto agent = CreateAgent(-6.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), PlaceOf(body)));
    for (int32 frame = 0; frame < 600 && Testing::SimulatedPosition(agent).X < kApproachX; ++frame)
        Step();
    body.Destroy();
    world->ProcessCommands();
    float64 nearest = 1.0e9;
    for (int32 frame = 0; frame < 600; ++frame)
    {
        Step();
        nearest = std::min(nearest, Testing::DistanceAcross(Testing::SimulatedPosition(agent), Testing::SimulatedPosition(arrived)));
    }

    EXPECT_GE(nearest, 2.0f * kAgentRadius - kContactTolerance) << "the agent walked into the arrived agent";
    EXPECT_LE(Testing::DistanceAcross(Testing::SimulatedPosition(arrived), rest), kPushedMeters) << "the agent pushed it aside";
}
