// The AI names of script code (AiScriptNames): a bound input and a bound condition drive a program in one call per
// program on the calling thread, a newer load of the script assembly keeps the names it registers again and the close of
// the older load removes the others, and a name that other code registered is refused with the fix.
#include "AIECS/AiRegistry.h"
#include "AIECS/AiScriptApi.h"
#include "AIECS/AiScriptNames.h"
#include "AIECS/AiTaskContext.h"
#include "AIECS/AiTestWorld.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiCells/AiCellsMedium.h"
#include "AIECS/Components/AiCells/AiCellsSmall.h"
#include "AiRegistryTestAccess.h"
#include "ECS/ECSTemplates.h"
#include "ECS/ModuleRegistration.h"
#include "ECS/World.h"
#include "EngineLogCapture.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

using namespace GameEngine;
namespace AiScript = GameEngine::AIECS::Script;

namespace
{

constexpr const char* kAssembly = "Game.Scripts";

// Idle holds until the script condition Cs.Ready holds, then Alert holds.
constexpr const char* kWatch = R"({ "root": { "id": 1, "name": "Watch", "children": [
    { "id": 2, "name": "Idle", "tasks": ["Hold"], "transitions": [ { "to": 3, "on": "condition", "condition": "Cs.Ready" } ] },
    { "id": 3, "name": "Alert", "tasks": ["Hold"] } ] } })";
// Flee scores the script input Cs.Threat, Stay the native input Calm (0.5 for every agent).
constexpr const char* kChoose = R"({ "root": { "id": 1, "name": "Choose", "policy": "utility", "children": [
    { "id": 2, "name": "Flee", "tasks": ["Hold"],
      "option": { "considerations": [ { "input": "Cs.Threat", "curve": { "preset": "linear" } } ] } },
    { "id": 3, "name": "Stay", "tasks": ["Hold"],
      "option": { "considerations": [ { "input": "Calm", "curve": { "preset": "linear" } } ] } } ] } })";
// One state whose option reads the input `Name`.
constexpr const char* kReadKept = R"({ "root": { "id": 1, "name": "Read", "policy": "utility", "children": [
    { "id": 2, "name": "Go", "tasks": ["Hold"],
      "option": { "considerations": [ { "input": "Cs.Kept", "curve": { "preset": "linear" } } ] } } ] } })";
constexpr const char* kReadDropped = R"({ "root": { "id": 1, "name": "Read", "policy": "utility", "children": [
    { "id": 2, "name": "Go", "tasks": ["Hold"],
      "option": { "considerations": [ { "input": "Cs.Dropped", "curve": { "preset": "linear" } } ] } } ] } })";

constexpr uint16 kIdle = 1;
constexpr uint16 kAlert = 2;
constexpr uint16 kFlee = 1;
constexpr uint16 kStay = 2;

// The calls of the bound functions: the number of calls and the agents of all calls, by context.
struct BoundCalls
{
    uint32 Calls = 0;
    uint32 Agents = 0;
};
BoundCalls g_Calls[4];

AIECS::AiTaskStatus TickHold(AIECS::AiTaskContext&)
{
    return AIECS::AiTaskStatus::Running;
}

void ReadCalm(const ECS::World&, std::span<const ECS::EntityHandle>, std::span<float32> out)
{
    std::fill(out.begin(), out.end(), 0.5f);
}

// The value of the entity: its index times a quarter plus its version, so that two inputs give the same column.
float32 ValueOf(ECS::EntityHandle entity)
{
    return static_cast<float32>(entity.Index) * 0.25f + static_cast<float32>(entity.Version);
}

void ReadValueNative(const ECS::World&, std::span<const ECS::EntityHandle> agents, std::span<float32> out)
{
    for (size_t index = 0; index < agents.size(); ++index)
        out[index] = ValueOf(agents[index]);
}

void ReadValueBound(uint64 context, const ECS::EntityHandle* agents, uint32 count, float32* out)
{
    ++g_Calls[context].Calls;
    g_Calls[context].Agents += count;
    for (uint32 index = 0; index < count; ++index)
        out[index] = ValueOf(agents[index]);
}

// 1 for an agent of even index, else 0.
void ReadEvenBound(uint64 context, const ECS::EntityHandle* agents, uint32 count, float32* out)
{
    ++g_Calls[context].Calls;
    g_Calls[context].Agents += count;
    for (uint32 index = 0; index < count; ++index)
        out[index] = agents[index].Index % 2 == 0 ? 1.0f : 0.0f;
}

