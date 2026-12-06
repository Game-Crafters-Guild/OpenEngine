// The game's signals: a send reaches each agent whose program waits for the signal, once, at its next step, in one
// order with any number of job threads. An agent whose program has no row for the signal gets nothing. A row that
// names a signal that the list of SetSignals does not hold is refused with its state and the fix.
#include "AI/StateTree/StateTreeCompileError.h"
#include "AIECS/AiEvent.h"
#include "AIECS/AiRegistry.h"
#include "AIECS/AiSignal.h"
#include "AIECS/AiTaskContext.h"
#include "AIECS/AiTestWorld.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiCells/AiCellsSmall.h"
#include "AIECS/Components/AiClock.h"
#include "AIECS/Components/AiStateTree.h"
#include "ECS/ECSTemplates.h"
#include "EngineLogCapture.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <span>
#include <string>
#include <vector>

using namespace GameEngine;

namespace
{

const GUID kGateEnteredId("6b0d7c4e-2f1a-4c3b-9e8d-1a2b3c4d5e6f");
const GUID kAlarmId("0e9f8a7b-6c5d-4e3f-8a1b-2c3d4e5f6a7b");

// Idle waits for the signal Gate entered, then Alert runs. Both run Listen.
constexpr const char* kGuard = R"({ "root": { "id": 1, "name": "Guard", "children": [
    { "id": 2, "name": "Idle", "tasks": ["Listen"], "transitions": [
      { "to": 3, "on": "signal", "signal": "6b0d7c4e-2f1a-4c3b-9e8d-1a2b3c4d5e6f" } ] },
    { "id": 3, "name": "Alert", "tasks": ["Listen"] } ] } })";
// Idle waits for the signal Alarm only.
constexpr const char* kSentry = R"({ "root": { "id": 1, "name": "Sentry", "children": [
    { "id": 2, "name": "Idle", "tasks": ["Listen"], "transitions": [
      { "to": 3, "on": "signal", "signal": "0e9f8a7b-6c5d-4e3f-8a1b-2c3d4e5f6a7b" } ] },
    { "id": 3, "name": "Alert", "tasks": ["Listen"] } ] } })";
// No row waits for a signal.
constexpr const char* kWorker = R"({ "root": { "id": 1, "name": "Worker", "children": [
    { "id": 2, "name": "Idle", "tasks": ["Listen"] }, { "id": 3, "name": "Alert", "tasks": ["Listen"] } ] } })";

constexpr uint16 kIdle = 1;
constexpr uint16 kAlert = 2;
constexpr uint32 kSlowCadence = 5;
// Listen writes the count of the events it saw to cell kCountCell, and the first payload word of each to the cells
// after it, while they last. A task writes only its own agent's cells, so the jobs do not share a write.
constexpr uint32 kCountCell = 0;
constexpr uint32 kFirstPayloadCell = 1;

void EnterListen(AIECS::AiTaskContext& context)
{
    const std::span<uint32> cells = context.GetCells();
    for (const AIECS::AiEvent& event : context.GetEvents())
    {
        const uint32 slot = kFirstPayloadCell + cells[kCountCell]++;
        if (slot < cells.size())
            cells[slot] = event.Payload[0];
    }
}

AIECS::AiTaskStatus TickListen(AIECS::AiTaskContext& context)
{
    EnterListen(context);
    return AIECS::AiTaskStatus::Running;
}

// The signal number that Relay posts as an event; Relay writes 1 to cell kCountCell when PostEvent takes it, else 2.
uint16 g_RelayedType = 0;
// One state that runs Relay.
constexpr const char* kRelay = R"({ "root": { "id": 1, "name": "Relay", "tasks": ["Relay"] } })";

AIECS::AiTaskStatus TickRelay(AIECS::AiTaskContext& context)
{
    context.GetCells()[kCountCell] = context.PostEvent({.Type = g_RelayedType, .Target = context.GetAgent()}) ? 1 : 2;
    return AIECS::AiTaskStatus::Running;
}

uint16 Compile(AIECS::AiRegistry& registry, const char* text)
{
    AIECS::AiStateTreeData data;
    std::string error;
    EXPECT_TRUE(AIECS::ParseAiStateTree(text, data, error)) << error;
    return registry.CompileStateTree(data);
}

