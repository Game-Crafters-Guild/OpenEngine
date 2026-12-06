// The engine's MoveTo task: a program with no game code orders an agent's NavigationAgent to a point on a baked
// surface and succeeds when the agent arrives; it fails with the navigation's reason, drops only its own order when
// its state is left, and gives its order again after a game load, which does not keep the order.

#include "AIECS/AiGroupKnowledge.h"
#include "AIECS/AiRegistry.h"
#include "AIECS/AiScriptApi.h"
#include "AIECS/AiTestWorld.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiCells/AiCellsSmall.h"
#include "AIECS/Components/AiClock.h"
#include "AIECS/Components/AiStateTree.h"
#include "AssetCore/GUID.h"
#include "Components/Name.h"
#include "Components/Navigation/NavigationAgent.h"
#include "Components/Navigation/NavigationSurface.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "EngineLogCapture.h"
#include "NavigationTestSurfaces.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "PathfindingECS/Navigation.h"
#include "PathfindingECS/NavigationScriptApi.h"
#include "PathfindingECS/NavigationService.h"
#include "PathfindingECS/Systems/Navigation/NavigationPoseBlendSystem.h"
#include "PathfindingECS/Systems/NavigationMovementSystem.h"
#include "PathfindingECS/Systems/NavigationPathfindingSystem.h"
#include "PathfindingECS/Systems/NavigationWorldHooks.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "Scene/SceneIO.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <string>
#include <vector>

using namespace GameEngine;
using Navigation::AgentState;

namespace
{

constexpr uint64 kSeed = 9;
constexpr uint32 kNotDone = 0xFFFFFFFF;
// More AI ticks than any walk of these tests takes: 20 m at 3.5 m/s is under 120 ticks at 20 ticks a second.
constexpr uint32 kMostSteps = 400;
// A simulation step that does not reach the next AI tick leaves the clock as it was; this bounds the retries.
constexpr uint32 kMostUpdatesPerTick = 64;
// The grid surface covers x and z from 0 to 16 m; the agents start at (2, 0, 2).
constexpr float64 kStart = 2.0;
constexpr float64 kArrivalTolerance = 0.5;

// Waits 4 ticks, then walks to (12, 0, 12).
constexpr const char* kErrand = R"({ "root": { "id": 1, "name": "Errand", "tasks": [
    { "name": "Wait", "arguments": { "ticks": 4 } },
    { "name": "MoveTo", "arguments": { "point": [12.0, 0.0, 12.0] } } ] } })";
constexpr const char* kWalk =
    R"({ "root": { "id": 1, "name": "Walk", "tasks": [ { "name": "MoveTo", "arguments": { "point": [12.0, 0.0, 12.0] } } ] } })";
// (60, 0, 60) is 44 m beyond the surface.
constexpr const char* kWalkOffTheSurface =
    R"({ "root": { "id": 1, "name": "Walk", "tasks": [ { "name": "MoveTo", "arguments": { "point": [60.0, 0.0, 60.0] } } ] } })";
// Go walks to (14, 0, 14) and gives way to Rest after 3 ticks, long before the agent arrives.
constexpr const char* kGoThenRest = R"({ "root": { "id": 1, "name": "Errand", "children": [
    { "id": 2, "name": "Go", "tasks": [ { "name": "MoveTo", "arguments": { "point": [14.0, 0.0, 14.0] } } ],
      "transitions": [ { "to": 3, "on": "timeout", "ticks": 3 } ] },
    { "id": 3, "name": "Rest", "tasks": [ { "name": "Wait", "arguments": { "ticks": 1000 } } ] } ] } })";
// MoveTo and a Wait of 0 ticks side by side: the "any" join stops at the Wait in the first step.
constexpr const char* kGlance = R"({ "root": { "id": 1, "name": "Glance", "join": "any", "tasks": [
    { "name": "MoveTo", "arguments": { "point": [14.0, 0.0, 14.0] } }, { "name": "Wait", "arguments": { "ticks": 0 } } ] } })";

uint16 CompileTree(const char* text)
{
    AIECS::AiStateTreeData data;
    std::string error;
    EXPECT_TRUE(AIECS::ParseAiStateTree(text, data, error)) << error;
    data.StableId = GUID::Generate();
    return AIECS::AiRegistry::Get().CompileStateTree(data);
}

