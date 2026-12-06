// The engine's Wait task: a program with no game code waits a number of AI ticks, counted from the step that entered
// the task, also after another task of a sequence and across a game save.

#include "AIECS/AiRegistry.h"
#include "AIECS/AiTestWorld.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiCells/AiCellsSmall.h"
#include "AIECS/Components/AiClock.h"
#include "AIECS/Components/AiStateTree.h"
#include "AssetCore/GUID.h"
#include "Components/Name.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Scene/SceneIO.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <string_view>

using namespace GameEngine;

namespace
{

constexpr uint64 kSeed = 5;
constexpr uint32 kNotDone = 0xFFFFFFFF;
constexpr uint32 kMostSteps = 32;

// A Wait of 2 ticks, then a Wait of 3 ticks.
constexpr const char* kTwoWaits = R"({ "root": { "id": 1, "name": "Pause", "tasks": [
    { "name": "Wait", "arguments": { "ticks": 2 } }, { "name": "Wait", "arguments": { "ticks": 3 } } ] } })";
// One Wait of 6 ticks.
constexpr const char* kOneWait =
    R"({ "root": { "id": 1, "name": "Pause", "tasks": [ { "name": "Wait", "arguments": { "ticks": 6 } } ] } })";

uint16 CompileTree(const char* text)
{
    AIECS::AiStateTreeData data;
    std::string error;
    EXPECT_TRUE(AIECS::ParseAiStateTree(text, data, error)) << error;
    data.StableId = GUID::Generate();
    return AIECS::AiRegistry::Get().CompileStateTree(data);
}

ECS::EntityHandle CreateAgent(ECS::World& world, uint16 program)
{
    const ECS::EntityHandle agent = world.CreateEntity();
    world.AddComponentImmediate(agent, Components::MakeName("Agent"));
    world.AddComponentImmediate(agent, Components::AiAgent{.Program = program});
    world.AddComponentImmediate(agent, Components::AiCellsSmall{});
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

// Writes `world` as a game save in `directory` and loads it into the cleared world of `loaded`; returns the agent.
ECS::EntityHandle SaveAndLoad(ECS::World& world, AIECS::AiTestWorld& loaded, const std::filesystem::path& directory)
{
    const std::filesystem::path path = directory / "saved.scene";
    Scene::SceneWriteOptions options;
    options.writeSimulationTick = true;
    EXPECT_TRUE(Scene::WriteSceneFile(world, path, options));
    const Scene::SceneInstantiateResult result = Scene::ReadSceneInto(loaded.GetWorld(), path, {});
    EXPECT_TRUE(result) << result.Error->message;
    Components::AiClock clock;
    clock.Seed = kSeed;
    loaded.GetWorld().SetSingleton(clock);
    return FindAgent(loaded.GetWorld());
}

uint32 CurrentTick(ECS::World& world)
{
    return world.GetSingleton<Components::AiClock>()->Tick;
}

// Steps the world until the agent's program completes, and returns the AI tick of that step; kNotDone when it does
// not complete within kMostSteps.
uint32 StepUntilDone(AIECS::AiTestWorld& test, ECS::EntityHandle agent)
{
    for (uint32 step = 0; step < kMostSteps; ++step)
    {
        test.Step();
        const Components::AiStateTree* tree = test.GetWorld().GetComponent<Components::AiStateTree>(agent);
        if (tree != nullptr && tree->State.Result != AI::StateTreeTaskStatus::Running)
            return CurrentTick(test.GetWorld());
    }
    return kNotDone;
}

} // namespace

// The second Wait enters in the step where the first one ends, so the program ends 2 + 3 ticks after it started, not
// 3 ticks after the state was entered.
TEST(AiWaitTaskTests, AWaitAfterAnotherTaskOfASequenceCountsFromItsOwnEntry)
{
    const uint16 program = CompileTree(kTwoWaits);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle agent = CreateAgent(test.GetWorld(), program);
    test.Step();
    const uint32 start = CurrentTick(test.GetWorld());

    const uint32 done = StepUntilDone(test, agent);

    EXPECT_EQ(done, start + 5);
    EXPECT_EQ(test.GetWorld().GetComponent<Components::AiStateTree>(agent)->State.Result,
              AI::StateTreeTaskStatus::Succeeded);
}

// A game save in the middle of a Wait keeps its start in the task's memory: after the load the Wait ends at the same
// tick as in the run that was never saved, with no new Enter.
TEST(AiWaitTaskTests, AWaitEndsAtTheSameTickAfterAGameSaveAndLoad)
{
    const uint16 program = CompileTree(kOneWait);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld unsaved(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle agent = CreateAgent(unsaved.GetWorld(), program);
    unsaved.Step();
    const uint32 start = CurrentTick(unsaved.GetWorld());
    unsaved.Step(2);

    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("AiWaitTaskTests")};
    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle loadedAgent = SaveAndLoad(unsaved.GetWorld(), loaded, directory.Path());
    ASSERT_TRUE(loadedAgent.IsValid());

    EXPECT_EQ(StepUntilDone(unsaved, agent), start + 6);
    EXPECT_EQ(StepUntilDone(loaded, loadedAgent), start + 6);
}

// A load into a world whose AI tick is lower than the saved start of a Wait, here a world whose clock starts again at
// tick 0 after the load: the count starts again at the first step, and the Wait does not end at once.
TEST(AiWaitTaskTests, AWaitWhoseSavedStartIsAfterTheCurrentTickCountsAgain)
{
    const uint16 program = CompileTree(kOneWait);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld unsaved(AIECS::AiRegistry::Get(), kSeed);
    unsaved.Step(20);
    CreateAgent(unsaved.GetWorld(), program);
    unsaved.Step(3);

    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("AiWaitTaskTests")};
    AIECS::AiTestWorld loaded(AIECS::AiRegistry::Get(), kSeed);
    const ECS::EntityHandle loadedAgent = SaveAndLoad(unsaved.GetWorld(), loaded, directory.Path());
    ASSERT_TRUE(loadedAgent.IsValid());
    loaded.GetWorld().GetSimulationClock().Reset();
    // The saved path takes its place at the first AI tick, with its last step moved to that tick (every saved tick is
    // 20 or later); the agent's first step after the load comes after it.
    const Components::AiStateTree* tree = nullptr;
    for (uint32 step = 0; step < kMostSteps && (tree == nullptr || tree->LastStepTick >= 20); ++step)
    {
        loaded.Step();
        tree = loaded.GetWorld().GetComponent<Components::AiStateTree>(loadedAgent);
    }
    ASSERT_NE(tree, nullptr);
    const uint32 restored = tree->LastStepTick;
    for (uint32 step = 0; step < kMostSteps && tree->LastStepTick == restored; ++step)
    {
        loaded.Step();
        tree = loaded.GetWorld().GetComponent<Components::AiStateTree>(loadedAgent);
    }
    const uint32 restart = tree->LastStepTick;
    ASSERT_LT(restart, 20u) << "the agent did not step after the load";
    ASSERT_EQ(tree->State.Result, AI::StateTreeTaskStatus::Running) << "the Wait ended at the first step after the load";

    EXPECT_EQ(StepUntilDone(loaded, loadedAgent), restart + 6);
}
