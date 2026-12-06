// The arguments of a condition and a task of script code: the registration gives the argument list and the size of the
// arguments struct, a program file sets the values as it sets those of a C++ task, and the engine gives the methods
// the bytes of the struct: one struct for a condition call, or one for each agent when an argument is an entity, and
// one for each row of a task call. The functions here stand for the generated batch loops of a C# class.
#include "AIECS/AiArgument.h"
#include "AIECS/AiRegistry.h"
#include "AIECS/AiScriptNames.h"
#include "AIECS/AiScriptTask/AiScriptTask.h"
#include "AIECS/AiTaskContext.h"
#include "AIECS/AiTestWorld.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeAsset.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiCells/AiCellsSmall.h"
#include "AIECS/Components/AiEntityParameters.h"
#include "AIECS/Components/AiPathTrace.h"
#include "AiRegistryTestAccess.h"
#include "AssetCore/GUID.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "EngineLogCapture.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Memory/AllocationCountScope.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

using namespace GameEngine;

namespace
{

constexpr uint64 kSeed = 5;
constexpr const char* kAssembly = "Game.Scripts";
const GUID kSound("00112233-4455-6677-8899-aabbccddeeff");

using Type = AIECS::AiArgumentType;

// The registration contexts of the fake classes: each indexes kStructBytes.
constexpr uint64 kBelow = 0;
constexpr uint64 kEachType = 1;
constexpr uint64 kNear = 2;
constexpr uint64 kGuard = 3;
constexpr uint64 kWait = 4;
constexpr uint64 kWaitFaster = 5;
constexpr uint64 kFlip = 6;

// The size of the arguments struct of each fake class.
constexpr uint32 kStructBytes[] = {4, 36, 8, 12, 4, 8, 12};

const AIECS::AiArgument kBelowArguments[] = {
    {.Name = "fraction", .Type = Type::Number, .Default = 0.5f, .Caption = "Health fraction"},
};
const AIECS::AiArgument kEachTypeArguments[] = {
    {.Name = "fraction", .Type = Type::Number, .Default = 0.25f, .Caption = "Fraction"},
    {.Name = "ticks", .Type = Type::WholeNumber, .Default = uint32{40}, .Caption = "Wait time", .Unit = "ticks"},
    {.Name = "offset", .Type = Type::Vector3, .Default = Mathematics::Vector3(0.0f, 0.0f, 1.5f), .Unit = "m"},
    {.Name = "sound", .Type = Type::Asset, .Default = kSound, .Caption = "Sound"},
};
const AIECS::AiArgument kNearArguments[] = {
    {.Name = "post", .Type = Type::Entity, .Caption = "Post"},
};
const AIECS::AiArgument kGuardArguments[] = {
    {.Name = "ticks", .Type = Type::WholeNumber, .Default = uint32{40}},
    {.Name = "post", .Type = Type::Entity, .Caption = "Post"},
};
const AIECS::AiArgument kWaitArguments[] = {
    {.Name = "ticks", .Type = Type::WholeNumber, .Default = uint32{20}, .Caption = "Wait time", .Unit = "ticks"},
};
// The arguments of a later load of Cs.Wait: "ticks" with another default, then a new argument with no default.
const AIECS::AiArgument kWaitLaterArguments[] = {
    {.Name = "ticks", .Type = Type::WholeNumber, .Default = uint32{30}, .Caption = "Wait time", .Unit = "ticks"},
};
const AIECS::AiArgument kWaitFasterArguments[] = {
    {.Name = "ticks", .Type = Type::WholeNumber, .Default = uint32{30}},
    {.Name = "speed", .Type = Type::Number},
};
const AIECS::AiArgument kFlipArguments[] = {
    {.Name = "every", .Type = Type::WholeNumber, .Default = uint32{5}},
    {.Name = "post", .Type = Type::Entity},
};

// One call of a fake condition: its agents and the bytes of its structs.
struct ConditionCall
{
    uint64 Context = 0;
    std::vector<ECS::EntityHandle> Agents;
    uint32 Stride = 0;
    std::vector<uint8> Bytes;
};
std::vector<ConditionCall> g_ConditionCalls;

template <typename T>
T Read(const std::vector<uint8>& bytes, size_t offset)
{
    T value;
    std::memcpy(&value, bytes.data() + offset, sizeof(T));
    return value;
}

// Holds when the agent's first argument, a Number, is above 0.6; records the call.
void TestBelow(uint64 context, const ECS::EntityHandle* agents, uint32 count, const uint8* arguments, uint32 stride,
               uint8* out)
{
    ConditionCall call{context, {agents, agents + count}, stride};
    const size_t bytes = stride != 0 ? size_t{stride} * count : kStructBytes[context];
    call.Bytes.assign(arguments, arguments + bytes);
    for (uint32 index = 0; index < count; ++index)
        out[index] = Read<float32>(call.Bytes, size_t{stride} * index) > 0.6f ? 1 : 0;
    g_ConditionCalls.push_back(std::move(call));
}

// Runs for ever and records nothing.
void TickQuietly(uint64, AIECS::AiScriptTaskCall* call)
{
    std::fill(call->Results, call->Results + call->Count, static_cast<uint8>(AIECS::AiTaskStatus::Running));
}

AIECS::AiTaskStatus TickHold(AIECS::AiTaskContext&)
{
    return AIECS::AiTaskStatus::Running;
}

AIECS::AiScriptTask QuietTask(uint64 context)
{
    return {nullptr, &TickQuietly, nullptr, context, kStructBytes[context]};
}

AIECS::AiBoundCondition BelowCondition(uint64 context)
{
    return {&TestBelow, context, kStructBytes[context]};
}

uint16 Compile(AIECS::AiRegistry& registry, const std::string& text)
{
    AIECS::AiStateTreeData data;
    std::string error;
    EXPECT_TRUE(AIECS::ParseAiStateTree(text, data, error)) << error;
    return registry.CompileStateTree(data);
}

ECS::EntityHandle AddAgent(ECS::World& world, uint16 program)
{
    return world.Create(Components::AiAgent{.Program = program}, Components::AiCellsSmall{}).GetHandle();
}

// Gives the agent the entity `entity` for the parameter `id`.
void GiveParameter(ECS::World& world, ECS::EntityHandle agent, uint32 id, ECS::EntityHandle entity)
{
    Components::AiEntityParameters parameters;
    parameters.Set(id, entity);
    world.AddComponentImmediate(agent, parameters);
}

template <typename Step>
std::vector<std::string> CaptureErrors(Step step)
{
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
    step();
    Logger::Log::Flush();
    return lines;
}

// One row of one call of a fake task: the kind, the agent, the bytes of its struct and its memory.
struct TaskRow
{
    char Kind = 0;
    uint64 Context = 0;
    uint32 Tick = 0;
    uint32 Invocation = 0;
    ECS::EntityHandle Agent;
    std::vector<uint8> Bytes;
    std::vector<uint32> Memory;
    AIECS::AiTaskExitReason Reason = AIECS::AiTaskExitReason::Completed;
};
std::vector<TaskRow> g_Rows;
uint32 g_Invocations = 0;

void Reset()
{
    g_ConditionCalls.clear();
    g_Rows.clear();
    g_Invocations = 0;
}

void Record(char kind, uint64 context, AIECS::AiScriptTaskCall& call)
{
    ++g_Invocations;
    for (uint32 row = 0; row < call.Count; ++row)
    {
        TaskRow recorded{kind, context, call.Tick, g_Invocations, call.Agents[row]};
        const uint8* bytes = call.Arguments + size_t{row} * call.ArgumentBytes;
        recorded.Bytes.assign(bytes, bytes + call.ArgumentBytes);
        recorded.Memory.assign(call.Memory + size_t{row} * call.MemoryCells,
                               call.Memory + size_t{row + 1} * call.MemoryCells);
        if (call.Reasons != nullptr)
            recorded.Reason = static_cast<AIECS::AiTaskExitReason>(call.Reasons[row]);
        g_Rows.push_back(std::move(recorded));
    }
}

// The "ticks" argument at the front of the struct of row `row`.
uint32 TicksOf(const AIECS::AiScriptTaskCall& call, uint32 row)
{
    uint32 ticks = 0;
    std::memcpy(&ticks, call.Arguments + size_t{row} * call.ArgumentBytes, sizeof(ticks));
    return ticks;
}

// Enter keeps the AI tick at which the task succeeds: the enter tick plus the "ticks" argument.
void EnterWait(uint64 context, AIECS::AiScriptTaskCall* call)
{
    Record('E', context, *call);
    for (uint32 row = 0; row < call->Count; ++row)
        call->Memory[size_t{row} * call->MemoryCells] = call->Tick + TicksOf(*call, row);
}

void TickWait(uint64 context, AIECS::AiScriptTaskCall* call)
{
    Record('T', context, *call);
    for (uint32 row = 0; row < call->Count; ++row)
    {
        const bool done = call->Tick >= call->Memory[size_t{row} * call->MemoryCells];
        call->Results[row] = static_cast<uint8>(done ? AIECS::AiTaskStatus::Succeeded : AIECS::AiTaskStatus::Running);
    }
}

void ExitWait(uint64 context, AIECS::AiScriptTaskCall* call)
{
    Record('X', context, *call);
}

// Succeeds when the agent's index plus the AI tick is a multiple of its "every" argument.
void TickFlip(uint64 context, AIECS::AiScriptTaskCall* call)
{
    Record('T', context, *call);
    for (uint32 row = 0; row < call->Count; ++row)
    {
        const uint32 every = std::max(TicksOf(*call, row), 1u);
        const bool done = (call->Agents[row].Index + call->Tick) % every == 0;
        call->Results[row] = static_cast<uint8>(done ? AIECS::AiTaskStatus::Succeeded : AIECS::AiTaskStatus::Running);
    }
}

// Holds for each agent and records nothing, so a call asks for no memory.
void TestQuietly(uint64, const ECS::EntityHandle*, uint32 count, const uint8*, uint32, uint8* out)
{
    std::fill(out, out + count, uint8{1});
}

// The C++ twin of TestQuietly.
void TestNativeQuietly(const ECS::World&, const AIECS::AiArguments&, std::span<const ECS::EntityHandle>,
                       std::span<uint8> out)
{
    std::fill(out.begin(), out.end(), uint8{1});
}

AIECS::AiScriptTask WaitFunctions(uint64 context)
{
    return {&EnterWait, &TickWait, &ExitWait, context, kStructBytes[context]};
}

std::vector<TaskRow> RowsOf(char kind)
{
    std::vector<TaskRow> rows;
    std::copy_if(g_Rows.begin(), g_Rows.end(), std::back_inserter(rows),
                 [kind](const TaskRow& row) { return row.Kind == kind; });
    return rows;
}

// A program file on disk, loaded as an asset that its program follows.
class ProgramFile
{
public:
    explicit ProgramFile(const std::string& text)
    {
        Write(text);
        m_Asset = std::make_shared<AIECS::AiStateTreeAsset>(GUID::Generate(), m_Path);
        EXPECT_TRUE(m_Asset->Load());
    }

