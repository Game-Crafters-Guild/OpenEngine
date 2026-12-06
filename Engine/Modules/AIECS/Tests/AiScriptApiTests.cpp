// The Ai script API, called as a native script calls it: an event and a signal by name, the active state by name,
// and the program by the GUID of its asset, with each refusal and its fix.

#include "AIECS/AiEvent.h"
#include "AIECS/AiRegistry.h"
#include "AIECS/AiScriptApi.h"
#include "AIECS/AiSignal.h"
#include "AIECS/AiTaskContext.h"
#include "AIECS/AiTestWorld.h"
#include "AIECS/Assets/AiOptionSetData.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeAsset.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiCells/AiCellsSmall.h"
#include "AiRegistryTestAccess.h"
#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/AI/AiProgramLoader.h"
#include "EngineLogCapture.h"
#include "FileSystem/FileReadQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

using namespace GameEngine;
namespace AiScript = GameEngine::AIECS::Script;

namespace
{

constexpr uint64 kSeed = 5;
constexpr const char* kAlarm = "ScriptApiTest.Alarm";
const GUID kGateEnteredId("2f3c8e41-7a5b-4c6d-9e0f-1a2b3c4d5e6f");
constexpr const char* kGuardTree = R"({ "root": { "id": 1, "name": "Guard", "tasks": ["ScriptApiTest.Hold"] } })";
// Idle holds until the Alarm event or the Gate entered signal, then Alert holds. The state indices are 0 (Watch),
// 1 (Idle) and 2 (Alert).
constexpr const char* kWatchTree = R"({ "root": { "id": 1, "name": "Watch", "children": [
    { "id": 2, "name": "Idle", "tasks": ["ScriptApiTest.Hold"],
      "transitions": [ { "to": 3, "on": "event", "event": "ScriptApiTest.Alarm" },
                       { "to": 3, "on": "signal", "signal": "2f3c8e41-7a5b-4c6d-9e0f-1a2b3c4d5e6f" } ] },
    { "id": 3, "name": "Alert", "tasks": ["ScriptApiTest.Hold"] } ] } })";
// The state of id 2 is named "State 3", and the state of id 3 has no name, so its title is "State 3" too. The Alarm
// event moves the agent from the first to the second.
constexpr const char* kTitleTree = R"({ "root": { "id": 1, "name": "Post", "children": [
    { "id": 2, "name": "State 3", "tasks": ["ScriptApiTest.Hold"],
      "transitions": [ { "to": 3, "on": "event", "event": "ScriptApiTest.Alarm" } ] },
    { "id": 3, "tasks": ["ScriptApiTest.Hold"] } ] } })";

uint32 g_Enters = 0;
uint32 g_Preempted = 0;

void EnterHold(AIECS::AiTaskContext&)
{
    ++g_Enters;
}

AIECS::AiTaskStatus TickHold(AIECS::AiTaskContext&)
{
    return AIECS::AiTaskStatus::Running;
}

void ExitHold(AIECS::AiTaskContext&, AIECS::AiTaskExitReason reason)
{
    if (reason == AIECS::AiTaskExitReason::Preempted)
        ++g_Preempted;
}

// The script API reads the global registry, so the test registers there once, with the game's signals.
void RegisterOnce()
{
    static const bool registered = []
    {
        AIECS::AiRegistry& registry = AIECS::AiRegistry::Get();
        registry.RegisterTask({.Enter = &EnterHold, .Tick = &TickHold, .Exit = &ExitHold, .Name = "ScriptApiTest.Hold"});
        registry.RegisterEventType(kAlarm);
        const AIECS::AiSignal signals[] = {{kGateEnteredId, "Gate entered"}};
        EXPECT_TRUE(registry.SetSignals(signals));
        return true;
    }();
    (void)registered;
}

