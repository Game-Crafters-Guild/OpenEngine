// The reload of a state-tree program file: the next AI tick moves the running agents to the new program by
// stable id, and the cells of the agents stay in range.
#include "AIECS/AiRegistry.h"
#include "AIECS/AiStateTreeProgram.h"
#include "AIECS/AiTaskContext.h"
#include "AIECS/AiTestWorld.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeAsset.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiCells/AiCellsSmall.h"
#include "AIECS/Components/AiStateTree.h"
#include "ECS/ECSTemplates.h"
#include "ECS/ModuleRegistration.h"
#include "EngineLogCapture.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{

// Guard > Watch > Hold, each with a cooldown, so the program has two cooldown slots.
constexpr const char* kOld = R"({ "root": { "id": 1, "name": "Guard", "children": [
    { "id": 2, "name": "Watch", "modifiers": [ { "kind": "cooldown", "ticks": 40 } ], "children": [
        { "id": 3, "name": "Hold", "tasks": ["Hold"], "modifiers": [ { "kind": "cooldown", "ticks": 40 } ] } ] } ] } })";
// Hold is gone; Rest comes before Watch, so Watch has another index; one cooldown slot.
constexpr const char* kNew = R"({ "root": { "id": 1, "name": "Guard", "children": [
    { "id": 4, "name": "Rest", "tasks": ["Hold"] },
    { "id": 2, "name": "Watch", "tasks": ["Hold"], "modifiers": [ { "kind": "cooldown", "ticks": 40 } ] } ] } })";
// One state that holds, with no cooldown, so it writes no cell.
constexpr const char* kStill = R"({ "root": { "id": 1, "name": "Still", "tasks": ["Hold"] } })";
// The root of kOld with one task: the file's first task name, so both edits give it task kind 0.
constexpr const char* kRootHolds = R"({ "root": { "id": 1, "name": "Guard", "tasks": ["Hold"] } })";
constexpr const char* kRootWalks = R"({ "root": { "id": 1, "name": "Guard", "tasks": ["Walk"] } })";
// Count (id 2, the id of kOld's Watch) runs Tally, which keeps its count in one cell of task memory.
constexpr const char* kCount = R"({ "root": { "id": 1, "name": "Guard", "children": [
    { "id": 2, "name": "Count", "tasks": ["Tally"] } ] } })";
// kCount with Count renamed: the task memory stays in its cell.
constexpr const char* kCountRenamed = R"({ "root": { "id": 1, "name": "Guard", "children": [
    { "id": 2, "name": "Counting", "tasks": ["Tally"] } ] } })";
// kCount with a sibling whose task keeps 3 cells: the agent keeps 3 cells, and Count's cell moves.
constexpr const char* kCountMoved = R"({ "root": { "id": 1, "name": "Guard", "children": [
    { "id": 2, "name": "Count", "tasks": ["Tally"] },
    { "id": 4, "name": "Load", "tasks": ["Carry"] } ] } })";
// The root runs Stamp; Nap and Doze keep two cooldowns behind its cell of task memory.
constexpr const char* kStampWithCooldowns = R"({ "root": { "id": 1, "name": "Guard", "tasks": ["Stamp"], "children": [
    { "id": 2, "name": "Idle", "tasks": ["Hold"] },
    { "id": 3, "name": "Nap", "tasks": ["Hold"], "modifiers": [ { "kind": "cooldown", "ticks": 4 } ] },
    { "id": 4, "name": "Doze", "tasks": ["Hold"], "modifiers": [ { "kind": "cooldown", "ticks": 4 } ] } ] } })";
// The root runs Stamp with no cooldowns: Stamp's cell is the last cell, where a cooldown was.
constexpr const char* kStampAlone = R"({ "root": { "id": 1, "name": "Guard", "tasks": ["Stamp"], "children": [
    { "id": 2, "name": "Idle", "tasks": ["Hold"] } ] } })";
constexpr uint32 kStampValue = 100;

constexpr uint32 kWatchId = 2;
constexpr uint32 kFrontValue = 0xA5A5A5A5u;

std::vector<AIECS::AiTaskExitReason> g_Exits;
int g_WalkEnters = 0;

AIECS::AiTaskStatus TickHold(AIECS::AiTaskContext&)
{
    return AIECS::AiTaskStatus::Running;
}

void EnterWalk(AIECS::AiTaskContext&)
{
    ++g_WalkEnters;
}

// The counts that Tally kept in its memory, in call order. One agent runs it.
std::vector<uint32> g_Tallies;

AIECS::AiTaskStatus TickTally(AIECS::AiTaskContext& context)
{
    g_Tallies.push_back(++context.GetMemory()[0]);
    return AIECS::AiTaskStatus::Running;
}

void ExitTally(AIECS::AiTaskContext&, AIECS::AiTaskExitReason reason)
{
    g_Exits.push_back(reason);
}