    // Saves `text` as the file and reloads the asset.
    void Rewrite(const std::string& text)
    {
        Write(text);
        EXPECT_EQ(m_Asset->Reload(), ReloadOutcome::Reloaded);
    }

    const SharedPtr<AIECS::AiStateTreeAsset>& GetAsset() const { return m_Asset; }

private:
    void Write(const std::string& text) { std::ofstream(m_Path, std::ios::binary | std::ios::trunc) << text; }

    TestUtils::ScopedTempDir m_Directory{TestUtils::MakeUniqueTempDirectory("AiScriptArgumentTests")};
    std::filesystem::path m_Path = m_Directory.Path() / "program.scribe";
    SharedPtr<AIECS::AiStateTreeAsset> m_Asset;
};

// What a run of the determinism test gives: the bytes of each agent's path trace, each call as (tick, agent, "every"),
// and the rows whose entity is not the parameter entity of their own agent.
struct FlipRun
{
    std::vector<uint8> Bytes;
    std::vector<std::tuple<uint32, uint64, uint32>> Calls;
    size_t ForeignRows = 0;
};

// Runs 150 agents of `program`, each with an entity of its own for the parameter 1, for 30 AI ticks with `jobs` (null:
// the calling thread).
FlipRun RunFlips(AIECS::AiRegistry& registry, uint16 program, JobSystem::WorkStealingThreadPool* jobs)
{
    g_Rows.clear();
    AIECS::AiTestWorld test(registry, kSeed, jobs);
    ECS::World& world = test.GetWorld();
    std::vector<ECS::EntityHandle> agents;
    for (int agent = 0; agent < 150; ++agent)
    {
        agents.push_back(AddAgent(world, program));
        world.AddComponentImmediate(agents.back(), Components::AiPathTrace{});
        GiveParameter(world, agents.back(), 1, world.CreateEntity());
    }
    test.Step(30);
    FlipRun run;
    for (const ECS::EntityHandle agent : agents)
    {
        const auto* begin = reinterpret_cast<const uint8*>(world.GetComponent<Components::AiPathTrace>(agent));
        run.Bytes.insert(run.Bytes.end(), begin, begin + sizeof(Components::AiPathTrace));
    }
    for (const TaskRow& row : g_Rows)
    {
        run.Calls.emplace_back(row.Tick, row.Agent.Bits(), Read<uint32>(row.Bytes, 0));
        const ECS::EntityHandle post = *world.GetComponent<Components::AiEntityParameters>(row.Agent)->Find(1);
        run.ForeignRows += Read<uint64>(row.Bytes, 4) != post.Bits() ? 1 : 0;
    }
    return run;
}

} // namespace