// A world that runs the AI systems and, in each simulation step after them, the navigation's solve, movement and pose
// blend, in the order of the engine's schedule.
class NavigationAiWorld
{
  public:
    NavigationAiWorld()
    {
        Components::AiClock clock;
        clock.Seed = kSeed;
        m_World.SetSingleton(clock);
        AIECS::RegisterAiWorldHooks(m_World);
        PathfindingECS::RegisterNavigationWorldHooks(m_World);
        AIECS::AiTestWorld::AddAiSchedule(AIECS::AiRegistry::Get(), m_Ai);
    }

    ECS::World& GetWorld() { return m_World; }

    // Runs simulation steps until the next AI tick ran, and returns that tick.
    uint32 Step()
    {
        const float32 seconds = static_cast<float32>(m_World.GetSimulationClock().GetFixedDeltaSeconds());
        for (uint32 update = 0; update < kMostUpdatesPerTick; ++update)
        {
            m_Ai.Update(m_World, seconds);
            m_Paths.Update(m_World, seconds);
            m_Movement.Update(m_World, seconds);
            m_PoseBlend.Update(m_World, seconds);
            m_World.ProcessCommands();
            const Components::AiClock& clock = *m_World.GetSingleton<Components::AiClock>();
            if (clock.Due && clock.Tick != m_LastTick)
            {
                m_LastTick = clock.Tick;
                return m_LastTick;
            }
        }
        ADD_FAILURE() << "the simulation clock does not step";
        return m_LastTick;
    }

    // Steps until the agent's program completes, and returns the AI tick of that step; kNotDone after kMostSteps.
    uint32 StepUntilDone(ECS::EntityHandle agent)
    {
        for (uint32 step = 0; step < kMostSteps; ++step)
        {
            const uint32 tick = Step();
            const Components::AiStateTree* tree = m_World.GetComponent<Components::AiStateTree>(agent);
            if (tree != nullptr && tree->State.Result != AI::StateTreeTaskStatus::Running)
                return tick;
        }
        return kNotDone;
    }

  private:
    ECS::World m_World;
    ECS::SystemManager m_Ai;
    PathfindingECS::NavigationPathfindingSystem m_Paths;
    PathfindingECS::NavigationMovementSystem m_Movement;
    PathfindingECS::NavigationPoseBlendSystem m_PoseBlend;
    uint32 m_LastTick = AIECS::AiTestWorld::kNoTick;
};

// A walking agent named "Agent" at (2, 0, 2) that runs `program`; no program when it is kNoProgram.
ECS::EntityHandle CreateWalker(ECS::World& world, uint16 program)
{
    const ECS::EntityHandle agent = world.CreateEntity();
    world.AddComponentImmediate(agent, Components::MakeName("Agent"));
    Components::NavigationAgent navigation{};
    navigation.ReplanInterval = 0.0f;
    world.AddComponentImmediate(agent, navigation);
    Components::Transform transform{};
    transform.Position = Mathematics::WorldPosition{kStart, 0.0, kStart};
    world.AddComponentImmediate(agent, transform);
    Components::WorldTransform placed{};
    placed.Position = transform.Position;
    world.AddComponentImmediate(agent, placed);
    world.AddComponentImmediate(agent, Components::AiCellsSmall{});
    if (program != Components::AiAgent::kNoProgram)
        world.AddComponentImmediate(agent, Components::AiAgent{.Program = program});
    return agent;
}

ECS::EntityHandle FindAgent(ECS::World& world)
{
    ECS::EntityHandle found;
    world.Query<ECS::Read<Components::Name>>().Each(
        [&found](ECS::EntityHandle entity, const Components::Name& name)
        {
            if (name.View() == "Agent")
                found = entity;
        });
    return found;
}

// The horizontal distance from the agent's place in the simulation to (x, z).
float64 DistanceTo(ECS::World& world, ECS::EntityHandle agent, float64 x, float64 z)
{
    const Mathematics::WorldPosition position = PathfindingECS::Testing::SimulatedPosition(ECS::Entity(&world, agent));
    return std::hypot(position.X - x, position.Z - z);
}

