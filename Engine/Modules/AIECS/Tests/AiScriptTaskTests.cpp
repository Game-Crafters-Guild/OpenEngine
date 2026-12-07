// A task of script code (AiRegistry::RegisterTask with an AiScriptTask): the state-tree host writes rows in place of
// calls, AiDecideSystem runs them in one batch on its calling thread after its jobs, every exit, then every enter, then
// every tick, and the next decision reads a tick's result from the hidden cell of the task's memory. The functions here
// stand for the generated batch loops of a C# class.
#include "AIECS/AiRegistry.h"
#include "AIECS/AiScriptNames.h"
#include "AIECS/AiScriptTask/AiScriptTask.h"
#include "AIECS/AiTaskContext.h"
#include "AIECS/AiTestWorld.h"
#include "AIECS/Assets/AiOptionSetData.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeAsset.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiCells/AiCellsSmall.h"
#include "AIECS/Components/AiClock.h"
#include "AIECS/Components/AiGroup.h"
#include "AIECS/Components/AiPathTrace.h"
#include "AIECS/Components/AiStateTree.h"
#include "AiDecisionRow.h"
#include "AiScriptCommand/AiCommandData.h"
#include "AiScriptTask/AiScriptTaskBatch.h"
#include "AssetCore/GUID.h"
#include "Components/Name.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "EngineLogCapture.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Memory/AllocationCountScope.h"
#include "Scene/SceneIO.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{

constexpr uint64 kSeed = 3;
constexpr const char* kAssembly = "Game.Scripts";

// The task numbers that the registrations give as their context: each indexes g_Behaviors.
constexpr uint64 kRest = 0;
constexpr uint64 kOther = 1;
constexpr uint64 kFlip = 2;
constexpr uint64 kNativeTwin = 3;

// The leaves of RestTree.
constexpr uint16 kResting = 1;
constexpr uint16 kDone = 2;

// What the fake class of a task does.
struct Behavior
{
    // Tick succeeds at the AI tick Enter wrote: the enter tick plus RestTicks.
    uint32 RestTicks = 3;
    bool EnterFails = false;
    bool TickFails = false;
    // Tick posts this many events of type Event to Listener.
    uint32 Posts = 0;
    uint16 Event = 0;
    ECS::EntityHandle Listener;
    // Tick tries to destroy this entity, as a C# method could through the script interface.
    ECS::EntityHandle Victim;
};
Behavior g_Behaviors[4];

// One row of one call of a fake function.
struct Call
{
    char Kind = 0;
    uint64 Task = 0;
    ECS::EntityHandle Agent;
    uint32 Tick = 0;
    std::vector<uint32> Memory;
    AIECS::AiTaskExitReason Reason = AIECS::AiTaskExitReason::Completed;
    std::thread::id Thread;
    // The AI tick of the agent's last decision when the call ran.
    uint32 LastStep = 0;
};
std::vector<Call> g_Calls;
// One entry for each call of a fake function: its kind, its task, its AI tick and its rows.
struct Invocation
{
    char Kind = 0;
    uint64 Task = 0;
    uint32 Tick = 0;
    uint32 Rows = 0;
};
std::vector<Invocation> g_Invocations;
// The events that a fake Tick posted and the refusals of the world.
uint32 g_Accepted = 0;
std::vector<std::string> g_Refusals;
ECS::World* g_World = nullptr;

void Reset()
{
    std::fill(std::begin(g_Behaviors), std::end(g_Behaviors), Behavior{});
    g_Calls.clear();
    g_Invocations.clear();
    g_Accepted = 0;
    g_Refusals.clear();
    g_World = nullptr;
}

std::span<uint32> MemoryOf(AIECS::AiScriptTaskCall& call, uint32 row)
{
    return {call.Memory + size_t{row} * call.MemoryCells, call.MemoryCells};
}

void Record(char kind, uint64 task, AIECS::AiScriptTaskCall& call)
{
    g_Invocations.push_back({kind, task, call.Tick, call.Count});
    for (uint32 row = 0; row < call.Count; ++row)
    {
        Call recorded;
        recorded.Kind = kind;
        recorded.Task = task;
        recorded.Agent = call.Agents[row];
        recorded.Tick = call.Tick;
        const std::span<uint32> memory = MemoryOf(call, row);
        recorded.Memory.assign(memory.begin(), memory.end());
        if (call.Reasons != nullptr)
            recorded.Reason = static_cast<AIECS::AiTaskExitReason>(call.Reasons[row]);
        recorded.Thread = std::this_thread::get_id();
        if (g_World != nullptr)
            recorded.LastStep = g_World->GetComponent<Components::AiStateTree>(call.Agents[row])->LastStepTick;
        g_Calls.push_back(std::move(recorded));
    }
}

// Posts as AiTaskContext.PostEvent of C# does: into the call, while the room of the row's decision lasts.
bool PostEvent(AIECS::AiScriptTaskCall& call, uint32 row, uint16 type, ECS::EntityHandle target)
{
    uint8& room = call.EventRooms[call.RoomOf[row]];
    if (room == 0 || call.EventCount >= call.EventCapacity)
        return false;
    AIECS::AiScriptTaskEvent& event = call.Events[call.EventCount++];
    event.Target = target;
    event.Row = row;
    event.Type = type;
    --room;
    return true;
}

void EnterRest(uint64 task, AIECS::AiScriptTaskCall* call)
{
    Record('E', task, *call);
    for (uint32 row = 0; row < call->Count; ++row)
    {
        const std::span<uint32> memory = MemoryOf(*call, row);
        if (!memory.empty())
            memory[0] = call->Tick + g_Behaviors[task].RestTicks;
        if (g_Behaviors[task].EnterFails)
            call->Results[row] = static_cast<uint8>(AIECS::AiTaskStatus::Failed);
    }
}

void TickRest(uint64 task, AIECS::AiScriptTaskCall* call)
{
    Record('T', task, *call);
    const Behavior& behavior = g_Behaviors[task];
    for (uint32 row = 0; row < call->Count; ++row)
    {
        for (uint32 post = 0; post < behavior.Posts; ++post)
            g_Accepted += PostEvent(*call, row, behavior.Event, behavior.Listener) ? 1 : 0;
        if (behavior.Victim.IsValid())
        {
            try
            {
                g_World->DestroyEntityImmediate(behavior.Victim);
            }
            catch (const std::logic_error& refusal)
            {
                g_Refusals.emplace_back(refusal.what());
            }
        }
        const std::span<uint32> memory = MemoryOf(*call, row);
        AIECS::AiTaskStatus status = AIECS::AiTaskStatus::Running;
        if (behavior.TickFails)
            status = AIECS::AiTaskStatus::Failed;
        else if (!memory.empty() && call->Tick >= memory[0])
            status = AIECS::AiTaskStatus::Succeeded;
        call->Results[row] = static_cast<uint8>(status);
    }
}

