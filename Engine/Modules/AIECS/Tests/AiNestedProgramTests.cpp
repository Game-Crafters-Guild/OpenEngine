// A state of a program file runs another program file (its "program"): the registry links the states of the run file
// below the run state, and the agent runs both as one program. The order of checks, the completion, the reload of
// each file, a game save and the path trace keep the path through both files.
#include "AI/StateTree/StateTreeProgram.h"
#include "AIECS/AiArgument.h"
#include "AIECS/AiArguments.h"
#include "AIECS/AiEvent.h"
#include "AIECS/AiRegistry.h"
#include "AIECS/AiScriptApi.h"
#include "AIECS/AiScriptNames.h"
#include "AIECS/AiSignal.h"
#include "AIECS/AiStateTreeProgram.h"
#include "AIECS/AiTaskContext.h"
#include "AIECS/AiTestWorld.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeAsset.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiCells/AiCellsLarge.h"
#include "AIECS/Components/AiCells/AiCellsSmall.h"
#include "AIECS/Components/AiClock.h"
#include "AIECS/Components/AiEntityParameters.h"
#include "AIECS/Components/AiPathTrace.h"
#include "AIECS/Components/AiStateTree.h"
#include "AiRegistryTestAccess.h"
#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Components/Name.h"
#include "ECS/ECSTemplates.h"
#include "ECS/ModuleRegistration.h"
#include "ECS/World.h"
#include "Engine/AI/AiProgramLoader.h"
#include "EngineLogCapture.h"
#include "FileSystem/FileReadQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Scene/SceneIO.h"
#include "TestTempDir.h"
#include "Types/Fnv1a.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;

namespace
{

constexpr const char* kFleeToken = "@FLEE@";
constexpr const char* kSelfToken = "@SELF@";

// Flee runs one task; Run is its one child.
constexpr const char* kFlee = R"({ "parameters": [ { "id": 7, "name": "Threat" } ],
  "root": { "id": 1, "name": "Flee", "children": [ { "id": 2, "name": "Run", "tasks": ["Nested.Run"] } ] } })";
// Flee with a sibling of Run: Run stays.
constexpr const char* kFleeWithRest = R"({ "parameters": [ { "id": 7, "name": "Threat" } ],
  "root": { "id": 1, "name": "Flee", "children": [ { "id": 2, "name": "Run", "tasks": ["Nested.Run"] },
    { "id": 3, "name": "Rest", "tasks": ["Nested.Hold"] } ] } })";
// Flee with Run under another id: Run is gone.
constexpr const char* kFleeWithOtherRun = R"({ "parameters": [ { "id": 7, "name": "Threat" } ],
  "root": { "id": 1, "name": "Flee", "children": [ { "id": 5, "name": "Run", "tasks": ["Nested.Run"] } ] } })";
// Run leaves for Rest on the flag, as the run state of kDeerOnFlag does.
constexpr const char* kFleeOnFlag = R"({ "root": { "id": 1, "name": "Flee", "children": [
    { "id": 2, "name": "Run", "tasks": ["Nested.Run"], "transitions": [ { "to": 3, "on": "condition", "condition": "Nested.Flag" } ] },
    { "id": 3, "name": "Rest", "tasks": ["Nested.Hold"] } ] } })";
// The root of Flee waits for the flag.
constexpr const char* kFleeWaits = R"({ "root": { "id": 1, "name": "Flee", "enterIf": "Nested.Flag", "children": [
    { "id": 2, "name": "Run", "tasks": ["Nested.Run"] } ] } })";
// Run keeps one cell of task memory and cools down.
constexpr const char* kFleeTallies = R"({ "root": { "id": 1, "name": "Flee", "children": [
    { "id": 2, "name": "Run", "tasks": ["Nested.Tally"], "modifiers": [ { "kind": "cooldown", "ticks": 5 } ] } ] } })";
// Run reads the entity of the parameter Threat.
constexpr const char* kFleeVisits = R"({ "parameters": [ { "id": 7, "name": "Threat" } ],
  "root": { "id": 1, "name": "Flee", "children": [
    { "id": 2, "name": "Run", "tasks": [ { "name": "Nested.Visit", "arguments": { "target": { "parameter": 7 } } } ] } ] } })";
// Run waits for a signal that no outer state waits for.
constexpr const char* kFleeOnHorn = R"({ "root": { "id": 1, "name": "Flee", "children": [
    { "id": 2, "name": "Run", "tasks": ["Nested.Run"], "transitions": [ { "to": 3, "on": "signal", "signal": "6b0d7c4e-2f1a-4c3b-9e8d-1a2b3c4d5e6f" } ] },
    { "id": 3, "name": "Rest", "tasks": ["Nested.Hold"] } ] } })";
// Run keeps 40 cells of task memory.
constexpr const char* kFleeWide = R"({ "root": { "id": 1, "name": "Flee", "children": [
    { "id": 2, "name": "Run", "tasks": ["Nested.Wide"] } ] } })";
// Six levels.
constexpr const char* kDeep = R"({ "root": { "id": 1, "children": [ { "id": 2, "children": [ { "id": 3, "children": [
    { "id": 4, "children": [ { "id": 5, "children": [ { "id": 6, "tasks": ["Nested.Hold"] } ] } ] } ] } ] } ] } })";

// Run away runs Flee; its result chooses Graze or Hide.
constexpr const char* kDeer = R"({ "root": { "id": 1, "name": "Deer", "children": [
    { "id": 2, "name": "Run away", "program": { "asset": "@FLEE@" },
      "transitions": [ { "to": 3, "on": "completion", "result": "succeeded" }, { "to": 4, "on": "completion", "result": "failed" } ] },
    { "id": 3, "name": "Graze", "tasks": ["Nested.Hold"] },
    { "id": 4, "name": "Hide", "tasks": ["Nested.Hold"] } ] } })";
// kDeer with Graze renamed.
constexpr const char* kDeerRenamed = R"({ "root": { "id": 1, "name": "Deer", "children": [
    { "id": 2, "name": "Run away", "program": { "asset": "@FLEE@" },
      "transitions": [ { "to": 3, "on": "completion", "result": "succeeded" }, { "to": 4, "on": "completion", "result": "failed" } ] },
    { "id": 3, "name": "Feed", "tasks": ["Nested.Hold"] },
    { "id": 4, "name": "Hide", "tasks": ["Nested.Hold"] } ] } })";
// Run away leaves for Hide on the flag.
constexpr const char* kDeerOnFlag = R"({ "root": { "id": 1, "name": "Deer", "children": [
    { "id": 2, "name": "Run away", "program": { "asset": "@FLEE@" },
      "transitions": [ { "to": 4, "on": "condition", "condition": "Nested.Flag" } ] },
    { "id": 4, "name": "Hide", "tasks": ["Nested.Hold"] } ] } })";
// Run away has a task of its own that succeeds at once.
constexpr const char* kDeerDone = R"({ "root": { "id": 1, "name": "Deer", "children": [
    { "id": 2, "name": "Run away", "tasks": ["Nested.Done"], "program": { "asset": "@FLEE@" },
      "transitions": [ { "to": 3, "on": "completion" } ] },
    { "id": 3, "name": "Graze", "tasks": ["Nested.Hold"] } ] } })";
// Run away keeps two cells of task memory; Graze runs Flee too.
constexpr const char* kDeerTwice = R"({ "root": { "id": 1, "name": "Deer", "children": [
    { "id": 2, "name": "Run away", "tasks": ["Nested.Pair"], "program": { "asset": "@FLEE@" } },
    { "id": 3, "name": "Graze", "program": { "asset": "@FLEE@" } } ] } })";
// Run away keeps 30 cells of task memory.
constexpr const char* kDeerWide = R"({ "root": { "id": 1, "name": "Deer", "children": [
    { "id": 2, "name": "Run away", "tasks": ["Nested.Thirty"], "program": { "asset": "@FLEE@" } } ] } })";
// Run away gives the parameter Wolf for Flee's Threat.
constexpr const char* kDeerGives = R"({ "parameters": [ { "id": 1, "name": "Wolf" } ], "root": { "id": 1, "name": "Deer", "children": [
    { "id": 2, "name": "Run away", "program": { "asset": "@FLEE@", "parameters": [ { "id": 7, "parameter": 1 } ] } } ] } })";
// Run away gives no entity for Flee's Threat.
constexpr const char* kDeerGivesNothing = R"({ "parameters": [ { "id": 1, "name": "Wolf" } ], "root": { "id": 1, "name": "Deer", "children": [
    { "id": 2, "name": "Run away", "program": { "asset": "@FLEE@" } } ] } })";