uint16 CompileTree(const char* text, const GUID& stableId)
{
    AIECS::AiStateTreeData data;
    std::string error;
    EXPECT_TRUE(AIECS::ParseAiStateTree(text, data, error)) << error;
    data.StableId = stableId;
    const uint16 program = AIECS::AiRegistry::Get().CompileStateTree(data);
    EXPECT_NE(program, Components::AiAgent::kNoProgram);
    return program;
}

ECS::EntityHandle CreateAgent(ECS::World& world, uint16 program, uint16 cadence = 1, ECS::EntityHandle group = {})
{
    Components::AiAgent agent;
    agent.Program = program;
    agent.Cadence = cadence;
    agent.Group = group;
    return world.Create(agent, Components::AiCellsSmall{}).GetHandle();
}

const Components::AiAgent& AgentOf(const ECS::World& world, ECS::EntityHandle entity)
{
    return *world.GetComponent<Components::AiAgent>(entity);
}

class AiScriptApiTests : public testing::Test
{
  protected:
    void SetUp() override
    {
        RegisterOnce();
        g_Enters = 0;
        g_Preempted = 0;
    }

    AIECS::AiTestWorld m_Test{AIECS::AiRegistry::Get(), kSeed};
    ECS::World& m_World = m_Test.GetWorld();
};

} // namespace

// An event posted by its name reaches the agent it names, and each agent of the group it names, at the next AI tick.
TEST_F(AiScriptApiTests, PostEventByNameReachesTheAgentAndEachAgentOfTheGroup)
{
    const uint16 watch = CompileTree(kWatchTree, GUID::Generate());
    const ECS::EntityHandle camp = m_World.CreateEntity();
    const ECS::EntityHandle guard = CreateAgent(m_World, watch);
    const ECS::EntityHandle sentry = CreateAgent(m_World, watch, 1, camp);
    const ECS::EntityHandle bell = m_World.CreateEntity();
    m_Test.Step();
    ASSERT_TRUE(AiScript::IsInState(m_World, guard, "Idle"));

    EXPECT_TRUE(AiScript::PostEvent(m_World, guard, kAlarm, bell, 3, 4));
    m_Test.Step();
    EXPECT_TRUE(AiScript::IsInState(m_World, guard, "Alert"));
    EXPECT_TRUE(AiScript::IsInState(m_World, sentry, "Idle"));

    EXPECT_TRUE(AiScript::PostEvent(m_World, camp, kAlarm, ECS::EntityHandle()));
    m_Test.Step();
    EXPECT_TRUE(AiScript::IsInState(m_World, sentry, "Alert"));
}

// A name that no loaded code registers posts nothing, and the error lists the registered events.
TEST_F(AiScriptApiTests, PostEventRefusesAnEventNameThatNoCodeRegisters)
{
    const ECS::EntityHandle guard = CreateAgent(m_World, CompileTree(kWatchTree, GUID::Generate()));
    m_Test.Step();
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        EXPECT_FALSE(AiScript::PostEvent(m_World, guard, "ScriptApiTest.Alrm", ECS::EntityHandle()));
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "no loaded code registers the AI event 'ScriptApiTest.Alrm'"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, kAlarm), 1u);
    m_Test.Step();
    EXPECT_TRUE(AiScript::IsInState(m_World, guard, "Idle"));
}

// A signal sent by its name, in any letter case, reaches each agent whose program waits for it; a name that the
// game's list does not hold sends nothing.
TEST_F(AiScriptApiTests, SendSignalByNameReachesEachAgentWhoseProgramWaitsForIt)
{
    const uint16 watch = CompileTree(kWatchTree, GUID::Generate());
    const ECS::EntityHandle first = CreateAgent(m_World, watch);
    const ECS::EntityHandle second = CreateAgent(m_World, watch);
    m_Test.Step();

    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        EXPECT_FALSE(AiScript::SendSignal(m_World, "Gate left", ECS::EntityHandle()));
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "the game's signals have no signal named 'Gate left'"), 1u);
    m_Test.Step();
    EXPECT_TRUE(AiScript::IsInState(m_World, first, "Idle"));

    EXPECT_TRUE(AiScript::SendSignal(m_World, "gate ENTERED", first, 7));
    m_Test.Step();
    EXPECT_TRUE(AiScript::IsInState(m_World, first, "Alert"));
    EXPECT_TRUE(AiScript::IsInState(m_World, second, "Alert"));
}