void TestEvenBound(uint64 context, const ECS::EntityHandle* agents, uint32 count, const uint8*, uint32, uint8* out)
{
    ++g_Calls[context].Calls;
    g_Calls[context].Agents += count;
    for (uint32 index = 0; index < count; ++index)
        out[index] = agents[index].Index % 2 == 0 ? 1 : 0;
}

// The value `context` for every agent.
void ReadContextBound(uint64 context, const ECS::EntityHandle*, uint32 count, float32* out)
{
    ++g_Calls[context].Calls;
    g_Calls[context].Agents += count;
    std::fill(out, out + count, static_cast<float32>(context));
}

void ResetCalls()
{
    std::fill(std::begin(g_Calls), std::end(g_Calls), BoundCalls{});
}

// What a condition that tries to change the world sees: the world, the entity it destroys, and the text of each
// refusal.
struct ChangeAttempt
{
    ECS::World* World = nullptr;
    ECS::EntityHandle Target;
    std::vector<std::string> Refusals;
};
ChangeAttempt g_Attempt;

// Runs `change` and keeps the text of its refusal in g_Attempt.
template <typename Change>
void RecordRefusal(Change&& change)
{
    try
    {
        change();
    }
    catch (const std::logic_error& refusal)
    {
        g_Attempt.Refusals.emplace_back(refusal.what());
    }
}

// Tries to destroy g_Attempt.Target and to add a component to each agent, as a C# condition could through the script
// interface; keeps the text of each refusal. Holds for no agent.
void TestChangingTheWorld(uint64, const ECS::EntityHandle* agents, uint32 count, const uint8*, uint32, uint8* out)
{
    RecordRefusal([] { g_Attempt.World->DestroyEntityImmediate(g_Attempt.Target); });
    for (uint32 index = 0; index < count; ++index)
    {
        RecordRefusal([&] { g_Attempt.World->AddComponentImmediate(agents[index], Components::AiCellsMedium{}); });
        out[index] = 0;
    }
}

// Tries to destroy g_Attempt.Target at once, as a C# input could, and keeps the text of the refusal. Reads 0.
void ReadDestroyingTheTarget(uint64, const ECS::EntityHandle*, uint32 count, float32* out)
{
    RecordRefusal([] { g_Attempt.World->DestroyEntityImmediate(g_Attempt.Target); });
    std::fill(out, out + count, 0.0f);
}

// Asks for a deferred destroy of g_Attempt.Target, as a C# condition could through a command, and keeps the text of
// the refusal. Holds for no agent.
void TestDeferringADestroy(uint64, const ECS::EntityHandle*, uint32 count, const uint8*, uint32, uint8* out)
{
    RecordRefusal([] { g_Attempt.World->DestroyEntity(g_Attempt.Target); });
    std::fill(out, out + count, uint8{0});
}

// The program that the condition of the reservation test asks for, the agent it asks it for, and the answer.
struct ReservationAttempt
{
    ECS::World* World = nullptr;
    ECS::EntityHandle Agent;
    GUID Program;
    bool Answer = true;
};
ReservationAttempt g_Reservation;

// Sets a program that the registry does not hold yet on g_Reservation.Agent, as a C# condition could through
// Ai.SetProgram. Holds for no agent.
void TestSettingANewProgram(uint64, const ECS::EntityHandle*, uint32 count, const uint8*, uint32, uint8* out)
{
    g_Reservation.Answer = AiScript::SetProgram(*g_Reservation.World, g_Reservation.Agent, g_Reservation.Program);
    std::fill(out, out + count, uint8{0});
}

uint16 Compile(AIECS::AiRegistry& registry, const char* text)
{
    AIECS::AiStateTreeData data;
    std::string error;
    EXPECT_TRUE(AIECS::ParseAiStateTree(text, data, error)) << error;
    return registry.CompileStateTree(data);
}

std::vector<ECS::EntityHandle> AddAgents(ECS::World& world, uint16 program, uint32 count)
{
    std::vector<ECS::EntityHandle> agents;
    for (uint32 index = 0; index < count; ++index)
    {
        Components::AiAgent agent;
        agent.Program = program;
        agent.Cadence = 1;
        agents.push_back(world.Create(agent, Components::AiCellsSmall{}).GetHandle());
    }
    return agents;
}