// 1. A C# condition gets the values of its use: the file gives "fraction" 0.8, and the struct of the call holds 0.8.
TEST(AiScriptArgumentTests, AConditionGetsTheValuesOfItsUse)
{
    Reset();
    AIECS::AiRegistry registry;
    registry.RegisterTask({.Tick = &TickHold, .Name = "Hold"});
    ASSERT_NE(registry.RegisterCondition(BelowCondition(kBelow), "Cs.Below", kBelowArguments),
              AIECS::AiRegistry::kNoId);
    const uint16 program = Compile(registry, R"({ "root": { "id": 1, "name": "Guard",
        "enterIf": { "name": "Cs.Below", "arguments": { "fraction": 0.8 } }, "tasks": ["Hold"] } })");
    AIECS::AiTestWorld test(registry, kSeed);
    const ECS::EntityHandle agent = AddAgent(test.GetWorld(), program);

    test.Step();

    ASSERT_EQ(g_ConditionCalls.size(), 1u);
    EXPECT_EQ(g_ConditionCalls[0].Stride, 0u);
    ASSERT_EQ(g_ConditionCalls[0].Bytes.size(), 4u);
    EXPECT_EQ(Read<float32>(g_ConditionCalls[0].Bytes, 0), 0.8f);
    EXPECT_EQ(test.GetWorld().GetComponent<Components::AiAgent>(agent)->PathDepth, 1u) << "0.8 is above 0.6: entered";
}

// 2. Two uses of one C# condition with other values in one program are two calls, each with its own struct.
TEST(AiScriptArgumentTests, TwoUsesOfOneConditionAreTwoCallsWithTheirOwnStructs)
{
    Reset();
    AIECS::AiRegistry registry;
    registry.RegisterTask({.Tick = &TickHold, .Name = "Hold"});
    registry.RegisterCondition(BelowCondition(kBelow), "Cs.Below", kBelowArguments);
    const uint16 program = Compile(registry, R"({ "root": { "id": 1, "name": "Root", "children": [
        { "id": 2, "name": "High", "enterIf": { "name": "Cs.Below", "arguments": { "fraction": 0.3 } },
          "tasks": ["Hold"] },
        { "id": 3, "name": "Low", "enterIf": { "name": "Cs.Below", "arguments": { "fraction": 0.7 } },
          "tasks": ["Hold"] } ] } })");
    AIECS::AiTestWorld test(registry, kSeed);
    AddAgent(test.GetWorld(), program);

    test.Step();

    ASSERT_EQ(g_ConditionCalls.size(), 2u);
    std::vector<float32> fractions{Read<float32>(g_ConditionCalls[0].Bytes, 0),
                                   Read<float32>(g_ConditionCalls[1].Bytes, 0)};
    std::sort(fractions.begin(), fractions.end());
    EXPECT_EQ(fractions, (std::vector<float32>{0.3f, 0.7f}));
}