void ExitRest(uint64 task, AIECS::AiScriptTaskCall* call)
{
    Record('X', task, *call);
}

// Runs for ever and records nothing, so a call asks for no memory.
void TickQuietly(uint64, AIECS::AiScriptTaskCall* call)
{
    std::fill(call->Results, call->Results + call->Count, static_cast<uint8>(AIECS::AiTaskStatus::Running));
}

// Succeeds at the AI ticks where the agent's index plus the tick is a multiple of 5.
void TickFlip(uint64 task, AIECS::AiScriptTaskCall* call)
{
    Record('T', task, *call);
    for (uint32 row = 0; row < call->Count; ++row)
    {
        const bool done = (call->Agents[row].Index + call->Tick) % 5 == 0;
        call->Results[row] = static_cast<uint8>(done ? AIECS::AiTaskStatus::Succeeded : AIECS::AiTaskStatus::Running);
    }
}

AIECS::AiScriptTask RestFunctions(uint64 task)
{
    return {&EnterRest, &TickRest, &ExitRest, task};
}

// The native twin of the fake Rest class.
void EnterNativeRest(AIECS::AiTaskContext& context)
{
    context.GetMemory()[0] = context.GetTick() + g_Behaviors[kNativeTwin].RestTicks;
}

AIECS::AiTaskStatus TickNativeRest(AIECS::AiTaskContext& context)
{
    return context.GetTick() >= context.GetMemory()[0] ? AIECS::AiTaskStatus::Succeeded : AIECS::AiTaskStatus::Running;
}

AIECS::AiTaskStatus TickHold(AIECS::AiTaskContext&)
{
    return AIECS::AiTaskStatus::Running;
}

// Succeeds at its second tick.
AIECS::AiTaskStatus TickDoneSecond(AIECS::AiTaskContext& context)
{
    return ++context.GetMemory()[0] >= 2 ? AIECS::AiTaskStatus::Succeeded : AIECS::AiTaskStatus::Running;
}

// Posts two events of type g_Behaviors[kNativeTwin].Event to its listener.
AIECS::AiTaskStatus TickPostTwo(AIECS::AiTaskContext& context)
{
    const Behavior& behavior = g_Behaviors[kNativeTwin];
    for (int post = 0; post < 2; ++post)
        context.PostEvent({.Type = behavior.Event, .Target = behavior.Listener});
    return AIECS::AiTaskStatus::Running;
}

// The events from other agents that the listener got.
uint32 g_Heard = 0;

AIECS::AiTaskStatus TickListen(AIECS::AiTaskContext& context)
{
    for (const AIECS::AiEvent& event : context.GetEvents())
        g_Heard += event.Source != context.GetAgent() ? 1 : 0;
    return AIECS::AiTaskStatus::Running;
}

void TestAlways(const ECS::World&, const AIECS::AiArguments&, std::span<const ECS::EntityHandle>, std::span<uint8> out)
{
    std::fill(out.begin(), out.end(), uint8{1});
}

// Resting runs `task` until it completes, then Done runs `hold`.
std::string RestTree(const std::string& task, const std::string& hold = "Hold")
{
    return R"({ "root": { "id": 1, "name": "Root", "children": [
        { "id": 2, "name": "Resting", "tasks": [")" +
           task + R"("], "transitions": [ { "to": 3, "on": "completion" } ] },
        { "id": 3, "name": "Done", "tasks": [")" +
           hold + R"("] } ] } })";
}

uint16 Compile(AIECS::AiRegistry& registry, const std::string& text, bool withStableId = false)
{
    AIECS::AiStateTreeData data;
    std::string error;
    EXPECT_TRUE(AIECS::ParseAiStateTree(text, data, error)) << error;
    if (withStableId)
        data.StableId = GUID::Generate();
    return registry.CompileStateTree(data);
}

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
    return agent.PathDepth > 0 ? agent.ActivePath[agent.PathDepth - 1] : Components::AiAgent::kNoState;
}

uint32 TickOf(const ECS::World& world)
{
    return world.GetSingleton<Components::AiClock>()->Tick;
}

// Steps until the agent's leaf is `leaf`, and returns the AI tick of that step; 0 when it is not by `steps`.
uint32 StepUntilLeaf(AIECS::AiTestWorld& test, ECS::EntityHandle agent, uint16 leaf, uint32 steps)
{
    for (uint32 step = 0; step < steps; ++step)
    {
        test.Step();
        if (LeafOf(test.GetWorld(), agent) == leaf)
            return TickOf(test.GetWorld());
    }
    return 0;
}

std::vector<Call> CallsOf(char kind)
{
    std::vector<Call> calls;
    std::copy_if(g_Calls.begin(), g_Calls.end(), std::back_inserter(calls),
                 [kind](const Call& call) { return call.Kind == kind; });
    return calls;
}

// The place of an invocation in the order of a batch: exits, then enters, then ticks; in each kind by task.
int BatchOrderOf(const Invocation& invocation)
{
    const int kind = invocation.Kind == 'X' ? 0 : invocation.Kind == 'E' ? 1 : 2;
    return kind * 16 + static_cast<int>(invocation.Task);
}

// The program of the double-tick test: the root runs Cs.Long; Loop runs `first` and `second` under `join`, repeats
// three times, and enters itself again on a timeout and on its completion.
std::string LoopTree(const char* first, const char* second, const char* join)
{
    return std::string(R"({ "root": { "id": 1, "name": "Root", "tasks": ["Cs.Long"], "children": [
        { "id": 2, "name": "Loop", "tasks": [")") +
           first + R"(", ")" + second + R"("], "join": ")" + join + R"(",
          "modifiers": [ { "kind": "repeat", "count": 3 } ],
          "transitions": [ { "to": 2, "on": "timeout", "ticks": 3 }, { "to": 2, "on": "completion" } ] } ] } })";
}

void WriteText(const std::filesystem::path& path, const std::string& text)
{
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file << text;
}

// Writes `world` as a game save to `file`, loads it into the cleared world of `loaded`, and returns the loaded entity
// with a Name: the agent.
ECS::EntityHandle SaveAndLoad(ECS::World& world, AIECS::AiTestWorld& loaded, const std::filesystem::path& file)
{
    Scene::SceneWriteOptions options;
    options.writeSimulationTick = true;
    EXPECT_TRUE(Scene::WriteSceneFile(world, file, options));
    const Scene::SceneInstantiateResult result = Scene::ReadSceneInto(loaded.GetWorld(), file, {});
    EXPECT_TRUE(result) << result.Error->message;
    Components::AiClock clock;
    clock.Seed = kSeed;
    loaded.GetWorld().SetSingleton(clock);
    ECS::EntityHandle found;
    loaded.GetWorld().Query<ECS::Read<Components::Name>>().Each(
        [&found](ECS::EntityHandle entity, const Components::Name&) { found = entity; });
    return found;
}

