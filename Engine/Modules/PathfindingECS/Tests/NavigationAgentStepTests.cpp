// What a game sees of its agents at any frame rate: the navigation systems as the module schedules
// them, driven frame by frame through SystemManager::Update and the world's SimulationClock.

#include "NavigationTestSurfaces.h"

#include "Components/Navigation/NavigationAgent.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "PathfindingECS/Components/NavigationDebugSettings.h"
#include "PathfindingECS/Navigation.h"
#include "PathfindingECS/NavigationScriptApi.h"
#include "PathfindingECS/NavigationService.h"
#include "PathfindingECS/Systems/NavigationPathfindingSystem.h"
#include "PathfindingECS/Systems/NavigationWorldHooks.h"
#include "PathfindingECS/Systems/RegisterPathfindingSystems.h"
#include "Systems/Navigation/NavigationAgentReservations.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Transform.h"
#include "Components/TransformDirtyFeed.h"
#include "ECSModules/Rendering/Systems/RegisterRenderingSystems.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/SystemScheduling.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "Mathematics/Angle.h"
#include "PhysicsECS/Components/PhysicsBody.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::PathfindingECS;

namespace
{

// The frame rates a game runs at: below, at and above the default 1/60 s step.
constexpr float32 kFrameRates[] = {30.0f, 60.0f, 144.0f, 240.0f};

// Takes the place of a system that another module owns, or of one the test runs itself.
class StandInSystem : public ECS::ISystem
{
public:
    const char* GetName() const override { return "StandIn"; }
    void Update(ECS::World&, float32) override {}
};

// Records, for each agent, the tick of the first simulation step after its path was solved.
class SolvedTickProbe : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;

    SolvedTickProbe(const std::vector<ECS::EntityHandle>* agents, std::vector<uint64>* ticks)
        : m_Agents(agents), m_Ticks(ticks)
    {
    }

    const char* GetName() const override { return "SolvedTickProbe"; }
    void Update(ECS::World& world, float32) override
    {
        for (size_t index = 0; index < m_Agents->size(); ++index)
        {
            const auto* state = world.GetComponent<Components::NavigationAgentState>((*m_Agents)[index]);
            const bool solved = state && (state->Status == Pathfinding::PathStatus::Complete ||
                                          state->Status == Pathfinding::PathStatus::Partial);
            if (solved && (*m_Ticks)[index] == 0)
                (*m_Ticks)[index] = world.GetSimulationClock().GetTick();
        }
    }

private:
    const std::vector<ECS::EntityHandle>* m_Agents;
    std::vector<uint64>* m_Ticks;
};

// Where a TransformOnlyMover puts the Transform of its agent.
struct AgentMove
{
    Mathematics::WorldPosition Place{4.5, 0.0, 10.5};
    // Calls CutTransformHistory after the write.
    bool IsCut = false;
};

// A game's simulation system ordered after the movement: at one tick it moves an agent by its
// Transform only, as game code does.
class TransformOnlyMover : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;

    TransformOnlyMover(ECS::EntityHandle agent, uint64 tick, const AgentMove& move)
        : m_Agent(agent), m_Tick(tick), m_Move(move)
    {
    }

    const char* GetName() const override { return "TransformOnlyMover"; }
    void Update(ECS::World& world, float32) override
    {
        if (world.GetSimulationClock().GetTick() != m_Tick)
            return;
        if (auto* transform = world.GetComponentForWrite<Components::Transform>(m_Agent))
            transform->Position = m_Move.Place;
        if (m_Move.IsCut)
            Components::CutTransformHistory(world, m_Agent);
    }

private:
    ECS::EntityHandle m_Agent;
    uint64 m_Tick;
    AgentMove m_Move;
};

// A game's simulation system that moves a root 2 cm along +X through its Transform at each step.
class RootStepMover : public ECS::ISystem
{
public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;

    explicit RootStepMover(ECS::EntityHandle root) : m_Root(root) {}

    const char* GetName() const override { return "RootStepMover"; }
    void Update(ECS::World& world, float32) override
    {
        if (auto* transform = world.GetComponentForWrite<Components::Transform>(m_Root))
            transform->Position.X += kStepMeters;
    }

private:
    static constexpr float64 kStepMeters = 0.02;
    ECS::EntityHandle m_Root;
};

// A direct writer that moves a root after the hierarchy, as the physics writeback does: 1 cm up in each frame.
class RootLifter : public ECS::ISystem
{
public:
    explicit RootLifter(ECS::EntityHandle root) : m_Root(root) {}

    const char* GetName() const override { return "RootLifter"; }
    void Update(ECS::World& world, float32) override
    {
        auto* transform = world.GetComponentForWrite<Components::Transform>(m_Root);
        auto* worldTransform = world.GetComponentForWrite<Components::WorldTransform>(m_Root);
        if (!transform || !worldTransform)
            return;
        transform->Position.Y += kLiftPerFrame;
        worldTransform->Position = transform->Position;
        Components::BumpWorldTransform(world, m_Root, *worldTransform);
    }

private:
    static constexpr float64 kLiftPerFrame = 0.01;
    ECS::EntityHandle m_Root;
};

// A direct writer that turns a root about +Y after the hierarchy, as the physics writeback turns a body: 20 degrees
// once, in frame kTurnFrame.
class RootTurner : public ECS::ISystem
{
public:
    static constexpr int kTurnFrame = 6;

    explicit RootTurner(ECS::EntityHandle root) : m_Root(root) {}

    const char* GetName() const override { return "RootTurner"; }
    void Update(ECS::World& world, float32) override
    {
        if (m_Frame++ != kTurnFrame)
            return;
        auto* transform = world.GetComponentForWrite<Components::Transform>(m_Root);
        auto* worldTransform = world.GetComponentForWrite<Components::WorldTransform>(m_Root);
        if (!transform || !worldTransform)
            return;
        const glm::quat turn =
            Mathematics::Quaternion::FromAxisAngle(Mathematics::Vector3{0.0f, 1.0f, 0.0f}, kTurn).GetGLM();
        transform->Rotate(turn.x, turn.y, turn.z, turn.w);
        worldTransform->Basis = transform->Basis;
        Components::BumpWorldTransform(world, m_Root, *worldTransform);
    }

private:
    static constexpr Mathematics::Radians kTurn = Mathematics::ToRadians(20.0f);
    ECS::EntityHandle m_Root;
    int m_Frame = 0;
};

class NavigationAgentStepTest : public ::testing::Test
{
protected:
    void SetUp() override { StartWorld(); }

    void TearDown() override { StopWorld(); }

    void StartWorld()
    {
        NavigationService::Initialize();
        world = std::make_unique<ECS::World>();
        RegisterNavigationWorldHooks(*world);
    }

    void StopWorld()
    {
        systems.reset();
        world.reset();
        ECS::ComponentRegistry::Clear();
        NavigationService::Shutdown();
    }

    // A new world, for the next frame rate.
    void RestartWorld()
    {
        StopWorld();
        StartWorld();
    }