// 3. An argument that the file leaves out has its default: a number, a whole number, a vector and an asset.
TEST(AiScriptArgumentTests, AnArgumentThatTheFileLeavesOutHasItsDefault)
{
    Reset();
    AIECS::AiRegistry registry;
    registry.RegisterTask({.Tick = &TickHold, .Name = "Hold"});
    ASSERT_NE(registry.RegisterCondition(BelowCondition(kEachType), "Cs.Each", kEachTypeArguments),
              AIECS::AiRegistry::kNoId);
    const uint16 program =
        Compile(registry, R"({ "root": { "id": 1, "name": "Guard", "enterIf": "Cs.Each", "tasks": ["Hold"] } })");
    AIECS::AiTestWorld test(registry, kSeed);
    AddAgent(test.GetWorld(), program);

    test.Step();

    ASSERT_EQ(g_ConditionCalls.size(), 1u);
    const std::vector<uint8>& bytes = g_ConditionCalls[0].Bytes;
    ASSERT_EQ(bytes.size(), 36u);
    EXPECT_EQ(Read<float32>(bytes, 0), 0.25f);
    EXPECT_EQ(Read<uint32>(bytes, 4), 40u);
    EXPECT_EQ(Read<float32>(bytes, 8), 0.0f);
    EXPECT_EQ(Read<float32>(bytes, 12), 0.0f);
    EXPECT_EQ(Read<float32>(bytes, 16), 1.5f);
    EXPECT_EQ(Read<GUID::Data>(bytes, 20), kSound.GetData());
}

// 4. An Entity argument gives each agent of a condition call a struct with its own entity, and the empty entity for
// one that is destroyed.
TEST(AiScriptArgumentTests, AnEntityArgumentGivesEachAgentItsOwnStruct)
{
    Reset();
    AIECS::AiRegistry registry;
    registry.RegisterTask({.Tick = &TickHold, .Name = "Hold"});
    ASSERT_NE(registry.RegisterCondition(BelowCondition(kNear), "Cs.Near", kNearArguments), AIECS::AiRegistry::kNoId);
    const uint16 program = Compile(registry, R"({ "parameters": [ { "id": 4, "name": "Post" } ],
        "root": { "id": 1, "name": "Guard", "tasks": ["Hold"],
                  "enterIf": { "name": "Cs.Near", "arguments": { "post": { "parameter": 4 } } } } })");
    AIECS::AiTestWorld test(registry, kSeed);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle north = world.CreateEntity();
    const ECS::EntityHandle south = world.CreateEntity();
    const ECS::EntityHandle first = AddAgent(world, program);
    const ECS::EntityHandle second = AddAgent(world, program);
    GiveParameter(world, first, 4, north);
    GiveParameter(world, second, 4, south);

    test.Step();
    world.DestroyEntityImmediate(south);
    test.Step();

    ASSERT_EQ(g_ConditionCalls.size(), 2u);
    for (size_t step = 0; step < g_ConditionCalls.size(); ++step)
    {
        const ConditionCall& call = g_ConditionCalls[step];
        ASSERT_EQ(call.Stride, 8u);
        ASSERT_EQ(call.Agents.size(), 2u);
        for (size_t index = 0; index < call.Agents.size(); ++index)
        {
            const ECS::EntityHandle southNow = step == 0 ? south : ECS::EntityHandle{};
            const ECS::EntityHandle given = call.Agents[index] == first ? north : southNow;
            EXPECT_EQ(Read<uint64>(call.Bytes, index * 8), given.Bits()) << "step " << step << ", agent " << index;
        }
    }
}

// 8. A program file that gives a C# class an argument that it does not declare is refused, and the text lists the
// arguments of the class.
TEST(AiScriptArgumentTests, AnArgumentThatTheClassDoesNotDeclareIsRefusedWithItsArguments)
{
    Reset();
    AIECS::AiRegistry registry;
    registry.RegisterTask(QuietTask(kGuard), "Cs.Guard", 1, kGuardArguments);
    uint16 program = 0;
    const std::vector<std::string> errors = CaptureErrors([&] {
        program = Compile(registry, R"({ "parameters": [ { "id": 1, "name": "Post" } ], "root": { "id": 1,
            "name": "Guard", "tasks": [
              { "name": "Cs.Guard", "arguments": { "tick": 60, "post": { "parameter": 1 } } } ] } })");
    });

    EXPECT_EQ(program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "Guard (state 1) gives the task 'Cs.Guard' (task 1) the argument "
                                                    "'tick', which it does not take. Use one of its arguments: ticks, "
                                                    "post."),
              1u);
}

// 9. A value of another type, and no value for an argument with no default, are refused with the fix.
TEST(AiScriptArgumentTests, AValueOfAnotherTypeAndAMissingValueAreRefusedWithTheFix)
{
    Reset();
    AIECS::AiRegistry registry;
    registry.RegisterTask(QuietTask(kGuard), "Cs.Guard", 1, kGuardArguments);
    uint16 halfTick = 0;
    uint16 noPost = 0;
    // A refused file logs its first refusal, so each file holds one.
    const std::vector<std::string> errors = CaptureErrors([&] {
        halfTick = Compile(registry, R"({ "parameters": [ { "id": 1, "name": "Post" } ], "root": { "id": 1,
            "name": "Guard", "tasks": [
              { "name": "Cs.Guard", "arguments": { "ticks": 2.5, "post": { "parameter": 1 } } } ] } })");
        noPost = Compile(registry, R"({ "root": { "id": 1, "name": "Guard",
            "tasks": [ { "name": "Cs.Guard", "arguments": { "ticks": 2 } } ] } })");
    });

    EXPECT_EQ(halfTick, Components::AiAgent::kNoProgram);
    EXPECT_EQ(noPost, Components::AiAgent::kNoProgram);
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "Guard (state 1) gives the task 'Cs.Guard' (task 1) 2.5 for the "
                                                    "argument 'ticks', which takes a whole number. Write a whole "
                                                    "number of 0 or more, such as 20."),
              1u);
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "Guard (state 1) gives the task 'Cs.Guard' (task 1) no value for "
                                                    "the argument 'post', which has no default. Add it: "
                                                    "\"arguments\": { \"post\": <an entity parameter> }."),
              1u);
}