AgentState StateOf(ECS::World& world, ECS::EntityHandle agent)
{
    return Navigation::GetStatus(world, agent).State;
}

class AiMoveToTaskTests : public testing::Test
{
  protected:
    void SetUp() override { PathfindingECS::NavigationService::Initialize(); }
    void TearDown() override { PathfindingECS::NavigationService::Shutdown(); }
};

} // namespace

// A program file with no game code: the agent stands for the 4 ticks of the Wait, then walks to the point of MoveTo on
// the baked surface, and the program succeeds when it arrives.
TEST_F(AiMoveToTaskTests, AProgramWithNoGameCodeWaitsThenWalksToThePointAndArrives)
{
    const uint16 program = CompileTree(kErrand);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    NavigationAiWorld test;
    ECS::World& world = test.GetWorld();
    PathfindingECS::Testing::CreateFlatGridSurface(world, 16, 16, 1.0f);
    const ECS::EntityHandle agent = CreateWalker(world, program);

    const uint32 start = test.Step();
    while (test.Step() < start + 3)
    {
    }
    EXPECT_EQ(StateOf(world, agent), AgentState::Idle) << "the agent has an order before its Wait ended";
    EXPECT_LT(DistanceTo(world, agent, kStart, kStart), 0.01) << "the agent moved before its Wait ended";

    EXPECT_NE(test.StepUntilDone(agent), kNotDone);
    EXPECT_EQ(world.GetComponent<Components::AiStateTree>(agent)->State.Result, AI::StateTreeTaskStatus::Succeeded);
    EXPECT_EQ(StateOf(world, agent), AgentState::Arrived);
    EXPECT_LT(DistanceTo(world, agent, 12.0, 12.0), kArrivalTolerance);
}

// The agent arrived at the point of an order that game code gave before the program started. MoveTo enters and ticks
// in the program's first step, while the navigation still reports that arrival: the task does not read it as its own.
TEST_F(AiMoveToTaskTests, TheArrivalOfAnEarlierOrderIsNotTheArrivalOfMoveTo)
{
    const uint16 program = CompileTree(kWalk);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    NavigationAiWorld test;
    ECS::World& world = test.GetWorld();
    PathfindingECS::Testing::CreateFlatGridSurface(world, 16, 16, 1.0f);
    const ECS::EntityHandle agent = CreateWalker(world, Components::AiAgent::kNoProgram);
    ASSERT_TRUE(Navigation::SetDestination(world, agent, {3.0, 0.0, kStart}));
    for (uint32 step = 0; step < kMostSteps && StateOf(world, agent) != AgentState::Arrived; ++step)
        test.Step();
    ASSERT_EQ(StateOf(world, agent), AgentState::Arrived);

    world.AddComponentImmediate(agent, Components::AiAgent{.Program = program});
    test.Step();

    EXPECT_EQ(world.GetComponent<Components::AiStateTree>(agent)->State.Result, AI::StateTreeTaskStatus::Running);
    EXPECT_NE(test.StepUntilDone(agent), kNotDone);
    EXPECT_LT(DistanceTo(world, agent, 12.0, 12.0), kArrivalTolerance);
}

// The navigation refuses a point off the surface: MoveTo fails at its next step, and the log names the agent and gives
// the navigation's own text for the reason.
TEST_F(AiMoveToTaskTests, AMoveToAPointOffTheSurfaceFailsWithTheNavigationsReason)
{
    const uint16 program = CompileTree(kWalkOffTheSurface);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    NavigationAiWorld test;
    ECS::World& world = test.GetWorld();
    PathfindingECS::Testing::CreateFlatGridSurface(world, 16, 16, 1.0f);
    const ECS::EntityHandle agent = CreateWalker(world, program);

    std::vector<std::string> lines;
    uint32 done = kNotDone;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        done = test.StepUntilDone(agent);
        Logger::Log::Flush();
    }

    ASSERT_NE(done, kNotDone);
    EXPECT_EQ(world.GetComponent<Components::AiStateTree>(agent)->State.Result, AI::StateTreeTaskStatus::Failed);
    const std::string reason = Navigation::FormatAgentStatus(
        {.State = AgentState::Failed, .Reason = Navigation::StatusReason::DestinationOffSurface});
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "MoveTo: the agent " + agent.ToString() + " cannot reach (60, 0, "
                                                   "60), so the task fails. " + reason),
              1u);
}