const std::array<AIECS::AiSignal, 2> kGameSignals{{{kGateEnteredId, "Gate entered"}, {kAlarmId, "Alarm"}}};

struct Fixture
{
    AIECS::AiRegistry Registry;
    uint16 Guard = 0;
    uint16 Sentry = 0;
    uint16 Worker = 0;
    uint16 GateEntered = 0;
    uint16 Alarm = 0;
    Fixture()
    {
        EXPECT_TRUE(Registry.SetSignals(kGameSignals));
        Registry.RegisterTask({&EnterListen, &TickListen, nullptr, "Listen"});
        Guard = Compile(Registry, kGuard);
        Sentry = Compile(Registry, kSentry);
        Worker = Compile(Registry, kWorker);
        GateEntered = Registry.FindSignal("Gate entered");
        Alarm = Registry.FindSignal("Alarm");
    }
};

ECS::EntityHandle AddAgent(ECS::World& world, uint16 program, uint16 cadence = 1)
{
    Components::AiAgent agent;
    agent.Program = program;
    agent.Cadence = cadence;
    return world.Create(agent, Components::AiCellsSmall{}).GetHandle();
}

uint16 LeafOf(const ECS::World& world, ECS::EntityHandle entity)
{
    const Components::AiAgent& agent = *world.GetComponent<Components::AiAgent>(entity);
    return agent.ActivePath[agent.PathDepth - 1];
}

// The payload words that the agent's Listen tasks saw, in the order they saw them.
std::vector<uint32> HeardBy(const ECS::World& world, ECS::EntityHandle entity)
{
    const std::array<uint32, Components::AiCellsSmall::kCount>& cells =
        world.GetComponent<Components::AiCellsSmall>(entity)->Values;
    const uint32 kept = std::min<uint32>(cells[kCountCell], Components::AiCellsSmall::kCount - kFirstPayloadCell);
    std::vector<uint32> heard(cells.begin() + kFirstPayloadCell, cells.begin() + kFirstPayloadCell + kept);
    if (cells[kCountCell] > kept)
        heard.push_back(0xFFFFFFFF);
    return heard;
}

// Each agent's heard payloads after a fixed run: 300 agents of the three programs at cadences 1 to 3, and sends from
// three sources in a shuffled order across two AI ticks.
std::vector<std::vector<uint32>> RunMixedSends(Fixture& fixture, JobSystem::WorkStealingThreadPool* jobs)
{
    AIECS::AiTestWorld test(fixture.Registry, 1, jobs);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle low = world.CreateEntity();
    const ECS::EntityHandle middle = world.CreateEntity();
    const ECS::EntityHandle high = world.CreateEntity();
    const uint16 programs[] = {fixture.Guard, fixture.Sentry, fixture.Worker};
    std::vector<ECS::EntityHandle> agents;
    for (uint32 index = 0; index < 300; ++index)
        agents.push_back(AddAgent(world, programs[index % 3], static_cast<uint16>(1 + index % 3)));
    test.Step();
    EXPECT_TRUE(AIECS::SendAiSignal(world, fixture.GateEntered, high, {3, 0}));
    EXPECT_TRUE(AIECS::SendAiSignal(world, fixture.Alarm, middle, {2, 0}));
    EXPECT_TRUE(AIECS::SendAiSignal(world, fixture.GateEntered, low, {1, 0}));
    test.Step();
    EXPECT_TRUE(AIECS::SendAiSignal(world, fixture.GateEntered, middle, {4, 0}));
    test.Step(4);
    std::vector<std::vector<uint32>> heard;
    for (const ECS::EntityHandle agent : agents)
        heard.push_back(HeardBy(world, agent));
    return heard;
}

} // namespace