// A state named Run, as Flee has one.
constexpr const char* kDeerWithRun = R"({ "root": { "id": 1, "name": "Deer", "children": [
    { "id": 2, "name": "Run away", "program": { "asset": "@FLEE@" } },
    { "id": 3, "name": "Run", "tasks": ["Nested.Hold"] } ] } })";
// Run away is at level 4.
constexpr const char* kDeerDeep = R"({ "root": { "id": 1, "name": "Deer", "children": [ { "id": 2, "children": [
    { "id": 3, "children": [ { "id": 4, "name": "Run away", "program": { "asset": "@FLEE@" } } ] } ] } ] } })";
// Guard runs itself.
constexpr const char* kGuardRunsItself = R"({ "root": { "id": 1, "name": "Guard", "children": [
    { "id": 4, "name": "Search", "program": { "asset": "@SELF@" } } ] } })";
// Guard runs Flee, and Flee (as kFleeRunsSelf) runs Guard.
constexpr const char* kFleeRunsSelf = R"({ "root": { "id": 1, "name": "Flee", "children": [
    { "id": 9, "name": "Return", "program": { "asset": "@SELF@" } } ] } })";
constexpr const char* kRunStateWithChildren = R"({ "root": { "id": 1, "children": [
    { "id": 2, "program": { "asset": "3f2a1b4c-0d5e-4f60-8a71-92b3c4d5e6f7" }, "children": [ { "id": 3 } ] } ] } })";

constexpr const char* kNextToken = "@NEXT@";
// Hop runs the file of @NEXT@.
constexpr const char* kMid = R"({ "parameters": [ { "id": 3, "name": "Prey" } ], "root": { "id": 1, "name": "Mid", "children": [
    { "id": 2, "name": "Hop", "program": { "asset": "@NEXT@" } } ] } })";
// Back runs the file of @NEXT@.
constexpr const char* kCub = R"({ "root": { "id": 1, "name": "Cub", "children": [
    { "id": 2, "name": "Back", "program": { "asset": "@NEXT@" } } ] } })";
// Hop gives its Prey to the parameter 9 of the file of @NEXT@.
constexpr const char* kMidGivesNine = R"({ "parameters": [ { "id": 3, "name": "Prey" } ], "root": { "id": 1, "name": "Mid", "children": [
    { "id": 2, "name": "Hop", "program": { "asset": "@NEXT@", "parameters": [ { "id": 9, "parameter": 3 } ] } } ] } })";
constexpr const char* kDash = R"({ "root": { "id": 1, "name": "Dash", "children": [
    { "id": 2, "name": "Sprint", "tasks": ["Nested.Hold"] } ] } })";
// Lookout takes the id @ID@.
constexpr const char* kDeerWithLookout = R"({ "root": { "id": 1, "name": "Deer", "children": [
    { "id": 2, "name": "Run away", "program": { "asset": "@FLEE@" } },
    { "id": @ID@, "name": "Lookout", "tasks": ["Nested.Hold"] } ] } })";
// The entity of cells 2 and 3, and in Flee the entity of cells 3 and 4.
constexpr const char* kDeerWithCells = R"({ "entityCells": [2], "root": { "id": 1, "name": "Deer", "children": [
    { "id": 2, "name": "Run away", "program": { "asset": "@FLEE@" } } ] } })";
constexpr const char* kFleeWithCells = R"({ "entityCells": [3], "root": { "id": 1, "name": "Flee", "tasks": ["Nested.Hold"] } })";
// Four levels.
constexpr const char* kFour = R"({ "root": { "id": 1, "children": [ { "id": 2, "children": [ { "id": 3, "children": [
    { "id": 4, "tasks": ["Nested.Hold"] } ] } ] } ] } })";
// Run away keeps 24 cells of task memory.
constexpr const char* kDeerTwentyFour = R"({ "root": { "id": 1, "name": "Deer", "children": [
    { "id": 2, "name": "Run away", "tasks": ["Nested.TwentyFour"], "program": { "asset": "@FLEE@" } } ] } })";
// The files of the wide chain: F0 to F22 each run the next file from 4 states, and F23 is one state.
constexpr int kChainFiles = 24;
constexpr int kChainWidth = 4;

constexpr uint64 kSeed = 31;
const GUID kHorn("6b0d7c4e-2f1a-4c3b-9e8d-1a2b3c4d5e6f");

// What the tasks of the tests did, in call order. The tests that log run their decisions on the calling thread.
std::vector<std::string> g_Log;
std::vector<AIECS::AiTaskExitReason> g_RunExits;
AIECS::AiTaskStatus g_RunResult = AIECS::AiTaskStatus::Running;
bool g_Flag = false;
std::vector<ECS::EntityHandle> g_Visited;

void EnterRun(AIECS::AiTaskContext&)
{
    g_Log.push_back("enter Run");
}

AIECS::AiTaskStatus TickRun(AIECS::AiTaskContext&)
{
    g_Log.push_back("tick Run");
    return g_RunResult;
}

void ExitRun(AIECS::AiTaskContext&, AIECS::AiTaskExitReason reason)
{
    g_RunExits.push_back(reason);
}

AIECS::AiTaskStatus TickHold(AIECS::AiTaskContext&)
{
    return AIECS::AiTaskStatus::Running;
}

AIECS::AiTaskStatus TickDone(AIECS::AiTaskContext&)
{
    return AIECS::AiTaskStatus::Succeeded;
}

// Counts its ticks in its one cell of task memory; the cells belong to the agent, so any thread may run it.
AIECS::AiTaskStatus TickTally(AIECS::AiTaskContext& context)
{
    ++context.GetMemory()[0];
    return context.GetMemory()[0] % 3 == 0 ? AIECS::AiTaskStatus::Succeeded : AIECS::AiTaskStatus::Running;
}

AIECS::AiTaskStatus TickVisit(AIECS::AiTaskContext& context)
{
    g_Visited.push_back(context.GetArguments().GetEntity(0, context.GetWorld(), context.GetAgent()));
    return AIECS::AiTaskStatus::Running;
}

void ReadFlag(const ECS::World&, const AIECS::AiArguments&, std::span<const ECS::EntityHandle> agents,
              std::span<uint8> out)
{
    for (size_t index = 0; index < agents.size(); ++index)
        out[index] = g_Flag ? 1 : 0;
}

const AIECS::AiArgument kVisitArguments[] = {{.Name = "target", .Type = AIECS::AiArgumentType::Entity}};

void RegisterTasks(AIECS::AiRegistry& registry)
{
    registry.RegisterTask({.Enter = &EnterRun, .Tick = &TickRun, .Exit = &ExitRun, .Name = "Nested.Run"});
    registry.RegisterTask({.Tick = &TickHold, .Name = "Nested.Hold"});
    registry.RegisterTask({.Tick = &TickDone, .Name = "Nested.Done"});
    registry.RegisterTask({.Tick = &TickTally, .Name = "Nested.Tally", .MemoryCells = 1});
    registry.RegisterTask({.Tick = &TickHold, .Name = "Nested.Pair", .MemoryCells = 2});
    registry.RegisterTask({.Tick = &TickHold, .Name = "Nested.Wide", .MemoryCells = 40});
    registry.RegisterTask({.Tick = &TickHold, .Name = "Nested.Thirty", .MemoryCells = 30});
    registry.RegisterTask({.Tick = &TickHold, .Name = "Nested.TwentyFour", .MemoryCells = 24});
    registry.RegisterTask({.Tick = &TickVisit, .Name = "Nested.Visit", .Arguments = kVisitArguments});
    registry.RegisterCondition(&ReadFlag, "Nested.Flag");
}

// The engine's registry, which the script API and the scene schemas read, with the tasks of the tests.
AIECS::AiRegistry& EngineRegistry()
{
    static const bool registered = []
    {
        RegisterTasks(AIECS::AiRegistry::Get());
        return true;
    }();
    (void)registered;
    return AIECS::AiRegistry::Get();
}

// `text` with each `token` written as `value`.
std::string WithText(std::string text, std::string_view token, const std::string& value)
{
    for (size_t at = text.find(token); at != std::string::npos; at = text.find(token, at + value.size()))
        text.replace(at, token.size(), value);
    return text;
}

// `text` with each `token` written as `guid`.
std::string WithGuid(std::string text, std::string_view token, const GUID& guid)
{
    return WithText(std::move(text), token, guid.ToString());
}