// 10. A struct whose size is not the sum of the sizes of its arguments is refused with the fix, and adds no name.
TEST(AiScriptArgumentTests, AStructThatIsNotTheSumOfItsArgumentsIsRefusedWithTheFix)
{
    Reset();
    AIECS::AiRegistry registry;
    AIECS::AiScriptTask task = QuietTask(kGuard);
    task.ArgumentBytes = 16;
    AIECS::AiBoundCondition condition = BelowCondition(kBelow);
    condition.ArgumentBytes = 8;
    const std::vector<std::string> errors = CaptureErrors([&] {
        EXPECT_EQ(registry.RegisterTask(task, "Cs.Guard", 1, kGuardArguments), AIECS::AiRegistry::kNoId);
        EXPECT_EQ(registry.RegisterCondition(condition, "Cs.Below", kBelowArguments), AIECS::AiRegistry::kNoId);
    });

    EXPECT_EQ(TestLog::CountLinesContaining(errors, "AiRegistry::RegisterTask: the arguments struct of the task "
                                                    "'Cs.Guard' is 16 bytes, and its 2 arguments take 12 bytes, so no "
                                                    "task is added. Give the struct one field for each argument and no "
                                                    "other field, with the default layout."),
              1u);
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "AiRegistry::RegisterCondition: the arguments struct of the "
                                                    "condition 'Cs.Below' is 8 bytes, and its 1 argument takes 4 "
                                                    "bytes, so no condition is added."),
              1u);
    EXPECT_TRUE(registry.GetTaskNames().empty());
    EXPECT_TRUE(registry.GetConditionNames().empty());
}

// A struct over 64 bytes is refused with the fix, also when it is the sum of its arguments: each row of a task call
// carries a copy of it.
TEST(AiScriptArgumentTests, AStructOverTheLimitIsRefusedWithTheFix)
{
    Reset();
    AIECS::AiRegistry registry;
    std::vector<std::string> names;
    std::vector<AIECS::AiArgument> arguments;
    for (int index = 0; index < 17; ++index)
        names.push_back("n" + std::to_string(index));
    for (const std::string& name : names)
        arguments.push_back({.Name = name, .Type = Type::Number, .Default = 1.0f});
    AIECS::AiScriptTask task = QuietTask(kGuard);
    task.ArgumentBytes = 68;
    AIECS::AiBoundCondition condition = BelowCondition(kBelow);
    condition.ArgumentBytes = 68;
    const std::vector<std::string> errors = CaptureErrors([&] {
        EXPECT_EQ(registry.RegisterTask(task, "Cs.Large", 1, arguments), AIECS::AiRegistry::kNoId);
        EXPECT_EQ(registry.RegisterCondition(condition, "Cs.Large", arguments), AIECS::AiRegistry::kNoId);
    });

    EXPECT_EQ(TestLog::CountLinesContaining(errors, "AiRegistry::RegisterTask: the arguments struct of the task "
                                                    "'Cs.Large' is 68 bytes, and the arguments of a task or a "
                                                    "condition take 64 bytes at most, so no task is added. Use fewer "
                                                    "arguments."),
              1u);
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "AiRegistry::RegisterCondition: the arguments struct of the "
                                                    "condition 'Cs.Large' is 68 bytes"),
              1u);
    EXPECT_TRUE(registry.GetTaskNames().empty());
    EXPECT_TRUE(registry.GetConditionNames().empty());
}

// 16. GetTaskArguments and GetConditionArguments give the list of a C# class with the name, the type, the default, the
// caption and the unit of each argument: the path that an editor panel reads.
TEST(AiScriptArgumentTests, TheRegistryGivesTheArgumentListOfACsClass)
{
    Reset();
    AIECS::AiRegistry registry;
    registry.RegisterTask(QuietTask(kEachType), "Cs.Each", 1, kEachTypeArguments);
    registry.RegisterCondition(BelowCondition(kNear), "Cs.Near", kNearArguments);

    const std::vector<AIECS::AiRegistry::NamedArgument> task = registry.GetTaskArguments("Cs.Each");
    ASSERT_EQ(task.size(), 4u);
    EXPECT_EQ(task[1].Name, "ticks");
    EXPECT_EQ(task[1].Type, Type::WholeNumber);
    ASSERT_TRUE(task[1].Default.has_value() && std::holds_alternative<uint32>(*task[1].Default));
    EXPECT_EQ(std::get<uint32>(*task[1].Default), 40u);
    EXPECT_EQ(task[1].Caption, "Wait time");
    EXPECT_EQ(task[1].Unit, "ticks");
    ASSERT_TRUE(task[2].Default.has_value() && std::holds_alternative<Mathematics::Vector3>(*task[2].Default));
    EXPECT_EQ(std::get<Mathematics::Vector3>(*task[2].Default).z, 1.5f);
    ASSERT_TRUE(task[3].Default.has_value() && std::holds_alternative<GUID>(*task[3].Default));
    EXPECT_EQ(std::get<GUID>(*task[3].Default), kSound);
    const std::vector<AIECS::AiRegistry::NamedArgument> condition = registry.GetConditionArguments("Cs.Near");
    ASSERT_EQ(condition.size(), 1u);
    EXPECT_EQ(condition[0].Name, "post");
    EXPECT_EQ(condition[0].Type, Type::Entity);
    EXPECT_FALSE(condition[0].Default.has_value());
    EXPECT_EQ(condition[0].Caption, "Post");
}