TEST(AiSignals, ASignalReachesEachAgentThatWaitsOnceAtItsNextStepWhateverItsCadence)
{
    Fixture fixture;
    AIECS::AiTestWorld test(fixture.Registry, 1);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle due = AddAgent(world, fixture.Guard);
    const ECS::EntityHandle slow = AddAgent(world, fixture.Guard, kSlowCadence);
    // Send right after a step of the slow agent, so that its next step is a full cadence later.
    test.Step();
    while (world.GetComponent<Components::AiStateTree>(slow)->LastStepTick !=
           world.GetSingleton<Components::AiClock>()->Tick)
        test.Step();
    ASSERT_TRUE(AIECS::SendAiSignal(world, fixture.GateEntered, ECS::EntityHandle(), {9, 0}));
    EXPECT_EQ(LeafOf(world, due), kIdle);
    test.Step();
    EXPECT_EQ(LeafOf(world, due), kAlert);
    for (uint32 tick = 1; tick < kSlowCadence; ++tick)
    {
        EXPECT_EQ(LeafOf(world, slow), kIdle) << tick;
        test.Step();
    }
    EXPECT_EQ(LeafOf(world, slow), kAlert);
    test.Step(2 * kSlowCadence);
    EXPECT_EQ(HeardBy(world, due), std::vector<uint32>{9});
    EXPECT_EQ(HeardBy(world, slow), std::vector<uint32>{9});
}

TEST(AiSignals, AnAgentWhoseProgramHasNoRowForTheSignalGetsNothing)
{
    Fixture fixture;
    AIECS::AiTestWorld test(fixture.Registry, 1);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle sentry = AddAgent(world, fixture.Sentry);
    const ECS::EntityHandle worker = AddAgent(world, fixture.Worker);
    const ECS::EntityHandle guard = AddAgent(world, fixture.Guard);
    test.Step();
    ASSERT_TRUE(AIECS::SendAiSignal(world, fixture.GateEntered, ECS::EntityHandle(), {5, 0}));
    test.Step(3);
    EXPECT_EQ(LeafOf(world, sentry), kIdle);
    EXPECT_EQ(LeafOf(world, worker), kIdle);
    EXPECT_TRUE(HeardBy(world, sentry).empty());
    EXPECT_TRUE(HeardBy(world, worker).empty());
    EXPECT_EQ(HeardBy(world, guard), std::vector<uint32>{5});
}

TEST(AiSignals, SignalsReachTheAgentsInOneOrderWithOneThreadAndWithAllWorkers)
{
    Fixture fixture;
    const std::vector<std::vector<uint32>> oneThread = RunMixedSends(fixture, nullptr);
    JobSystem::WorkStealingThreadPool jobs;
    ASSERT_GT(jobs.GetWorkerCount(), 1u);
    EXPECT_EQ(RunMixedSends(fixture, &jobs), oneThread);
    // A Guard hears the Gate entered sends of a tick in source order, then the later tick's send; a Sentry hears the
    // Alarm; a Worker hears nothing.
    EXPECT_EQ(oneThread[0], (std::vector<uint32>{1, 3, 4}));
    EXPECT_EQ(oneThread[1], std::vector<uint32>{2});
    EXPECT_TRUE(oneThread[2].empty());
}

// A signal takes its place among the agent's own events and its group's events of one AI tick by its sender, as the
// events do among themselves.
TEST(AiSignals, ASignalFallsAmongTheOwnAndGroupEventsOfItsTickInSenderOrder)
{
    Fixture fixture;
    const uint16 horn = fixture.Registry.RegisterEventType("Horn");
    AIECS::AiTestWorld test(fixture.Registry, 1);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle first = world.CreateEntity();
    const ECS::EntityHandle second = world.CreateEntity();
    const ECS::EntityHandle third = world.CreateEntity();
    const ECS::EntityHandle group = world.CreateEntity();
    const ECS::EntityHandle guard = AddAgent(world, fixture.Guard);
    world.GetComponentForWrite<Components::AiAgent>(guard)->Group = group;
    test.Step();
    ASSERT_TRUE(AIECS::PostAiEvent(world, {.Type = horn, .Source = third, .Target = group, .Payload = {3, 0}}));
    ASSERT_TRUE(AIECS::SendAiSignal(world, fixture.GateEntered, second, {2, 0}));
    ASSERT_TRUE(AIECS::PostAiEvent(world, {.Type = horn, .Source = first, .Target = guard, .Payload = {1, 0}}));
    test.Step();
    EXPECT_EQ(HeardBy(world, guard), (std::vector<uint32>{1, 2, 3}));
}