    // The module's schedule. The surface is baked once by the test, so a stand-in takes the place
    // of the scheduled bake, which would bake it again on a later frame; another stand-in takes the
    // debug drawing. The first registration of a name wins (SystemScheduleBuilder). With a mover, the
    // engine's TransformHierarchySystem and its late pass run, so a write to a Transform reaches the
    // WorldTransform at the next frame, as in a game; they run with a child agent too, and when
    // `runHierarchy` is true.
    void Schedule(const std::vector<ECS::EntityHandle>* probedAgents = nullptr, std::vector<uint64>* ticks = nullptr,
                  const ECS::EntityHandle* transformMovedAgent = nullptr, const ECS::EntityHandle* childAgent = nullptr,
                  bool runHierarchy = false, const AgentMove& move = {})
    {
        systems = std::make_unique<ECS::SystemManager>();
        ECS::SystemScheduleBuilder builder;
        if (transformMovedAgent || childAgent || runHierarchy)
            Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
        builder.Add<StandInSystem>("TransformHierarchy", ECS::SystemPhase::Extraction, 1, {});
        builder.Add<StandInSystem>("PhysicsWriteback", ECS::SystemPhase::Extraction, 7, {});
        builder.Add<StandInSystem>("NavigationSurfaceSystem", ECS::SystemPhase::Early, 10,
                                   {"TransformHierarchy", "PhysicsWriteback"});
        builder.Add<StandInSystem>("NavigationDebugSystem", ECS::SystemPhase::Render, 5, {});
        AddPathfindingSystemsToSchedule(builder);
        if (probedAgents)
            builder.Add<SolvedTickProbe>("SolvedTickProbe", ECS::SystemPhase::Early, 25,
                                         {"NavigationPathfindingSystem"}, probedAgents, ticks);
        if (transformMovedAgent)
            builder.Add<TransformOnlyMover>("TransformOnlyMover", ECS::SystemPhase::Early, 35,
                                            {"NavigationMovementSystem"}, *transformMovedAgent, uint64{40}, move);
        builder.BuildAndRegisterWithWaves(*systems);
    }

    // The module's schedule with its own debug drawing system; a stand-in takes the place of the scheduled bake.
    void ScheduleWithTheDebugDrawing()
    {
        systems = std::make_unique<ECS::SystemManager>();
        ECS::SystemScheduleBuilder builder;
        builder.Add<StandInSystem>("TransformHierarchy", ECS::SystemPhase::Extraction, 1, {});
        builder.Add<StandInSystem>("PhysicsWriteback", ECS::SystemPhase::Extraction, 7, {});
        builder.Add<StandInSystem>("NavigationSurfaceSystem", ECS::SystemPhase::Early, 10,
                                   {"TransformHierarchy", "PhysicsWriteback"});
        AddPathfindingSystemsToSchedule(builder);
        builder.BuildAndRegisterWithWaves(*systems);
    }

    // The hierarchy, its late pass and the module's schedule, with `root` moved by a RootWriter after the
    // hierarchy in each frame, as the physics writeback moves a body.
    template <typename RootWriter>
    void ScheduleWithARootWriter(ECS::EntityHandle root)
    {
        systems = std::make_unique<ECS::SystemManager>();
        ECS::SystemScheduleBuilder builder;
        Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
        builder.Add<RootWriter>("PhysicsWriteback", ECS::SystemPhase::Extraction, 7, {"TransformHierarchy"}, root);
        builder.Add<StandInSystem>("NavigationSurfaceSystem", ECS::SystemPhase::Early, 10,
                                   {"TransformHierarchy", "PhysicsWriteback"});
        builder.Add<StandInSystem>("NavigationDebugSystem", ECS::SystemPhase::Render, 5, {});
        AddPathfindingSystemsToSchedule(builder);
        builder.BuildAndRegisterWithWaves(*systems);
    }

    // An entity at `position` without a Parent, with its WorldTransform at the same place.
    ECS::Entity CreateRootAt(const Mathematics::WorldPosition& position)
    {
        auto root = world->Create();
        Components::Transform transform{};
        transform.Position = position;
        root.Set(transform);
        Components::WorldTransform worldTransform{};
        worldTransform.Position = position;
        root.Set(worldTransform);
        return root;
    }

    // A walker at (1.5, 1.5) two deep, under a middle entity 1 m along +X from `root`, ordered 13 m along +X.
    ECS::Entity CreateWalkerTwoDeepUnder(ECS::Entity& root)
    {
        auto middle = world->Create();
        Components::Transform middleTransform{};
        middleTransform.Position = Mathematics::WorldPosition{1.0, 0.0, 0.0};
        middle.Set(middleTransform);
        middle.Set(Components::WorldTransform{});
        middle.Set(Components::Parent{root.GetHandle()});
        auto walker = CreateAgent(1.5f, 1.5f);
        walker.GetForWrite<Components::Transform>()->Position = Mathematics::WorldPosition{-9.5, 0.0, 1.5};
        walker.Set(Components::Parent{middle.GetHandle()});
        world->ProcessCommands();
        EXPECT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {14.5f, 0.0f, 1.5f}));
        return walker;
    }

    // The drawn place and the composed WorldTransform of `walker` are one place on the ground.
    static void ExpectDrawnAtItsPlace(ECS::Entity& walker)
    {
        const auto* state = walker.Get<Components::NavigationAgentState>();
        ASSERT_GT(state->DrawnPosition.X, 2.0) << "the walker did not walk";
        const Mathematics::WorldPosition drawn = walker.Get<Components::WorldTransform>()->Position;
        constexpr float64 kMicrometer = 1.0e-6;
        EXPECT_NEAR(state->DrawnPosition.Y, 0.0, kMicrometer) << "the walker's place rose with its root";
        EXPECT_NEAR(drawn.X, state->DrawnPosition.X, kMicrometer) << "the walker is drawn away from its place";
        EXPECT_NEAR(drawn.Y, state->DrawnPosition.Y, kMicrometer);
        EXPECT_NEAR(drawn.Z, state->DrawnPosition.Z, kMicrometer);
    }

    ECS::Entity CreateAgent(float32 x, float32 z)
    {
        auto entity = world->Create();
        Components::NavigationAgent agent{};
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

    // One frame of `1 / rate` seconds, as the engine runs it.
    void RunFrame(float32 rate)
    {
        systems->Update(*world, 1.0f / rate);
        world->ProcessCommands();
    }

    void RunFor(float32 rate, float32 seconds)
    {
        const long frames = std::lround(rate * seconds);
        for (long frame = 0; frame < frames; ++frame)
            RunFrame(rate);
    }

    static Mathematics::WorldPosition DrawnPosition(ECS::Entity& agent)
    {
        return agent.Get<Components::Transform>()->GetPosition();
    }

    // The cells of every grid surface whose reservation names `agentId`. A surface without a grid is a failure.
    size_t CellsHeldBy(uint32 agentId)
    {
        size_t held = 0;
        world->Query<ECS::Read<Components::NavigationSurface>>().Each(
            [&](ECS::EntityHandle, const Components::NavigationSurface& surface)
            { held += CountCellsHeldBy(ResolveNavigationSurfaceGrid(*world, surface), agentId); });
        return held;
    }

    static size_t CountCellsHeldBy(const Pathfinding::GridMap* grid, uint32 agentId)
    {
        if (!grid)
        {
            ADD_FAILURE() << "a navigation surface has no grid";
            return 0;
        }
        size_t held = 0;
        for (uint32 z = 0; z < grid->GetSettings().Depth; ++z)
            for (uint32 x = 0; x < grid->GetSettings().Width; ++x)
                held += grid->GetCellReservation(x, z).AgentId == agentId ? 1u : 0u;
        return held;
    }

    // An agent at (1.5, 1.5) on a 16 x 16 grid of 1 m cells, ordered 13 m along +X.
    ECS::Entity OrderAnAgentAlongX()
    {
        Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
        auto agent = CreateAgent(1.5f, 1.5f);
        EXPECT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {14.5f, 0.0f, 1.5f}));
        return agent;
    }

    // The way the drawn agent faces: its rotation applied to +Z.
    static Mathematics::Vector3 DrawnForward(ECS::Entity& agent)
    {
        return agent.Get<Components::Transform>()->GetRotation().Rotate(Mathematics::Vector3{0.0f, 0.0f, 1.0f});
    }

    // Turns the agent to `degrees` about +Y in both of its transforms, as a game does.
    void FaceAgent(ECS::Entity& agent, float32 degrees)
    {
        const Mathematics::Quaternion turn =
            Mathematics::Quaternion::FromAxisAngle(Mathematics::Vector3{0.0f, 1.0f, 0.0f}, Mathematics::ToRadians(degrees));
        auto* transform = agent.GetForWrite<Components::Transform>();
        transform->Basis = Components::Transform::FromTRS(transform->Position, turn, Mathematics::Vector3{1.0f, 1.0f, 1.0f}).Basis;
        agent.GetForWrite<Components::WorldTransform>()->Basis = transform->Basis;
        world->ProcessCommands();
    }

    static void SetTurnSpeed(ECS::Entity& agent, float32 degreesPerSecond)
    {
        agent.GetForWrite<Components::NavigationAgent>()->TurnSpeed = degreesPerSecond;
    }

    std::unique_ptr<ECS::World> world;
    std::unique_ptr<ECS::SystemManager> systems;
};

} // namespace