// What a run of the determinism test gives: the bytes of each agent's path trace, and each call as (kind, tick, agent).
struct TraceRun
{
    std::vector<uint8> Bytes;
    std::vector<std::tuple<char, uint32, uint64>> Calls;
};

// Runs 150 agents of `program`, with cadences 1 to 3, for 30 AI ticks with `jobs` (null: the calling thread).
TraceRun RunTraced(AIECS::AiRegistry& registry, uint16 program, JobSystem::WorkStealingThreadPool* jobs)
{
    g_Calls.clear();
    AIECS::AiTestWorld test(registry, kSeed, jobs);
    std::vector<ECS::EntityHandle> agents;
    for (int agent = 0; agent < 150; ++agent)
    {
        agents.push_back(AddAgent(test.GetWorld(), program, static_cast<uint16>(1 + agent % 3)));
        test.GetWorld().AddComponentImmediate(agents.back(), Components::AiPathTrace{});
    }
    test.Step(30);
    TraceRun run;
    for (const ECS::EntityHandle agent : agents)
    {
        const Components::AiPathTrace& trace = *test.GetWorld().GetComponent<Components::AiPathTrace>(agent);
        const auto* begin = reinterpret_cast<const uint8*>(&trace);
        run.Bytes.insert(run.Bytes.end(), begin, begin + sizeof(trace));
    }
    for (const Call& call : g_Calls)
        run.Calls.emplace_back(call.Kind, call.Tick, call.Agent.Bits());
    return run;
}

// A registry with the native Hold and the fake Rest class, Cs.Rest.
struct Fixture
{
    AIECS::AiRegistry Registry;
    uint16 Rest = 0;

    explicit Fixture(uint16 memoryCells = 1)
    {
        Reset();
        Registry.RegisterTask({.Tick = &TickHold, .Name = "Hold"});
        Rest = Registry.RegisterTask(RestFunctions(kRest), "Cs.Rest", memoryCells, {});
        EXPECT_NE(Rest, AIECS::AiRegistry::kNoId);
    }
};

} // namespace

// 1. The task's Enter, its ticks and its Exit run in one call for each kind and AI tick, for all 200 agents, on the
// calling thread, after the agents' decisions of that AI tick.
TEST(AiScriptTaskTests, EnterTicksAndExitRunInOneBatchOnTheCallingThreadAfterTheJobs)
{
    Fixture fixture;
    g_Behaviors[kRest].RestTicks = 2;
    const uint16 program = Compile(fixture.Registry, RestTree("Cs.Rest"));
    JobSystem::WorkStealingThreadPool jobs;
    AIECS::AiTestWorld test(fixture.Registry, kSeed, &jobs);
    for (int agent = 0; agent < 200; ++agent)
        AddAgent(test.GetWorld(), program);
    g_World = &test.GetWorld();

    test.Step(5);

    ASSERT_EQ(g_Invocations.size(), 5u);
    const uint32 first = g_Invocations[0].Tick;
    const std::vector<std::pair<char, uint32>> expected{{'E', first}, {'T', first}, {'T', first + 1},
                                                        {'T', first + 2}, {'X', first + 3}};
    for (size_t index = 0; index < expected.size(); ++index)
    {
        EXPECT_EQ(g_Invocations[index].Kind, expected[index].first) << index;
        EXPECT_EQ(g_Invocations[index].Tick, expected[index].second) << index;
        EXPECT_EQ(g_Invocations[index].Rows, 200u) << index;
    }
    for (const Call& call : g_Calls)
    {
        EXPECT_EQ(call.Thread, std::this_thread::get_id());
        EXPECT_EQ(call.LastStep, call.Tick) << "the decision of the AI tick ran before the call";
    }
    ASSERT_FALSE(CallsOf('X').empty());
    EXPECT_EQ(CallsOf('X').front().Reason, AIECS::AiTaskExitReason::Completed);
}

// 2. The program reads the result of a C# task at the next decision: the state completes one AI tick after a native
// twin that counts the same ticks.
TEST(AiScriptTaskTests, TheResultIsReadOneAiTickAfterTheNativeTwin)
{
    Fixture fixture;
    g_Behaviors[kRest].RestTicks = 3;
    g_Behaviors[kNativeTwin].RestTicks = 3;
    fixture.Registry.RegisterTask(
        {.Enter = &EnterNativeRest, .Tick = &TickNativeRest, .Name = "Rest", .MemoryCells = 1});
    const uint16 script = Compile(fixture.Registry, RestTree("Cs.Rest"));
    const uint16 native = Compile(fixture.Registry, RestTree("Rest"));
    AIECS::AiTestWorld scriptTest(fixture.Registry, kSeed);
    AIECS::AiTestWorld nativeTest(fixture.Registry, kSeed);
    const ECS::EntityHandle scriptAgent = AddAgent(scriptTest.GetWorld(), script);
    const ECS::EntityHandle nativeAgent = AddAgent(nativeTest.GetWorld(), native);

    const uint32 scriptDone = StepUntilLeaf(scriptTest, scriptAgent, kDone, 10);
    const uint32 nativeDone = StepUntilLeaf(nativeTest, nativeAgent, kDone, 10);

    ASSERT_NE(nativeDone, 0u);
    EXPECT_EQ(scriptDone, nativeDone + 1);
    ASSERT_EQ(CallsOf('X').size(), 1u);
    EXPECT_EQ(CallsOf('X').front().Tick, scriptDone);
}

// 3. A result that ends the task wakes the agent: with a cadence of 8 the next AI tick reads it.
TEST(AiScriptTaskTests, AResultThatEndsTheTaskWakesTheAgent)
{
    Fixture fixture;
    g_Behaviors[kRest].RestTicks = 3;
    const uint16 program = Compile(fixture.Registry, RestTree("Cs.Rest"));
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    const ECS::EntityHandle agent = AddAgent(test.GetWorld(), program, 8);

    const uint32 done = StepUntilLeaf(test, agent, kDone, 40);

    const std::vector<Call> ticks = CallsOf('T');
    ASSERT_GE(ticks.size(), 2u);
    EXPECT_EQ(ticks[1].Tick, ticks[0].Tick + 8);
    EXPECT_EQ(done, ticks.back().Tick + 1);
}