// The id that the link gives state `fileId` of the file `file` that the state `runStateId` runs: a 64-bit FNV-1a hash
// of the three, folded to 32 bits.
uint32 RunFileStateId(uint32 runStateId, const GUID& file, uint32 fileId)
{
    uint64 hash = Hashing::Fnv1a64Value(Hashing::kFnv1a64OffsetBasis, runStateId);
    hash = Hashing::Fnv1a64Value(hash, file.GetData());
    hash = Hashing::Fnv1a64Value(hash, fileId);
    return static_cast<uint32>(hash ^ (hash >> 32));
}

// File `index` of the wide chain: four states that each run `next`, or one state when `next` is null.
std::string ChainFile(int index, const GUID& next)
{
    if (next.IsNull())
        return R"({ "root": { "id": 1, "name": "F)" + std::to_string(index) + R"(", "tasks": ["Nested.Hold"] } })";
    std::string children;
    for (int child = 0; child < kChainWidth; ++child)
        children += std::string(child == 0 ? "" : ", ") + R"({ "id": )" + std::to_string(child + 2) +
                    R"(, "name": "Run )" + std::to_string(child + 1) + R"(", "program": { "asset": ")" +
                    next.ToString() + R"(" } })";
    return R"({ "root": { "id": 1, "name": "F)" + std::to_string(index) + R"(", "children": [ )" + children + " ] } }";
}

// The errors or the warnings that `step` logs.
template <typename Step>
std::vector<std::string> CaptureLog(Logger::LogLevel level, Step step)
{
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, level);
    step();
    Logger::Log::Flush();
    return lines;
}

class AiNestedProgramTests : public testing::Test
{
  protected:
    void SetUp() override
    {
        g_Log.clear();
        g_RunExits.clear();
        g_RunResult = AIECS::AiTaskStatus::Running;
        g_Flag = false;
        g_Visited.clear();
        RegisterTasks(m_Registry);
    }

    // Writes `text` as the file `name` and loads it as an asset with the GUID `id`.
    SharedPtr<AIECS::AiStateTreeAsset> MakeFile(std::string_view name, const std::string& text,
                                               const GUID& id = GUID::Generate())
    {
        const std::filesystem::path path = m_Directory.Path() / name;
        std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
        auto asset = std::make_shared<AIECS::AiStateTreeAsset>(id, path);
        EXPECT_TRUE(asset->Load()) << name;
        return asset;
    }

    // Saves `text` as the file of `asset` and reloads the asset.
    static void Rewrite(AIECS::AiStateTreeAsset& asset, const std::string& text)
    {
        std::ofstream(asset.GetPath().OnDisk(), std::ios::binary | std::ios::trunc) << text;
        ASSERT_EQ(asset.Reload(), ReloadOutcome::Reloaded);
    }

    // Flee as a file of the registry, and the outer file `outer` that runs it, loaded as a program.
    uint16 LoadDeer(const char* outer, const char* flee = kFlee)
    {
        m_Flee = MakeFile("Flee.scribe", flee);
        AIECS::AiRegistryTestAccess::AddProgramFile(m_Registry, m_Flee);
        m_Deer = MakeFile("Deer.scribe", WithGuid(outer, kFleeToken, m_Flee->GetGUID()));
        return m_Registry.LoadStateTree(m_Deer);
    }

    static ECS::EntityHandle AddAgent(ECS::World& world, uint16 program)
    {
        return world.Create(Components::AiAgent{.Program = program}, Components::AiCellsSmall{}).GetHandle();
    }

    // The names of the agent's active states in the program of `registry`, from the root down.
    static std::vector<std::string> PathNamesIn(const AIECS::AiRegistry& registry, const ECS::World& world,
                                                ECS::EntityHandle agent)
    {
        const Components::AiAgent& state = *world.GetComponent<Components::AiAgent>(agent);
        const AIECS::AiStateTreeProgram* program = registry.FindStateTree(state.Program);
        std::vector<std::string> names;
        for (uint8 depth = 0; depth < state.PathDepth && program != nullptr; ++depth)
            names.push_back(program->StateNames[state.ActivePath[depth]]);
        return names;
    }

    std::vector<std::string> PathNames(const ECS::World& world, ECS::EntityHandle agent) const
    {
        return PathNamesIn(m_Registry, world, agent);
    }

    TestUtils::ScopedTempDir m_Directory{TestUtils::MakeUniqueTempDirectory("AiNestedProgramTests")};
    AIECS::AiRegistry m_Registry;
    SharedPtr<AIECS::AiStateTreeAsset> m_Flee;
    SharedPtr<AIECS::AiStateTreeAsset> m_Deer;
};

using Path = std::vector<std::string>;

} // namespace

TEST_F(AiNestedProgramTests, AStateRunsTheProgramThatItNames)
{
    const uint16 program = LoadDeer(kDeer);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(m_Registry, kSeed);
    const ECS::EntityHandle agent = AddAgent(test.GetWorld(), program);

    test.Step();

    EXPECT_EQ(PathNames(test.GetWorld(), agent), (Path{"Deer", "Run away", "Flee", "Run"}));
    EXPECT_EQ(g_Log, (std::vector<std::string>{"enter Run", "tick Run"}));
}

TEST_F(AiNestedProgramTests, TheRunStateCompletesWithTheResultOfTheNestedRoot)
{
    const uint16 program = LoadDeer(kDeer);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(m_Registry, kSeed);
    const ECS::EntityHandle succeeds = AddAgent(test.GetWorld(), program);
    test.Step();
    g_RunResult = AIECS::AiTaskStatus::Succeeded;
    test.Step(2);
    EXPECT_EQ(PathNames(test.GetWorld(), succeeds), (Path{"Deer", "Graze"}));
    EXPECT_EQ(g_RunExits, std::vector<AIECS::AiTaskExitReason>{AIECS::AiTaskExitReason::Completed});

    g_RunResult = AIECS::AiTaskStatus::Failed;
    g_RunExits.clear();
    const ECS::EntityHandle fails = AddAgent(test.GetWorld(), program);
    test.Step(2);
    EXPECT_EQ(PathNames(test.GetWorld(), fails), (Path{"Deer", "Hide"}));
    EXPECT_EQ(g_RunExits, std::vector<AIECS::AiTaskExitReason>{AIECS::AiTaskExitReason::Failed});
}

TEST_F(AiNestedProgramTests, ATransitionOfTheRunStateExitsTheNestedTasksWithPreempted)
{
    const uint16 program = LoadDeer(kDeerOnFlag);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(m_Registry, kSeed);
    const ECS::EntityHandle agent = AddAgent(test.GetWorld(), program);
    test.Step();
    ASSERT_EQ(PathNames(test.GetWorld(), agent).size(), 4u);

    g_Flag = true;
    test.Step();

    EXPECT_EQ(PathNames(test.GetWorld(), agent), (Path{"Deer", "Hide"}));
    EXPECT_EQ(g_RunExits, std::vector<AIECS::AiTaskExitReason>{AIECS::AiTaskExitReason::Preempted});
}

TEST_F(AiNestedProgramTests, AnOuterTransitionFiresBeforeANestedTransitionOnTheSameEvent)
{
    const uint16 program = LoadDeer(kDeerOnFlag, kFleeOnFlag);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(m_Registry, kSeed);
    const ECS::EntityHandle agent = AddAgent(test.GetWorld(), program);
    test.Step();

    g_Flag = true;
    test.Step();

    EXPECT_EQ(PathNames(test.GetWorld(), agent), (Path{"Deer", "Hide"})) << "not Flee's Rest";
}

TEST_F(AiNestedProgramTests, ATaskOfTheRunStateThatEndsItPreemptsTheNestedProgram)
{
    const uint16 program = LoadDeer(kDeerDone);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(m_Registry, kSeed);
    const ECS::EntityHandle agent = AddAgent(test.GetWorld(), program);

    test.Step(2);

    EXPECT_EQ(PathNames(test.GetWorld(), agent), (Path{"Deer", "Graze"}));
    EXPECT_EQ(g_RunExits, std::vector<AIECS::AiTaskExitReason>{AIECS::AiTaskExitReason::Preempted});
}