TEST_F(NavigationAgentStepTest, TheSameTicksGiveTheSameAgentPositionAtEveryFrameRate)
{
    std::vector<Mathematics::WorldPosition> positions;
    std::vector<Mathematics::WorldPosition> steps;
    for (const float32 rate : kFrameRates)
    {
        RestartWorld();
        auto agent = OrderAnAgentAlongX();
        Schedule();
        // 0.5 s is 30 steps of 1/60 s at every rate.
        RunFor(rate, 0.5f);
        EXPECT_EQ(world->GetSimulationClock().GetTick(), 30u) << rate << " fps";
        positions.push_back(DrawnPosition(agent));
        steps.push_back(agent.Get<Components::NavigationAgentState>()->StepPosition);
    }
    ASSERT_GT(positions[0].X, 1.5) << "the agent did not walk";
    // The place in the simulation is the same to the bit.
    for (size_t index = 1; index < steps.size(); ++index)
        EXPECT_EQ(steps[index], steps[0]) << kFrameRates[index] << " fps steps the agent to another place";
    // The steps are the same; the alpha that the agent is drawn at differs by a rounding of the
    // frame deltas, well under a millimeter.
    constexpr float64 kMillimeter = 1.0e-3;
    for (size_t index = 1; index < positions.size(); ++index)
    {
        EXPECT_NEAR(positions[index].X, positions[0].X, kMillimeter)
            << kFrameRates[index] << " fps draws the agent at x " << positions[index].X << ", 30 fps at x "
            << positions[0].X;
        EXPECT_NEAR(positions[index].Z, positions[0].Z, kMillimeter) << kFrameRates[index] << " fps";
    }
}

// Four walkers in rows 2 m apart start 2 cm apart along +X, so when the second order comes at step
// 50 some are drawn less than one step before the cell edge at x = 4. Each walks unsmoothed cell
// paths, so the cell its second path starts from decides the first cell it turns to.
TEST_F(NavigationAgentStepTest, ASecondOrderWhileTheAgentWalksGivesTheSamePlaceAtEveryFrameRate)
{
    constexpr int kWalkers = 4;
    std::vector<std::vector<Mathematics::WorldPosition>> stepsByRate;
    for (const float32 rate : kFrameRates)
    {
        RestartWorld();
        Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
        std::vector<ECS::Entity> walkers;
        for (int index = 0; index < kWalkers; ++index)
        {
            const float32 z = 1.5f + 2.0f * static_cast<float32>(index);
            auto walker = CreateAgent(1.47f + 0.02f * static_cast<float32>(index), z);
            walker.GetForWrite<Components::NavigationAgent>()->SmoothPaths = false;
            world->ProcessCommands();
            EXPECT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {14.5f, 0.0f, z}));
            walkers.push_back(walker);
        }
        Schedule();
        RunFor(rate, 50.0f / 60.0f);
        // The second order comes at step 50 at every rate, while the walkers walk.
        for (auto& walker : walkers)
        {
            const float32 z = static_cast<float32>(walker.Get<Components::NavigationAgentState>()->StepPosition.Z);
            ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {0.5f, 0.0f, z + 1.0f}));
        }
        RunFor(rate, 0.5f);
        EXPECT_EQ(world->GetSimulationClock().GetTick(), 80u) << rate << " fps";
        std::vector<Mathematics::WorldPosition> steps;
        for (auto& walker : walkers)
            steps.push_back(walker.Get<Components::NavigationAgentState>()->StepPosition);
        stepsByRate.push_back(steps);
    }
    for (size_t index = 1; index < stepsByRate.size(); ++index)
        for (int walker = 0; walker < kWalkers; ++walker)
            EXPECT_EQ(stepsByRate[index][walker], stepsByRate[0][walker])
                << kFrameRates[index] << " fps steps walker " << walker << " to another place";
}

TEST_F(NavigationAgentStepTest, OnlyAMovingAgentWritesItsWorldTransform)
{
    Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
    auto agent = CreateAgent(1.5f, 1.5f);
    Schedule();
    const ECS::ComponentTypeId worldTransform = ECS::GetComponentTypeId<Components::WorldTransform>();
    RunFor(144.0f, 0.1f);

    const uint64 atRest = world->GetEntityColumnVersion(agent.GetHandle(), worldTransform);
    RunFor(144.0f, 0.1f);
    EXPECT_EQ(world->GetEntityColumnVersion(agent.GetHandle(), worldTransform), atRest)
        << "an agent at rest stamped its WorldTransform";

    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {14.5f, 0.0f, 1.5f}));
    RunFor(144.0f, 0.1f);
    EXPECT_GT(world->GetEntityColumnVersion(agent.GetHandle(), worldTransform), atRest);
    EXPECT_GT(DrawnPosition(agent).X, 1.5);
    EXPECT_EQ(DrawnPosition(agent), agent.Get<Components::WorldTransform>()->Position);
}

// The agent systems run only in Play: while the manager runs no Play-only system, as in the editor's edit mode, an
// ordered agent stays where it is. When the Play-only systems run, it walks.
TEST_F(NavigationAgentStepTest, AnOrderedAgentWalksOnlyWhilePlayOnlySystemsRun)
{
    auto agent = OrderAnAgentAlongX();
    Schedule();
    const Mathematics::WorldPosition ordered = DrawnPosition(agent);

    systems->SetRunPlayOnlySystems(false);
    RunFor(60.0f, 0.5f);
    EXPECT_EQ(DrawnPosition(agent), ordered) << "the agent moved while the Play-only systems did not run";

    systems->SetRunPlayOnlySystems(true);
    RunFor(60.0f, 0.5f);
    EXPECT_GT(DrawnPosition(agent).X, ordered.X) << "the agent did not walk";
}