// The active state is the path of the last AI step, read by the names of the program file: a state above the deepest
// one is active too. An agent that has not stepped, or runs a utility program, has none.
TEST_F(AiScriptApiTests, TheActiveStateIsThePathOfTheLastStepByName)
{
    const ECS::EntityHandle guard = CreateAgent(m_World, CompileTree(kWatchTree, GUID::Generate()));
    AIECS::AiOptionSetData options;
    options.TaskNames = {"ScriptApiTest.Hold"};
    options.Options.Options.push_back({.Weight = 1.0f, .Action = 0});
    const ECS::EntityHandle worker = CreateAgent(m_World, AIECS::AiRegistry::Get().CompileProgram(options));
    EXPECT_FALSE(AiScript::IsInState(m_World, guard, "Idle"));
    EXPECT_EQ(AiScript::GetActiveState(m_World, guard), "");

    m_Test.Step();
    EXPECT_TRUE(AiScript::IsInState(m_World, guard, "Watch"));
    EXPECT_TRUE(AiScript::IsInState(m_World, guard, "Idle"));
    EXPECT_FALSE(AiScript::IsInState(m_World, guard, "Alert"));
    EXPECT_EQ(AiScript::GetActiveState(m_World, guard), "Idle");
    EXPECT_EQ(AgentOf(m_World, worker).PathDepth, 1u);
    EXPECT_FALSE(AiScript::IsInState(m_World, worker, "Idle"));
    EXPECT_EQ(AiScript::GetActiveState(m_World, worker), "");
    EXPECT_FALSE(AiScript::IsInState(m_World, m_World.CreateEntity(), "Idle"));
}

// A name that the program does not have, such as the old name of a renamed state, answers false with one warning
// for the program and the name.
TEST_F(AiScriptApiTests, IsInStateWarnsOnceForAStateNameThatTheProgramDoesNotHave)
{
    const GUID watchId = GUID::Generate();
    const ECS::EntityHandle guard = CreateAgent(m_World, CompileTree(kWatchTree, watchId));
    m_Test.Step();
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        EXPECT_FALSE(AiScript::IsInState(m_World, guard, "Resting"));
        EXPECT_FALSE(AiScript::IsInState(m_World, guard, "Resting"));
        EXPECT_TRUE(AiScript::IsInState(m_World, guard, "Idle"));
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "has no state named 'Resting'"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, watchId.ToString()), 1u);
}

// A program refuses two states of one name, but a state with no name reads as "State <id>", which a named state can
// also be. IsInState is true when any state of the name is on the path.
TEST_F(AiScriptApiTests, IsInStateIsTrueForEachStateOfTheNameOnThePath)
{
    const ECS::EntityHandle guard = CreateAgent(m_World, CompileTree(kTitleTree, GUID::Generate()));
    m_Test.Step();
    ASSERT_TRUE(AiScript::IsInState(m_World, guard, "State 3"));
    AiScript::PostEvent(m_World, guard, kAlarm, ECS::EntityHandle());
    m_Test.Step();
    EXPECT_EQ(AgentOf(m_World, guard).ActivePath[1], 2u);
    EXPECT_EQ(AiScript::GetActiveState(m_World, guard), "State 3");
    EXPECT_TRUE(AiScript::IsInState(m_World, guard, "State 3"));
}