// 4. A Running result does not wake the agent: its ticks stay 4 AI ticks apart.
TEST(AiScriptTaskTests, ARunningResultDoesNotWakeTheAgent)
{
    Fixture fixture;
    g_Behaviors[kRest].RestTicks = 1000;
    const uint16 program = Compile(fixture.Registry, RestTree("Cs.Rest"));
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    AddAgent(test.GetWorld(), program, 4);

    test.Step(24);

    const std::vector<Call> ticks = CallsOf('T');
    ASSERT_GE(ticks.size(), 5u);
    for (size_t index = 1; index < ticks.size(); ++index)
        EXPECT_EQ(ticks[index].Tick, ticks[index - 1].Tick + 4) << index;
}

// 5. A woken agent that decides with its group decides one time off the group's tick, then on the group's ticks.
TEST(AiScriptTaskTests, AWokenAgentOfAGroupDecidesOnceOffTheGroupTick)
{
    Fixture fixture;
    g_Behaviors[kRest].RestTicks = 1;
    const uint16 program = Compile(fixture.Registry, RestTree("Cs.Rest"));
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle group = world.Create(Components::AiGroup{}).GetHandle();
    Components::AiAgent member;
    member.Program = program;
    member.Cadence = 4;
    member.Group = group;
    member.DecideWithGroup = true;
    const ECS::EntityHandle agent = world.Create(member, Components::AiCellsSmall{}).GetHandle();

    std::vector<uint32> decisions;
    for (int step = 0; step < 20; ++step)
    {
        test.Step();
        if (world.GetComponent<Components::AiStateTree>(agent)->LastStepTick == TickOf(world))
            decisions.push_back(TickOf(world));
    }

    ASSERT_GE(decisions.size(), 5u);
    const uint32 first = decisions[0];
    EXPECT_EQ(decisions[1], first + 4);
    EXPECT_EQ(decisions[2], first + 5) << "the woken decision";
    EXPECT_EQ(decisions[3], first + 8);
    EXPECT_EQ(decisions[4], first + 12);
}

// 6. One batch calls every exit, then every enter, then every tick; in each kind by task, then by entity, whatever the
// split into jobs and the order in which the entities were made.
TEST(AiScriptTaskTests, OneBatchCallsExitsThenEntersThenTicksByTaskThenEntity)
{
    Fixture fixture;
    g_Behaviors[kRest].RestTicks = 1000;
    g_Behaviors[kOther].RestTicks = 1000;
    const uint16 other = fixture.Registry.RegisterTask(RestFunctions(kOther), "Cs.Other", 1, {});
    ASSERT_GT(other, fixture.Rest);
    const uint16 program = Compile(fixture.Registry, R"({ "root": { "id": 1, "name": "Root", "children": [
        { "id": 2, "name": "First", "tasks": ["Cs.Other", "Cs.Rest"], "join": "all",
          "transitions": [ { "to": 3, "on": "timeout", "ticks": 2 } ] },
        { "id": 3, "name": "Second", "tasks": ["Cs.Rest", "Cs.Other"], "join": "all",
          "transitions": [ { "to": 2, "on": "timeout", "ticks": 2 } ] } ] } })");
    JobSystem::WorkStealingThreadPool jobs;
    AIECS::AiTestWorld test(fixture.Registry, kSeed, &jobs);
    ECS::World& world = test.GetWorld();
    std::vector<ECS::EntityHandle> spare;
    for (int entity = 0; entity < 160; ++entity)
        spare.push_back(world.CreateEntity());
    for (const ECS::EntityHandle entity : spare)
        world.DestroyEntityImmediate(entity);
    for (int agent = 0; agent < 80; ++agent)
        AddAgent(world, program);
    test.Step();
    for (int agent = 0; agent < 80; ++agent)
        AddAgent(world, program);

    test.Step(8);

    bool allKinds = false;
    size_t row = 0;
    std::string kindsOfTick;
    for (size_t index = 0; index < g_Invocations.size(); ++index)
    {
        const Invocation& invocation = g_Invocations[index];
        if (index > 0 && g_Invocations[index - 1].Tick == invocation.Tick)
        {
            EXPECT_LT(BatchOrderOf(g_Invocations[index - 1]), BatchOrderOf(invocation)) << "invocation " << index;
        }
        if (index == 0 || g_Invocations[index - 1].Tick != invocation.Tick)
            kindsOfTick.clear();
        kindsOfTick += invocation.Kind;
        const bool hasEveryKind = kindsOfTick.find('X') != std::string::npos &&
                                  kindsOfTick.find('E') != std::string::npos &&
                                  kindsOfTick.find('T') != std::string::npos;
        allKinds = allKinds || hasEveryKind;
        for (uint32 call = 1; call < invocation.Rows; ++call)
            EXPECT_LT(g_Calls[row + call - 1].Agent, g_Calls[row + call].Agent) << "invocation " << index;
        row += invocation.Rows;
    }
    EXPECT_TRUE(allKinds) << "a batch with exits, enters and ticks";
}

// 7. A task whose state is entered and left in the first decision of its program gets no call.
TEST(AiScriptTaskTests, ATaskEnteredAndLeftInOneDecisionGetsNoCall)
{
    Fixture fixture;
    fixture.Registry.RegisterCondition(&TestAlways, "Always");
    const uint16 program = Compile(fixture.Registry, R"({ "root": { "id": 1, "name": "Root", "children": [
        { "id": 2, "name": "Resting", "tasks": ["Cs.Rest"],
          "transitions": [ { "to": 3, "on": "condition", "condition": "Always" } ] },
        { "id": 3, "name": "Done", "tasks": ["Hold"] } ] } })");
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    const ECS::EntityHandle agent = AddAgent(test.GetWorld(), program);

    test.Step(3);

    EXPECT_EQ(LeafOf(test.GetWorld(), agent), kDone);
    EXPECT_TRUE(g_Calls.empty());
}