// The reservation drawing outlines each cell that a walker holds, with four lines, and no other cell. In edit mode
// the movement and path systems wait and their clock stops, while the drawing goes on: after longer than a
// reservation lasts in edit mode, Play still shows the walker's reserved cells.
TEST_F(NavigationAgentStepTest, TheReservationDrawingShowsAWalkersCellsInPlayAfterTimeInEditMode)
{
    auto walker = OrderAnAgentAlongX();
    const uint32 walkerId = NavigationAgentId(walker.GetHandle());
    ScheduleWithTheDebugDrawing();
    Components::NavigationDebugSettings settings{};
    settings.ShowReservations = true;
    world->Create().Set(settings);
    world->ProcessCommands();

    systems->SetRunPlayOnlySystems(false);
    RunFor(60.0f, 3.0f);
    systems->SetRunPlayOnlySystems(true);
    RunFor(60.0f, 0.5f);

    const size_t heldCells = CellsHeldBy(walkerId);
    ASSERT_GT(heldCells, 0u) << "the walker holds no cell in Play";
    EXPECT_EQ(NavigationService::GetDebugData().Lines.size(), 4u * heldCells)
        << "the drawing does not outline exactly the " << heldCells << " cells that the walker holds";
}

TEST_F(NavigationAgentStepTest, TheDrawnAgentMovesOnEveryFrameAboveTheStepRate)
{
    for (const float32 rate : {144.0f, 240.0f})
    {
        RestartWorld();
        auto agent = OrderAnAgentAlongX();
        Schedule();
        RunFor(rate, 0.1f);
        const long frames = std::lround(rate * 0.25f);
        long moved = 0;
        Mathematics::WorldPosition last = DrawnPosition(agent);
        for (long frame = 0; frame < frames; ++frame)
        {
            RunFrame(rate);
            const Mathematics::WorldPosition drawn = DrawnPosition(agent);
            if (drawn != last)
                ++moved;
            last = drawn;
        }
        EXPECT_EQ(moved, frames) << "the agent moved on " << moved << " of " << frames << " frames at " << rate
                                 << " fps";
    }
}

TEST_F(NavigationAgentStepTest, APathRequestIsSolvedAtTheSameTickAtEveryFrameRate)
{
    std::vector<std::vector<uint64>> ticksByRate;
    for (const float32 rate : kFrameRates)
    {
        RestartWorld();
        Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
        std::vector<ECS::EntityHandle> agents;
        for (int index = 0; index < 3; ++index)
        {
            auto agent = CreateAgent(1.5f, 1.5f + 4.0f * static_cast<float32>(index));
            agents.push_back(agent.GetHandle());
            EXPECT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(),
                                                   {14.5f, 0.0f, 1.5f + 4.0f * static_cast<float32>(index)}));
        }
        std::vector<uint64> ticks(agents.size(), 0);
        Schedule(&agents, &ticks);
        // One solve a step, so the three requests land on three different steps.
        systems->GetSystem<NavigationPathfindingSystem>()->MaxPathSolvesPerFrame = 1;
        RunFor(rate, 0.25f);
        ticksByRate.push_back(ticks);
    }
    for (const uint64 tick : ticksByRate[0])
        ASSERT_NE(tick, 0u) << "a request was not solved";
    for (size_t index = 1; index < ticksByRate.size(); ++index)
        EXPECT_EQ(ticksByRate[index], ticksByRate[0]) << kFrameRates[index] << " fps solves at other ticks";
}

TEST_F(NavigationAgentStepTest, ATeleportedAgentIsNotDrawnBetweenItsOldAndNewPlace)
{
    auto agent = OrderAnAgentAlongX();
    Schedule();
    RunFor(144.0f, 0.25f);

    // A game moves the walking agent 9 m along +Z, as a teleport does.
    const Mathematics::WorldPosition teleported{DrawnPosition(agent).X, 0.0, 10.5};
    agent.GetForWrite<Components::Transform>()->Position = teleported;
    agent.GetForWrite<Components::WorldTransform>()->Position = teleported;
    world->ProcessCommands();

    for (int frame = 0; frame < 10; ++frame)
    {
        RunFrame(144.0f);
        EXPECT_GT(DrawnPosition(agent).Z, 10.0) << "frame " << frame << " draws the agent on its way from its old place";
    }
}

TEST_F(NavigationAgentStepTest, AnAgentThatASimulationSystemMovesByItsTransformStartsItsNextStepThere)
{
    auto agent = OrderAnAgentAlongX();
    const ECS::EntityHandle handle = agent.GetHandle();
    Schedule(nullptr, nullptr, &handle);
    // 40 steps at 144 fps; the mover puts the walker at z 10.5 in step 40.
    RunFor(144.0f, 40.0f / 60.0f);
    // The walker heads back to its path at 3.5 m/s, so 5 steps take it less than 0.3 m from z 10.5.
    const ECS::SimulationClock& clock = world->GetSimulationClock();
    while (clock.GetTick() < 45)
    {
        RunFrame(144.0f);
        const auto* state = agent.Get<Components::NavigationAgentState>();
        if (clock.GetTick() > 40)
            EXPECT_GT(state->StepPosition.Z, 10.0) << "step " << clock.GetTick() << " put the walker back";
        if (clock.GetTick() > 41)
            EXPECT_GT(agent.Get<Components::WorldTransform>()->Position.Z, 10.0)
                << "step " << clock.GetTick() << " drew the walker at its old place";
    }
}

// The same walker and mover at every frame rate, also below 30 fps, where a frame runs several
// steps before the hierarchy copies the moved Transform into the WorldTransform.
TEST_F(NavigationAgentStepTest, AnAgentMovedByItsTransformStepsToTheSamePlaceAtEveryFrameRate)
{
    const float32 rates[] = {20.0f, 30.0f, 60.0f, 144.0f, 240.0f};
    std::vector<Mathematics::WorldPosition> steps;
    for (const float32 rate : rates)
    {
        RestartWorld();
        auto agent = OrderAnAgentAlongX();
        const ECS::EntityHandle handle = agent.GetHandle();
        Schedule(nullptr, nullptr, &handle);
        // 1 s is 60 steps; the mover acts in step 40.
        RunFor(rate, 1.0f);
        EXPECT_EQ(world->GetSimulationClock().GetTick(), 60u) << rate << " fps";
        steps.push_back(agent.Get<Components::NavigationAgentState>()->StepPosition);
    }
    EXPECT_GT(steps[0].Z, 9.0) << "the move by the Transform was lost";
    for (size_t index = 1; index < steps.size(); ++index)
        EXPECT_EQ(steps[index], steps[0]) << rates[index] << " fps steps the walker to another place";
}