TEST(AiSignals, OnlySendAiSignalSendsASignalAndItRefusesAnEventWithTheFix)
{
    Fixture fixture;
    const uint16 eventType = fixture.Registry.RegisterEventType("Horn");
    fixture.Registry.RegisterTask({nullptr, &TickRelay, nullptr, "Relay"});
    g_RelayedType = fixture.GateEntered;
    AIECS::AiTestWorld test(fixture.Registry, 1);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle relay = AddAgent(world, Compile(fixture.Registry, kRelay));
    test.Step();
    EXPECT_EQ(world.GetComponent<Components::AiCellsSmall>(relay)->Values[kCountCell], 2u);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        EXPECT_FALSE(AIECS::SendAiSignal(world, eventType, ECS::EntityHandle()));
        EXPECT_FALSE(AIECS::SendAiSignal(world, fixture.Registry.FindSignal("Gate left"), ECS::EntityHandle()));
        EXPECT_FALSE(AIECS::PostAiEvent(world, {.Type = fixture.GateEntered}));
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Post an event with PostAiEvent"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "AiRegistry::FindSignal found no signal"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Send a signal with SendAiSignal"), 1u);
    EXPECT_EQ(fixture.Registry.FindSignal("gate ENTERED"), fixture.GateEntered);
}

TEST(AiSignals, ARowThatNamesASignalOutsideTheListIsRefusedWithTheStateAndTheFix)
{
    AIECS::AiRegistry registry;
    registry.RegisterTask({&EnterListen, &TickListen, nullptr, "Listen"});
    ASSERT_TRUE(registry.SetSignals(std::span(kGameSignals).subspan(1)));
    AIECS::AiStateTreeData data;
    std::string error;
    ASSERT_TRUE(AIECS::ParseAiStateTree(kGuard, data, error)) << error;

    const std::vector<AI::StateTreeCompileError> refusals = registry.CheckStateTreeNames(data.Source);
    ASSERT_EQ(refusals.size(), 1u);
    EXPECT_EQ(refusals[0].StateId, 2u);
    EXPECT_EQ(refusals[0].Item, AI::StateTreeCompileItem::Transition);
    EXPECT_EQ(refusals[0].ItemIndex, 0);
    EXPECT_EQ(refusals[0].Message, "Idle (state 2) waits for the signal 6b0d7c4e-2f1a-4c3b-9e8d-1a2b3c4d5e6f, which "
                                   "the game's signals do not hold. Add the signal to the list that "
                                   "AiRegistry::SetSignals takes, or change the id in the row.");
    std::vector<std::string> lines;
    uint16 program = 0;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        program = registry.CompileStateTree(data);
        Logger::Log::Flush();
    }
    EXPECT_EQ(program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Idle (state 2) waits for the signal"), 1u);
}

TEST(AiSignals, ARenameKeepsTheSignalAndARemovalStopsTheProgramsThatWaitForIt)
{
    Fixture fixture;
    const std::array<AIECS::AiSignal, 2> renamed{{{kGateEnteredId, "Gate crossed"}, {kAlarmId, "Alarm"}}};
    ASSERT_TRUE(fixture.Registry.SetSignals(renamed));
    EXPECT_EQ(fixture.Registry.FindSignal("Gate crossed"), fixture.GateEntered);
    EXPECT_EQ(fixture.Registry.FindSignal("Gate entered"), AIECS::AiRegistry::kNoId);
    EXPECT_TRUE(fixture.Registry.IsProgramRunnable(fixture.Guard));

    ASSERT_TRUE(fixture.Registry.SetSignals(std::span(renamed).subspan(1)));
    EXPECT_FALSE(fixture.Registry.IsProgramRunnable(fixture.Guard));
    EXPECT_TRUE(fixture.Registry.IsProgramRunnable(fixture.Sentry));
    EXPECT_EQ(fixture.Registry.FindSignal("Alarm"), fixture.Alarm);
    {
        AIECS::AiTestWorld test(fixture.Registry, 1);
        AddAgent(test.GetWorld(), fixture.Guard);
        std::vector<std::string> lines;
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        test.Step();
        Logger::Log::Flush();
        EXPECT_EQ(TestLog::CountLinesContaining(lines, "waits for the signal 6b0d7c4e-2f1a-4c3b-9e8d-1a2b3c4d5e6f"), 1u)
            << "the error of the stopped program names the missing signal";
    }

    ASSERT_TRUE(fixture.Registry.SetSignals(renamed));
    EXPECT_TRUE(fixture.Registry.IsProgramRunnable(fixture.Guard));
    EXPECT_EQ(fixture.Registry.FindSignal("Gate crossed"), fixture.GateEntered);
}