// 8. The state of a running task is left after the task's tick in the same step: the batch drops that tick and calls
// Exit with Preempted.
TEST(AiScriptTaskTests, AnExitRemovesTheTickOfTheSameStep)
{
    Fixture fixture;
    g_Behaviors[kRest].RestTicks = 1000;
    fixture.Registry.RegisterTask({.Tick = &TickDoneSecond, .Name = "DoneSecond", .MemoryCells = 1});
    const uint16 program = Compile(fixture.Registry, R"({ "root": { "id": 1, "name": "Root", "children": [
        { "id": 2, "name": "Outer", "tasks": ["Cs.Rest"], "children": [
            { "id": 3, "name": "Inner", "tasks": ["DoneSecond"],
              "transitions": [ { "to": 4, "on": "completion" } ] } ] },
        { "id": 4, "name": "Away", "tasks": ["Hold"] } ] } })");
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    AddAgent(test.GetWorld(), program);

    test.Step(3);

    ASSERT_EQ(g_Invocations.size(), 3u);
    const uint32 first = g_Invocations[0].Tick;
    EXPECT_EQ(g_Invocations[0].Kind, 'E');
    EXPECT_EQ(g_Invocations[1].Kind, 'T');
    EXPECT_EQ(g_Invocations[1].Tick, first);
    EXPECT_EQ(g_Invocations[2].Kind, 'X');
    EXPECT_EQ(g_Invocations[2].Tick, first + 1);
    ASSERT_FALSE(CallsOf('X').empty());
    EXPECT_EQ(CallsOf('X').front().Reason, AIECS::AiTaskExitReason::Preempted);
}

// 9. Exit gets the memory of its own instance when the next task of the step takes the same cells and zeroes them.
TEST(AiScriptTaskTests, ExitGetsTheMemoryOfItsOwnInstance)
{
    Fixture fixture;
    g_Behaviors[kRest].RestTicks = 1000;
    const uint16 program = Compile(fixture.Registry, R"({ "root": { "id": 1, "name": "Root", "children": [
        { "id": 2, "name": "One", "tasks": ["Cs.Rest"], "transitions": [ { "to": 3, "on": "timeout", "ticks": 2 } ] },
        { "id": 3, "name": "Two", "tasks": ["Cs.Rest"] } ] } })");
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    AddAgent(test.GetWorld(), program);

    test.Step(4);

    const std::vector<Call> enters = CallsOf('E');
    const std::vector<Call> exits = CallsOf('X');
    ASSERT_EQ(enters.size(), 2u);
    ASSERT_EQ(exits.size(), 1u);
    EXPECT_EQ(exits[0].Tick, enters[1].Tick);
    EXPECT_EQ(exits[0].Memory, (std::vector<uint32>{enters[0].Tick + 1000}));
    EXPECT_EQ(enters[1].Memory, (std::vector<uint32>{0}));
}

// 10. Enter gets zeroed memory, and the tick of the same batch reads what Enter wrote.
TEST(AiScriptTaskTests, EnterGetsZeroedMemoryAndTheTickOfTheBatchReadsWhatEnterWrote)
{
    Fixture fixture(2);
    g_Behaviors[kRest].RestTicks = 1000;
    const uint16 program = Compile(fixture.Registry, RestTree("Cs.Rest"));
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    Components::AiAgent agent;
    agent.Program = program;
    Components::AiCellsSmall cells;
    cells.Values.fill(0xA5A5A5A5u);
    test.GetWorld().Create(agent, cells);

    test.Step();

    ASSERT_EQ(g_Calls.size(), 2u);
    EXPECT_EQ(g_Calls[0].Kind, 'E');
    EXPECT_EQ(g_Calls[0].Memory, (std::vector<uint32>{0, 0}));
    EXPECT_EQ(g_Calls[1].Kind, 'T');
    EXPECT_EQ(g_Calls[1].Memory, (std::vector<uint32>{g_Calls[0].Tick + 1000, 0}));
}

// 11. An option set that names a C# task is refused when it loads, with the text that states the fix.
TEST(AiScriptTaskTests, AnOptionSetRefusesACsTaskWithTheFix)
{
    Fixture fixture;
    AIECS::AiOptionSetData data;
    data.TaskNames = {"Cs.Rest"};
    data.Options.Options.push_back({.Weight = 1.0f, .Action = 0});
    std::vector<std::string> lines;
    uint16 program = 0;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        program = fixture.Registry.CompileProgram(data);
        Logger::Log::Flush();
    }

    EXPECT_EQ(program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "option 0 runs the C# task 'Cs.Rest'. An option set cannot run a C# "
                                                   "task: the result of a C# task comes one decision late"),
              1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Run the task from a state-tree program, or provide the task from "
                                                   "C++ (GE_REGISTER_AI_TASK)."),
              1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "memory cell"), 0u);
}

// 12. The events of a C# task go into its agent's decision and reach the apply system in the same AI tick, so the
// listener gets them at its next step; the limit of 4 events holds with the native task of the same decision.
TEST(AiScriptTaskTests, EventsReachTheListenerAtItsNextStepAndShareTheLimitOfFour)
{
    Fixture fixture;
    g_Behaviors[kRest].RestTicks = 1000;
    g_Heard = 0;
    const uint16 ping = fixture.Registry.RegisterEventType("Ping");
    fixture.Registry.RegisterTask({.Tick = &TickPostTwo, .Name = "PostTwo"});
    fixture.Registry.RegisterTask({.Tick = &TickListen, .Name = "Listen"});
    const uint16 poster = Compile(fixture.Registry, R"({ "root": { "id": 1, "name": "Post",
        "tasks": ["PostTwo", "Cs.Rest"], "join": "all" } })");
    const uint16 listener =
        Compile(fixture.Registry, R"({ "root": { "id": 1, "name": "Listen", "tasks": ["Listen"] } })");
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    const ECS::EntityHandle listenerAgent = AddAgent(test.GetWorld(), listener);
    AddAgent(test.GetWorld(), poster);
    g_Behaviors[kRest].Posts = 3;
    g_Behaviors[kRest].Event = ping;
    g_Behaviors[kRest].Listener = listenerAgent;
    g_Behaviors[kNativeTwin].Event = ping;
    g_Behaviors[kNativeTwin].Listener = listenerAgent;

    test.Step();
    EXPECT_EQ(g_Accepted, 2u) << "the native task took 2 of the 4 events of the decision";
    EXPECT_EQ(g_Heard, 0u);
    test.Step();

    EXPECT_EQ(g_Heard, 4u);
}

// Two uses of one C# task on one path share the 4 events of their decision: each tries 3, PostEvent accepts 4 in all,
// and the listener gets those 4.
TEST(AiScriptTaskTests, TwoUsesOfOneTaskInOneDecisionShareItsFourEvents)
{
    Fixture fixture;
    g_Behaviors[kRest].RestTicks = 1000;
    g_Heard = 0;
    const uint16 ping = fixture.Registry.RegisterEventType("Ping");
    fixture.Registry.RegisterTask({.Tick = &TickListen, .Name = "Listen"});
    const uint16 poster = Compile(fixture.Registry, R"({ "root": { "id": 1, "name": "Post",
        "tasks": ["Cs.Rest", "Cs.Rest"], "join": "all" } })");
    const uint16 listener =
        Compile(fixture.Registry, R"({ "root": { "id": 1, "name": "Listen", "tasks": ["Listen"] } })");
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    const ECS::EntityHandle listenerAgent = AddAgent(test.GetWorld(), listener);
    AddAgent(test.GetWorld(), poster);
    g_Behaviors[kRest].Posts = 3;
    g_Behaviors[kRest].Event = ping;
    g_Behaviors[kRest].Listener = listenerAgent;

    test.Step();
    EXPECT_EQ(g_Accepted, 4u);
    test.Step();

    EXPECT_EQ(g_Heard, 4u);
}