void EnterStamp(AIECS::AiTaskContext& context)
{
    context.GetMemory()[0] = kStampValue;
}

// The memory that each Exit of the two-cell Tally saw; each Exit then writes its last cell.
std::vector<std::vector<uint32>> g_ExitMemory;

void ExitWideTally(AIECS::AiTaskContext& context, AIECS::AiTaskExitReason)
{
    const std::span<uint32> memory = context.GetMemory();
    g_ExitMemory.emplace_back(memory.begin(), memory.end());
    if (!memory.empty())
        memory.back() = kStampValue;
}

void ExitHold(AIECS::AiTaskContext&, AIECS::AiTaskExitReason reason)
{
    g_Exits.push_back(reason);
}

} // namespace

// In AIECS, so that AiRegistry can name it a friend.
namespace GameEngine::AIECS
{

class AiStateTreeReload : public ::testing::Test
{
protected:
    void SetUp() override
    {
        g_Exits.clear();
        g_WalkEnters = 0;
        g_Tallies.clear();
        g_ExitMemory.clear();
        m_Root = std::filesystem::temp_directory_path() / ("ai-state-tree-reload-" + GUID::Generate().ToString());
        std::filesystem::create_directories(m_Root);
        m_Path = m_Root / "guard.scribe";
        Write(kOld);
        m_Asset = std::make_shared<AIECS::AiStateTreeAsset>(GUID::Generate(), m_Path);
        ASSERT_TRUE(m_Asset->Load());
        m_Registry.RegisterTask({nullptr, &TickHold, &ExitHold, "Hold"});
        m_Program = m_Registry.LoadStateTree(m_Asset);
        ASSERT_NE(m_Program, Components::AiAgent::kNoProgram);
    }

    void TearDown() override
    {
        std::error_code error;
        std::filesystem::remove_all(m_Root, error);
    }

    void Write(const char* text)
    {
        std::ofstream file(m_Path, std::ios::binary | std::ios::trunc);
        file << text;
        file.close();
        ASSERT_TRUE(file);
    }

    ECS::EntityHandle AddAgent(ECS::World& world, uint16 program)
    {
        Components::AiAgent agent;
        agent.Program = program;
        Components::AiCellsSmall cells;
        cells.Values.fill(kFrontValue);
        return world.Create(agent, cells).GetHandle();
    }

    // The number of worlds that have a remap mark in m_Registry.
    size_t CountRemappedWorlds() const { return m_Registry.m_RemappedGenerations.Size(); }

    std::filesystem::path m_Root;
    std::filesystem::path m_Path;
    SharedPtr<AIECS::AiStateTreeAsset> m_Asset;
    AIECS::AiRegistry m_Registry;
    uint16 m_Program = 0;
};

} // namespace GameEngine::AIECS

using AIECS::AiStateTreeReload;

TEST_F(AiStateTreeReload, AnEditedFileKeepsThePathByStableIdAndTheLostStateExitsWithReloaded)
{
    AIECS::AiTestWorld test(m_Registry, 1);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle entity = AddAgent(world, m_Program);
    test.Step();
    ASSERT_EQ(world.GetComponent<Components::AiAgent>(entity)->PathDepth, 3u);

    Write(kNew);
    ASSERT_EQ(m_Asset->Reload(), ReloadOutcome::Reloaded);
    test.Step();

    const Components::AiAgent& agent = *world.GetComponent<Components::AiAgent>(entity);
    ASSERT_EQ(agent.PathDepth, 2u);
    const auto states = m_Registry.FindStateTree(m_Program)->Program.GetStates();
    EXPECT_EQ(states[agent.ActivePath[1]].StableId, kWatchId);
    ASSERT_FALSE(g_Exits.empty());
    EXPECT_EQ(g_Exits.front(), AIECS::AiTaskExitReason::Reloaded);
}

TEST_F(AiStateTreeReload, AnEditThatGivesAKeptStateAnotherTaskExitsTheOldTaskAndEntersTheNewOne)
{
    m_Registry.RegisterTask({.Enter = &EnterWalk, .Tick = &TickHold, .Name = "Walk"});
    AIECS::AiTestWorld test(m_Registry, 1);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle entity = AddAgent(world, m_Program);
    Write(kRootHolds);
    ASSERT_EQ(m_Asset->Reload(), ReloadOutcome::Reloaded);
    test.Step();
    ASSERT_EQ(world.GetComponent<Components::AiAgent>(entity)->PathDepth, 1u);
    g_Exits.clear();

    Write(kRootWalks);
    ASSERT_EQ(m_Asset->Reload(), ReloadOutcome::Reloaded);
    test.Step();

    EXPECT_EQ(g_Exits, std::vector<AIECS::AiTaskExitReason>{AIECS::AiTaskExitReason::Reloaded}) << "Hold exits";
    EXPECT_EQ(g_WalkEnters, 1) << "Walk enters";
}