TEST_F(AiNestedProgramTests, TheNestedRootWaitsForItsEnterCondition)
{
    const uint16 program = LoadDeer(kDeer, kFleeWaits);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(m_Registry, kSeed);
    const ECS::EntityHandle agent = AddAgent(test.GetWorld(), program);
    test.Step();
    EXPECT_EQ(PathNames(test.GetWorld(), agent), (Path{"Deer", "Run away"}));

    g_Flag = true;
    test.Step();

    EXPECT_EQ(PathNames(test.GetWorld(), agent), (Path{"Deer", "Run away", "Flee", "Run"}));
}

TEST_F(AiNestedProgramTests, NestedTaskMemoryFollowsTheMemoryOfTheRunState)
{
    const uint16 program = LoadDeer(kDeerTwice, kFleeTallies);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    const AI::StateTreeProgram& compiled = m_Registry.FindStateTree(program)->Program;

    // Pair takes cells 0 and 1; the Tally below Run away takes cell 2, and the Tally below Graze takes cell 0.
    std::vector<uint16> tallyOffsets;
    for (const AI::StateTreeProgram::Task& task : compiled.GetTasks())
    {
        if (task.MemoryCells == 1)
            tallyOffsets.push_back(task.MemoryOffset);
    }
    EXPECT_EQ(tallyOffsets.size(), 2u);
    EXPECT_NE(std::find(tallyOffsets.begin(), tallyOffsets.end(), uint16{2}), tallyOffsets.end());
    EXPECT_EQ(compiled.GetTaskMemoryCellCount(), 3u);
}

TEST_F(AiNestedProgramTests, TwoRunStatesShareTheirMemoryCells)
{
    const uint16 program = LoadDeer(kDeerTwice, kFleeTallies);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    const AI::StateTreeProgram& compiled = m_Registry.FindStateTree(program)->Program;
    std::vector<uint16> tallyOffsets;
    for (const AI::StateTreeProgram::Task& task : compiled.GetTasks())
    {
        if (task.MemoryCells == 1)
            tallyOffsets.push_back(task.MemoryOffset);
    }
    ASSERT_EQ(tallyOffsets.size(), 2u);
    EXPECT_EQ(std::min(tallyOffsets[0], tallyOffsets[1]), 0u) << "the Tally below Graze takes the cells of Pair";
}

TEST_F(AiNestedProgramTests, AProgramThatDoesNotFitWithItsNestedProgramIsRefusedAndTheTextNamesTheNestedShare)
{
    uint16 program = 0;
    const std::vector<std::string> errors =
        CaptureLog(Logger::LogLevel::Error, [&] { program = LoadDeer(kDeerWide, kFleeWide); });
    EXPECT_EQ(program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "needs 70 cells of task memory (40 of them for Flee.scribe, which "
                                                    "Run away (state 2) runs)"),
              1u);
}

TEST_F(AiNestedProgramTests, AProgramThatRunsItselfIsRefusedWithTheChain)
{
    const GUID guard = GUID::Generate();
    const auto itself = MakeFile("Guard.scribe", WithGuid(kGuardRunsItself, kSelfToken, guard), guard);
    uint16 program = 0;
    std::vector<std::string> errors =
        CaptureLog(Logger::LogLevel::Error, [&] { program = m_Registry.LoadStateTree(itself); });
    EXPECT_EQ(program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "Guard.scribe: Search (state 4) runs Guard.scribe, its own file. A "
                                                    "program cannot run itself."),
              1u);

    const GUID patrol = GUID::Generate();
    const auto search = MakeFile("Search.scribe", WithGuid(kFleeRunsSelf, kSelfToken, patrol));
    AIECS::AiRegistryTestAccess::AddProgramFile(m_Registry, search);
    const auto outer = MakeFile("Patrol.scribe", WithGuid(kDeer, kFleeToken, search->GetGUID()), patrol);
    errors = CaptureLog(Logger::LogLevel::Error, [&] { program = m_Registry.LoadStateTree(outer); });
    EXPECT_EQ(program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "Patrol.scribe: Run away (state 2) runs Search.scribe, and Return "
                                                    "(state 9) of Search.scribe runs Patrol.scribe again."),
              1u);
}

TEST_F(AiNestedProgramTests, APathDeeperThanEightStatesThroughANestedProgramIsRefusedWithTheFix)
{
    uint16 program = 0;
    const std::vector<std::string> errors =
        CaptureLog(Logger::LogLevel::Error, [&] { program = LoadDeer(kDeerDeep, kDeep); });
    EXPECT_EQ(program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "Deer.scribe: Run away (state 4) is at level 4 and runs Flee.scribe, "
                                                    "which is 6 levels deep. A path is at most 8 states deep. Move Run "
                                                    "away (state 4) up, or make Flee.scribe less deep."),
              1u);
}

TEST_F(AiNestedProgramTests, ANestedItemReadsTheEntityThatTheRunStateGivesItsParameter)
{
    const uint16 program = LoadDeer(kDeerGives, kFleeVisits);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(m_Registry, kSeed);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle wolf = world.CreateEntity();
    const ECS::EntityHandle agent = AddAgent(world, program);
    Components::AiEntityParameters parameters;
    parameters.Set(1, wolf);
    world.AddComponentImmediate(agent, parameters);

    test.Step();

    EXPECT_EQ(g_Visited, std::vector<ECS::EntityHandle>{wolf});
}

TEST_F(AiNestedProgramTests, ANestedParameterThatTheRunStateDoesNotGiveIsRefusedWithTheFix)
{
    uint16 program = 0;
    const std::vector<std::string> errors =
        CaptureLog(Logger::LogLevel::Error, [&] { program = LoadDeer(kDeerGivesNothing, kFleeVisits); });
    EXPECT_EQ(program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "Deer.scribe: Run away (state 2) runs Flee.scribe and gives no entity "
                                                    "for its parameter 'Threat' (id 7), which the task 'Nested.Visit' of "
                                                    "Run (state 2) of Flee.scribe reads. Add { \"id\": 7"),
              1u);
}

TEST_F(AiNestedProgramTests, ARunStateWithChildrenIsRefusedWithTheFix)
{
    AIECS::AiStateTreeData data;
    std::string error;
    EXPECT_FALSE(AIECS::ParseAiStateTree(kRunStateWithChildren, data, error));
    EXPECT_EQ(error, "root.children[0]: a state with 'program' cannot have 'children', 'policy' or 'utility': the "
                     "program is its one child. Move the children into a state of their own, or remove 'program'.");
}

TEST_F(AiNestedProgramTests, AnOptionSetFileInARunStateIsRefusedWithTheFix)
{
    const GUID options = GUID::Generate();
    AIECS::AiRegistryTestAccess::SetAssetLookup(
        m_Registry,
        [&options](const GUID& guid, AssetType& outType)
        {
            outType = guid == options ? AssetType::AiOptionSet : AssetType::AiStateTree;
            return true;
        },
        {});
    const auto deer = MakeFile("Deer.scribe", WithGuid(kDeer, kFleeToken, options));
    uint16 program = 0;
    const std::vector<std::string> errors =
        CaptureLog(Logger::LogLevel::Error, [&] { program = m_Registry.LoadStateTree(deer); });
    EXPECT_EQ(program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "which is an option set file, and a state runs only a .scribe "
                                                    "program. Write the options as the children of a state with the "
                                                    "policy \"utility\"."),
              1u);
    EXPECT_TRUE(AIECS::AiRegistryTestAccess::GetMissingProgramFiles(m_Registry).empty());
}

TEST_F(AiNestedProgramTests, ACompileOfDataWithNoAssetRefusesAStateThatRunsAProgram)
{
    AIECS::AiStateTreeData data;
    std::string error;
    ASSERT_TRUE(AIECS::ParseAiStateTree(WithGuid(kDeer, kFleeToken, GUID::Generate()), data, error)) << error;
    uint16 program = 0;
    const std::vector<std::string> errors =
        CaptureLog(Logger::LogLevel::Error, [&] { program = m_Registry.CompileStateTree(data); });
    EXPECT_EQ(program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "Load the file as an asset with AiRegistry::LoadStateTree."), 1u);
}

TEST_F(AiNestedProgramTests, TwoFilesMayHaveAStateOfOneName)
{
    const uint16 program = LoadDeer(kDeerWithRun);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    const std::vector<std::string>& names = m_Registry.FindStateTree(program)->StateNames;
    EXPECT_EQ(std::count(names.begin(), names.end(), "Run"), 2);
}