// SetProgram with the GUID of a program moves the agent at the next AI tick, whatever its cadence: the old tasks exit
// with Preempted and the new program starts at its root. Until that step the old states stay readable. The GUID of
// the program the agent runs changes nothing.
TEST_F(AiScriptApiTests, SetProgramMovesTheAgentToTheProgramWithTheGuidAtTheNextTick)
{
    const uint16 guard = CompileTree(kGuardTree, GUID::Generate());
    const GUID watchId = GUID::Generate();
    const uint16 watch = CompileTree(kWatchTree, watchId);
    const ECS::EntityHandle agent = CreateAgent(m_World, guard, 20);
    m_Test.Step(20);
    ASSERT_TRUE(AiScript::IsInState(m_World, agent, "Guard"));
    g_Enters = 0;

    EXPECT_TRUE(AiScript::SetProgram(m_World, agent, watchId));
    EXPECT_EQ(AgentOf(m_World, agent).Program, watch);
    EXPECT_EQ(AiScript::GetActiveState(m_World, agent), "Guard");
    m_Test.Step();
    EXPECT_EQ(AgentOf(m_World, agent).PathProgram, watch);
    EXPECT_EQ(AiScript::GetActiveState(m_World, agent), "Idle");
    EXPECT_EQ(g_Preempted, 1u);
    EXPECT_EQ(g_Enters, 1u);

    EXPECT_TRUE(AiScript::SetProgram(m_World, agent, watchId));
    m_Test.Step(20);
    EXPECT_EQ(g_Preempted, 1u);
    EXPECT_EQ(g_Enters, 1u);
}

// The GUID of an asset that no program uses yet reserves a program that the engine's loader loads. Until it binds,
// the agent does not decide and keeps its states; after, it starts the new program.
TEST_F(AiScriptApiTests, SetProgramLoadsTheAssetOfAGuidThatNoProgramHasYet)
{
    TestUtils::ScopedTempDir directory(TestUtils::MakeUniqueTempDirectory("AiScriptApiTests"));
    const std::filesystem::path file = directory.Path() / "watch.scribe";
    std::ofstream(file, std::ios::binary) << kWatchTree;
    const GUID assetId = GUID::Generate();
    const auto asset = std::make_shared<AIECS::AiStateTreeAsset>(assetId, file);
    ASSERT_TRUE(asset->Load());
    JobSystem::WorkStealingThreadPool pool(1);
    FileSystem::FileReadQueue readQueue{pool};
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(&readQueue));
    assets.RegisterLoadedAsset(assetId, asset);
    AIECS::AiRegistry& registry = AIECS::AiRegistry::Get();
    AIECS::AiProgramLoader loader(registry, assets);
    // The project's asset registry is empty here; the lookup answers as it does for a project with the file.
    AIECS::AiRegistryTestAccess::SetAssetLookup(
        registry,
        [assetId](const GUID& guid, AssetType& outType)
        {
            outType = AssetType::AiStateTree;
            return guid == assetId;
        },
        {});

    const ECS::EntityHandle agent = CreateAgent(m_World, CompileTree(kGuardTree, GUID::Generate()));
    m_Test.Step();
    ASSERT_TRUE(AiScript::SetProgram(m_World, agent, assetId));
    const uint16 program = AgentOf(m_World, agent).Program;
    EXPECT_TRUE(registry.IsProgramPending(program));
    EXPECT_EQ(registry.GetStableId(program), assetId);
    m_Test.Step();
    EXPECT_TRUE(AiScript::IsInState(m_World, agent, "Guard"));
    EXPECT_EQ(g_Preempted, 0u);

    loader.Update();
    EXPECT_FALSE(registry.IsProgramPending(program));
    m_Test.Step();
    EXPECT_TRUE(AiScript::IsInState(m_World, agent, "Idle"));
    EXPECT_EQ(g_Preempted, 1u);
    assets.Shutdown();
}