// A step puts a walking agent, or its parent, 9 m away and calls CutTransformHistory: the next frame draws the agent
// there, no frame draws it on the way, and it walks on from there. Only the WorldTransform of an agent with a parent
// tells navigation of the move.
TEST_F(NavigationAgentStepTest, AnAgentThatAStepPutsElsewhereWithACutIsThereInTheNextFrame)
{
    struct Case
    {
        const char* Name;
        bool HasParent = false;
        bool HasBody = false;
        bool MovesParent = false;
    };
    for (const Case& test : {Case{"a root"}, Case{"a child", true}, Case{"a child with a body", true, true},
                             Case{"a child whose parent is put elsewhere", true, false, true}})
    {
        for (const float32 rate : kFrameRates)
        {
            SCOPED_TRACE(::testing::Message() << test.Name << ", " << rate << " fps");
            RestartWorld();
            auto agent = OrderAnAgentAlongX();
            AgentMove move{.IsCut = true};
            ECS::EntityHandle moved = agent.GetHandle();
            if (test.HasParent)
            {
                auto parent = CreateRootAt({10.0, 0.0, 0.0});
                agent.GetForWrite<Components::Transform>()->Position.X -= 10.0;
                agent.Set(Components::Parent{parent.GetHandle()});
                move.Place.X -= 10.0;
                if (test.MovesParent)
                {
                    moved = parent.GetHandle();
                    move.Place = {10.0, 0.0, 9.0};
                }
            }
            if (test.HasBody)
                agent.Set(Components::PhysicsBody{.motionType = Physics::MotionType::Kinematic});
            world->ProcessCommands();
            Schedule(nullptr, nullptr, &moved, nullptr, false, move);
            // The walker heads back to its path at 3.5 m/s, so 5 steps take it less than 0.3 m from z 10.5.
            for (uint64 tick = 0; tick < 45;)
            {
                RunFrame(rate);
                tick = world->GetSimulationClock().GetTick();
                const float64 z = agent.Get<Components::WorldTransform>()->Position.Z;
                if (tick < 40)
                    EXPECT_LT(z, 2.0) << "step " << tick;
                else
                    EXPECT_GT(z, 10.0) << "step " << tick;
            }
            EXPECT_GT(agent.Get<Components::NavigationAgentState>()->StepPosition.Z, 10.0) << "it walks elsewhere";
        }
    }
}

// A child walker's Transform is local to its parent, so only its WorldTransform says where it is.
TEST_F(NavigationAgentStepTest, AChildAgentKeepsItsWorldPlace)
{
    Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
    auto parent = world->Create();
    Components::Transform parentTransform{};
    parentTransform.Position = Mathematics::WorldPosition{10.0, 0.0, 0.0};
    parent.Set(parentTransform);
    Components::WorldTransform parentWorld{};
    parentWorld.Position = parentTransform.Position;
    parent.Set(parentWorld);
    auto child = CreateAgent(1.5f, 1.5f);
    child.GetForWrite<Components::Transform>()->Position = Mathematics::WorldPosition{-8.5, 0.0, 1.5};
    child.Set(Components::Parent{parent.GetHandle()});
    world->ProcessCommands();
    Schedule();
    RunFor(60.0f, 0.5f);
    const auto* state = child.Get<Components::NavigationAgentState>();
    ASSERT_TRUE(state->HasStepPosition);
    EXPECT_EQ(state->StepPosition, (Mathematics::WorldPosition{1.5, 0.0, 1.5}))
        << "the step took the child's local Transform as its place";
}

// An item that a walking agent holds is a child with an offset in the agent's space. After a frame, the item is
// at the agent's world pose of that frame times its offset: extraction reads both poses after the blend.
TEST_F(NavigationAgentStepTest, AHeldItemIsAtTheAgentsPoseOfTheSameFrame)
{
    auto agent = OrderAnAgentAlongX();
    auto item = world->Create();
    Components::Transform offset{};
    offset.Position = Mathematics::WorldPosition{0.3, 1.2, 0.4};
    item.Set(offset);
    item.Set(Components::WorldTransform{});
    item.Set(Components::Parent{agent.GetHandle()});
    world->ProcessCommands();
    Schedule(nullptr, nullptr, nullptr, nullptr, true);
    RunFor(60.0f, 0.25f);

    const Mathematics::WorldPosition before = agent.Get<Components::WorldTransform>()->Position;
    RunFrame(60.0f);
    const Components::WorldTransform* agentWorld = agent.Get<Components::WorldTransform>();
    ASSERT_GT(agentWorld->Position.X - before.X, 0.01) << "the agent did not walk in the frame";

    Components::WorldTransform expected;
    Components::ComposeWorldPose(*agentWorld, offset, expected);
    const Mathematics::WorldPosition held = item.Get<Components::WorldTransform>()->Position;
    constexpr float64 kMicrometer = 1.0e-6;
    EXPECT_NEAR(held.X, expected.Position.X, kMicrometer)
        << "the item is " << expected.Position.X - held.X << " m behind the agent along X";
    EXPECT_NEAR(held.Y, expected.Position.Y, kMicrometer);
    EXPECT_NEAR(held.Z, expected.Position.Z, kMicrometer);
}

// A child walker under a root that a direct writer moves after the hierarchy. The late pass composes the walker
// again from its Transform under the moved root, so the walker is drawn at its place only when the blend writes
// that Transform in the root's space.
TEST_F(NavigationAgentStepTest, AChildWalkerUnderARootMovedInTheSameFrameIsDrawnAtItsPlace)
{
    Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
    auto root = CreateRootAt({10.0, 0.0, 0.0});
    auto walker = CreateAgent(1.5f, 1.5f);
    walker.GetForWrite<Components::Transform>()->Position = Mathematics::WorldPosition{-8.5, 0.0, 1.5};
    walker.Set(Components::Parent{root.GetHandle()});
    world->ProcessCommands();
    ASSERT_TRUE(Navigation::SetDestination(*world, walker.GetHandle(), {14.5f, 0.0f, 1.5f}));

    ScheduleWithARootWriter<RootLifter>(root.GetHandle());
    RunFor(60.0f, 0.5f);
    ExpectDrawnAtItsPlace(walker);
}

// A child agent under a root that a simulation system moves takes its place from its composed WorldTransform
// at each step. That pose is the one of the steps, not one drawn between two steps, so the same ticks give the
// same place at every frame rate.
TEST_F(NavigationAgentStepTest, AChildAgentUnderARootThatAStepMovesTakesTheSamePlaceAtEveryFrameRate)
{
    const float32 rates[] = {60.0f, 240.0f};
    std::vector<Mathematics::WorldPosition> places;
    for (const float32 rate : rates)
    {
        RestartWorld();
        Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
        auto root = CreateRootAt({4.0, 0.0, 0.0});
        auto child = CreateAgent(1.5f, 1.5f);
        child.Set(Components::Parent{root.GetHandle()});
        world->ProcessCommands();

        systems = std::make_unique<ECS::SystemManager>();
        ECS::SystemScheduleBuilder builder;
        Engine::Renderer::AddTransformHierarchyToSchedule(builder, {});
        builder.Add<RootStepMover>("RootStepMover", ECS::SystemPhase::Early, 0, {"TransformHierarchy"},
                                   root.GetHandle());
        builder.Add<StandInSystem>("PhysicsWriteback", ECS::SystemPhase::Extraction, 7, {});
        builder.Add<StandInSystem>("NavigationSurfaceSystem", ECS::SystemPhase::Early, 10,
                                   {"TransformHierarchy", "PhysicsWriteback"});
        builder.Add<StandInSystem>("NavigationDebugSystem", ECS::SystemPhase::Render, 5, {});
        AddPathfindingSystemsToSchedule(builder);
        builder.BuildAndRegisterWithWaves(*systems);
        // 1 s is 60 steps.
        RunFor(rate, 1.0f);
        EXPECT_EQ(world->GetSimulationClock().GetTick(), 60u) << rate << " fps";
        places.push_back(child.Get<Components::NavigationAgentState>()->StepPosition);
    }
    EXPECT_GT(places[0].X, 6.0) << "the child agent did not follow its root";
    EXPECT_EQ(places[1], places[0]) << "240 fps puts the child agent at another place";
}