uint16 LeafOf(const ECS::World& world, ECS::EntityHandle entity)
{
    const Components::AiAgent& agent = *world.GetComponent<Components::AiAgent>(entity);
    return agent.PathDepth > 0 ? agent.ActivePath[agent.PathDepth - 1] : Components::AiAgent::kNoState;
}

bool Contains(const std::vector<std::string>& names, const char* name)
{
    return std::find(names.begin(), names.end(), name) != names.end();
}

} // namespace

// A script condition fills its column for all 200 due agents in one call per AI tick before the jobs start, and its
// result moves the agents it holds for to Alert.
TEST(AiScriptNamesTests, ScriptConditionRunsOncePerProgramBeforeTheJobsAndDrivesTheTree)
{
    ResetCalls();
    AIECS::AiRegistry registry;
    AIECS::AiScriptNames names(registry);
    registry.RegisterTask({.Tick = &TickHold, .Name = "Hold"});
    const uint64 load = names.OpenLoad(kAssembly);
    ASSERT_NE(names.RegisterCondition(load, {&TestEvenBound, 0}, "Cs.Ready", {}), AIECS::AiRegistry::kNoId);
    const uint16 program = Compile(registry, kWatch);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    JobSystem::WorkStealingThreadPool jobs;
    AIECS::AiTestWorld test(registry, 1, &jobs);
    const std::vector<ECS::EntityHandle> agents = AddAgents(test.GetWorld(), program, 200);

    test.Step(2);

    EXPECT_EQ(g_Calls[0].Calls, 2u);
    EXPECT_EQ(g_Calls[0].Agents, 400u);
    for (const ECS::EntityHandle agent : agents)
        EXPECT_EQ(LeafOf(test.GetWorld(), agent), agent.Index % 2 == 0 ? kAlert : kIdle) << agent.ToString();
}

// A script input scores a utility option like a native input: the agents whose input reads 1 choose Flee over Stay.
TEST(AiScriptNamesTests, ScriptInputScoresAnOption)
{
    ResetCalls();
    AIECS::AiRegistry registry;
    AIECS::AiScriptNames names(registry);
    registry.RegisterTask({.Tick = &TickHold, .Name = "Hold"});
    registry.RegisterInput(&ReadCalm, AIECS::AiCallThreading::JobThreads, "Calm");
    const uint64 load = names.OpenLoad(kAssembly);
    ASSERT_NE(names.RegisterInput(load, {&ReadEvenBound, 1}, "Cs.Threat", "Threat", ""), AIECS::AiRegistry::kNoId);
    const uint16 program = Compile(registry, kChoose);
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(registry, 1);
    const std::vector<ECS::EntityHandle> agents = AddAgents(test.GetWorld(), program, 6);

    test.Step();

    EXPECT_EQ(g_Calls[1].Calls, 1u);
    for (const ECS::EntityHandle agent : agents)
        EXPECT_EQ(LeafOf(test.GetWorld(), agent), agent.Index % 2 == 0 ? kFlee : kStay) << agent.ToString();
}

// A bound input gives the same column as its native twin for the same agents.
TEST(AiScriptNamesTests, BoundInputGivesTheColumnOfItsNativeTwin)
{
    ResetCalls();
    AIECS::AiRegistry registry;
    AIECS::AiScriptNames names(registry);
    const uint16 native = registry.RegisterInput(&ReadValueNative, AIECS::AiCallThreading::JobThreads, "Value");
    const uint16 bound = names.RegisterInput(names.OpenLoad(kAssembly), {&ReadValueBound, 2}, "Cs.Value", "", "");
    ASSERT_NE(bound, AIECS::AiRegistry::kNoId);
    ECS::World world;
    std::vector<ECS::EntityHandle> agents;
    for (uint32 index = 0; index < 100; ++index)
        agents.push_back(world.Create(Components::AiAgent{}).GetHandle());
    std::vector<float32> nativeColumn(agents.size());
    std::vector<float32> boundColumn(agents.size(), -1.0f);

    registry.ReadInput(native, world, agents, nativeColumn);
    registry.ReadInput(bound, world, agents, boundColumn);

    EXPECT_EQ(boundColumn, nativeColumn);
}