TEST_F(AiNestedProgramTests, IsInStateFindsANestedStateByItsName)
{
    AIECS::AiRegistry& registry = EngineRegistry();
    const auto flee = MakeFile("Flee.scribe", kFlee);
    AIECS::AiRegistryTestAccess::AddProgramFile(registry, flee);
    const uint16 program =
        registry.LoadStateTree(MakeFile("Deer.scribe", WithGuid(kDeer, kFleeToken, flee->GetGUID())));
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(registry, kSeed);
    const ECS::EntityHandle agent = AddAgent(test.GetWorld(), program);
    test.Step();

    EXPECT_TRUE(AIECS::Script::IsInState(test.GetWorld(), agent, "Run"));
    EXPECT_TRUE(AIECS::Script::IsInState(test.GetWorld(), agent, "Run away"));
    EXPECT_EQ(AIECS::Script::GetActiveState(test.GetWorld(), agent), "Run");
}

TEST_F(AiNestedProgramTests, TwoUsesOfOneFileKeepTheirOwnMemoryAndCooldowns)
{
    const uint16 program = LoadDeer(kDeerTwice, kFleeTallies);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    const AIECS::AiStateTreeProgram& linked = *m_Registry.FindStateTree(program);
    EXPECT_EQ(linked.Program.GetCooldownSlotCount(), 2u) << "one cooldown for the Run of each use";
    std::vector<uint32> runIds;
    for (size_t state = 0; state < linked.StateNames.size(); ++state)
    {
        if (linked.StateNames[state] == "Run")
            runIds.push_back(linked.Program.GetStates()[state].StableId);
    }
    ASSERT_EQ(runIds.size(), 2u);
    EXPECT_NE(runIds[0], runIds[1]);
}

TEST_F(AiNestedProgramTests, ASaveOfTheNestedFileReachesTheAgentsOfEachProgramThatRunsIt)
{
    const uint16 deer = LoadDeer(kDeer);
    const auto wolf = MakeFile("Wolf.scribe", WithGuid(kDeerRenamed, kFleeToken, m_Flee->GetGUID()));
    const uint16 wolfProgram = m_Registry.LoadStateTree(wolf);
    ASSERT_NE(wolfProgram, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(m_Registry, kSeed);
    AddAgent(test.GetWorld(), deer);
    AddAgent(test.GetWorld(), wolfProgram);
    test.Step();

    Rewrite(*m_Flee, kFleeWithOtherRun);
    test.Step();

    EXPECT_EQ(g_RunExits, (std::vector<AIECS::AiTaskExitReason>{AIECS::AiTaskExitReason::Reloaded,
                                                                 AIECS::AiTaskExitReason::Reloaded}));
}

TEST_F(AiNestedProgramTests, AReloadOfTheNestedFileKeepsTheNestedStatesThatStay)
{
    const uint16 program = LoadDeer(kDeer);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(m_Registry, kSeed);
    const ECS::EntityHandle agent = AddAgent(test.GetWorld(), program);
    test.Step();
    g_Log.clear();

    Rewrite(*m_Flee, kFleeWithRest);
    test.Step();

    EXPECT_TRUE(g_RunExits.empty());
    EXPECT_EQ(g_Log, std::vector<std::string>{"tick Run"}) << "no Enter";
    EXPECT_EQ(PathNames(test.GetWorld(), agent), (Path{"Deer", "Run away", "Flee", "Run"}));
    EXPECT_EQ(m_Registry.FindStateTree(program)->StateNames.size(), 7u) << "the program has Rest";
}

TEST_F(AiNestedProgramTests, AReloadThatRemovesANestedStateExitsItsTasksWithReloaded)
{
    const uint16 program = LoadDeer(kDeer);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(m_Registry, kSeed);
    AddAgent(test.GetWorld(), program);
    test.Step();

    Rewrite(*m_Flee, kFleeWithOtherRun);
    test.Step();

    EXPECT_EQ(g_RunExits, std::vector<AIECS::AiTaskExitReason>{AIECS::AiTaskExitReason::Reloaded});
}

TEST_F(AiNestedProgramTests, AReloadOfTheOuterFileKeepsThePathThroughTheNestedProgram)
{
    const uint16 program = LoadDeer(kDeer);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(m_Registry, kSeed);
    const ECS::EntityHandle agent = AddAgent(test.GetWorld(), program);
    test.Step();
    g_Log.clear();

    Rewrite(*m_Deer, WithGuid(kDeerRenamed, kFleeToken, m_Flee->GetGUID()));
    test.Step();

    EXPECT_TRUE(g_RunExits.empty());
    EXPECT_EQ(g_Log, std::vector<std::string>{"tick Run"});
    EXPECT_EQ(PathNames(test.GetWorld(), agent), (Path{"Deer", "Run away", "Flee", "Run"}));
    EXPECT_EQ(m_Registry.FindStateTree(program)->StateNames[2], "Feed") << "the program is the new one";
}

TEST_F(AiNestedProgramTests, ANestedFileThatTheLinkRefusesKeepsTheRunningProgram)
{
    const uint16 program = LoadDeer(kDeer);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(m_Registry, kSeed);
    const ECS::EntityHandle agent = AddAgent(test.GetWorld(), program);
    test.Step();

    Rewrite(*m_Flee, WithGuid(kFleeRunsSelf, kSelfToken, m_Deer->GetGUID()));
    const std::vector<std::string> errors = CaptureLog(Logger::LogLevel::Error, [&] { test.Step(3); });

    EXPECT_EQ(TestLog::CountLinesContaining(errors, "A program cannot run itself."), 1u);
    EXPECT_EQ(errors.size(), 1u);
    EXPECT_TRUE(g_RunExits.empty());
    EXPECT_EQ(PathNames(test.GetWorld(), agent), (Path{"Deer", "Run away", "Flee", "Run"}));
}

TEST_F(AiNestedProgramTests, AProgramIsPendingUntilItsNestedAssetHasLoaded)
{
    const auto flee = MakeFile("Flee.scribe", kFlee);
    const auto deer = MakeFile("Deer.scribe", WithGuid(kDeer, kFleeToken, flee->GetGUID()));
    const uint16 program = m_Registry.LoadStateTree(deer);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    EXPECT_TRUE(m_Registry.IsProgramPending(program));
    EXPECT_EQ(AIECS::AiRegistryTestAccess::GetMissingProgramFiles(m_Registry), std::vector<GUID>{flee->GetGUID()});
    EXPECT_EQ(AIECS::AiRegistryTestAccess::CountPendingPrograms(m_Registry), 0u) << "the loader does not load Deer again";

    JobSystem::WorkStealingThreadPool pool(1);
    FileSystem::FileReadQueue readQueue{pool};
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(&readQueue));
    assets.RegisterLoadedAsset(flee->GetGUID(), flee);
    {
        AIECS::AiProgramLoader loader(m_Registry, assets);
        // The test's files are not in a project.
        AIECS::AiRegistryTestAccess::SetAssetLookup(m_Registry, {}, {});
        loader.Update();
    }
    EXPECT_FALSE(m_Registry.IsProgramPending(program));
    EXPECT_TRUE(AIECS::AiRegistryTestAccess::GetMissingProgramFiles(m_Registry).empty());
    AIECS::AiTestWorld test(m_Registry, kSeed);
    const ECS::EntityHandle agent = AddAgent(test.GetWorld(), program);
    test.Step();
    EXPECT_EQ(PathNames(test.GetWorld(), agent), (Path{"Deer", "Run away", "Flee", "Run"}));
    assets.Shutdown();
}

TEST_F(AiNestedProgramTests, OnePathTraceRecordHoldsTheStatesOfBothFiles)
{
    const uint16 program = LoadDeer(kDeer);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(m_Registry, kSeed);
    const ECS::EntityHandle agent = AddAgent(test.GetWorld(), program);
    test.GetWorld().AddComponentImmediate(agent, Components::AiPathTrace{});

    test.Step();

    const Components::AiPathTrace& trace = *test.GetWorld().GetComponent<Components::AiPathTrace>(agent);
    ASSERT_EQ(trace.Count, 1u);
    const AIECS::AiPathTraceRecord& record = trace.Records[0];
    ASSERT_EQ(record.Depth, 4u);
    const AIECS::AiStateTreeProgram& linked = *m_Registry.FindStateTree(program);
    std::vector<GUID> files;
    std::vector<uint32> fileIds;
    for (uint8 depth = 0; depth < record.Depth; ++depth)
    {
        files.push_back(linked.Files[linked.StateFiles[record.States[depth]]]);
        fileIds.push_back(linked.StateFileIds[record.States[depth]]);
    }
    EXPECT_EQ(files, (std::vector<GUID>{m_Deer->GetGUID(), m_Deer->GetGUID(), m_Flee->GetGUID(), m_Flee->GetGUID()}));
    EXPECT_EQ(fileIds, (std::vector<uint32>{1, 2, 1, 2}));
}