// A kept state keeps its task memory while the memory stays in its cells; an edit that moves the memory starts the
// task again, with its memory at zero.
TEST_F(AiStateTreeReload, AKeptStateKeepsItsTaskMemoryOnlyWhileTheMemoryStaysInPlace)
{
    m_Registry.RegisterTask({.Tick = &TickTally, .Exit = &ExitTally, .Name = "Tally", .MemoryCells = 1});
    m_Registry.RegisterTask({.Tick = &TickHold, .Name = "Carry", .MemoryCells = 3});
    AIECS::AiTestWorld test(m_Registry, 1);
    const ECS::EntityHandle entity = AddAgent(test.GetWorld(), m_Program);
    Write(kCount);
    ASSERT_EQ(m_Asset->Reload(), ReloadOutcome::Reloaded);
    test.Step(2);
    ASSERT_EQ(g_Tallies, (std::vector<uint32>{1, 2}));

    Write(kCountRenamed);
    ASSERT_EQ(m_Asset->Reload(), ReloadOutcome::Reloaded);
    g_Exits.clear();
    test.Step();
    EXPECT_TRUE(g_Exits.empty()) << "a rename keeps Tally running";
    EXPECT_EQ(g_Tallies.back(), 3u) << "and keeps its count";

    Write(kCountMoved);
    ASSERT_EQ(m_Asset->Reload(), ReloadOutcome::Reloaded);
    test.Step();
    EXPECT_EQ(g_Exits, std::vector<AIECS::AiTaskExitReason>{AIECS::AiTaskExitReason::Reloaded});
    EXPECT_EQ(g_Tallies.back(), 1u) << "Tally starts again with its memory at zero";
    EXPECT_EQ(test.GetWorld().GetComponent<Components::AiAgent>(entity)->PathDepth, 2u);
}

// A new build gives Tally two cells while an agent runs it with the one cell of the old program. The Exit of the
// restarted state gets two zeroed cells outside the agent's cells, and what it writes reaches no cell of an agent.
TEST_F(AiStateTreeReload, AnExitAfterABuildChangedTheMemoryCountGetsZeroedCellsOfTheNewCount)
{
    ECS::SetActiveRegistrationModule("FakeAiModule", 1);
    m_Registry.RegisterTask({.Tick = &TickTally, .Name = "Tally", .MemoryCells = 1});
    ECS::ClearActiveRegistrationModule();
    AIECS::AiTestWorld test(m_Registry, 1);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle entity = AddAgent(world, m_Program);
    AIECS::AiStateTreeData still;
    std::string error;
    ASSERT_TRUE(AIECS::ParseAiStateTree(kStill, still, error)) << error;
    const ECS::EntityHandle neighbor = AddAgent(world, m_Registry.CompileStateTree(still));
    Write(kCount);
    ASSERT_EQ(m_Asset->Reload(), ReloadOutcome::Reloaded);
    test.Step();
    ASSERT_EQ(world.GetComponent<Components::AiCellsSmall>(neighbor),
              world.GetComponent<Components::AiCellsSmall>(entity) + 1)
        << "the neighbor's cells follow the agent's last cell, Tally's old cell";
    ASSERT_EQ(world.GetComponent<Components::AiCellsSmall>(entity)->Values.back(), 1u);

    ECS::SetActiveRegistrationModule("FakeAiModule", 2);
    m_Registry.RegisterTask({.Tick = &TickTally, .Exit = &ExitWideTally, .Name = "Tally", .MemoryCells = 2});
    ECS::ClearActiveRegistrationModule();
    test.Step();

    EXPECT_EQ(g_ExitMemory, (std::vector<std::vector<uint32>>{{0, 0}})) << "one Exit, with two zeroed cells";
    const auto& cells = world.GetComponent<Components::AiCellsSmall>(entity)->Values;
    EXPECT_TRUE(std::all_of(cells.begin(), cells.end() - 2, [](uint32 value) { return value == kFrontValue; }))
        << "the game's cells are unchanged";
    const auto& neighborCells = world.GetComponent<Components::AiCellsSmall>(neighbor)->Values;
    EXPECT_TRUE(
        std::all_of(neighborCells.begin(), neighborCells.end(), [](uint32 value) { return value == kFrontValue; }));
}