// A newer load that registers Cs.Kept again keeps it, under its id, with the newer code; the close of the older load
// removes Cs.Dropped and the event Cs.Ping, which the newer load does not register. The program that reads Cs.Dropped
// logs one error and stops deciding, and the older code is not called again.
TEST(AiScriptNamesTests, CloseOfTheOlderLoadRemovesTheNamesThatTheNewerLoadDropped)
{
    ResetCalls();
    AIECS::AiRegistry registry;
    AIECS::AiScriptNames names(registry);
    registry.RegisterTask({.Tick = &TickHold, .Name = "Hold"});
    const uint64 older = names.OpenLoad(kAssembly);
    const uint16 kept = names.RegisterInput(older, {&ReadContextBound, 1}, "Cs.Kept", "", "");
    const uint16 dropped = names.RegisterInput(older, {&ReadContextBound, 3}, "Cs.Dropped", "", "");
    ASSERT_NE(names.RegisterEventType(older, "Cs.Ping"), AIECS::AiRegistry::kNoId);
    const uint16 readKept = Compile(registry, kReadKept);
    const uint16 readDropped = Compile(registry, kReadDropped);
    AIECS::AiTestWorld test(registry, 1);
    const ECS::EntityHandle keptAgent = AddAgents(test.GetWorld(), readKept, 1).front();
    const ECS::EntityHandle droppedAgent = AddAgents(test.GetWorld(), readDropped, 1).front();
    test.Step();
    ASSERT_EQ(g_Calls[3].Calls, 1u);

    const uint64 newer = names.OpenLoad(kAssembly);
    EXPECT_EQ(names.RegisterInput(newer, {&ReadContextBound, 2}, "Cs.Kept", "", ""), kept);
    ASSERT_TRUE(names.CloseLoad(older));
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        test.Step(3);
        Logger::Log::Flush();
    }

    EXPECT_TRUE(registry.HasInput(kept));
    EXPECT_FALSE(registry.HasInput(dropped));
    EXPECT_TRUE(Contains(registry.GetInputNames(), "Cs.Kept"));
    EXPECT_FALSE(Contains(registry.GetInputNames(), "Cs.Dropped"));
    EXPECT_FALSE(Contains(registry.GetEventTypeNames(), "Cs.Ping"));
    EXPECT_EQ(g_Calls[1].Calls, 1u);
    EXPECT_EQ(g_Calls[2].Calls, 3u);
    EXPECT_EQ(g_Calls[3].Calls, 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "or an input that its module removed"), 1u);
    EXPECT_EQ(LeafOf(test.GetWorld(), keptAgent), 1u);
    EXPECT_FALSE(names.CloseLoad(older));
    EXPECT_TRUE(names.CloseLoad(newer));
    EXPECT_FALSE(registry.HasInput(kept));
    (void)droppedAgent;
}

// A name that the engine, a native module or another class of the same load registered is refused, and the error names
// the owner and the fix.
TEST(AiScriptNamesTests, NameOfOtherCodeIsRefusedWithTheFix)
{
    ResetCalls();
    AIECS::AiRegistry registry;
    AIECS::AiScriptNames names(registry);
    registry.RegisterInput(&ReadCalm, AIECS::AiCallThreading::JobThreads, "Calm");
    ECS::SetActiveRegistrationModule("GameModule", 1);
    registry.RegisterInput(&ReadCalm, AIECS::AiCallThreading::JobThreads, "Distance");
    ECS::ClearActiveRegistrationModule();
    const uint64 load = names.OpenLoad(kAssembly);
    ASSERT_NE(names.RegisterCondition(load, {&TestEvenBound, 0}, "Cs.Ready", {}), AIECS::AiRegistry::kNoId);

    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        EXPECT_EQ(names.RegisterInput(load, {&ReadEvenBound, 1}, "Calm", "", ""), AIECS::AiRegistry::kNoId);
        EXPECT_EQ(names.RegisterInput(load, {&ReadEvenBound, 1}, "Distance", "", ""), AIECS::AiRegistry::kNoId);
        EXPECT_EQ(names.RegisterCondition(load, {&TestEvenBound, 1}, "Cs.Ready", {}), AIECS::AiRegistry::kNoId);
        Logger::Log::Flush();
    }

    EXPECT_EQ(TestLog::CountLinesContaining(lines, "the input 'Calm' is registered by the engine"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "the input 'Distance' is registered by module 'GameModule'"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "the condition 'Cs.Ready' is registered by the C# scripts 'Game.Scripts'"),
              1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "a name of its own"), 3u);
}