TEST_F(AiNestedProgramTests, ANestedProgramGivesTheSameTraceOnOneThreadAndOnAllWorkers)
{
    const uint16 program = LoadDeer(kDeerTwice, kFleeTallies);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    JobSystem::WorkStealingThreadPool jobs;
    ASSERT_GT(jobs.GetWorkerCount(), 1u);
    AIECS::AiTestWorld serial(m_Registry, kSeed);
    AIECS::AiTestWorld parallel(m_Registry, kSeed, &jobs);
    std::vector<ECS::EntityHandle> agents;
    for (AIECS::AiTestWorld* test : {&serial, &parallel})
    {
        agents.clear();
        for (int agent = 0; agent < 64; ++agent)
        {
            agents.push_back(AddAgent(test->GetWorld(), program));
            test->GetWorld().AddComponentImmediate(agents.back(), Components::AiPathTrace{});
        }
        test->Step(24);
    }
    for (const ECS::EntityHandle agent : agents)
    {
        const Components::AiPathTrace& left = *serial.GetWorld().GetComponent<Components::AiPathTrace>(agent);
        const Components::AiPathTrace& right = *parallel.GetWorld().GetComponent<Components::AiPathTrace>(agent);
        ASSERT_EQ(left.Count, right.Count);
        EXPECT_EQ(std::memcmp(left.Records.data(), right.Records.data(), sizeof(left.Records)), 0);
    }
}

TEST_F(AiNestedProgramTests, TheWriterKeepsAStatesProgramAndItsParameters)
{
    AIECS::AiStateTreeData data;
    std::string error;
    ASSERT_TRUE(AIECS::ParseAiStateTree(WithGuid(kDeerGives, kFleeToken, GUID::Generate()), data, error)) << error;
    ASSERT_EQ(data.Source.States[1].ProgramParameters.size(), 1u);

    std::string written;
    ASSERT_TRUE(AIECS::WriteAiStateTree(data.Source, written, error)) << error;
    AIECS::AiStateTreeData again;
    ASSERT_TRUE(AIECS::ParseAiStateTree(written, again, error)) << error;
    const AIECS::AiStateTreeSource::StateText& state = again.Source.States[1];
    EXPECT_EQ(state.Program, data.Source.States[1].Program);
    ASSERT_EQ(state.ProgramParameters.size(), 1u);
    EXPECT_EQ(state.ProgramParameters[0].Id, 7u);
    EXPECT_EQ(state.ProgramParameters[0].Parameter, 1u);
    std::string writtenAgain;
    ASSERT_TRUE(AIECS::WriteAiStateTree(again.Source, writtenAgain, error)) << error;
    EXPECT_EQ(writtenAgain, written);
}

// A signal that only a state of the run file waits for reaches the agent.
TEST_F(AiNestedProgramTests, ASignalThatOnlyANestedStateWaitsForReachesIt)
{
    const AIECS::AiSignal horn{kHorn, "Horn"};
    ASSERT_TRUE(m_Registry.SetSignals(std::span(&horn, 1)));
    const uint16 program = LoadDeer(kDeer, kFleeOnHorn);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(m_Registry, kSeed);
    const ECS::EntityHandle agent = AddAgent(test.GetWorld(), program);
    test.Step();

    ASSERT_TRUE(AIECS::SendAiSignal(test.GetWorld(), m_Registry.FindSignal("Horn"), {}));
    test.Step();

    EXPECT_EQ(PathNames(test.GetWorld(), agent), (Path{"Deer", "Run away", "Flee", "Rest"}));
}

// A module reload that removes a task of the run file stops the program until the task registers again.
TEST_F(AiNestedProgramTests, AModuleReloadThatRemovesANestedTaskStopsTheProgramUntilItRegistersAgain)
{
    ECS::SetActiveRegistrationModule("NestedModule", 1);
    m_Registry.RegisterTask({.Tick = &TickHold, .Name = "Nested.Module"});
    ECS::ClearActiveRegistrationModule();
    m_Flee = MakeFile("Flee.scribe", R"({ "root": { "id": 1, "tasks": ["Nested.Module"] } })");
    AIECS::AiRegistryTestAccess::AddProgramFile(m_Registry, m_Flee);
    const uint16 program =
        m_Registry.LoadStateTree(MakeFile("Deer.scribe", WithGuid(kDeer, kFleeToken, m_Flee->GetGUID())));
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    ASSERT_TRUE(m_Registry.IsProgramRunnable(program));

    m_Registry.RetireSupersededModuleRegistrations("NestedModule", 2);
    EXPECT_FALSE(m_Registry.IsProgramRunnable(program));

    ECS::SetActiveRegistrationModule("NestedModule", 2);
    m_Registry.RegisterTask({.Tick = &TickHold, .Name = "Nested.Module"});
    ECS::ClearActiveRegistrationModule();
    EXPECT_TRUE(m_Registry.IsProgramRunnable(program));
}

TEST_F(AiNestedProgramTests, ACycleThatDoesNotReturnToTheOuterFileIsRefusedWithTheChain)
{
    const GUID mid = GUID::Generate();
    const auto cub = MakeFile("Cub.scribe", WithGuid(kCub, kNextToken, mid));
    AIECS::AiRegistryTestAccess::AddProgramFile(
        m_Registry, MakeFile("Mid.scribe", WithGuid(kMid, kNextToken, cub->GetGUID()), mid));
    AIECS::AiRegistryTestAccess::AddProgramFile(m_Registry, cub);
    const auto deer = MakeFile("Deer.scribe", WithGuid(kDeer, kFleeToken, mid));
    uint16 program = 0;
    const std::vector<std::string> errors =
        CaptureLog(Logger::LogLevel::Error, [&] { program = m_Registry.LoadStateTree(deer); });
    EXPECT_EQ(program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "Deer.scribe: Run away (state 2) runs Mid.scribe, Hop (state 2) of "
                                                    "Mid.scribe runs Cub.scribe, and Back (state 2) of Cub.scribe runs "
                                                    "Mid.scribe again. A program cannot run itself."),
              1u);
}

TEST_F(AiNestedProgramTests, AReloadOfTheOuterFileThatNamesANewRunFileCompilesWhenTheFileArrives)
{
    const uint16 program = LoadDeer(kDeer);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(m_Registry, kSeed);
    const ECS::EntityHandle agent = AddAgent(test.GetWorld(), program);
    test.Step();
    const auto dash = MakeFile("Dash.scribe", kDash);

    Rewrite(*m_Deer, WithGuid(kDeer, kFleeToken, dash->GetGUID()));
    test.Step();
    EXPECT_EQ(PathNames(test.GetWorld(), agent), (Path{"Deer", "Run away", "Flee", "Run"}));
    EXPECT_EQ(AIECS::AiRegistryTestAccess::GetMissingProgramFiles(m_Registry), std::vector<GUID>{dash->GetGUID()});

    AIECS::AiRegistryTestAccess::AddProgramFile(m_Registry, dash);
    test.Step();
    EXPECT_EQ(PathNames(test.GetWorld(), agent), (Path{"Deer", "Run away", "Dash", "Sprint"}));
    EXPECT_EQ(g_RunExits, std::vector<AIECS::AiTaskExitReason>{AIECS::AiTaskExitReason::Reloaded});
}

TEST_F(AiNestedProgramTests, AProgramFileThatTheProjectDoesNotHaveIsRefusedWithTheFix)
{
    AIECS::AiRegistryTestAccess::SetAssetLookup(m_Registry, [](const GUID&, AssetType&) { return false; }, {});
    const GUID gone = GUID::Generate();
    const auto deer = MakeFile("Deer.scribe", WithGuid(kDeer, kFleeToken, gone));
    uint16 program = 0;
    const std::vector<std::string> errors =
        CaptureLog(Logger::LogLevel::Error, [&] { program = m_Registry.LoadStateTree(deer); });
    EXPECT_EQ(program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "Deer.scribe: Run away (state 2) runs " + gone.ToString() +
                                                        ", but the project has no asset with this GUID."),
              1u);
    EXPECT_TRUE(AIECS::AiRegistryTestAccess::GetMissingProgramFiles(m_Registry).empty());
}