// 5. A C# task gets the values of its use in Enter, in Tick and in Exit.
TEST(AiScriptArgumentTests, ATaskGetsTheValuesOfItsUseInEnterTickAndExit)
{
    Reset();
    AIECS::AiRegistry registry;
    registry.RegisterTask({.Tick = &TickHold, .Name = "Hold"});
    ASSERT_NE(registry.RegisterTask(WaitFunctions(kWait), "Cs.Wait", 1, kWaitArguments), AIECS::AiRegistry::kNoId);
    const uint16 program = Compile(registry, R"({ "root": { "id": 1, "name": "Root", "children": [
        { "id": 2, "name": "Waiting", "tasks": [ { "name": "Cs.Wait", "arguments": { "ticks": 2 } } ],
          "transitions": [ { "to": 3, "on": "completion" } ] },
        { "id": 3, "name": "Done", "tasks": ["Hold"] } ] } })");
    AIECS::AiTestWorld test(registry, kSeed);
    AddAgent(test.GetWorld(), program);

    test.Step(6);

    ASSERT_EQ(RowsOf('E').size(), 1u);
    ASSERT_FALSE(RowsOf('T').empty());
    ASSERT_EQ(RowsOf('X').size(), 1u);
    for (const TaskRow& row : g_Rows)
    {
        ASSERT_EQ(row.Bytes.size(), 4u) << row.Kind;
        EXPECT_EQ(Read<uint32>(row.Bytes, 0), 2u) << row.Kind;
    }
}

// 6. Two uses of one task with other values in one state are two rows of one call, each with its own values.
TEST(AiScriptArgumentTests, TwoUsesOfOneTaskInOneCallGetTheirOwnValues)
{
    Reset();
    AIECS::AiRegistry registry;
    registry.RegisterTask(WaitFunctions(kWait), "Cs.Wait", 1, kWaitArguments);
    const uint16 program = Compile(registry, R"({ "root": { "id": 1, "name": "Pair", "join": "all", "tasks": [
        { "name": "Cs.Wait", "arguments": { "ticks": 50 } },
        { "name": "Cs.Wait", "arguments": { "ticks": 60 } } ] } })");
    AIECS::AiTestWorld test(registry, kSeed);
    AddAgent(test.GetWorld(), program);

    test.Step(2);

    const std::vector<TaskRow> enters = RowsOf('E');
    ASSERT_EQ(enters.size(), 2u);
    EXPECT_EQ(enters[0].Invocation, enters[1].Invocation) << "one call for the two rows";
    std::vector<uint32> ticks{Read<uint32>(enters[0].Bytes, 0), Read<uint32>(enters[1].Bytes, 0)};
    std::sort(ticks.begin(), ticks.end());
    EXPECT_EQ(ticks, (std::vector<uint32>{50, 60}));
    for (const TaskRow& tick : RowsOf('T'))
    {
        const uint32 entered = tick.Memory[0] - Read<uint32>(tick.Bytes, 0);
        EXPECT_EQ(entered, enters[0].Tick) << "the tick row reads the values of its own use";
    }
}

// 7. An Entity argument of a task holds the entity that the agent of its row gives the parameter.
TEST(AiScriptArgumentTests, AnEntityArgumentOfATaskHoldsTheEntityOfItsAgent)
{
    Reset();
    AIECS::AiRegistry registry;
    registry.RegisterTask(WaitFunctions(kGuard), "Cs.Guard", 1, kGuardArguments);
    const uint16 program = Compile(registry, R"({ "parameters": [ { "id": 2, "name": "Post" } ], "root": { "id": 1,
        "name": "Guard", "tasks": [
          { "name": "Cs.Guard", "arguments": { "ticks": 100, "post": { "parameter": 2 } } } ] } })");
    AIECS::AiTestWorld test(registry, kSeed);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle north = world.CreateEntity();
    const ECS::EntityHandle south = world.CreateEntity();
    const ECS::EntityHandle first = AddAgent(world, program);
    const ECS::EntityHandle second = AddAgent(world, program);
    GiveParameter(world, first, 2, north);
    GiveParameter(world, second, 2, south);

    test.Step(2);

    ASSERT_EQ(RowsOf('E').size(), 2u);
    ASSERT_FALSE(RowsOf('T').empty());
    for (const TaskRow& row : g_Rows)
    {
        ASSERT_EQ(row.Bytes.size(), 12u);
        EXPECT_EQ(Read<uint32>(row.Bytes, 0), 100u);
        EXPECT_EQ(Read<uint64>(row.Bytes, 4), (row.Agent == first ? north : south).Bits()) << row.Kind;
    }
}

