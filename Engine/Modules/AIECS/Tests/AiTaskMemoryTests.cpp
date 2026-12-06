// The memory of a task in a state-tree program: each use of a task keeps its own cells of the agent, in front of the
// cooldowns, zero when it enters; states that are never active together share the cells; a program that needs more
// cells than the largest cell class is refused, and so is an option set whose task keeps memory.
#include "AIECS/AiProgram.h"
#include "AIECS/AiRegistry.h"
#include "AIECS/AiStateTreeProgram.h"
#include "AIECS/AiTaskContext.h"
#include "AIECS/AiTestWorld.h"
#include "AIECS/Assets/AiOptionSetData.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiCells/AiCells.h"
#include "AIECS/Components/AiCells/AiCellsSmall.h"
#include "ECS/ECSTemplates.h"
#include "ECS/ModuleRegistration.h"
#include "EngineLogCapture.h"

#include <gtest/gtest.h>

#include <array>
#include <span>
#include <string>
#include <vector>

using namespace GameEngine;

namespace
{

constexpr uint32 kStampValue = 100;
constexpr uint16 kBigMemoryCells = 40;

// Stamp, then Tally, in the sequence join of the root.
constexpr const char* kStampThenTally = R"({ "root": { "id": 1, "name": "Count", "tasks": ["Stamp", "Tally"] } })";
// Work and Rest are siblings that each run Tally and move to the other when it completes.
constexpr const char* kShift = R"({ "root": { "id": 1, "name": "Shift", "children": [
    { "id": 2, "name": "Work", "tasks": ["Tally"], "transitions": [ { "to": 3, "on": "completion" } ] },
    { "id": 3, "name": "Rest", "tasks": ["Tally"], "transitions": [ { "to": 2, "on": "completion" } ] } ] } })";
// Two uses of Big on one path: 80 cells of task memory.
constexpr const char* kTwoBig = R"({ "root": { "id": 1, "name": "Heavy", "tasks": ["Big", "Big"] } })";
// Two uses of Counter that run side by side, so a stop of the path exits both.
constexpr const char* kTwoCounters =
    R"({ "root": { "id": 1, "name": "Pair", "join": "all", "tasks": ["Counter", "Counter"] } })";
// One task with no memory.
constexpr const char* kIdle = R"({ "root": { "id": 1, "name": "Idle", "tasks": ["Idle"] } })";

// The values that Tally read from its memory at Enter, and after each tick, in call order. One agent runs them.
std::vector<uint32> g_EnterValues;
std::vector<uint32> g_Tallies;
// The game's cell count that Tally saw at each tick.
std::vector<size_t> g_GameCells;
// The first memory cell that Tally saw at each tick.
std::vector<uint16> g_FirstCells;

void EnterStamp(AIECS::AiTaskContext& context)
{
    context.GetMemory()[0] = kStampValue;
}

AIECS::AiTaskStatus TickDone(AIECS::AiTaskContext&)
{
    return AIECS::AiTaskStatus::Succeeded;
}

void EnterTally(AIECS::AiTaskContext& context)
{
    g_EnterValues.push_back(context.GetMemory()[0]);
}

// Succeeds on its third tick; the count lives in the task's memory.
AIECS::AiTaskStatus TickTally(AIECS::AiTaskContext& context)
{
    g_GameCells.push_back(context.GetCells().size());
    g_FirstCells.push_back(context.GetFirstMemoryCell());
    g_Tallies.push_back(++context.GetMemory()[0]);
    return g_Tallies.back() % 3 == 0 ? AIECS::AiTaskStatus::Succeeded : AIECS::AiTaskStatus::Running;
}

AIECS::AiTaskStatus TickHold(AIECS::AiTaskContext&)
{
    return AIECS::AiTaskStatus::Running;
}

// Counts its ticks in its first memory cell.
AIECS::AiTaskStatus TickCounter(AIECS::AiTaskContext& context)
{
    ++context.GetMemory()[0];
    return AIECS::AiTaskStatus::Running;
}

// The memory and the first memory cell that each Exit of the two-cell Counter saw; each Exit then writes its last cell.
std::vector<std::vector<uint32>> g_ExitMemory;
std::vector<uint16> g_ExitFirstCells;

void ExitWideCounter(AIECS::AiTaskContext& context, AIECS::AiTaskExitReason)
{
    const std::span<uint32> memory = context.GetMemory();
    g_ExitMemory.emplace_back(memory.begin(), memory.end());
    g_ExitFirstCells.push_back(context.GetFirstMemoryCell());
    if (!memory.empty())
        memory.back() = kStampValue;
}