// A walker two deep: under a middle entity under a root that a direct writer moves after the hierarchy. The
// hierarchy composed the middle's WorldTransform against the root's old pose, so the blend takes the parent's
// pose from the Transforms up the chain.
TEST_F(NavigationAgentStepTest, AWalkerTwoDeepUnderARootMovedInTheSameFrameIsDrawnAtItsPlace)
{
    Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
    auto root = CreateRootAt({10.0, 0.0, 0.0});
    auto walker = CreateWalkerTwoDeepUnder(root);
    ScheduleWithARootWriter<RootLifter>(root.GetHandle());
    RunFor(60.0f, 0.5f);
    ExpectDrawnAtItsPlace(walker);
}

TEST_F(NavigationAgentStepTest, ANewAgentIsDrawnWhereItIsSpawned)
{
    auto walker = OrderAnAgentAlongX();
    Schedule();
    RunFor(144.0f, 0.25f);

    auto spawned = CreateAgent(8.5f, 8.5f);
    const Mathematics::WorldPosition spawnedAt = DrawnPosition(spawned);
    for (int frame = 0; frame < 10; ++frame)
    {
        RunFrame(144.0f);
        EXPECT_EQ(DrawnPosition(spawned), spawnedAt) << "frame " << frame << " draws the new agent elsewhere";
    }
    EXPECT_GT(DrawnPosition(walker).X, 1.5) << "the other agent did not walk";
}

TEST_F(NavigationAgentStepTest, APausedClockHoldsTheDrawnAgent)
{
    auto agent = OrderAnAgentAlongX();
    Schedule();
    RunFor(144.0f, 0.3f);
    // The pause comes after a frame that ran a step and left part of a step, so the agent is
    // drawn between its last two steps, not on the last one.
    const ECS::SimulationClock& clock = world->GetSimulationClock();
    for (int frame = 0; frame < 6 && (clock.GetStepsThisFrame() == 0 || clock.GetAlpha() == 0.0f); ++frame)
        RunFrame(144.0f);
    ASSERT_GT(clock.GetStepsThisFrame(), 0u);
    ASSERT_GT(clock.GetAlpha(), 0.0f);
    const Mathematics::WorldPosition held = DrawnPosition(agent);
    ASSERT_GT(held.X, 1.5) << "the agent did not walk";

    world->GetSimulationClock().Pause(ECS::SimulationClock::PauseSource::Game);
    for (int frame = 0; frame < 30; ++frame)
    {
        RunFrame(144.0f);
        EXPECT_EQ(DrawnPosition(agent), held) << "paused frame " << frame << " moved the agent";
    }

    world->GetSimulationClock().Resume(ECS::SimulationClock::PauseSource::Game);
    world->GetSimulationClock().SetTimeScale(0.0);
    for (int frame = 0; frame < 30; ++frame)
    {
        RunFrame(144.0f);
        EXPECT_EQ(DrawnPosition(agent), held) << "frame " << frame << " at time scale 0 moved the agent";
    }
}

namespace
{

// Within one degree of the way: the cosine of one degree, and its sine for the other axis.
constexpr float32 kOneDegreeCosine = 0.99984769f;
constexpr float32 kOneDegreeSine = 0.017452406f;
// Radians: the float rounding of a yaw summed over 30 steps.
constexpr float32 kYawRounding = 1.0e-5f;

} // namespace

TEST_F(NavigationAgentStepTest, AnAgentThatWalksAlongXOnAGridFacesX)
{
    auto agent = OrderAnAgentAlongX();
    Schedule();
    RunFor(60.0f, 1.0f);
    ASSERT_TRUE(agent.Get<Components::NavigationAgentState>()->HasDestination) << "the agent stopped before the check";
    const Mathematics::Vector3 forward = DrawnForward(agent);
    EXPECT_GT(forward.x, kOneDegreeCosine) << "the agent faces (" << forward.x << ", " << forward.z << ")";
    EXPECT_LT(std::abs(forward.z), kOneDegreeSine);
}

TEST_F(NavigationAgentStepTest, AnAgentThatWalksAlongXOnAMeshFacesX)
{
    Testing::CreateFlatMeshSurface(*world, 16.0f);
    auto agent = CreateAgent(-6.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {6.0f, 0.0f, 0.0f}));
    Schedule();
    RunFor(60.0f, 1.0f);
    const auto* state = agent.Get<Components::NavigationAgentState>();
    ASSERT_TRUE(state->HasDestination) << "the agent stopped before the check";
    ASSERT_GE(state->CrowdAgentHandle, 0) << "the agent does not walk with the crowd";
    const Mathematics::Vector3 forward = DrawnForward(agent);
    EXPECT_GT(forward.x, kOneDegreeCosine) << "the agent faces (" << forward.x << ", " << forward.z << ")";
    EXPECT_LT(std::abs(forward.z), kOneDegreeSine);
}

// The ground is a plane at height 0: on each frame of its walk the agent is drawn at that height, in its
// Transform and in its WorldTransform, and not at the top of a cell of the mesh above the ground.
TEST_F(NavigationAgentStepTest, AnAgentThatWalksOnAMeshIsDrawnAtTheGroundsHeight)
{
    Testing::CreateFlatMeshSurface(*world, 16.0f);
    auto agent = CreateAgent(-6.0f, 0.0f);
    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {6.0f, 0.0f, 0.0f}));
    Schedule();
    constexpr float64 kMillimeter = 1.0e-3;
    float64 farthest = 0.0;
    for (int32 frame = 0; frame < 120; ++frame)
    {
        RunFrame(60.0f);
        farthest = std::max({farthest, std::abs(DrawnPosition(agent).Y),
                             std::abs(agent.Get<Components::WorldTransform>()->Position.Y)});
    }
    ASSERT_GE(agent.Get<Components::NavigationAgentState>()->CrowdAgentHandle, 0) << "the agent does not walk with the crowd";
    ASSERT_GT(DrawnPosition(agent).X, -5.0) << "the agent did not walk";
    EXPECT_LE(farthest, kMillimeter) << "the agent was drawn " << farthest << " m from the ground";
}

// At 90 degrees per second, a quarter turn takes 60 steps of 1/60 s: each step turns 1.5 degrees at most.
TEST_F(NavigationAgentStepTest, EachStepTurnsTheAgentByItsTurnSpeedAtMost)
{
    auto agent = OrderAnAgentAlongX();
    SetTurnSpeed(agent, 90.0f);
    Schedule();
    const float32 maxStepTurn = Mathematics::ToRadians(90.0f) / 60.0f;
    const ECS::SimulationClock& clock = world->GetSimulationClock();
    float32 yaw = agent.Get<Components::NavigationAgentState>()->StepYaw;
    uint64 tick = clock.GetTick();
    for (int frame = 0; frame < 30; ++frame)
    {
        RunFrame(60.0f);
        const float32 next = agent.Get<Components::NavigationAgentState>()->StepYaw;
        const float32 steps = static_cast<float32>(clock.GetTick() - tick);
        EXPECT_LE(std::abs(Mathematics::SignedAngleDifference(yaw, next)), maxStepTurn * steps + kYawRounding)
            << "step " << clock.GetTick();
        yaw = next;
        tick = clock.GetTick();
    }
    // Half a second turns the agent at most half the way to +X, and on its way.
    EXPECT_GT(yaw, Mathematics::ToRadians(30.0f));
    EXPECT_LT(yaw, Mathematics::ToRadians(45.0f) + kYawRounding);
}