// 11. A reload that changes the arguments while the file still fits: the program compiles again at the next AI tick,
// and the running task gets no Exit and no Enter, keeps its memory and reads the new values at its next Tick.
TEST(AiScriptArgumentTests, AReloadThatChangesTheArgumentsKeepsTheTaskAndGivesTheNewValues)
{
    Reset();
    AIECS::AiRegistry registry;
    AIECS::AiScriptNames names(registry);
    const uint64 older = names.OpenLoad(kAssembly);
    ASSERT_NE(names.RegisterTask(older, WaitFunctions(kWait), "Cs.Wait", 1, kWaitArguments), AIECS::AiRegistry::kNoId);
    ProgramFile file(R"({ "root": { "id": 1, "name": "Guard", "tasks": ["Cs.Wait"] } })");
    const uint16 program = registry.LoadStateTree(file.GetAsset());
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(registry, kSeed);
    AddAgent(test.GetWorld(), program);
    test.Step(2);
    ASSERT_EQ(RowsOf('E').size(), 1u);
    const uint32 endTick = RowsOf('T').back().Memory[0];
    EXPECT_EQ(Read<uint32>(RowsOf('T').back().Bytes, 0), 20u);

    const uint64 newer = names.OpenLoad(kAssembly);
    ASSERT_NE(names.RegisterTask(newer, WaitFunctions(kWait), "Cs.Wait", 1, kWaitLaterArguments),
              AIECS::AiRegistry::kNoId);
    ASSERT_TRUE(names.CloseLoad(older));
    g_Rows.clear();
    test.Step(2);

    EXPECT_TRUE(RowsOf('E').empty());
    EXPECT_TRUE(RowsOf('X').empty());
    ASSERT_EQ(RowsOf('T').size(), 2u);
    for (const TaskRow& tick : RowsOf('T'))
    {
        EXPECT_EQ(Read<uint32>(tick.Bytes, 0), 30u);
        EXPECT_EQ(tick.Memory[0], endTick) << "the instance keeps its memory";
    }
    ASSERT_TRUE(names.CloseLoad(newer));
}

// 12. A reload after which the file does not fit: the compile is refused with the text, the agents do not decide, a
// task that exits meanwhile gets the defaults of the new list, and the agents decide again when the file is corrected.
TEST(AiScriptArgumentTests, AReloadAfterWhichTheFileDoesNotFitStopsTheAgentsUntilTheFileIsCorrected)
{
    Reset();
    AIECS::AiRegistry registry;
    AIECS::AiScriptNames names(registry);
    registry.RegisterTask({.Tick = &TickHold, .Name = "Hold"});
    const uint64 older = names.OpenLoad(kAssembly);
    ASSERT_NE(names.RegisterTask(older, WaitFunctions(kWait), "Cs.Wait", 1, kWaitArguments), AIECS::AiRegistry::kNoId);
    ProgramFile file(R"({ "root": { "id": 1, "name": "Guard",
        "tasks": [ { "name": "Cs.Wait", "arguments": { "ticks": 1000 } } ] } })");
    const uint16 program = registry.LoadStateTree(file.GetAsset());
    const uint16 hold = Compile(registry, R"({ "root": { "id": 1, "name": "Still", "tasks": ["Hold"] } })");
    AIECS::AiTestWorld test(registry, kSeed);
    const ECS::EntityHandle leaving = AddAgent(test.GetWorld(), program);
    const ECS::EntityHandle staying = AddAgent(test.GetWorld(), program);
    test.Step(2);

    const uint64 newer = names.OpenLoad(kAssembly);
    ASSERT_NE(names.RegisterTask(newer, WaitFunctions(kWaitFaster), "Cs.Wait", 1, kWaitFasterArguments),
              AIECS::AiRegistry::kNoId);
    ASSERT_TRUE(names.CloseLoad(older));
    g_Rows.clear();
    const std::vector<std::string> errors = CaptureErrors([&] { test.Step(2); });
    EXPECT_TRUE(g_Rows.empty()) << "the agents of the program do not decide";
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "no value for the argument 'speed', which has no default"), 1u);

    test.GetWorld().GetComponentForWrite<Components::AiAgent>(leaving)->Program = hold;
    test.Step();
    ASSERT_EQ(RowsOf('X').size(), 1u);
    const TaskRow exit = RowsOf('X').front();
    EXPECT_EQ(exit.Agent, leaving);
    ASSERT_EQ(exit.Bytes.size(), 8u);
    EXPECT_EQ(Read<uint32>(exit.Bytes, 0), 30u) << "the default of the new list, not the value of the old file";
    EXPECT_EQ(Read<float32>(exit.Bytes, 4), 0.0f);

    g_Rows.clear();
    file.Rewrite(R"({ "root": { "id": 1, "name": "Guard",
        "tasks": [ { "name": "Cs.Wait", "arguments": { "ticks": 1000, "speed": 2 } } ] } })");
    test.Step(2);
    ASSERT_FALSE(RowsOf('T').empty());
    for (const TaskRow& tick : RowsOf('T'))
    {
        EXPECT_EQ(tick.Agent, staying);
        EXPECT_EQ(Read<float32>(tick.Bytes, 4), 2.0f);
    }
    ASSERT_TRUE(names.CloseLoad(newer));
}

// 13. A C# task with arguments runs inside a program file that a state of another program runs, and its Entity
// argument is the entity that the run state gives the parameter of the file.
TEST(AiScriptArgumentTests, ATaskOfARunProgramReadsTheEntityThatTheRunStateGives)
{
    Reset();
    AIECS::AiRegistry registry;
    registry.RegisterTask(WaitFunctions(kGuard), "Cs.Guard", 1, kGuardArguments);
    ProgramFile flee(R"({ "parameters": [ { "id": 7, "name": "Threat" } ], "root": { "id": 1, "name": "Flee",
        "tasks": [ { "name": "Cs.Guard", "arguments": { "ticks": 100, "post": { "parameter": 7 } } } ] } })");
    AIECS::AiRegistryTestAccess::AddProgramFile(registry, flee.GetAsset());
    const std::string fleeGuid = flee.GetAsset()->GetGUID().ToString();
    ProgramFile deer(R"({ "parameters": [ { "id": 1, "name": "Wolf" } ], "root": { "id": 1, "name": "Deer",
        "children": [ { "id": 2, "name": "Run away", "program": { "asset": ")" + fleeGuid +
                     R"(", "parameters": [ { "id": 7, "parameter": 1 } ] } } ] } })");
    const uint16 program = registry.LoadStateTree(deer.GetAsset());
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(registry, kSeed);
    ECS::World& world = test.GetWorld();
    const ECS::EntityHandle wolf = world.CreateEntity();
    const ECS::EntityHandle agent = AddAgent(world, program);
    GiveParameter(world, agent, 1, wolf);

    test.Step(2);

    ASSERT_EQ(RowsOf('E').size(), 1u);
    ASSERT_FALSE(RowsOf('T').empty());
    for (const TaskRow& row : g_Rows)
    {
        EXPECT_EQ(Read<uint32>(row.Bytes, 0), 100u);
        EXPECT_EQ(Read<uint64>(row.Bytes, 4), wolf.Bits()) << row.Kind;
    }
}