// A script that holds a former GUID of a renamed asset gets the program of the current GUID that is registered, and
// no second program is reserved. The lookup finds the asset by either GUID, as the project's asset registry does.
TEST_F(AiScriptApiTests, SetProgramWithAFormerGuidFindsTheProgramOfTheCurrentGuid)
{
    AIECS::AiRegistry& registry = AIECS::AiRegistry::Get();
    const GUID current = GUID::Generate();
    const GUID former = GUID::Generate();
    const uint16 watch = CompileTree(kWatchTree, current);
    AIECS::AiRegistryTestAccess::SetAssetLookup(
        registry,
        [current, former](const GUID& guid, AssetType& outType)
        {
            outType = AssetType::AiStateTree;
            return guid == current || guid == former;
        },
        [current, former](const GUID& guid) { return guid == former ? current : guid; });
    const size_t pending = AIECS::AiRegistryTestAccess::CountPendingPrograms(registry);
    const ECS::EntityHandle agent = CreateAgent(m_World, CompileTree(kGuardTree, GUID::Generate()));

    EXPECT_TRUE(AiScript::SetProgram(m_World, agent, former));
    AIECS::AiRegistryTestAccess::SetAssetLookup(registry, {}, {});
    EXPECT_EQ(AgentOf(m_World, agent).Program, watch);
    EXPECT_EQ(AIECS::AiRegistryTestAccess::CountPendingPrograms(registry), pending);
}

// The null GUID clears the program: the next AI tick exits the old tasks, and the agent then has no active state.
TEST_F(AiScriptApiTests, TheNullGuidClearsTheProgramAndTheOldTasksExit)
{
    const ECS::EntityHandle agent = CreateAgent(m_World, CompileTree(kGuardTree, GUID::Generate()));
    m_Test.Step();
    EXPECT_TRUE(AiScript::SetProgram(m_World, agent, GUID()));
    EXPECT_EQ(AgentOf(m_World, agent).Program, Components::AiAgent::kNoProgram);
    m_Test.Step();
    EXPECT_EQ(g_Preempted, 1u);
    EXPECT_EQ(AiScript::GetActiveState(m_World, agent), "");
    EXPECT_FALSE(AiScript::IsInState(m_World, agent, "Guard"));
}

// An entity with no AiAgent, and a GUID that names no program and no asset, are refused with the fix, and the
// program does not change.
TEST_F(AiScriptApiTests, SetProgramRefusesAnEntityWithNoAgentAndAGuidWithNoProgramOrAsset)
{
    const uint16 guard = CompileTree(kGuardTree, GUID::Generate());
    const ECS::EntityHandle agent = CreateAgent(m_World, guard);
    const GUID unknown = GUID::Generate();
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        EXPECT_FALSE(AiScript::SetProgram(m_World, m_World.CreateEntity(), unknown));
        EXPECT_FALSE(AiScript::SetProgram(m_World, agent, unknown));
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "has no AiAgent, so it runs no program"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "no AI program and no asset of the project has the GUID " +
                                                       unknown.ToString()),
              1u);
    EXPECT_EQ(AgentOf(m_World, agent).Program, guard);
}

// The GUID of an asset that is not an AI program is refused with the two program file types, and the program does
// not change.
TEST_F(AiScriptApiTests, SetProgramRefusesTheGuidOfAnAssetThatIsNotAnAiProgram)
{
    AIECS::AiRegistry& registry = AIECS::AiRegistry::Get();
    const GUID texture = GUID::Generate();
    AIECS::AiRegistryTestAccess::SetAssetLookup(
        registry,
        [texture](const GUID& guid, AssetType& outType)
        {
            outType = AssetType::Texture;
            return guid == texture;
        },
        {});
    const uint16 guard = CompileTree(kGuardTree, GUID::Generate());
    const ECS::EntityHandle agent = CreateAgent(m_World, guard);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        EXPECT_FALSE(AiScript::SetProgram(m_World, agent, texture));
        Logger::Log::Flush();
    }
    AIECS::AiRegistryTestAccess::SetAssetLookup(registry, {}, {});
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NE(lines.front().find(texture.ToString()), std::string::npos) << lines.front();
    EXPECT_NE(lines.front().find(".scribe or .aioptions"), std::string::npos) << lines.front();
    EXPECT_EQ(AgentOf(m_World, agent).Program, guard);
}