TEST_F(NavigationAgentStepTest, TheSameTicksGiveTheSameFacingAtEveryFrameRate)
{
    std::vector<float32> yaws;
    std::vector<Mathematics::Vector3> forwards;
    for (const float32 rate : kFrameRates)
    {
        RestartWorld();
        auto agent = OrderAnAgentAlongX();
        // Half a second at 90 degrees per second ends half way through the turn to +X.
        SetTurnSpeed(agent, 90.0f);
        Schedule();
        RunFor(rate, 0.5f);
        EXPECT_EQ(world->GetSimulationClock().GetTick(), 30u) << rate << " fps";
        yaws.push_back(agent.Get<Components::NavigationAgentState>()->StepYaw);
        forwards.push_back(DrawnForward(agent));
    }
    ASSERT_GT(yaws[0], 0.0f) << "the agent did not turn";
    for (size_t index = 1; index < yaws.size(); ++index)
    {
        EXPECT_EQ(yaws[index], yaws[0]) << kFrameRates[index] << " fps steps the agent to another facing";
        // The drawn facing differs by the alpha's rounding of the frame deltas, well under 0.1 degree.
        EXPECT_GT(Mathematics::Vector3::Dot(forwards[index], forwards[0]), 0.9999985f)
            << kFrameRates[index] << " fps draws the agent facing (" << forwards[index].x << ", "
            << forwards[index].z << ")";
    }
}

TEST_F(NavigationAgentStepTest, ATurnSpeedOfZeroLeavesTheRotationAlone)
{
    auto agent = OrderAnAgentAlongX();
    FaceAgent(agent, -30.0f);
    SetTurnSpeed(agent, 0.0f);
    const Mathematics::Matrix3x3 authored = agent.Get<Components::Transform>()->Basis;
    Schedule();
    RunFor(144.0f, 0.5f);
    EXPECT_GT(DrawnPosition(agent).X, 2.0) << "the agent did not walk";
    EXPECT_EQ(std::memcmp(&agent.Get<Components::Transform>()->Basis, &authored, sizeof(authored)), 0)
        << "navigation turned an agent whose turn speed is 0";
}

TEST_F(NavigationAgentStepTest, AnAgentThatStopsKeepsItsFacing)
{
    Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
    auto agent = CreateAgent(1.5f, 1.5f);
    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {5.5f, 0.0f, 1.5f}));
    Schedule();
    RunFor(144.0f, 3.0f);
    ASSERT_EQ(Navigation::GetStatus(*world, agent.GetHandle()).State, Navigation::AgentState::Arrived);
    const Mathematics::Matrix3x3 arrived = agent.Get<Components::Transform>()->Basis;
    const Mathematics::Vector3 forward = DrawnForward(agent);
    EXPECT_GT(forward.x, kOneDegreeCosine) << "the agent arrived facing (" << forward.x << ", " << forward.z << ")";
    RunFor(144.0f, 1.0f);
    EXPECT_EQ(std::memcmp(&agent.Get<Components::Transform>()->Basis, &arrived, sizeof(arrived)), 0)
        << "the agent turned after it stopped";
}

// A game turns a standing agent to face -Z; ordered along +X, it turns from there, the short way.
TEST_F(NavigationAgentStepTest, AFacingThatAGameGivesIsWhereTheNextTurnStarts)
{
    Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
    auto agent = CreateAgent(1.5f, 1.5f);
    SetTurnSpeed(agent, 90.0f);
    Schedule();
    RunFor(60.0f, 0.1f);
    FaceAgent(agent, 180.0f);
    RunFor(60.0f, 0.1f);
    const float32 faced = agent.Get<Components::NavigationAgentState>()->StepYaw;
    EXPECT_GT(std::abs(faced), Mathematics::ToRadians(179.0f)) << "the step took a facing of " << faced << " rad";
    ASSERT_TRUE(Navigation::SetDestination(*world, agent.GetHandle(), {14.5f, 0.0f, 1.5f}));
    RunFor(60.0f, 0.5f);
    // At most 45 degrees of the quarter turn from 180 toward 90 degrees.
    const float32 yaw = agent.Get<Components::NavigationAgentState>()->StepYaw;
    EXPECT_GT(yaw, Mathematics::ToRadians(135.0f) - kYawRounding) << "the agent turned from another facing";
    EXPECT_LT(yaw, Mathematics::ToRadians(150.0f));
}

// A parent at the origin turned an exact quarter turn about +Y holds a child agent whose local rotation is
// the identity, so the child faces +X in the world. Ordered along +Z, the child turns to +Z in the world and
// stays there: a turn that the parent's turn adds on each step would spin it.
TEST_F(NavigationAgentStepTest, AChildAgentUnderATurnedParentFacesTheWayItWalksInTheWorld)
{
    Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
    auto parent = world->Create();
    Components::Transform parentTransform{};
    parentTransform.Basis = Mathematics::Matrix3x3::FromRows(
        Mathematics::Vector3{0.0f, 0.0f, 1.0f}, Mathematics::Vector3{0.0f, 1.0f, 0.0f}, Mathematics::Vector3{-1.0f, 0.0f, 0.0f});
    parent.Set(parentTransform);
    Components::WorldTransform parentWorld{};
    parentWorld.Basis = parentTransform.Basis;
    parent.Set(parentWorld);
    auto child = CreateAgent(1.5f, 1.5f);
    child.GetForWrite<Components::Transform>()->Position =
        Components::LocalPositionUnder(parentWorld, Mathematics::WorldPosition{1.5, 0.0, 1.5});
    child.GetForWrite<Components::WorldTransform>()->Basis = parentWorld.Basis;
    child.Set(Components::Parent{parent.GetHandle()});
    world->ProcessCommands();
    ASSERT_TRUE(Navigation::SetDestination(*world, child.GetHandle(), {1.5f, 0.0f, 14.5f}));
    const ECS::EntityHandle handle = child.GetHandle();
    Schedule(nullptr, nullptr, nullptr, &handle);
    // At the default 360 degrees per second the quarter turn takes 15 steps of 1/60 s.
    constexpr int kTurnSteps = 30;
    for (int step = 0; step < 600; ++step)
    {
        RunFrame(60.0f);
        const Mathematics::Vector3 forward{child.Get<Components::WorldTransform>()->Basis[2]};
        if (step >= kTurnSteps && forward.z <= kOneDegreeCosine)
        {
            ADD_FAILURE() << "step " << step << ": the child faces (" << forward.x << ", " << forward.z << ") in the world";
            break;
        }
    }
    EXPECT_GT(child.Get<Components::WorldTransform>()->Position.Z, 14.0) << "the child did not walk its path";
}