// 14. A program file changes and a state goes: its task gets Exit with Reloaded and the values of the old file, though
// the registry frees the old program before the batch.
TEST(AiScriptArgumentTests, AnExitOfAFileReloadReadsTheValuesOfTheOldFile)
{
    Reset();
    AIECS::AiRegistry registry;
    registry.RegisterTask({.Tick = &TickHold, .Name = "Hold"});
    registry.RegisterTask(WaitFunctions(kWait), "Cs.Wait", 1, kWaitArguments);
    ProgramFile file(R"({ "root": { "id": 1, "name": "Root", "children": [
        { "id": 2, "name": "Waiting", "tasks": [ { "name": "Cs.Wait", "arguments": { "ticks": 700 } } ] } ] } })");
    const uint16 program = registry.LoadStateTree(file.GetAsset());
    ASSERT_NE(program, Components::AiAgent::kNoProgram);
    AIECS::AiTestWorld test(registry, kSeed);
    AddAgent(test.GetWorld(), program);
    test.Step(2);

    g_Rows.clear();
    file.Rewrite(R"({ "root": { "id": 1, "name": "Root", "children": [
        { "id": 3, "name": "Resting", "tasks": [ { "name": "Cs.Wait", "arguments": { "ticks": 900 } } ] } ] } })");
    test.Step();

    const std::vector<TaskRow> exits = RowsOf('X');
    ASSERT_EQ(exits.size(), 1u);
    EXPECT_EQ(exits[0].Reason, AIECS::AiTaskExitReason::Reloaded);
    EXPECT_EQ(Read<uint32>(exits[0].Bytes, 0), 700u);
    ASSERT_EQ(RowsOf('E').size(), 1u);
    EXPECT_EQ(Read<uint32>(RowsOf('E').front().Bytes, 0), 900u);
}

// 15. A warm AI tick with a C# task and condition that take arguments asks for no more memory than the same AI tick
// with a C++ task and condition that take them: the bytes of the rows and of the condition calls keep their lists.
TEST(AiScriptArgumentTests, AWarmAiTickWithCsArgumentsAsksForNoMoreMemoryThanWithCppArguments)
{
    Reset();
    AIECS::AiRegistry registry;
    registry.RegisterTask({nullptr, &TickQuietly, nullptr, kWait, 4}, "Cs.Quiet", 1, kWaitArguments);
    registry.RegisterCondition({&TestQuietly, kBelow, 4}, "Cs.Below", kBelowArguments);
    registry.RegisterTask({.Tick = &TickHold, .Name = "Hold", .Arguments = kWaitArguments, .MemoryCells = 1});
    registry.RegisterCondition(&TestNativeQuietly, "Below", kBelowArguments);
    std::vector<uint64> counts;
    for (const auto& [task, condition] : {std::pair("Hold", "Below"), std::pair("Cs.Quiet", "Cs.Below")})
    {
        const std::string text = std::string(R"({ "root": { "id": 1, "name": "Root", "enterIf": { "name": ")") +
                                 condition + R"(", "arguments": { "fraction": 0.9 } }, "tasks": [ { "name": ")" + task +
                                 R"(", "arguments": { "ticks": 5 } } ] } })";
        const uint16 program = Compile(registry, text);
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
    EXPECT_EQ(counts[1], counts[0]) << "the C++ program asked for " << counts[0] << " allocations";
}

// 17. A program with C# arguments gives the same trace on one thread and on many, and each row holds the entity of its
// own agent: the bytes of the rows of each job follow their rows into the batch.
TEST(AiScriptArgumentTests, AProgramWithCsArgumentsGivesTheSameTraceOnOneThreadAndOnMany)
{
    Reset();
    AIECS::AiRegistry registry;
    registry.RegisterTask({nullptr, &TickFlip, nullptr, kFlip, kStructBytes[kFlip]}, "Cs.Flip", 1, kFlipArguments);
    const uint16 program = Compile(registry, R"({ "parameters": [ { "id": 1, "name": "Post" } ],
      "root": { "id": 1, "name": "Root", "children": [
        { "id": 2, "name": "Work", "transitions": [ { "to": 3, "on": "completion" } ],
          "tasks": [ { "name": "Cs.Flip", "arguments": { "every": 3, "post": { "parameter": 1 } } } ] },
        { "id": 3, "name": "Rest", "transitions": [ { "to": 2, "on": "completion" } ],
          "tasks": [ { "name": "Cs.Flip", "arguments": { "every": 7, "post": { "parameter": 1 } } } ] } ] } })");
    const FlipRun single = RunFlips(registry, program, nullptr);
    JobSystem::WorkStealingThreadPool jobs;
    const FlipRun many = RunFlips(registry, program, &jobs);

    ASSERT_FALSE(single.Calls.empty());
    EXPECT_EQ(single.ForeignRows, 0u) << "rows that hold the entity of another agent";
    EXPECT_EQ(many.ForeignRows, 0u) << "rows that hold the entity of another agent";
    EXPECT_TRUE(single.Bytes == many.Bytes);
    EXPECT_EQ(single.Calls, many.Calls);
}