// 13. A task whose load closed gets no row and no call: its program does not run, and a program change exits its
// path with no call.
TEST(AiScriptTaskTests, ATaskWhoseLoadClosedGetsNoCall)
{
    Reset();
    AIECS::AiRegistry registry;
    AIECS::AiScriptNames names(registry);
    registry.RegisterTask({.Tick = &TickHold, .Name = "Hold"});
    const uint64 load = names.OpenLoad(kAssembly);
    ASSERT_NE(names.RegisterTask(load, RestFunctions(kRest), "Cs.Rest", 1, {}), AIECS::AiRegistry::kNoId);
    g_Behaviors[kRest].RestTicks = 1000;
    const uint16 program = Compile(registry, RestTree("Cs.Rest"));
    const uint16 hold = Compile(registry, R"({ "root": { "id": 1, "name": "Still", "tasks": ["Hold"] } })");
    AIECS::AiTestWorld test(registry, kSeed);
    const ECS::EntityHandle agent = AddAgent(test.GetWorld(), program);
    test.Step(2);
    ASSERT_FALSE(g_Calls.empty());

    ASSERT_TRUE(names.CloseLoad(load));
    g_Calls.clear();
    test.Step(2);
    test.GetWorld().GetComponentForWrite<Components::AiAgent>(agent)->Program = hold;
    test.Step(2);

    EXPECT_TRUE(g_Calls.empty());
    EXPECT_EQ(LeafOf(test.GetWorld(), agent), 0u);
}

// 14. An agent that game code destroys between two AI ticks gets no call; the other agent goes on.
TEST(AiScriptTaskTests, ADestroyedAgentGetsNoCall)
{
    Fixture fixture;
    g_Behaviors[kRest].RestTicks = 1000;
    const uint16 program = Compile(fixture.Registry, RestTree("Cs.Rest"));
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    const ECS::EntityHandle destroyed = AddAgent(test.GetWorld(), program);
    const ECS::EntityHandle kept = AddAgent(test.GetWorld(), program);
    test.Step(2);

    test.GetWorld().DestroyEntityImmediate(destroyed);
    g_Calls.clear();
    test.Step(2);

    ASSERT_EQ(g_Calls.size(), 2u);
    for (const Call& call : g_Calls)
    {
        EXPECT_EQ(call.Agent, kept);
        EXPECT_EQ(call.Kind, 'T');
    }
}

// 15. A hot reload that changes the size of the memory struct: the program of the asset compiles again, and the
// remap exits the old instance with Reloaded and zeroed memory of the new size, then enters, both with the new code.
TEST(AiScriptTaskTests, AReloadThatChangesTheMemorySizeExitsWithReloadedAndZerosThenEnters)
{
    Reset();
    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("AiScriptTaskTests")};
    const std::filesystem::path path = directory.Path() / "rest.scribe";
    {
        std::ofstream file(path, std::ios::binary);
        file << RestTree("Cs.Rest");
    }
    AIECS::AiRegistry registry;
    AIECS::AiScriptNames names(registry);
    registry.RegisterTask({.Tick = &TickHold, .Name = "Hold"});
    g_Behaviors[kRest].RestTicks = 1000;
    g_Behaviors[kOther].RestTicks = 1000;
    const uint64 older = names.OpenLoad(kAssembly);
    ASSERT_NE(names.RegisterTask(older, RestFunctions(kRest), "Cs.Rest", 1, {}), AIECS::AiRegistry::kNoId);
    const auto asset = std::make_shared<AIECS::AiStateTreeAsset>(GUID::Generate(), path);
    ASSERT_TRUE(asset->Load());
    const uint16 program = registry.LoadStateTree(asset);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(registry, kSeed);
    AddAgent(test.GetWorld(), program);
    test.Step(2);

    const uint64 newer = names.OpenLoad(kAssembly);
    ASSERT_NE(names.RegisterTask(newer, RestFunctions(kOther), "Cs.Rest", 2, {}), AIECS::AiRegistry::kNoId);
    ASSERT_TRUE(names.CloseLoad(older));
    g_Calls.clear();
    test.Step();

    ASSERT_GE(g_Calls.size(), 2u);
    EXPECT_EQ(g_Calls[0].Kind, 'X');
    EXPECT_EQ(g_Calls[0].Task, kOther);
    EXPECT_EQ(g_Calls[0].Reason, AIECS::AiTaskExitReason::Reloaded);
    EXPECT_EQ(g_Calls[0].Memory, (std::vector<uint32>{0, 0}));
    EXPECT_EQ(g_Calls[1].Kind, 'E');
    EXPECT_EQ(g_Calls[1].Task, kOther);
    ASSERT_TRUE(names.CloseLoad(newer));
}

// 16. No instance gets two tick rows in one AI tick: a first decision, tasks that complete under each join, a repeat,
// a transition to the active state and a remap of the file in the same AI ticks. The batch asserts on a second row.
TEST(AiScriptTaskTests, NoInstanceTicksTwiceInOneAiTick)
{
    Reset();
    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("AiScriptTaskTests")};
    const std::filesystem::path path = directory.Path() / "loop.scribe";
    WriteText(path, LoopTree("Cs.Rest", "Cs.Other", "any"));
    AIECS::AiRegistry registry;
    registry.RegisterTask(RestFunctions(kRest), "Cs.Rest", 1, {});
    registry.RegisterTask(RestFunctions(kOther), "Cs.Other", 1, {});
    registry.RegisterTask(RestFunctions(kFlip), "Cs.Long", 0, {});
    g_Behaviors[kRest].RestTicks = 1;
    g_Behaviors[kOther].RestTicks = 2;
    g_Behaviors[kFlip].RestTicks = 100000;
    const auto asset = std::make_shared<AIECS::AiStateTreeAsset>(GUID::Generate(), path);
    ASSERT_TRUE(asset->Load());
    const uint16 program = registry.LoadStateTree(asset);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(registry, kSeed);
    for (int agent = 0; agent < 4; ++agent)
        AddAgent(test.GetWorld(), program);

    const char* joins[] = {"any", "all", "primary", "sequence"};
    for (int round = 0; round < 8; ++round)
    {
        test.Step(3);
        const char* join = joins[round % 4];
        WriteText(path, round % 2 == 0 ? LoopTree("Cs.Other", "Cs.Rest", join) : LoopTree("Cs.Rest", "Cs.Other", join));
        ASSERT_EQ(asset->Reload(), ReloadOutcome::Reloaded);
    }

    ASSERT_FALSE(CallsOf('T').empty());
    std::vector<std::tuple<uint32, uint64, uint64>> ticks;
    for (const Call& call : CallsOf('T'))
        ticks.emplace_back(call.Tick, call.Task, call.Agent.Bits());
    std::sort(ticks.begin(), ticks.end());
    EXPECT_EQ(std::adjacent_find(ticks.begin(), ticks.end()), ticks.end());
}