TEST_F(AiNestedProgramTests, TwoStatesWithOneIdAreRefusedWithTheFix)
{
    const GUID flee("5b1c2d3e-4f50-4a61-9b72-c3d4e5f60718");
    const uint32 rootId = RunFileStateId(2, flee, 1);
    AIECS::AiRegistryTestAccess::AddProgramFile(m_Registry, MakeFile("Flee.scribe", kFlee, flee));
    const auto deer = MakeFile(
        "Deer.scribe", WithText(WithGuid(kDeerWithLookout, kFleeToken, flee), "@ID@", std::to_string(rootId)));
    uint16 program = 0;
    const std::vector<std::string> errors =
        CaptureLog(Logger::LogLevel::Error, [&] { program = m_Registry.LoadStateTree(deer); });
    EXPECT_EQ(program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "Deer.scribe: Flee (state 1) of Flee.scribe and Lookout (state " +
                                                        std::to_string(rootId) +
                                                        ") of Deer.scribe get the same id in the program. Change the "
                                                        "id of one of the two states in its file."),
              1u);
}

TEST_F(AiNestedProgramTests, ARunStateThatGivesAParameterTheRunFileDoesNotHaveIsRefusedWithTheOuterFile)
{
    m_Flee = MakeFile("Flee.scribe", kFlee);
    const auto mid = MakeFile("Mid.scribe", WithGuid(kMidGivesNine, kNextToken, m_Flee->GetGUID()));
    AIECS::AiRegistryTestAccess::AddProgramFile(m_Registry, m_Flee);
    AIECS::AiRegistryTestAccess::AddProgramFile(m_Registry, mid);
    const auto deer = MakeFile("Deer.scribe", WithGuid(kDeer, kFleeToken, mid->GetGUID()));
    uint16 program = 0;
    const std::vector<std::string> errors =
        CaptureLog(Logger::LogLevel::Error, [&] { program = m_Registry.LoadStateTree(deer); });
    EXPECT_EQ(program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "Deer.scribe: Mid.scribe: Hop (state 2) gives an entity to the "
                                                    "parameter 9 of Flee.scribe, which Flee.scribe does not have."),
              1u);
}

TEST_F(AiNestedProgramTests, TwoFilesWhoseEntityCellsShareACellAreRefused)
{
    uint16 program = 0;
    const std::vector<std::string> errors =
        CaptureLog(Logger::LogLevel::Error, [&] { program = LoadDeer(kDeerWithCells, kFleeWithCells); });
    EXPECT_EQ(program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(TestLog::CountLinesContaining(
                  errors, "Deer.scribe: the 'entityCells' of Flee.scribe and of the programs that run it share a cell."),
              1u);
}

TEST_F(AiNestedProgramTests, ARunFileThatDoesNotLoadKeepsTheProgramPendingWithOneError)
{
    const GUID gone = GUID::Generate();
    const uint16 program = m_Registry.LoadStateTree(MakeFile("Deer.scribe", WithGuid(kDeer, kFleeToken, gone)));
    ASSERT_TRUE(m_Registry.IsProgramPending(program));
    JobSystem::WorkStealingThreadPool pool(1);
    FileSystem::FileReadQueue readQueue{pool};
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(&readQueue));
    std::vector<std::string> errors;
    {
        AIECS::AiProgramLoader loader(m_Registry, assets);
        // The test's files are not in a project.
        AIECS::AiRegistryTestAccess::SetAssetLookup(m_Registry, {}, {});
        errors = CaptureLog(Logger::LogLevel::Error,
                            [&]
                            {
                                loader.Update();
                                loader.Update();
                            });
    }
    EXPECT_TRUE(m_Registry.IsProgramPending(program));
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "AiProgramLoader: the program file " + gone.ToString() +
                                                        " that a state of a program runs did not load"),
              1u);
    assets.Shutdown();
}

TEST_F(AiNestedProgramTests, APathOfEightStatesThroughARunFileLinks)
{
    const uint16 program = LoadDeer(kDeerDeep, kFour);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(m_Registry, kSeed);
    const ECS::EntityHandle agent = AddAgent(test.GetWorld(), program);

    test.Step();

    EXPECT_EQ(test.GetWorld().GetComponent<Components::AiAgent>(agent)->PathDepth, 8u);
}

TEST_F(AiNestedProgramTests, AProgramOfSixtyFourCellsLinks)
{
    const uint16 program = LoadDeer(kDeerTwentyFour, kFleeWide);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(m_Registry.FindStateTree(program)->Program.GetTaskMemoryCellCount(), 64u);
}

// The walk reads each file once, so a chain whose paths number 4 to the power 23 is refused for its depth at once.
TEST_F(AiNestedProgramTests, AWideChainDeeperThanThePathLimitIsRefusedAtOnce)
{
    GUID next;
    SharedPtr<AIECS::AiStateTreeAsset> first;
    for (int index = kChainFiles - 1; index >= 0; --index)
    {
        const std::string name = "F" + std::to_string(index) + ".scribe";
        const SharedPtr<AIECS::AiStateTreeAsset> file = MakeFile(name, ChainFile(index, next));
        next = file->GetGUID();
        if (index > 0)
            AIECS::AiRegistryTestAccess::AddProgramFile(m_Registry, file);
        else
            first = file;
    }
    uint16 program = 0;
    const std::vector<std::string> errors =
        CaptureLog(Logger::LogLevel::Error, [&] { program = m_Registry.LoadStateTree(first); });
    EXPECT_EQ(program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "F0.scribe: Run 1 (state 2) is at level 2 and runs F1.scribe, "
                                                    "which is 45 levels deep."),
              1u);
}

TEST_F(AiNestedProgramTests, ASecondLevelRunFileOfAnotherTypeIsRefusedBeforeItsLoad)
{
    const GUID texture = GUID::Generate();
    AIECS::AiRegistryTestAccess::SetAssetLookup(
        m_Registry,
        [&texture](const GUID& guid, AssetType& outType)
        {
            outType = guid == texture ? AssetType::Texture : AssetType::AiStateTree;
            return true;
        },
        {});
    const auto mid = MakeFile("Mid.scribe", WithGuid(kMid, kNextToken, texture));
    AIECS::AiRegistryTestAccess::AddProgramFile(m_Registry, mid);
    const auto deer = MakeFile("Deer.scribe", WithGuid(kDeer, kFleeToken, mid->GetGUID()));
    uint16 program = 0;
    const std::vector<std::string> errors =
        CaptureLog(Logger::LogLevel::Error, [&] { program = m_Registry.LoadStateTree(deer); });
    EXPECT_EQ(program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "Deer.scribe: Mid.scribe: Hop (state 2) runs " +
                                                        texture.ToString() + ", which is an asset of type"),
              1u);
    EXPECT_TRUE(AIECS::AiRegistryTestAccess::GetMissingProgramFiles(m_Registry).empty()) << "no load is asked for";
}

// The check of each file names the outer file before the run file: many programs can run one file.
TEST_F(AiNestedProgramTests, ARefusalOfARunFileNamesTheOuterFileFirst)
{
    uint16 program = 0;
    const std::vector<std::string> errors = CaptureLog(
        Logger::LogLevel::Error,
        [&] {
            program = LoadDeer(kDeer, R"({ "root": { "id": 1, "name": "Flee", "children": [
                { "id": 2, "name": "Run", "tasks": ["Nested.Unknown"] } ] } })");
        });
    EXPECT_EQ(program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "Deer.scribe: Flee.scribe: Run (state 2) names the task "
                                                    "'Nested.Unknown'"),
              1u);
}

// A run file whose names, with those of the program, pass the limit of one kind is refused.
TEST_F(AiNestedProgramTests, ARunFileThatBringsTooManyNamesIsRefused)
{
    constexpr int kEventsPerFile = 33000;
    std::vector<SharedPtr<AIECS::AiStateTreeAsset>> files;
    for (const char* prefix : {"A", "B"})
    {
        std::string transitions;
        for (int event = 0; event < kEventsPerFile; ++event)
            transitions += std::string(event == 0 ? "" : ", ") + R"({ "to": 1, "on": "event", "event": ")" + prefix +
                           std::to_string(event) + R"(" })";
        files.push_back(MakeFile(std::string(prefix) + ".scribe",
                                 R"({ "root": { "id": 1, "transitions": [ )" + transitions + " ] } }"));
        AIECS::AiRegistryTestAccess::AddProgramFile(m_Registry, files.back());
    }
    const std::string deer = R"({ "root": { "id": 1, "name": "Deer", "children": [
        { "id": 2, "program": { "asset": ")" + files[0]->GetGUID().ToString() + R"(" } },
        { "id": 3, "program": { "asset": ")" + files[1]->GetGUID().ToString() + R"(" } } ] } })";
    uint16 program = 0;
    const std::vector<std::string> errors =
        CaptureLog(Logger::LogLevel::Error, [&] { program = m_Registry.LoadStateTree(MakeFile("Deer.scribe", deer)); });
    EXPECT_EQ(program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(TestLog::CountLinesContaining(
                  errors, "Deer.scribe: the program and the programs that its states run have more than 65534 names of "
                          "one kind"),
              1u);
}