class AiTaskMemory : public testing::Test
{
  protected:
    void SetUp() override
    {
        g_EnterValues.clear();
        g_Tallies.clear();
        g_GameCells.clear();
        g_FirstCells.clear();
        m_Registry.RegisterTask({.Enter = &EnterStamp, .Tick = &TickDone, .Name = "Stamp", .MemoryCells = 1});
        m_Registry.RegisterTask({.Enter = &EnterTally, .Tick = &TickTally, .Name = "Tally", .MemoryCells = 1});
        m_Registry.RegisterTask({.Tick = &TickHold, .Name = "Big", .MemoryCells = kBigMemoryCells});
    }

    uint16 Compile(const char* text)
    {
        AIECS::AiStateTreeData data;
        std::string error;
        EXPECT_TRUE(AIECS::ParseAiStateTree(text, data, error)) << error;
        return m_Registry.CompileStateTree(data);
    }

    ECS::EntityHandle AddAgent(ECS::World& world, uint16 program)
    {
        return world.Create(Components::AiAgent{.Program = program}, Components::AiCellsSmall{}).GetHandle();
    }

    AIECS::AiRegistry m_Registry;
};

} // namespace

// Tally runs after Stamp in one state: each has its own cell, in front of the cooldowns (none here), and Tally keeps
// its count from tick to tick. The game's tasks see the cells in front of the task memory.
TEST_F(AiTaskMemory, ALaterTaskOfASequenceKeepsItsMemoryAcrossTicks)
{
    const uint16 program = Compile(kStampThenTally);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(m_Registry, 1);
    const ECS::EntityHandle agent = AddAgent(test.GetWorld(), program);

    test.Step(4);

    EXPECT_EQ(g_EnterValues, std::vector<uint32>{0});
    EXPECT_EQ(g_Tallies, (std::vector<uint32>{1, 2, 3}));
    const auto& cells = test.GetWorld().GetComponent<Components::AiCellsSmall>(agent)->Values;
    EXPECT_EQ(cells[6], kStampValue) << "Stamp keeps the first cell of the task memory";
    EXPECT_EQ(cells[7], 3u) << "Tally keeps the cell after it";
    EXPECT_EQ(g_GameCells, (std::vector<size_t>(3, 6))) << "the game's cells end where the task memory starts";
}

// A command function reads a task's memory in the agent's cells at GetFirstMemoryCell: Tally's cell is cell 7, and the
// value there is the count that Tally keeps in its memory.
TEST_F(AiTaskMemory, TheFirstMemoryCellIsTheTasksPlaceInTheAgentsCells)
{
    const uint16 program = Compile(kStampThenTally);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(m_Registry, 1);
    const ECS::EntityHandle agent = AddAgent(test.GetWorld(), program);

    test.Step(3);

    ASSERT_EQ(g_FirstCells, (std::vector<uint16>{7, 7}));
    const std::span<uint32> memory = AIECS::FindTaskMemory(test.GetWorld(), agent, g_FirstCells.back(), 1);
    ASSERT_EQ(memory.size(), 1u);
    EXPECT_EQ(memory.data(), &test.GetWorld().GetComponent<Components::AiCellsSmall>(agent)->Values[7]);
    EXPECT_EQ(memory[0], g_Tallies.back());
}

// FindTaskMemory gives no cells for kNoCell, a negative cell, a range past the agent's cells, or an agent with no
// cells, so a command function needs no range check of its own.
TEST_F(AiTaskMemory, FindTaskMemoryGivesNothingForARangeThatTheCellsDoNotHold)
{
    AIECS::AiTestWorld test(m_Registry, 1);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle agent = AddAgent(world, Components::AiAgent::kNoProgram);
    const ECS::EntityHandle noCells = world.Create(Components::AiAgent{}).GetHandle();

    EXPECT_EQ(AIECS::FindTaskMemory(world, agent, 6, 2).size(), 2u);
    EXPECT_TRUE(AIECS::FindTaskMemory(world, agent, AIECS::AiTaskContext::kNoCell, 1).empty());
    EXPECT_TRUE(AIECS::FindTaskMemory(world, agent, -1, 1).empty());
    EXPECT_TRUE(AIECS::FindTaskMemory(world, agent, 7, 2).empty());
    EXPECT_TRUE(AIECS::FindTaskMemory(world, noCells, 0, 1).empty());
}