// The reload ends the old cooldowns before a new task enters: a task whose memory moves onto an old cooldown cell
// keeps what its Enter wrote.
TEST_F(AiStateTreeReload, AnEditThatEndsCooldownsKeepsWhatANewTaskEnteredInTheirCells)
{
    m_Registry.RegisterTask({.Enter = &EnterStamp, .Tick = &TickHold, .Name = "Stamp", .MemoryCells = 1});
    AIECS::AiTestWorld test(m_Registry, 1);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle entity = AddAgent(world, m_Program);
    Write(kStampWithCooldowns);
    ASSERT_EQ(m_Asset->Reload(), ReloadOutcome::Reloaded);
    test.Step();
    const auto& cells = world.GetComponent<Components::AiCellsSmall>(entity)->Values;
    ASSERT_EQ(cells[cells.size() - 3], kStampValue) << "Stamp's cell is in front of the two cooldowns";

    Write(kStampAlone);
    ASSERT_EQ(m_Asset->Reload(), ReloadOutcome::Reloaded);
    test.Step();

    EXPECT_EQ(world.GetComponent<Components::AiCellsSmall>(entity)->Values.back(), kStampValue);
}

TEST_F(AiStateTreeReload, AnOldProgramWithMoreCooldownSlotsWritesOnlyTheAgentsCooldownCells)
{
    AIECS::AiTestWorld test(m_Registry, 1);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle entity = AddAgent(world, m_Program);
    // Same components and a program that the reload does not change: the cells after the agent's cells in memory.
    AIECS::AiStateTreeData still;
    std::string error;
    ASSERT_TRUE(AIECS::ParseAiStateTree(kStill, still, error)) << error;
    const ECS::EntityHandle neighbor = AddAgent(world, m_Registry.CompileStateTree(still));
    test.Step();
    ASSERT_EQ(world.GetComponent<Components::AiCellsSmall>(neighbor),
              world.GetComponent<Components::AiCellsSmall>(entity) + 1);

    Write(kNew);
    ASSERT_EQ(m_Asset->Reload(), ReloadOutcome::Reloaded);
    test.Step();

    const auto& cells = world.GetComponent<Components::AiCellsSmall>(entity)->Values;
    const size_t taskCells = cells.size() - 2;
    EXPECT_TRUE(
        std::all_of(cells.begin(), cells.begin() + taskCells, [](uint32 value) { return value == kFrontValue; }));
    const auto& neighborCells = world.GetComponent<Components::AiCellsSmall>(neighbor)->Values;
    EXPECT_TRUE(
        std::all_of(neighborCells.begin(), neighborCells.end(), [](uint32 value) { return value == kFrontValue; }));
}

TEST_F(AiStateTreeReload, APathWithAStateOutsideTheOldProgramStartsTheNewProgramAndLogsTheState)
{
    AIECS::AiTestWorld test(m_Registry, 1);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle entity = AddAgent(world, m_Program);
    test.Step();
    world.GetComponentForWrite<Components::AiStateTree>(entity)->State.Path[2].State = 77;

    Write(kNew);
    ASSERT_EQ(m_Asset->Reload(), ReloadOutcome::Reloaded);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        test.Step();
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "holds state 77"), 1u);
    EXPECT_TRUE(g_Exits.empty()) << "no task of the path exits";
    const Components::AiAgent& agent = *world.GetComponent<Components::AiAgent>(entity);
    ASSERT_GE(agent.PathDepth, 2u);
    EXPECT_EQ(m_Registry.FindStateTree(m_Program)->Program.GetStates()[agent.ActivePath[1]].StableId, 4u);
}

TEST_F(AiStateTreeReload, ATickWithNoRetiredProgramForgetsTheWorldsThatAreGone)
{
    {
        AIECS::AiTestWorld gone(m_Registry, 1);
        gone.Step();
    }
    AIECS::AiTestWorld live(m_Registry, 1);
    live.Step();
    EXPECT_EQ(CountRemappedWorlds(), 1u);
}

TEST_F(AiStateTreeReload, AWorldThatTicksAfterTheReloadMovesItsAgentsFromTheOldProgram)
{
    AIECS::AiTestWorld first(m_Registry, 1);
    AIECS::AiTestWorld second(m_Registry, 1);
    const ECS::EntityHandle firstAgent = AddAgent(first.GetWorld(), m_Program);
    const ECS::EntityHandle secondAgent = AddAgent(second.GetWorld(), m_Program);
    first.Step();
    second.Step();

    Write(kNew);
    ASSERT_EQ(m_Asset->Reload(), ReloadOutcome::Reloaded);
    first.Step();
    second.Step();

    const auto states = m_Registry.FindStateTree(m_Program)->Program.GetStates();
    for (const auto& [world, entity] :
         {std::pair(&first.GetWorld(), firstAgent), std::pair(&second.GetWorld(), secondAgent)})
    {
        const Components::AiAgent& agent = *world->GetComponent<Components::AiAgent>(entity);
        ASSERT_EQ(agent.PathDepth, 2u);
        EXPECT_EQ(states[agent.ActivePath[1]].StableId, kWatchId);
    }
    EXPECT_EQ(std::count(g_Exits.begin(), g_Exits.end(), AIECS::AiTaskExitReason::Reloaded), 2);
}