// The newer load of an assembly closes first while the older load stays open: the older load's input comes back
// under its id, and it goes when the older load closes.
TEST(AiScriptNamesTests, CloseOfTheNewerLoadFirstGivesTheNameBackToTheOlderLoad)
{
    ResetCalls();
    AIECS::AiRegistry registry;
    AIECS::AiScriptNames names(registry);
    const uint64 older = names.OpenLoad(kAssembly);
    const uint16 kept = names.RegisterInput(older, {&ReadContextBound, 1}, "Cs.Kept", "", "");
    const uint64 newer = names.OpenLoad(kAssembly);
    ASSERT_EQ(names.RegisterInput(newer, {&ReadContextBound, 2}, "Cs.Kept", "", ""), kept);
    ECS::World world;
    const std::vector<ECS::EntityHandle> agents{world.Create(Components::AiAgent{}).GetHandle()};
    std::vector<float32> column(1);

    ASSERT_TRUE(names.CloseLoad(newer));

    ASSERT_TRUE(registry.HasInput(kept));
    registry.ReadInput(kept, world, agents, column);
    EXPECT_EQ(column[0], 1.0f);
    EXPECT_EQ(g_Calls[1].Calls, 1u);
    EXPECT_EQ(g_Calls[2].Calls, 0u);
    ASSERT_TRUE(names.CloseLoad(older));
    EXPECT_FALSE(registry.HasInput(kept));
}

// A script condition that destroys an entity and adds a component while the AI decides is refused with the read
// rule: the entity and the agents' archetypes stay as they are, and each agent steps its tree.
TEST(AiScriptNamesTests, ScriptConditionThatChangesTheWorldIsRefusedAndTheTreeStepsOn)
{
    ResetCalls();
    AIECS::AiRegistry registry;
    AIECS::AiScriptNames names(registry);
    registry.RegisterTask({.Tick = &TickHold, .Name = "Hold"});
    ASSERT_NE(names.RegisterCondition(names.OpenLoad(kAssembly), {&TestChangingTheWorld, 0}, "Cs.Ready", {}),
              AIECS::AiRegistry::kNoId);
    const uint16 program = Compile(registry, kWatch);
    AIECS::AiTestWorld test(registry, 1);
    const std::vector<ECS::EntityHandle> agents = AddAgents(test.GetWorld(), program, 4);
    g_Attempt = {&test.GetWorld(), test.GetWorld().CreateEntity(), {}};

    test.Step(2);

    EXPECT_TRUE(test.GetWorld().IsValid(g_Attempt.Target));
    ASSERT_FALSE(g_Attempt.Refusals.empty());
    for (const std::string& refusal : g_Attempt.Refusals)
        EXPECT_NE(refusal.find("only reads"), std::string::npos) << refusal;
    for (const ECS::EntityHandle agent : agents)
    {
        EXPECT_FALSE(test.GetWorld().HasComponent<Components::AiCellsMedium>(agent)) << agent.ToString();
        EXPECT_EQ(LeafOf(test.GetWorld(), agent), kIdle) << agent.ToString();
    }
    g_Attempt = {};
}

// A script input that destroys an entity while the AI decides is refused with the read rule, and the entity stays.
TEST(AiScriptNamesTests, ScriptInputThatDestroysAnEntityIsRefused)
{
    ResetCalls();
    AIECS::AiRegistry registry;
    AIECS::AiScriptNames names(registry);
    registry.RegisterTask({.Tick = &TickHold, .Name = "Hold"});
    registry.RegisterInput(&ReadCalm, AIECS::AiCallThreading::JobThreads, "Calm");
    ASSERT_NE(names.RegisterInput(names.OpenLoad(kAssembly), {&ReadDestroyingTheTarget, 0}, "Cs.Threat", "", ""),
              AIECS::AiRegistry::kNoId);
    const uint16 program = Compile(registry, kChoose);
    AIECS::AiTestWorld test(registry, 1);
    const std::vector<ECS::EntityHandle> agents = AddAgents(test.GetWorld(), program, 2);
    g_Attempt = {&test.GetWorld(), test.GetWorld().CreateEntity(), {}};

    test.Step();

    EXPECT_TRUE(test.GetWorld().IsValid(g_Attempt.Target));
    ASSERT_EQ(g_Attempt.Refusals.size(), 1u);
    EXPECT_NE(g_Attempt.Refusals[0].find("only reads"), std::string::npos) << g_Attempt.Refusals[0];
    for (const ECS::EntityHandle agent : agents)
        EXPECT_EQ(LeafOf(test.GetWorld(), agent), kStay) << agent.ToString();
    g_Attempt = {};
}