// Work and Rest are never active together, so they share one cell; Rest enters with it at zero after Work counted to 3.
TEST_F(AiTaskMemory, ASiblingEntersItsSharedRangeAtZero)
{
    const uint16 program = Compile(kShift);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    const AI::StateTreeProgram& compiled = m_Registry.FindStateTree(program)->Program;
    ASSERT_EQ(compiled.GetTaskMemoryCellCount(), 1u);
    AIECS::AiTestWorld test(m_Registry, 1);
    AddAgent(test.GetWorld(), program);

    test.Step(4);

    EXPECT_EQ(g_Tallies, (std::vector<uint32>{1, 2, 3, 1}));
    EXPECT_EQ(g_EnterValues, (std::vector<uint32>{0, 0}));
}

TEST_F(AiTaskMemory, AProgramOverTheCellLimitIsRefusedWithTheFix)
{
    std::vector<std::string> lines;
    uint16 program = 0;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        program = Compile(kTwoBig);
        Logger::Log::Flush();
    }
    EXPECT_EQ(program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "80 cells of task memory"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "AiCellsLarge) holds 64"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Give the tasks of one path fewer memory cells"), 1u);
}

TEST_F(AiTaskMemory, AnOptionSetRefusesATaskWithMemory)
{
    AIECS::AiOptionSetData data;
    data.TaskNames = {"Tally"};
    data.Options.Options.push_back({.Weight = 1.0f, .Action = 0});
    std::vector<std::string> lines;
    uint16 program = 0;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        program = m_Registry.CompileProgram(data);
        Logger::Log::Flush();
    }
    EXPECT_EQ(program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "the task 'Tally', which keeps 1 memory cell,"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Run the task from a state-tree program"), 1u);
}

// No program can give a task more cells than the largest cell class, so the registration refuses it with the fix.
TEST_F(AiTaskMemory, ARegistrationOfMoreCellsThanTheLargestCellClassIsRefused)
{
    std::vector<std::string> lines;
    uint16 task = 0;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        task = m_Registry.RegisterTask({.Tick = &TickHold, .Name = "Huge", .MemoryCells = 65});
        Logger::Log::Flush();
    }
    EXPECT_EQ(task, AIECS::AiRegistry::kNoId);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Give the task 64 memory cells or fewer"), 1u);
}

// A new build gives Counter two cells while an agent runs a program that the game compiled with one cell for it. The
// game then gives the agent another program, so the path stops: each of the two Exits gets two zeroed cells, also
// after the Exit before it wrote there, and the agent's cells are unchanged. Those cells are not the agent's, so
// GetFirstMemoryCell names none.
TEST_F(AiTaskMemory, EachExitOfAStoppedPathAfterABuildChangedTheCountGetsZeroedCells)
{
    g_ExitMemory.clear();
    g_ExitFirstCells.clear();
    m_Registry.RegisterTask({.Tick = &TickHold, .Name = "Idle"});
    ECS::SetActiveRegistrationModule("FakeAiModule", 1);
    m_Registry.RegisterTask({.Tick = &TickCounter, .Name = "Counter", .MemoryCells = 1});
    ECS::ClearActiveRegistrationModule();
    const uint16 pair = Compile(kTwoCounters);
    const uint16 idle = Compile(kIdle);
    ASSERT_NE(pair, Components::AiAgent::kNoProgram);
    ASSERT_NE(idle, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(m_Registry, 1);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle agent = AddAgent(world, pair);
    test.Step();
    const std::array<uint32, Components::AiCellsSmall::kCount> counted{0, 0, 0, 0, 0, 0, 1, 1};
    ASSERT_EQ(world.GetComponent<Components::AiCellsSmall>(agent)->Values, counted);

    ECS::SetActiveRegistrationModule("FakeAiModule", 2);
    m_Registry.RegisterTask({.Tick = &TickCounter, .Exit = &ExitWideCounter, .Name = "Counter", .MemoryCells = 2});
    ECS::ClearActiveRegistrationModule();
    world.GetComponentForWrite<Components::AiAgent>(agent)->Program = idle;
    test.Step();

    EXPECT_EQ(g_ExitMemory, (std::vector<std::vector<uint32>>{{0, 0}, {0, 0}}));
    EXPECT_EQ(g_ExitFirstCells, (std::vector<uint16>(2, AIECS::AiTaskContext::kNoCell)));
    EXPECT_EQ(world.GetComponent<Components::AiCellsSmall>(agent)->Values, counted);
}