namespace
{

// What a script condition that loads a program sees: the registry, the asset, and the id that LoadStateTree gave.
struct LoadAttempt
{
    AIECS::AiRegistry* Registry = nullptr;
    SharedPtr<AIECS::AiStateTreeAsset> Asset;
    uint16 Program = 0;
};
LoadAttempt g_LoadAttempt;

// Loads g_LoadAttempt.Asset as a C# condition could while the AI decides. Holds for no agent.
void TestLoadingAProgram(uint64, const ECS::EntityHandle*, uint32 count, const uint8*, uint32, uint8* out)
{
    g_LoadAttempt.Program = g_LoadAttempt.Registry->LoadStateTree(g_LoadAttempt.Asset);
    std::fill(out, out + count, uint8{0});
}

} // namespace

// A script condition that loads a program is refused while the AI decides: the registry adds no program, and the error
// states the rule.
TEST_F(AiNestedProgramTests, AScriptConditionThatLoadsAProgramIsRefusedWhileTheAiDecides)
{
    AIECS::AiScriptNames names(m_Registry);
    const uint64 load = names.OpenLoad("Game.Scripts.LoadsAProgram");
    ASSERT_NE(names.RegisterCondition(load, {&TestLoadingAProgram, 0}, "Cs.LoadsAProgram", {}),
              AIECS::AiRegistry::kNoId);
    AIECS::AiStateTreeData watch;
    std::string error;
    ASSERT_TRUE(AIECS::ParseAiStateTree(R"({ "root": { "id": 1, "name": "Watch", "children": [
        { "id": 2, "name": "Idle", "tasks": ["Nested.Hold"],
          "transitions": [ { "to": 3, "on": "condition", "condition": "Cs.LoadsAProgram" } ] },
        { "id": 3, "name": "Alert", "tasks": ["Nested.Hold"] } ] } })",
                                        watch, error))
        << error;
    const uint16 program = m_Registry.CompileStateTree(watch);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    m_Flee = MakeFile("Flee.scribe", kFlee);
    AIECS::AiRegistryTestAccess::AddProgramFile(m_Registry, m_Flee);
    g_LoadAttempt = {&m_Registry, MakeFile("Deer.scribe", WithGuid(kDeer, kFleeToken, m_Flee->GetGUID())), 0};
    AIECS::AiTestWorld test(m_Registry, kSeed);
    AddAgent(test.GetWorld(), program);

    const std::vector<std::string> errors = CaptureLog(Logger::LogLevel::Error, [&] { test.Step(); });

    EXPECT_EQ(g_LoadAttempt.Program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(m_Registry.FindStateTree(static_cast<uint16>(program + 1)), nullptr) << "no program is added";
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "AiRegistry::LoadStateTree: an AI input, condition or task of "
                                                    "script code runs, and it only reads"),
              1u);
    EXPECT_TRUE(names.CloseLoad(load));
    g_LoadAttempt = {};
}

namespace
{

// A game save of the engine's registry: the scene schemas find a program by its GUID there.
class AiNestedProgramSaveTests : public AiNestedProgramTests
{
  protected:
    uint16 LoadInEngineRegistry()
    {
        AIECS::AiRegistry& registry = EngineRegistry();
        m_Flee = MakeFile("Flee.scribe", kFlee);
        AIECS::AiRegistryTestAccess::AddProgramFile(registry, m_Flee);
        m_Deer = MakeFile("Deer.scribe", WithGuid(kDeer, kFleeToken, m_Flee->GetGUID()));
        return registry.LoadStateTree(m_Deer);
    }

    static ECS::EntityHandle CreateAgent(ECS::World& world, uint16 program)
    {
        const ECS::EntityHandle agent = world.CreateEntity();
        world.AddComponentImmediate(agent, Components::MakeName("Agent"));
        world.AddComponentImmediate(agent, Components::AiAgent{.Program = program});
        world.AddComponentImmediate(agent, Components::AiCellsSmall{});
        return agent;
    }

    std::filesystem::path Save(ECS::World& world)
    {
        const std::filesystem::path path = m_Directory.Path() / "saved.scene";
        Scene::SceneWriteOptions options;
        options.writeSimulationTick = true;
        EXPECT_TRUE(Scene::WriteSceneFile(world, path, options));
        return path;
    }

    static ECS::EntityHandle Load(AIECS::AiTestWorld& test, const std::filesystem::path& path)
    {
        ECS::World& world = test.GetWorld();
        const Scene::SceneInstantiateResult result = Scene::ReadSceneInto(world, path, {});
        EXPECT_TRUE(result) << result.Error->message;
        Components::AiClock clock;
        clock.Seed = kSeed;
        world.SetSingleton(clock);
        ECS::EntityHandle found;
        world.Query<ECS::Read<Components::Name>>().Each([&found](ECS::EntityHandle entity, const Components::Name& name)
                                                        {
                                                            if (name.View() == "Agent")
                                                                found = entity;
                                                        });
        return found;
    }
};

} // namespace

TEST_F(AiNestedProgramSaveTests, AGameSaveKeepsThePathThroughANestedProgramAndTheLoadRunsNoEnter)
{
    const uint16 program = LoadInEngineRegistry();
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld unsaved(EngineRegistry(), kSeed);
    const ECS::EntityHandle agent = CreateAgent(unsaved.GetWorld(), program);
    unsaved.Step(2);
    const std::filesystem::path path = Save(unsaved.GetWorld());

    AIECS::AiTestWorld loaded(EngineRegistry(), kSeed);
    const ECS::EntityHandle loadedAgent = Load(loaded, path);
    ASSERT_TRUE(loadedAgent.IsValid());
    unsaved.GetWorld().AddComponentImmediate(agent, Components::AiPathTrace{});
    loaded.GetWorld().AddComponentImmediate(loadedAgent, Components::AiPathTrace{});
    g_Log.clear();
    unsaved.Step(4);
    loaded.Step(4);

    EXPECT_EQ(std::count(g_Log.begin(), g_Log.end(), "enter Run"), 0);
    EXPECT_EQ(PathNamesIn(EngineRegistry(), loaded.GetWorld(), loadedAgent), (Path{"Deer", "Run away", "Flee", "Run"}));
    const Components::AiPathTrace& left = *unsaved.GetWorld().GetComponent<Components::AiPathTrace>(agent);
    const Components::AiPathTrace& right = *loaded.GetWorld().GetComponent<Components::AiPathTrace>(loadedAgent);
    ASSERT_EQ(left.Count, right.Count);
    EXPECT_EQ(std::memcmp(left.Records.data(), right.Records.data(), sizeof(left.Records)), 0);
}

TEST_F(AiNestedProgramSaveTests, ASaveFromBeforeTheNestedFileChangedEntersAgainBelowTheFirstStateThatDoesNotMatch)
{
    const uint16 program = LoadInEngineRegistry();
    AIECS::AiTestWorld unsaved(EngineRegistry(), kSeed);
    CreateAgent(unsaved.GetWorld(), program);
    unsaved.Step(2);
    const std::filesystem::path path = Save(unsaved.GetWorld());
    Rewrite(*m_Flee, kFleeWithOtherRun);
    // The AI tick of a world compiles the program again.
    unsaved.Step();

    AIECS::AiTestWorld loaded(EngineRegistry(), kSeed);
    const ECS::EntityHandle loadedAgent = Load(loaded, path);
    g_Log.clear();
    const std::vector<std::string> warnings = CaptureLog(Logger::LogLevel::Warning, [&] { loaded.Step(); });

    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "a state of the program file Flee.scribe,"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "state-tree program Deer.scribe (id "), 1u);
    EXPECT_EQ(std::count(g_Log.begin(), g_Log.end(), "enter Run"), 1) << "the new Run is entered";
    EXPECT_EQ(PathNamesIn(EngineRegistry(), loaded.GetWorld(), loadedAgent), (Path{"Deer", "Run away", "Flee", "Run"}));
}