// 17. A game save keeps a C# task's memory and its result: a load between Enter and the first result ticks with the
// saved memory and runs no Enter; a load between a result and its read exits with Completed at the first decision.
TEST(AiScriptTaskTests, AGameSaveKeepsTheMemoryAndTheResult)
{
    Reset();
    AIECS::AiRegistry& registry = AIECS::AiRegistry::Get();
    static const bool s_Registered =
        registry.RegisterTask(RestFunctions(kRest), "AiScriptTaskTests.Rest", 1, {}) != AIECS::AiRegistry::kNoId &&
        registry.RegisterTask({.Tick = &TickHold, .Name = "AiScriptTaskTests.Hold"}) != AIECS::AiRegistry::kNoId;
    ASSERT_TRUE(s_Registered);
    g_Behaviors[kRest].RestTicks = 3;
    const uint16 program = Compile(registry, RestTree("AiScriptTaskTests.Rest", "AiScriptTaskTests.Hold"), true);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("AiScriptTaskTests")};

    AIECS::AiTestWorld before(registry, kSeed);
    const ECS::EntityHandle agent = AddAgent(before.GetWorld(), program);
    before.GetWorld().AddComponentImmediate(agent, Components::MakeName("Agent"));
    before.Step();
    ASSERT_EQ(CallsOf('E').size(), 1u);
    const uint32 endTick = CallsOf('E').front().Tick + 3;
    AIECS::AiTestWorld afterEnter(registry, kSeed);
    const ECS::EntityHandle entered = SaveAndLoad(before.GetWorld(), afterEnter, directory.Path() / "entered.scene");
    g_Calls.clear();
    afterEnter.Step();
    ASSERT_EQ(g_Calls.size(), 1u);
    EXPECT_EQ(g_Calls[0].Kind, 'T');
    EXPECT_EQ(g_Calls[0].Agent, entered);
    EXPECT_EQ(g_Calls[0].Memory, (std::vector<uint32>{endTick}));

    // Steps until the batch got the result, which the next decision reads.
    for (int step = 0; step < 8 && (CallsOf('T').empty() || CallsOf('T').back().Tick < endTick); ++step)
        before.Step();
    ASSERT_FALSE(CallsOf('T').empty());
    ASSERT_EQ(CallsOf('T').back().Tick, endTick);
    ASSERT_EQ(LeafOf(before.GetWorld(), agent), kResting);
    AIECS::AiTestWorld afterResult(registry, kSeed);
    const ECS::EntityHandle resulted = SaveAndLoad(before.GetWorld(), afterResult, directory.Path() / "result.scene");
    g_Calls.clear();
    afterResult.Step();
    EXPECT_EQ(LeafOf(afterResult.GetWorld(), resulted), kDone);
    ASSERT_EQ(g_Calls.size(), 1u);
    EXPECT_EQ(g_Calls[0].Kind, 'X');
    EXPECT_EQ(g_Calls[0].Reason, AIECS::AiTaskExitReason::Completed);
}

// The batch runs on one thread in a fixed order, so a program with a C# task gives the same path trace and the same
// calls on the calling thread and with a job pool.
TEST(AiScriptTaskTests, AProgramWithACsTaskGivesTheSameTraceOnOneThreadAndOnMany)
{
    Reset();
    AIECS::AiRegistry registry;
    registry.RegisterTask({nullptr, &TickFlip, nullptr, kFlip}, "Cs.Flip", 1, {});
    const uint16 program = Compile(registry, R"({ "root": { "id": 1, "name": "Root", "children": [
        { "id": 2, "name": "Work", "tasks": ["Cs.Flip"], "transitions": [ { "to": 3, "on": "completion" } ] },
        { "id": 3, "name": "Rest", "tasks": ["Cs.Flip"], "transitions": [ { "to": 2, "on": "completion" } ] } ] } })");
    const TraceRun single = RunTraced(registry, program, nullptr);
    JobSystem::WorkStealingThreadPool jobs;
    const TraceRun many = RunTraced(registry, program, &jobs);

    EXPECT_FALSE(single.Calls.empty());
    EXPECT_TRUE(single.Bytes == many.Bytes);
    EXPECT_EQ(single.Calls, many.Calls);
}

// A C# task that destroys an entity in its Tick is refused with the read rule: the entity stays, the AI tick goes on.
TEST(AiScriptTaskTests, ATaskThatChangesTheWorldIsRefusedAndTheTickGoesOn)
{
    Fixture fixture;
    g_Behaviors[kRest].RestTicks = 1000;
    const uint16 program = Compile(fixture.Registry, RestTree("Cs.Rest"));
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    AddAgent(test.GetWorld(), program);
    g_World = &test.GetWorld();
    g_Behaviors[kRest].Victim = test.GetWorld().CreateEntity();

    test.Step(2);

    EXPECT_TRUE(test.GetWorld().IsValid(g_Behaviors[kRest].Victim));
    ASSERT_EQ(g_Refusals.size(), 2u);
    EXPECT_NE(g_Refusals[0].find("An AI input, condition or task only reads"), std::string::npos) << g_Refusals[0];
    EXPECT_EQ(CallsOf('T').size(), 2u);
}

// A C# task whose Enter fails does not tick; the next decision reads the failure and exits it with Failed.
TEST(AiScriptTaskTests, AFailedEnterSkipsTheTickAndTheNextDecisionExitsWithFailed)
{
    Fixture fixture;
    g_Behaviors[kRest].EnterFails = true;
    const uint16 program = Compile(fixture.Registry, R"({ "root": { "id": 1, "name": "Root", "children": [
        { "id": 2, "name": "Resting", "tasks": ["Cs.Rest"],
          "transitions": [ { "to": 3, "on": "completion", "result": "failed" } ] },
        { "id": 3, "name": "Failed", "tasks": ["Hold"] } ] } })");
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    const ECS::EntityHandle agent = AddAgent(test.GetWorld(), program, 8);

    test.Step(2);

    ASSERT_EQ(g_Invocations.size(), 2u);
    EXPECT_EQ(g_Invocations[0].Kind, 'E');
    EXPECT_EQ(g_Invocations[1].Kind, 'X');
    EXPECT_EQ(g_Invocations[1].Tick, g_Invocations[0].Tick + 1);
    ASSERT_FALSE(CallsOf('X').empty());
    EXPECT_EQ(CallsOf('X').front().Reason, AIECS::AiTaskExitReason::Failed);
    EXPECT_EQ(LeafOf(test.GetWorld(), agent), 2u);
}