// Go is left for Rest before the agent arrives: MoveTo's exit drops its order, and the agent stands.
TEST_F(AiMoveToTaskTests, AMoveToWhoseStateIsLeftDropsItsOrder)
{
    const uint16 program = CompileTree(kGoThenRest);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    NavigationAiWorld test;
    ECS::World& world = test.GetWorld();
    PathfindingECS::Testing::CreateFlatGridSurface(world, 16, 16, 1.0f);
    const ECS::EntityHandle agent = CreateWalker(world, program);
    test.Step();
    test.Step();
    ASSERT_EQ(StateOf(world, agent), AgentState::Walking);

    test.Step();
    test.Step();

    ASSERT_EQ(AIECS::Script::GetActiveState(world, agent), "Rest");
    EXPECT_EQ(StateOf(world, agent), AgentState::Idle);
    EXPECT_FALSE(world.GetComponent<Components::NavigationAgentState>(agent)->HasDestination);
}

// Game code orders the agent to a near point while MoveTo walks it to a far one. The status is then that of the game's
// order: MoveTo does not succeed at its arrival, fails with a warning that names the other order, and its exit keeps
// the game's order, so the agent arrives at the near point.
TEST_F(AiMoveToTaskTests, AMoveToWhoseAgentGetsAnotherOrderFailsAndKeepsThatOrder)
{
    const uint16 program = CompileTree(kWalk);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    NavigationAiWorld test;
    ECS::World& world = test.GetWorld();
    PathfindingECS::Testing::CreateFlatGridSurface(world, 16, 16, 1.0f);
    const ECS::EntityHandle agent = CreateWalker(world, program);
    test.Step();
    test.Step();
    ASSERT_EQ(StateOf(world, agent), AgentState::Walking);
    ASSERT_TRUE(Navigation::SetDestination(world, agent, {3.0, 0.0, 3.0}));

    std::vector<std::string> lines;
    uint32 done = kNotDone;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        done = test.StepUntilDone(agent);
        Logger::Log::Flush();
    }

    ASSERT_NE(done, kNotDone);
    EXPECT_EQ(world.GetComponent<Components::AiStateTree>(agent)->State.Result, AI::StateTreeTaskStatus::Failed);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "MoveTo: other code gave the agent " + agent.ToString() +
                                                       " another order while the task walked it to (12, 0, 12)"),
              1u);
    for (uint32 step = 0; step < kMostSteps && StateOf(world, agent) != AgentState::Arrived; ++step)
        test.Step();
    EXPECT_EQ(StateOf(world, agent), AgentState::Arrived) << "the exit dropped the game's order";
    EXPECT_LT(DistanceTo(world, agent, 3.0, 3.0), kArrivalTolerance);
}

// Glance's Wait of 0 ticks ends in the step that enters MoveTo, so the "any" join stops MoveTo in the same step that
// gave its order: the exit drops that order, and the agent has no order after the step.
TEST_F(AiMoveToTaskTests, AMoveToLeftInTheStepThatEntersItLeavesNoOrder)
{
    const uint16 program = CompileTree(kGlance);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    NavigationAiWorld test;
    ECS::World& world = test.GetWorld();
    PathfindingECS::Testing::CreateFlatGridSurface(world, 16, 16, 1.0f);
    const ECS::EntityHandle agent = CreateWalker(world, program);

    test.Step();

    ASSERT_NE(world.GetComponent<Components::AiStateTree>(agent)->State.Result, AI::StateTreeTaskStatus::Running)
        << "the fixture needs the state to stop in its first step";
    EXPECT_EQ(StateOf(world, agent), AgentState::Idle);
    EXPECT_FALSE(world.GetComponent<Components::NavigationAgentState>(agent)->HasDestination);
}