TEST(AiSignals, SetSignalsRefusesAListThatDoesNotNameEachSignalOnce)
{
    Fixture fixture;
    struct RefusedList
    {
        std::vector<AIECS::AiSignal> Signals;
        const char* Fix;
    };
    const RefusedList lists[] = {
        {{{GUID(), "Gate entered"}}, "Give each signal the id that was made with it"},
        {{{kGateEnteredId, ""}}, "Give it a name"},
        {{{kGateEnteredId, "Gate entered"}, {kGateEnteredId, "Gate left"}}, "Give each signal its own id"},
        {{{kGateEnteredId, "Gate entered"}, {kAlarmId, "GATE entered"}}, "Rename one of them"}};
    for (const RefusedList& list : lists)
    {
        std::vector<std::string> lines;
        {
            TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
            EXPECT_FALSE(fixture.Registry.SetSignals(list.Signals)) << list.Fix;
            Logger::Log::Flush();
        }
        EXPECT_EQ(TestLog::CountLinesContaining(lines, list.Fix), 1u) << list.Fix;
    }
    EXPECT_EQ(fixture.Registry.FindSignal("Alarm"), fixture.Alarm);
    EXPECT_TRUE(fixture.Registry.IsProgramRunnable(fixture.Guard));
}

// A world clear (a scene load, the end of Play) drops the signals that wait in the world's queue: an agent of the
// cleared world does not get a signal that was sent before the clear.
TEST(AiSignals, ASignalSentBeforeAWorldClearReachesNoAgentAfterIt)
{
    Fixture fixture;
    AIECS::AiTestWorld test(fixture.Registry, 1);
    ECS::World& world = test.GetWorld();
    AddAgent(world, fixture.Guard);
    test.Step();
    ASSERT_TRUE(AIECS::SendAiSignal(world, fixture.GateEntered, ECS::EntityHandle(), {6, 0}));
    world.Clear();
    const ECS::EntityHandle guard = AddAgent(world, fixture.Guard);
    test.Step(3);
    EXPECT_EQ(LeafOf(world, guard), kIdle);
    EXPECT_TRUE(HeardBy(world, guard).empty());
}

// A signal that game code sends after a world clear and before the next AI tick is of the new world: it reaches the
// agent that waits for it.
TEST(AiSignals, ASignalSentAfterAWorldClearReachesTheAgentsOfTheNewWorld)
{
    Fixture fixture;
    AIECS::AiTestWorld test(fixture.Registry, 1);
    ECS::World& world = test.GetWorld();
    AddAgent(world, fixture.Guard);
    test.Step();
    const Components::AiClock clock = *world.GetSingleton<Components::AiClock>();
    world.Clear();
    const ECS::EntityHandle guard = AddAgent(world, fixture.Guard);
    // A simulation step that is not an AI tick makes the clock again with the same tick, as this line does.
    world.SetSingleton(clock);
    ASSERT_TRUE(AIECS::SendAiSignal(world, fixture.GateEntered, ECS::EntityHandle(), {8, 0}));
    test.Step();
    EXPECT_EQ(LeafOf(world, guard), kAlert);
    // The agent's first step starts its tree and fires the row: both Listen enters of that step see the signal.
    const std::vector<uint32> heard = HeardBy(world, guard);
    EXPECT_FALSE(heard.empty());
    EXPECT_TRUE(std::all_of(heard.begin(), heard.end(), [](uint32 value) { return value == 8; }));
}