// The batch keeps the order of writing of each instance at any count of rows: 40 instances, written from the highest
// entity down, each entered and left in one AI tick, get no call.
TEST(AiScriptTaskTests, TheBatchKeepsTheOrderOfWritingOfEachInstanceAmongManyRows)
{
    Fixture fixture;
    ECS::World world;
    std::vector<ECS::EntityHandle> agents;
    for (int agent = 0; agent < 40; ++agent)
        agents.push_back(world.Create(Components::AiAgent{}, Components::AiCellsSmall{}).GetHandle());
    const auto rows = std::make_shared<AIECS::AiScriptTaskRows>();
    const uint32 memory[] = {0};
    for (auto agent = agents.rbegin(); agent != agents.rend(); ++agent)
    {
        AIECS::AiScriptTaskRow row;
        row.Agent = *agent;
        row.Task = fixture.Rest;
        row.Cells = 2;
        row.Kind = AIECS::AiScriptTaskRowKind::Enter;
        rows->Rows.push_back(row);
        row.Reason = AIECS::AiTaskExitReason::Preempted;
        rows->AddExit(row, memory);
    }
    std::vector<AIECS::AiDecisionRow> decisionRows(1);
    AIECS::AiScriptTaskBatch batch(fixture.Registry, rows, std::make_shared<AIECS::AiCommandData>());

    batch.Run(world, 1, decisionRows);

    EXPECT_TRUE(g_Calls.empty()) << g_Calls.size() << " calls";
}

// The batch skips a row whose entity is destroyed, and a row whose entity has no AiAgent: no call and no wake. Systems
// between the remap of AiTickSystem and the batch can do either.
TEST(AiScriptTaskTests, TheBatchSkipsARowOfADestroyedEntityOrOfAnEntityWithNoAgent)
{
    Fixture fixture;
    ECS::World world;
    const ECS::EntityHandle destroyed = world.Create(Components::AiAgent{}, Components::AiCellsSmall{}).GetHandle();
    world.DestroyEntityImmediate(destroyed);
    const ECS::EntityHandle withoutAgent = world.Create(Components::AiCellsSmall{}).GetHandle();
    const auto rows = std::make_shared<AIECS::AiScriptTaskRows>();
    AIECS::AiScriptTaskRow exit;
    exit.Agent = destroyed;
    exit.Task = fixture.Rest;
    exit.Cells = 2;
    exit.Reason = AIECS::AiTaskExitReason::Preempted;
    const uint32 memory[] = {7};
    rows->AddExit(exit, memory);
    AIECS::AiScriptTaskRow tick;
    tick.Agent = withoutAgent;
    tick.Task = fixture.Rest;
    tick.Cells = 2;
    tick.Kind = AIECS::AiScriptTaskRowKind::Tick;
    rows->Rows.push_back(tick);
    std::vector<AIECS::AiDecisionRow> decisionRows(1);
    AIECS::AiScriptTaskBatch batch(fixture.Registry, rows, std::make_shared<AIECS::AiCommandData>());

    batch.Run(world, 1, decisionRows);

    EXPECT_TRUE(g_Calls.empty());
    EXPECT_TRUE(rows->Rows.empty());
}

// A warm AI tick asks for no more memory with a C# task than with a C++ task: the rows of each chunk and of the batch
// keep their lists across AI ticks, and the chunks hand them over with no lock.
TEST(AiScriptTaskTests, AWarmAiTickOfAProgramWithACsTaskAsksForNoMoreMemoryThanACppTask)
{
    Reset();
    AIECS::AiRegistry registry;
    registry.RegisterTask({nullptr, &TickQuietly, nullptr, kRest}, "Cs.Quiet", 1, {});
    registry.RegisterTask({.Tick = &TickHold, .Name = "Hold"});
    std::vector<uint64> counts;
    for (const char* task : {"Hold", "Cs.Quiet"})
    {
        const uint16 program =
            Compile(registry, std::string(R"({ "root": { "id": 1, "name": "Root", "tasks": [")") + task + R"("] } })");
        // 300 agents are 5 chunks; with no job pool, the chunks run on this thread.
        AIECS::AiTestWorld test(registry, kSeed);
        for (int agent = 0; agent < 300; ++agent)
            AddAgent(test.GetWorld(), program);
        test.Step(8);
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        test.Step(4);
        counts.push_back(scope.Count());
    }

    ASSERT_EQ(counts.size(), 2u);
    EXPECT_EQ(counts[1], counts[0]) << "a C++ task program asked for " << counts[0] << " allocations";
}

// A name that native code or another class registered is refused with its owner and the fix, and so is a memory struct
// that the largest cell class cannot hold with the hidden cell.
TEST(AiScriptTaskTests, ATaskOfAnotherOwnerOrTooMuchMemoryIsRefusedWithTheFix)
{
    Fixture fixture;
    AIECS::AiScriptNames names(fixture.Registry);
    const uint64 load = names.OpenLoad(kAssembly);
    ASSERT_NE(names.RegisterTask(load, RestFunctions(kOther), "Cs.Other", 1, {}), AIECS::AiRegistry::kNoId);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        EXPECT_EQ(names.RegisterTask(load, RestFunctions(kOther), "Hold", 1, {}), AIECS::AiRegistry::kNoId);
        EXPECT_EQ(names.RegisterTask(load, RestFunctions(kOther), "Cs.Other", 1, {}), AIECS::AiRegistry::kNoId);
        EXPECT_EQ(names.RegisterTask(load, RestFunctions(kOther), "Cs.Big", 64, {}), AIECS::AiRegistry::kNoId);
        Logger::Log::Flush();
    }

    EXPECT_EQ(TestLog::CountLinesContaining(lines, "the task 'Hold' is registered by the engine"), 1u);
    EXPECT_EQ(
        TestLog::CountLinesContaining(lines, "the task 'Cs.Other' is registered by the C# scripts 'Game.Scripts'"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Make the memory struct 252 bytes or smaller"), 1u);
    EXPECT_TRUE(names.CloseLoad(load));
}