// An agent with no NavigationAgent cannot walk: MoveTo fails, and the error names the fix.
TEST_F(AiMoveToTaskTests, AMoveToOnAnAgentWithNoNavigationAgentFailsWithTheFix)
{
    const uint16 program = CompileTree(kWalk);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    NavigationAiWorld test;
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle agent = world.CreateEntity();
    world.AddComponentImmediate(agent, Components::AiAgent{.Program = program});
    world.AddComponentImmediate(agent, Components::AiCellsSmall{});

    std::vector<std::string> lines;
    uint32 done = kNotDone;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        done = test.StepUntilDone(agent);
        Logger::Log::Flush();
    }

    ASSERT_NE(done, kNotDone);
    EXPECT_EQ(world.GetComponent<Components::AiStateTree>(agent)->State.Result, AI::StateTreeTaskStatus::Failed);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "has no NavigationAgent, so it cannot walk and the task fails. Add a "
                                                   "NavigationAgent to the agent."),
              1u);
}

// A game save does not keep the navigation's order: the loaded agent stands with no order. MoveTo, which the load does
// not enter again, gives the order again from its memory at its first step, and the agent arrives.
TEST_F(AiMoveToTaskTests, AfterAGameLoadMoveToGivesItsOrderAgainAndTheAgentArrives)
{
    const uint16 program = CompileTree(kWalk);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("AiMoveToTaskTests")};
    const std::filesystem::path path = directory.Path() / "saved.scene";
    const float64 startDistance = std::hypot(12.0 - kStart, 12.0 - kStart);
    {
        NavigationAiWorld unsaved;
        ECS::World& world = unsaved.GetWorld();
        PathfindingECS::Testing::CreateFlatGridSurface(world, 16, 16, 1.0f);
        const ECS::EntityHandle agent = CreateWalker(world, program);
        for (uint32 step = 0; step < 10; ++step)
            unsaved.Step();
        ASSERT_EQ(StateOf(world, agent), AgentState::Walking);
        // The save holds only the agent: the loaded world bakes its own surface.
        std::vector<ECS::EntityHandle> ground;
        world.Query<ECS::Read<Components::NavigationSurface>>().Each(
            [&ground](ECS::EntityHandle entity, const Components::NavigationSurface&) { ground.push_back(entity); });
        world.Query<ECS::Read<Components::PhysicsBody>>().Each(
            [&ground](ECS::EntityHandle entity, const Components::PhysicsBody&) { ground.push_back(entity); });
        world.DestroyEntitiesImmediate(ground);
        Scene::SceneWriteOptions options;
        options.writeSimulationTick = true;
        ASSERT_TRUE(Scene::WriteSceneFile(world, path, options));
    }

    // The load clears the world, so the surface is baked after it.
    NavigationAiWorld loaded;
    ECS::World& world = loaded.GetWorld();
    const Scene::SceneInstantiateResult result = Scene::ReadSceneInto(world, path, {});
    ASSERT_TRUE(result) << result.Error->message;
    Components::AiClock clock;
    clock.Seed = kSeed;
    world.SetSingleton(clock);
    PathfindingECS::Testing::CreateFlatGridSurface(world, 16, 16, 1.0f);
    const ECS::EntityHandle agent = FindAgent(world);
    ASSERT_TRUE(agent.IsValid());
    // The transform hierarchy, which this world does not run, places a loaded entity where its Transform is.
    Components::WorldTransform placed{};
    placed.Position = world.GetComponent<Components::Transform>(agent)->Position;
    placed.Version = 1u;
    world.AddComponentImmediate(agent, placed);
    ASSERT_EQ(StateOf(world, agent), AgentState::Idle) << "the save kept the order";
    ASSERT_LT(DistanceTo(world, agent, 12.0, 12.0), startDistance - 0.5) << "the agent did not walk before the save";

    loaded.Step();
    EXPECT_NE(StateOf(world, agent), AgentState::Idle) << "MoveTo did not give its order again";
    EXPECT_NE(loaded.StepUntilDone(agent), kNotDone);
    EXPECT_EQ(world.GetComponent<Components::AiStateTree>(agent)->State.Result, AI::StateTreeTaskStatus::Succeeded);
    EXPECT_LT(DistanceTo(world, agent, 12.0, 12.0), kArrivalTolerance);
}