// A deferred request (a command push) of a script condition is refused too: no destroy waits for the next command
// flush.
TEST(AiScriptNamesTests, DeferredRequestOfAScriptConditionIsRefused)
{
    ResetCalls();
    AIECS::AiRegistry registry;
    AIECS::AiScriptNames names(registry);
    registry.RegisterTask({.Tick = &TickHold, .Name = "Hold"});
    ASSERT_NE(names.RegisterCondition(names.OpenLoad(kAssembly), {&TestDeferringADestroy, 0}, "Cs.Ready", {}),
              AIECS::AiRegistry::kNoId);
    const uint16 program = Compile(registry, kWatch);
    AIECS::AiTestWorld test(registry, 1);
    AddAgents(test.GetWorld(), program, 1);
    g_Attempt = {&test.GetWorld(), test.GetWorld().CreateEntity(), {}};

    test.Step();
    test.GetWorld().ProcessCommands();

    EXPECT_TRUE(test.GetWorld().IsValid(g_Attempt.Target));
    ASSERT_FALSE(g_Attempt.Refusals.empty());
    EXPECT_NE(g_Attempt.Refusals[0].find("also not through a deferred command"), std::string::npos)
        << g_Attempt.Refusals[0];
    g_Attempt = {};
}

// A script condition that sets a program that the registry does not hold yet is refused while the AI decides: no
// program is reserved, the agent keeps its program, and the error states the rule.
TEST(AiScriptNamesTests, ScriptConditionThatSetsANewProgramIsRefusedAndReservesNothing)
{
    AIECS::AiRegistry& registry = AIECS::AiRegistry::Get();
    AIECS::AiScriptNames names(registry);
    registry.RegisterTask({.Tick = &TickHold, .Name = "Hold"});
    const uint64 load = names.OpenLoad("Game.Scripts.Reservation");
    ASSERT_NE(names.RegisterCondition(load, {&TestSettingANewProgram, 0}, "Cs.SetsAProgram", {}),
              AIECS::AiRegistry::kNoId);
    const GUID asked = GUID::Generate();
    AIECS::AiRegistryTestAccess::SetAssetLookup(
        registry,
        [asked](const GUID& guid, AssetType& outType)
        {
            outType = AssetType::AiStateTree;
            return guid == asked;
        },
        {});
    const uint16 program = Compile(registry, R"({ "root": { "id": 1, "name": "Wait", "children": [
        { "id": 2, "name": "Idle", "tasks": ["Hold"], "transitions": [ { "to": 3, "on": "condition", "condition": "Cs.SetsAProgram" } ] },
        { "id": 3, "name": "Alert", "tasks": ["Hold"] } ] } })");
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    const size_t pending = AIECS::AiRegistryTestAccess::CountPendingPrograms(registry);
    AIECS::AiTestWorld test(registry, 1);
    const ECS::EntityHandle agent = AddAgents(test.GetWorld(), program, 1).front();
    g_Reservation = {&test.GetWorld(), agent, asked, true};

    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        test.Step();
        Logger::Log::Flush();
    }

    EXPECT_FALSE(g_Reservation.Answer);
    EXPECT_EQ(AIECS::AiRegistryTestAccess::CountPendingPrograms(registry), pending);
    EXPECT_EQ(test.GetWorld().GetComponent<Components::AiAgent>(agent)->Program, program);
    EXPECT_GE(TestLog::CountLinesContaining(lines, "AiRegistry::ReserveProgram: an AI input, condition or task of "
                                                   "script code runs, and it only reads"),
              1u);
    AIECS::AiRegistryTestAccess::SetAssetLookup(registry, {}, {});
    EXPECT_TRUE(names.CloseLoad(load));
    g_Reservation = {};
}