// A walker two deep under a root that a direct writer turns after the hierarchy, in a frame where the walker turns
// too. The blend turns the walker in the parent's pose from the Transforms up the chain, so the late pass composes
// the walker to face the way the blend drew it in the world.
TEST_F(NavigationAgentStepTest, AWalkerTwoDeepUnderARootTurnedInTheSameFrameFacesTheWayItWalksInTheWorld)
{
    Testing::CreateFlatGridSurface(*world, 16, 16, 1.0f);
    auto root = CreateRootAt({10.0, 0.0, 0.0});
    auto walker = CreateWalkerTwoDeepUnder(root);
    ScheduleWithARootWriter<RootTurner>(root.GetHandle());
    bool turnedWithTheRoot = false;
    for (int frame = 0; frame < 60; ++frame)
    {
        const Mathematics::Radians drawnBefore = walker.Get<Components::NavigationAgentState>()->DrawnYaw;
        RunFrame(60.0f);
        const auto* state = walker.Get<Components::NavigationAgentState>();
        if (state->DrawnYaw == drawnBefore)
            continue;
        turnedWithTheRoot = turnedWithTheRoot || frame == RootTurner::kTurnFrame;
        const Mathematics::Vector3 forward{walker.Get<Components::WorldTransform>()->Basis[2]};
        const float32 facing = forward.x * std::sin(state->DrawnYaw) + forward.z * std::cos(state->DrawnYaw);
        if (facing <= kOneDegreeCosine)
        {
            ADD_FAILURE() << "frame " << frame << ": the walker faces (" << forward.x << ", " << forward.z
                          << ") in the world, more than a degree from the way it was drawn";
            break;
        }
    }
    EXPECT_TRUE(turnedWithTheRoot) << "the walker did not turn in the frame where its root turned";
    const Mathematics::Vector3 forward{walker.Get<Components::WorldTransform>()->Basis[2]};
    EXPECT_GT(forward.x, kOneDegreeCosine) << "the walker faces (" << forward.x << ", " << forward.z
                                           << ") in the world, not the way it walks";
    EXPECT_GT(walker.Get<Components::NavigationAgentState>()->DrawnPosition.X, 2.0) << "the walker did not walk";
}

// At 144 fps a step frame leaves less than half a step, so the next frame runs no step. A game turns the
// walking agent on the step frame; the frame after it keeps the game's facing, and the next step starts there.
TEST_F(NavigationAgentStepTest, AGameTurnBetweenStepsOfAWalkingAgentIsWhereTheNextStepStarts)
{
    auto agent = OrderAnAgentAlongX();
    SetTurnSpeed(agent, 90.0f);
    Schedule();
    const ECS::SimulationClock& clock = world->GetSimulationClock();
    RunFor(144.0f, 0.2f);
    for (int frame = 0; frame < 4 && clock.GetStepsThisFrame() == 0; ++frame)
        RunFrame(144.0f);
    ASSERT_GT(clock.GetStepsThisFrame(), 0u);
    const auto* state = agent.Get<Components::NavigationAgentState>();
    ASSERT_NE(state->StepYaw, state->PreviousStepYaw) << "the agent does not turn, so the blend has nothing to write";

    FaceAgent(agent, 180.0f);
    const Mathematics::Matrix3x3 faced = agent.Get<Components::Transform>()->Basis;
    RunFrame(144.0f);
    ASSERT_EQ(clock.GetStepsThisFrame(), 0u);
    EXPECT_EQ(std::memcmp(&agent.Get<Components::Transform>()->Basis, &faced, sizeof(faced)), 0)
        << "the frame after the game's turn drew the agent at its own facing";

    for (int frame = 0; frame < 4 && clock.GetStepsThisFrame() == 0; ++frame)
        RunFrame(144.0f);
    ASSERT_EQ(clock.GetStepsThisFrame(), 1u);
    const float32 maxStepTurn = Mathematics::ToRadians(90.0f) / 60.0f;
    const float32 fromFaced = Mathematics::SignedAngleDifference(Mathematics::ToRadians(180.0f), state->StepYaw);
    EXPECT_LE(std::abs(fromFaced), maxStepTurn + kYawRounding)
        << "the step turned from " << state->StepYaw << " rad, not from the game's facing";
}

// The game takes the NavigationAgent of a character away, for example for a talk. The character is still drawn, and an
// animation reads its Velocity. This one is in the middle of a turn and holds no cell.
TEST_F(NavigationAgentStepTest, AWalkerWhoseNavigationAgentIsOffOrGoneStandsStillInEachPicture)
{
    for (const bool isRemoved : {false, true})
    {
        SCOPED_TRACE(isRemoved);
        RestartWorld();
        auto agent = OrderAnAgentAlongX();
        SetTurnSpeed(agent, 90.0f);
        agent.GetForWrite<Components::NavigationAgent>()->GridBody = Components::NavigationGridBody::NoCells;
        Schedule();
        RunFor(144.0f, 0.5f);
        const auto* walking = agent.Get<Components::NavigationAgentState>();
        ASSERT_GT(walking->Velocity.Length(), 1.0f);
        ASSERT_NE(walking->StepYaw, walking->PreviousStepYaw) << "setup: it does not turn";
        ASSERT_EQ(walking->CellReservationOwner, 0u) << "setup: it holds a cell";
        if (isRemoved)
            world->RemoveComponentImmediate<Components::NavigationAgent>(agent.GetHandle());
        else
            agent.SetEnabled<Components::NavigationAgent>(false);
        RunFor(144.0f, 0.1f);

        const Mathematics::WorldPosition place = DrawnPosition(agent);
        const Mathematics::Vector3 facing = DrawnForward(agent);
        for (int frame = 0; frame < 144; ++frame)
        {
            RunFrame(144.0f);
            ASSERT_EQ(DrawnPosition(agent), place) << "it trembles in picture " << frame;
            ASSERT_EQ((DrawnForward(agent) - facing).Length(), 0.0f) << "its facing swings in picture " << frame;
        }
        EXPECT_EQ(agent.Get<Components::NavigationAgentState>()->Velocity.Length(), 0.0f);
        EXPECT_NEAR(place.X, Testing::SimulatedPosition(agent).X, 1.0e-6) << "it stands at another place than its last step";
    }
}

// On a headless world, NavigationPoseBlendSystem publishes the exact current-step position
// (alpha = 1.0f) even when the simulation clock holds a partial-step alpha, without mutating
// SimulationClock::GetAlpha().
TEST_F(NavigationAgentStepTest, HeadlessWorldPublishesUnblendedCurrentStepPoseWithoutAlteringClockAlpha)
{
    auto visualAgent = OrderAnAgentAlongX();
    Schedule();
    // Run one full fixed step (1/60 s), then a half-step (0.5/60 s) so alpha == 0.5f.
    systems->Update(*world, 1.0f / 60.0f);
    systems->Update(*world, 0.5f / 60.0f);
    ASSERT_NEAR(world->GetSimulationClock().GetAlpha(), 0.5f, 1e-4f);
    const auto* visualState = visualAgent.Get<Components::NavigationAgentState>();
    ASSERT_NE(visualState, nullptr);
    ASSERT_TRUE(visualState->HasStepPosition);
    ASSERT_GT(visualState->StepPosition.X - visualState->PreviousStepPosition.X, 1e-4);
    const float64 visualDrawnX = DrawnPosition(visualAgent).X;
    const float64 visualExpectedMid =
        0.5 * (visualState->PreviousStepPosition.X + visualState->StepPosition.X);
    EXPECT_NEAR(visualDrawnX, visualExpectedMid, 1e-4) << "visual world blends at clock alpha";

    RestartWorld();
    world->SetHeadless(true);
    auto headlessAgent = OrderAnAgentAlongX();
    Schedule();
    systems->Update(*world, 1.0f / 60.0f);
    systems->Update(*world, 0.5f / 60.0f);
    EXPECT_NEAR(world->GetSimulationClock().GetAlpha(), 0.5f, 1e-4f)
        << "SimulationClock::GetAlpha() itself must stay unaltered on headless worlds";
    const auto* headlessState = headlessAgent.Get<Components::NavigationAgentState>();
    ASSERT_NE(headlessState, nullptr);
    ASSERT_TRUE(headlessState->HasStepPosition);
    EXPECT_DOUBLE_EQ(DrawnPosition(headlessAgent).X, headlessState->StepPosition.X)
        << "headless NavigationPoseBlendSystem must publish exact StepPosition (alpha = 1.0f)";
}
