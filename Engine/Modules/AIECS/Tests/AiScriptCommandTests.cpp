// A command of script code gets one call for its orders after the native orders of the walk, in the order of the
// command names; a task of script code gives orders through records. The functions stand for generated C# loops.
#include "AIECS/AiRegistry.h"
#include "AIECS/AiScriptCommand/AiScriptCommand.h"
#include "AIECS/AiScriptNames.h"
#include "AIECS/AiScriptTask/AiScriptTask.h"
#include "AIECS/AiTaskContext.h"
#include "AIECS/AiTestWorld.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiCells/AiCellsSmall.h"
#include "AIECS/Components/AiClock.h"
#include "AiDecisionRow.h"
#include "AiRegistryTestAccess.h"
#include "AiScriptCommand/AiCommandData.h"
#include "AiScriptTask/AiScriptTaskBatch.h"
#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "EngineLogCapture.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Memory/AllocationCountScope.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{

constexpr uint64 kSeed = 5;

// A component that the commands write and read.
struct Mark
{
    int32 Value = 0;
};

// One call of a fake command function.
struct CommandCall
{
    uint64 Context = 0;
    uint64 World = 0;
    uint32 Tick = 0;
    std::vector<ECS::EntityHandle> Agents;
    std::vector<uint8> Data;
    uint32 DataSize = 0;
    // The place of the call among the calls and the native orders.
    uint32 Sequence = 0;
};
std::vector<CommandCall> g_CommandCalls;
uint32 g_Sequence = 0;

// One order that a native command carried out, in the order of the walk.
struct NativeOrder
{
    uint32 Tick = 0;
    ECS::EntityHandle Agent;
    AIECS::AiCommand Command;
    uint32 Sequence = 0;
};
std::vector<NativeOrder> g_NativeOrders;

// An order that the fake C# task gives for each of its rows, and what IssueCommand returned for it.
struct PlannedOrder
{
    std::string Command;
    std::vector<uint8> Data;
};
std::vector<PlannedOrder> g_CsOrders;
std::vector<bool> g_CsGiven;
// The AI ticks of the calls of the fake C# task.
std::vector<uint32> g_CsTaskTicks;
// The orders that the native task gives at each tick; a null Target is the agent.
std::vector<AIECS::AiCommand> g_CppOrders;
// What the fake command of test 17 saw at its second order.
int32 g_SeenMark = -1;
bool g_SeenVictimValid = true;
ECS::EntityHandle g_Victim;

AIECS::AiRegistry* g_Registry = nullptr;

void Reset(AIECS::AiRegistry& registry)
{
    g_CommandCalls.clear();
    g_Sequence = 0;
    g_NativeOrders.clear();
    g_CsOrders.clear();
    g_CsGiven.clear();
    g_CsTaskTicks.clear();
    g_CppOrders.clear();
    g_SeenMark = -1;
    g_SeenVictimValid = true;
    g_Victim = {};
    g_Registry = &registry;
}

ECS::World& WorldOf(const AIECS::AiScriptCommandCall& call)
{
    return *reinterpret_cast<ECS::World*>(call.World);
}

uint32 TickOf(const ECS::World& world)
{
    return world.GetSingleton<Components::AiClock>()->Tick;
}

// Records each call: the generated loop of a C# class that does nothing in Apply.
void RecordCall(uint64 context, const AIECS::AiScriptCommandCall* call)
{
    CommandCall recorded;
    recorded.Context = context;
    recorded.World = call->World;
    recorded.Tick = TickOf(WorldOf(*call));
    recorded.Agents.assign(call->Agents, call->Agents + call->Count);
    if (call->Data != nullptr)
        recorded.Data.assign(call->Data, call->Data + size_t{call->Count} * call->DataSize);
    recorded.DataSize = call->DataSize;
    recorded.Sequence = g_Sequence++;
    g_CommandCalls.push_back(std::move(recorded));
}

// Order 0 writes the Mark of its agent and destroys g_Victim at once; order 1 reads both, as an Apply of C# could.
void WriteThenRead(uint64 context, const AIECS::AiScriptCommandCall* call)
{
    RecordCall(context, call);
    ECS::World& world = WorldOf(*call);
    for (uint32 order = 0; order < call->Count; ++order)
    {
        if (order == 0)
        {
            world.GetComponentForWrite<Mark>(call->Agents[0])->Value = 7;
            world.DestroyEntityImmediate(g_Victim);
            continue;
        }
        g_SeenMark = world.GetComponent<Mark>(call->Agents[0])->Value;
        g_SeenVictimValid = world.IsValid(g_Victim);
    }
}

// The program that the fake command of the reserve test reserved, as Ai.SetProgram does for a program that is not
// loaded yet.
uint16 g_Reserved = Components::AiAgent::kNoProgram;

void ReserveProgram(uint64, const AIECS::AiScriptCommandCall*)
{
    g_Reserved = AIECS::AiRegistryTestAccess::ReserveProgram(*g_Registry, GUID::Generate(), AssetType::AiStateTree);
}

// Does nothing, so a call asks for no memory.
void ApplyQuietly(uint64, const AIECS::AiScriptCommandCall*)
{
}

void ApplyNative(ECS::World& world, ECS::EntityHandle agent, const AIECS::AiCommand& command)
{
    g_NativeOrders.push_back({TickOf(world), agent, command, g_Sequence++});
}

void ApplyNativeQuietly(ECS::World&, ECS::EntityHandle, const AIECS::AiCommand&)
{
}

void ApplyDestroy(ECS::World& world, ECS::EntityHandle, const AIECS::AiCommand& command)
{
    world.DestroyEntityImmediate(command.Target);
}

// Gives an order as AiTaskContext.IssueCommand of C# does: into the call, while the room of the row's decision lasts.
bool GiveOrder(AIECS::AiScriptTaskCall& call, uint32 row, const PlannedOrder& planned)
{
    uint8& room = call.OrderRooms[call.RoomOf[row]];
    const uint16 command = g_Registry->FindCommand(planned.Command);
    if (room == 0 || call.OrderCount >= call.OrderCapacity || command == AIECS::AiRegistry::kNoId)
        return false;
    AIECS::AiScriptTaskOrder& order = call.Orders[call.OrderCount++];
    order.Row = row;
    order.Command = command;
    order.Size = static_cast<uint16>(planned.Data.size());
    std::copy(planned.Data.begin(), planned.Data.end(), order.Data.begin());
    --room;
    return true;
}

// The fake C# task: each row gives the orders of g_CsOrders.
void TickGive(uint64, AIECS::AiScriptTaskCall* call)
{
    g_CsTaskTicks.push_back(call->Tick);
    for (uint32 row = 0; row < call->Count; ++row)
    {
        for (const PlannedOrder& planned : g_CsOrders)
            g_CsGiven.push_back(GiveOrder(*call, row, planned));
        call->Results[row] = static_cast<uint8>(AIECS::AiTaskStatus::Running);
    }
}

// Gives each order of the fake C# task with no record, for a warm AI tick.
void TickGiveQuietly(uint64, AIECS::AiScriptTaskCall* call)
{
    for (uint32 row = 0; row < call->Count; ++row)
    {
        for (const PlannedOrder& planned : g_CsOrders)
            GiveOrder(*call, row, planned);
        call->Results[row] = static_cast<uint8>(AIECS::AiTaskStatus::Running);
    }
}

// The native task: gives the orders of g_CppOrders.
AIECS::AiTaskStatus TickGiveNative(AIECS::AiTaskContext& context)
{
    for (AIECS::AiCommand command : g_CppOrders)
    {
        if (!command.Target.IsValid())
            command.Target = context.GetAgent();
        context.IssueCommand(command);
    }
    return AIECS::AiTaskStatus::Running;
}

AIECS::AiScriptCommand ScriptCommand(AIECS::AiScriptCommandFunction function, uint64 context, uint32 dataSize,
                                     AIECS::AiCommandDataKind kind)
{
    AIECS::AiScriptCommand command;
    command.Function = function;
    command.Context = context;
    command.DataSize = dataSize;
    command.DataKind = kind;
    command.DataName = "Test.Data";
    return command;
}

// Registers a command of script code, as AiScriptNames does for a load.
uint16 RegisterScriptCommand(AIECS::AiRegistry& registry, AIECS::AiScriptCommand command, std::string_view name)
{
    return AIECS::AiRegistryTestAccess::RegisterCommand(registry, std::move(command), name);
}

std::vector<uint8> BytesOf(uint32 value)
{
    std::vector<uint8> bytes(sizeof(value));
    std::memcpy(bytes.data(), &value, sizeof(value));
    return bytes;
}

std::vector<uint8> BytesOf(const AIECS::AiOrderData& data)
{
    std::vector<uint8> bytes(sizeof(data));
    std::memcpy(bytes.data(), &data, sizeof(data));
    return bytes;
}

uint32 ValueAt(const CommandCall& call, size_t order)
{
    uint32 value = 0;
    std::memcpy(&value, call.Data.data() + order * call.DataSize, sizeof(value));
    return value;
}

// The registry of the tests: the native command Native.Mark, the C# commands Cs.Mark (no data) and Cs.Value (a uint32),
// the fake C# task Cs.Give and the native tasks Native.Give and Native.GiveAgain.
struct Fixture
{
    Fixture()
    {
        Reset(Registry);
        NativeMark = Registry.RegisterCommand(&ApplyNative, "Native.Mark");
        CsMark = RegisterScriptCommand(Registry, ScriptCommand(&RecordCall, 1, 0, AIECS::AiCommandDataKind::None),
                                       "Cs.Mark");
        CsValue = RegisterScriptCommand(
            Registry, ScriptCommand(&RecordCall, 2, sizeof(uint32), AIECS::AiCommandDataKind::Struct), "Cs.Value");
        CsGive = Registry.RegisterTask({nullptr, &TickGive, nullptr, 0}, "Cs.Give", 0, {});
        Registry.RegisterTask({.Tick = &TickGiveNative, .Name = "Native.Give"});
        Registry.RegisterTask({.Tick = &TickGiveNative, .Name = "Native.GiveAgain"});
    }

    AIECS::AiRegistry Registry;
    uint16 NativeMark = 0;
    uint16 CsMark = 0;
    uint16 CsValue = 0;
    uint16 CsGive = 0;
};

// A program of one state that runs all of `tasks` together ("join": "all").
uint16 Compile(AIECS::AiRegistry& registry, const std::string& tasks)
{
    AIECS::AiStateTreeData data;
    std::string error;
    const std::string text = R"({ "root": { "id": 1, "name": "Root", "join": "all", "tasks": [)" + tasks + "] } }";
    EXPECT_TRUE(AIECS::ParseAiStateTree(text, data, error)) << error;
    return registry.CompileStateTree(data);
}

ECS::EntityHandle AddAgent(ECS::World& world, uint16 program)
{
    Components::AiAgent agent;
    agent.Program = program;
    agent.Cadence = 1;
    return world.Create(agent, Components::AiCellsSmall{}, Mark{}).GetHandle();
}

std::vector<const CommandCall*> CallsOf(uint64 context)
{
    std::vector<const CommandCall*> calls;
    for (const CommandCall& call : g_CommandCalls)
    {
        if (call.Context == context)
            calls.push_back(&call);
    }
    return calls;
}

} // namespace

// A C# command gets one call in an AI tick for all its orders, after each native command of that AI tick.
TEST(AiScriptCommandTests, ACsCommandGetsOneCallForAllItsOrdersAfterTheNativeCommands)
{
    Fixture fixture;
    g_CsOrders = {{"Cs.Mark", {}}};
    g_CppOrders = {{.Type = fixture.NativeMark}};
    const uint16 program = Compile(fixture.Registry, R"("Cs.Give", "Native.Give")");
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    for (int agent = 0; agent < 3; ++agent)
        AddAgent(test.GetWorld(), program);

    test.Step(3);

    const std::vector<const CommandCall*> calls = CallsOf(1);
    ASSERT_EQ(calls.size(), 3u);
    for (const CommandCall* call : calls)
    {
        EXPECT_EQ(call->Agents.size(), 3u);
        uint32 nativeOfTick = 0;
        for (const NativeOrder& order : g_NativeOrders)
        {
            if (order.Tick != call->Tick)
                continue;
            ++nativeOfTick;
            EXPECT_LT(order.Sequence, call->Sequence);
        }
        EXPECT_EQ(nativeOfTick, 3u);
    }
    EXPECT_NE(calls[0]->Tick, calls[1]->Tick);
    EXPECT_NE(calls[1]->Tick, calls[2]->Tick);
}

// The orders of a call are in the order of the entity handles of the agents, and for one agent in the order of giving,
// also when the decision rows of the agents are in another order.
TEST(AiScriptCommandTests, TheOrdersOfACallAreInEntityOrderAndInTheOrderOfGiving)
{
    Fixture fixture;
    g_CsOrders = {{"Cs.Value", BytesOf(1u)}, {"Cs.Value", BytesOf(2u)}};
    // The second program has the lower id, so the decide system writes the row of the second agent first.
    const uint16 later = Compile(fixture.Registry, R"("Cs.Give", "Native.GiveAgain")");
    const uint16 earlier = Compile(fixture.Registry, R"("Cs.Give")");
    ASSERT_LT(later, earlier);
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    const ECS::EntityHandle first = AddAgent(test.GetWorld(), earlier);
    const ECS::EntityHandle second = AddAgent(test.GetWorld(), later);

    test.Step(1);

    const std::vector<const CommandCall*> calls = CallsOf(2);
    ASSERT_EQ(calls.size(), 1u);
    EXPECT_EQ(calls[0]->Agents, (std::vector<ECS::EntityHandle>{first, first, second, second}));
    EXPECT_EQ(ValueAt(*calls[0], 0), 1u);
    EXPECT_EQ(ValueAt(*calls[0], 1), 2u);
    EXPECT_EQ(ValueAt(*calls[0], 2), 1u);
    EXPECT_EQ(ValueAt(*calls[0], 3), 2u);
}

// Two C# commands run in the order of their names, also when they registered in the other order.
TEST(AiScriptCommandTests, TwoCsCommandsRunInTheOrderOfTheirNames)
{
    Fixture fixture;
    RegisterScriptCommand(fixture.Registry, ScriptCommand(&RecordCall, 20, 0, AIECS::AiCommandDataKind::None),
                          "Cs.Zeta");
    RegisterScriptCommand(fixture.Registry, ScriptCommand(&RecordCall, 10, 0, AIECS::AiCommandDataKind::None),
                          "Cs.Alpha");
    g_CsOrders = {{"Cs.Zeta", {}}, {"Cs.Alpha", {}}};
    const uint16 program = Compile(fixture.Registry, R"("Cs.Give")");
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    AddAgent(test.GetWorld(), program);

    test.Step(1);

    ASSERT_EQ(g_CommandCalls.size(), 2u);
    EXPECT_EQ(g_CommandCalls[0].Context, 10u);
    EXPECT_EQ(g_CommandCalls[1].Context, 20u);
}

// An order of a C# task is applied in the AI tick of its decision.
TEST(AiScriptCommandTests, AnOrderOfACsTaskIsAppliedInTheAiTickOfItsDecision)
{
    Fixture fixture;
    g_CsOrders = {{"Cs.Mark", {}}};
    const uint16 program = Compile(fixture.Registry, R"("Cs.Give")");
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    AddAgent(test.GetWorld(), program);

    test.Step(4);

    ASSERT_FALSE(g_CsTaskTicks.empty());
    ASSERT_EQ(g_CommandCalls.size(), g_CsTaskTicks.size());
    for (size_t index = 0; index < g_CsTaskTicks.size(); ++index)
        EXPECT_EQ(g_CommandCalls[index].Tick, g_CsTaskTicks[index]);
}

// The orders of the native tasks and of the C# tasks of one decision share the limit of 4: the fifth order is refused.
TEST(AiScriptCommandTests, NativeAndCsTasksShareTheFourOrdersOfADecision)
{
    Fixture fixture;
    g_CppOrders = {{.Type = fixture.NativeMark}, {.Type = fixture.NativeMark}, {.Type = fixture.NativeMark}};
    g_CsOrders = {{"Cs.Mark", {}}, {"Cs.Mark", {}}};
    const uint16 program = Compile(fixture.Registry, R"("Native.Give", "Cs.Give")");
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    AddAgent(test.GetWorld(), program);

    test.Step(1);

    ASSERT_EQ(g_CsGiven.size(), 2u);
    EXPECT_TRUE(g_CsGiven[0]);
    EXPECT_FALSE(g_CsGiven[1]);
    ASSERT_EQ(g_CommandCalls.size(), 1u);
    EXPECT_EQ(g_CommandCalls[0].Agents.size(), 1u);
    EXPECT_EQ(g_NativeOrders.size(), 3u);
}

// A data struct of 64 bytes reaches the call byte for byte, for two agents in one call.
TEST(AiScriptCommandTests, A64ByteDataStructReachesTheCallByteForByte)
{
    Fixture fixture;
    RegisterScriptCommand(fixture.Registry,
                          ScriptCommand(&RecordCall, 64, AIECS::kMaxCommandDataBytes, AIECS::AiCommandDataKind::Struct),
                          "Cs.Big");
    std::vector<uint8> bytes(AIECS::kMaxCommandDataBytes);
    for (size_t index = 0; index < bytes.size(); ++index)
        bytes[index] = static_cast<uint8>(index * 3 + 1);
    g_CsOrders = {{"Cs.Big", bytes}};
    const uint16 program = Compile(fixture.Registry, R"("Cs.Give")");
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    AddAgent(test.GetWorld(), program);
    AddAgent(test.GetWorld(), program);

    test.Step(1);

    const std::vector<const CommandCall*> calls = CallsOf(64);
    ASSERT_EQ(calls.size(), 1u);
    ASSERT_EQ(calls[0]->Agents.size(), 2u);
    std::vector<uint8> expected = bytes;
    expected.insert(expected.end(), bytes.begin(), bytes.end());
    EXPECT_EQ(calls[0]->Data, expected);
}

// The walk takes no C# order of an agent that a native command destroyed earlier in the walk.
TEST(AiScriptCommandTests, TheWalkTakesNoCsOrderOfAnAgentThatIsGone)
{
    Fixture fixture;
    const uint16 destroy = fixture.Registry.RegisterCommand(&ApplyDestroy, {});
    const uint16 csProgram = Compile(fixture.Registry, R"("Cs.Give")");
    const uint16 nativeProgram = Compile(fixture.Registry, R"("Native.Give")");
    g_CsOrders = {{"Cs.Mark", {}}};
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    const ECS::EntityHandle destroyer = AddAgent(test.GetWorld(), nativeProgram);
    const ECS::EntityHandle victim = AddAgent(test.GetWorld(), csProgram);
    const ECS::EntityHandle survivor = AddAgent(test.GetWorld(), csProgram);
    ASSERT_LT(destroyer, victim);
    g_CppOrders = {{.Target = victim, .Type = destroy}};

    test.Step(1);

    const std::vector<const CommandCall*> calls = CallsOf(1);
    ASSERT_EQ(calls.size(), 1u);
    EXPECT_EQ(calls[0]->Agents, std::vector<ECS::EntityHandle>{survivor});
    EXPECT_FALSE(test.GetWorld().IsValid(victim));
}

// A C++ task gives a C# command that takes AiOrderData, and the call gets the target and the number.
TEST(AiScriptCommandTests, ACppTaskGivesACsCommandThatTakesOrderData)
{
    Fixture fixture;
    const uint16 order = RegisterScriptCommand(
        fixture.Registry,
        ScriptCommand(&RecordCall, 16, sizeof(AIECS::AiOrderData), AIECS::AiCommandDataKind::OrderData), "Cs.Order");
    const uint16 program = Compile(fixture.Registry, R"("Native.Give")");
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    const ECS::EntityHandle target = test.GetWorld().Create(Mark{}).GetHandle();
    AddAgent(test.GetWorld(), program);
    g_CppOrders = {{.Target = target, .Argument = 3, .Type = order}};

    test.Step(1);

    const std::vector<const CommandCall*> calls = CallsOf(16);
    ASSERT_EQ(calls.size(), 1u);
    ASSERT_EQ(calls[0]->Data.size(), sizeof(AIECS::AiOrderData));
    AIECS::AiOrderData data;
    std::memcpy(&data, calls[0]->Data.data(), sizeof(data));
    EXPECT_EQ(data.Target, target);
    EXPECT_EQ(data.Argument, 3);
}

// A C++ task that gives a C# command that takes a struct of its class is refused with the fix, and its order reads no
// bytes of another order.
TEST(AiScriptCommandTests, ACppTaskCannotGiveACsCommandThatTakesAStructOfItsClass)
{
    Fixture fixture;
    const uint16 csProgram = Compile(fixture.Registry, R"("Cs.Give")");
    const uint16 nativeProgram = Compile(fixture.Registry, R"("Native.Give")");
    g_CsOrders = {{"Cs.Value", BytesOf(9u)}};
    // Place 0 is the order of the C# task.
    g_CppOrders = {{.Argument = 0, .Type = fixture.CsValue}};
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    const ECS::EntityHandle giver = AddAgent(test.GetWorld(), csProgram);
    AddAgent(test.GetWorld(), nativeProgram);

    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        test.Step(3);
        Logger::Log::Flush();
    }

    EXPECT_EQ(TestLog::CountLinesContaining(lines, "AiApplySystem: a C++ task gave the command 'Cs.Value', and its C# "
                                                   "class takes the data struct 'Test.Data', which a C++ task cannot "
                                                   "give, so the order is dropped. Give the command from a C# task, or "
                                                   "let its Apply take AiOrderData."),
              1u);
    const std::vector<const CommandCall*> calls = CallsOf(2);
    ASSERT_FALSE(calls.empty());
    for (const CommandCall* call : calls)
        EXPECT_EQ(call->Agents, std::vector<ECS::EntityHandle>{giver});
}

// The C++ task of an agent whose C# task gives the same command in the same decision cannot take the data of the C#
// order: its number names the place of that data, and the C++ order is still refused with the fix.
TEST(AiScriptCommandTests, ACppOrderTakesNoDataOfACsOrderOfTheSameAgentAndCommand)
{
    Fixture fixture;
    g_CsOrders = {{"Cs.Value", BytesOf(9u)}};
    g_CppOrders = {{.Argument = 0, .Type = fixture.CsValue}};
    const uint16 program = Compile(fixture.Registry, R"("Native.Give", "Cs.Give")");
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    const ECS::EntityHandle agent = AddAgent(test.GetWorld(), program);

    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        test.Step(3);
        Logger::Log::Flush();
    }

    EXPECT_EQ(TestLog::CountLinesContaining(lines, "AiApplySystem: a C++ task gave the command 'Cs.Value'"), 1u);
    const std::vector<const CommandCall*> calls = CallsOf(2);
    ASSERT_FALSE(calls.empty());
    for (const CommandCall* call : calls)
    {
        EXPECT_EQ(call->Agents, std::vector<ECS::EntityHandle>{agent});
        EXPECT_EQ(call->Data, BytesOf(9u));
    }
}

// A C# task gives a native command by its name, and the native function runs at the agent's place in the walk.
TEST(AiScriptCommandTests, ACsTaskGivesANativeCommandThatRunsAtTheAgentsPlace)
{
    Fixture fixture;
    const uint16 csProgram = Compile(fixture.Registry, R"("Cs.Give")");
    const uint16 nativeProgram = Compile(fixture.Registry, R"("Native.Give")");
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    const ECS::EntityHandle food = test.GetWorld().Create(Mark{}).GetHandle();
    g_CsOrders = {{"Native.Mark", BytesOf(AIECS::AiOrderData{food, 5})}};
    g_CppOrders = {{.Type = fixture.NativeMark}};
    const ECS::EntityHandle csAgent = AddAgent(test.GetWorld(), csProgram);
    const ECS::EntityHandle nativeAgent = AddAgent(test.GetWorld(), nativeProgram);

    test.Step(1);

    ASSERT_EQ(g_NativeOrders.size(), 2u);
    EXPECT_EQ(g_NativeOrders[0].Agent, csAgent);
    EXPECT_EQ(g_NativeOrders[0].Command.Target, food);
    EXPECT_EQ(g_NativeOrders[0].Command.Argument, 5);
    EXPECT_EQ(g_NativeOrders[1].Agent, nativeAgent);
}

// A record whose size is not the size that the command registered is dropped.
TEST(AiScriptCommandTests, ARecordOfAnotherSizeIsDropped)
{
    Fixture fixture;
    g_CsOrders = {{"Cs.Value", std::vector<uint8>(8, 1)}, {"Native.Mark", BytesOf(2u)}};
    const uint16 program = Compile(fixture.Registry, R"("Cs.Give")");
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    AddAgent(test.GetWorld(), program);

    test.Step(3);

    EXPECT_TRUE(g_CommandCalls.empty());
    EXPECT_TRUE(g_NativeOrders.empty());
}

// A record whose row and whose decision row name two agents is dropped: the decision row is of an older AI tick.
TEST(AiScriptCommandTests, ARecordOfARowWhoseDecisionRowIsOfAnotherAgentIsDropped)
{
    Fixture fixture;
    g_CsOrders = {{"Cs.Mark", {}}};
    ECS::World world;
    const ECS::EntityHandle agent = world.Create(Components::AiAgent{}, Components::AiCellsSmall{}).GetHandle();
    const ECS::EntityHandle other = world.Create(Components::AiAgent{}).GetHandle();
    const auto rows = std::make_shared<AIECS::AiScriptTaskRows>();
    AIECS::AiScriptTaskRow tick;
    tick.Agent = agent;
    tick.Task = fixture.CsGive;
    tick.Cells = 1;
    tick.Kind = AIECS::AiScriptTaskRowKind::Tick;
    rows->Rows.push_back(tick);
    std::vector<AIECS::AiDecisionRow> decisionRows(1);
    decisionRows[0].Agent = other;
    AIECS::AiScriptTaskBatch batch(fixture.Registry, rows, std::make_shared<AIECS::AiCommandData>());

    batch.Run(world, 1, decisionRows);

    ASSERT_EQ(g_CsGiven, std::vector<bool>{true});
    EXPECT_EQ(decisionRows[0].CommandCount, 0u);
}

// The command of a class that a reload dropped gets no call; a C++ order of its id is skipped with one error, and the
// programs go on.
TEST(AiScriptCommandTests, ACommandThatAReloadDroppedGetsNoCallAndTheProgramsGoOn)
{
    Fixture fixture;
    AIECS::AiScriptNames names(fixture.Registry);
    const uint64 load = names.OpenLoad("Game.Scripts");
    const uint16 dropped = names.RegisterCommand(
        load, ScriptCommand(&RecordCall, 30, 0, AIECS::AiCommandDataKind::None), "Cs.Dropped");
    ASSERT_NE(dropped, AIECS::AiRegistry::kNoId);
    g_CppOrders = {{.Type = dropped}, {.Type = fixture.NativeMark}};
    const uint16 program = Compile(fixture.Registry, R"("Native.Give")");
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    AddAgent(test.GetWorld(), program);
    test.Step(1);
    ASSERT_EQ(CallsOf(30).size(), 1u);
    ASSERT_TRUE(names.CloseLoad(load));
    g_NativeOrders.clear();

    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        test.Step(3);
        Logger::Log::Flush();
    }

    EXPECT_EQ(CallsOf(30).size(), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "command type " + std::to_string(dropped) + " is not registered"),
              1u);
    EXPECT_EQ(g_NativeOrders.size(), 3u);
}

// The function of a command call changes the world with no refusal: it writes a component and destroys an entity at
// once, and the next order of the call sees both.
TEST(AiScriptCommandTests, ACommandCallChangesTheWorldAndTheNextOrderSeesIt)
{
    Fixture fixture;
    RegisterScriptCommand(fixture.Registry, ScriptCommand(&WriteThenRead, 40, 0, AIECS::AiCommandDataKind::None),
                          "Cs.WriteThenRead");
    g_CsOrders = {{"Cs.WriteThenRead", {}}, {"Cs.WriteThenRead", {}}};
    const uint16 program = Compile(fixture.Registry, R"("Cs.Give")");
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    AddAgent(test.GetWorld(), program);
    g_Victim = test.GetWorld().Create(Mark{}).GetHandle();

    test.Step(1);

    ASSERT_EQ(CallsOf(40).size(), 1u);
    EXPECT_EQ(g_SeenMark, 7);
    EXPECT_FALSE(g_SeenVictimValid);
}

namespace
{

// The calls of the command of a run of `program` with 300 agents: their agents and their data.
std::vector<CommandCall> RunCalls(AIECS::AiRegistry& registry, uint16 program, JobSystem::WorkStealingThreadPool* jobs)
{
    g_CommandCalls.clear();
    AIECS::AiTestWorld test(registry, kSeed, jobs);
    for (int agent = 0; agent < 300; ++agent)
        AddAgent(test.GetWorld(), program);
    test.Step(4);
    return g_CommandCalls;
}

bool SameCalls(const std::vector<CommandCall>& left, const std::vector<CommandCall>& right)
{
    return std::equal(left.begin(), left.end(), right.begin(), right.end(),
                      [](const CommandCall& a, const CommandCall& b)
                      { return a.Context == b.Context && a.Agents == b.Agents && a.Data == b.Data; });
}

} // namespace

// A program with a C# task and a C# command gives the same calls on one thread and on many.
TEST(AiScriptCommandTests, ACsTaskAndACsCommandGiveTheSameWorldOnOneThreadAndOnMany)
{
    Fixture fixture;
    g_CsOrders = {{"Cs.Value", BytesOf(4u)}, {"Cs.Mark", {}}, {"Cs.Value", BytesOf(6u)}};
    const uint16 program = Compile(fixture.Registry, R"("Native.GiveAgain", "Cs.Give")");
    g_CppOrders = {{.Type = fixture.NativeMark}};

    const std::vector<CommandCall> single = RunCalls(fixture.Registry, program, nullptr);
    JobSystem::WorkStealingThreadPool jobs;
    const std::vector<CommandCall> many = RunCalls(fixture.Registry, program, &jobs);

    EXPECT_FALSE(single.empty());
    EXPECT_TRUE(SameCalls(single, many));
}

// A warm AI tick with a C# command asks for no more memory than the same AI tick with a native command.
TEST(AiScriptCommandTests, AWarmAiTickWithACsCommandAsksForNoMoreMemoryThanANativeCommand)
{
    Fixture fixture;
    fixture.Registry.RegisterCommand(&ApplyNativeQuietly, "Native.Quiet");
    RegisterScriptCommand(fixture.Registry,
                          ScriptCommand(&ApplyQuietly, 50, sizeof(uint32), AIECS::AiCommandDataKind::Struct),
                          "Cs.Quiet");
    fixture.Registry.RegisterTask({nullptr, &TickGiveQuietly, nullptr, 0}, "Cs.GiveQuietly", 0, {});
    std::vector<uint64> counts;
    for (const char* command : {"Native.Quiet", "Cs.Quiet"})
    {
        g_CsOrders = {{command, std::string(command) == "Cs.Quiet" ? BytesOf(1u) : BytesOf(AIECS::AiOrderData{})}};
        const uint16 program = Compile(fixture.Registry, R"("Cs.GiveQuietly")");
        AIECS::AiTestWorld test(fixture.Registry, kSeed);
        for (int agent = 0; agent < 300; ++agent)
            AddAgent(test.GetWorld(), program);
        test.Step(8);
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        test.Step(4);
        counts.push_back(scope.Count());
    }

    ASSERT_EQ(counts.size(), 2u);
    EXPECT_EQ(counts[1], counts[0]) << "the AI tick with a native command asked for " << counts[0] << " allocations";
}

// A command call is not a bound call: the registry reserves a program from it, as Ai.SetProgram asks for a program that
// is not loaded yet.
TEST(AiScriptCommandTests, ACommandCallCanReserveAProgram)
{
    Fixture fixture;
    RegisterScriptCommand(fixture.Registry, ScriptCommand(&ReserveProgram, 60, 0, AIECS::AiCommandDataKind::None),
                          "Cs.Reserve");
    g_CsOrders = {{"Cs.Reserve", {}}};
    g_Reserved = Components::AiAgent::kNoProgram;
    const uint16 program = Compile(fixture.Registry, R"("Cs.Give")");
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    AddAgent(test.GetWorld(), program);

    test.Step(1);

    EXPECT_NE(g_Reserved, Components::AiAgent::kNoProgram);
}

// A command call carries the world of its apply system.
TEST(AiScriptCommandTests, ACommandCallCarriesTheWorldOfItsApplySystem)
{
    Fixture fixture;
    g_CsOrders = {{"Cs.Mark", {}}};
    const uint16 program = Compile(fixture.Registry, R"("Cs.Give")");
    AIECS::AiTestWorld test(fixture.Registry, kSeed);
    AddAgent(test.GetWorld(), program);

    test.Step(1);

    ASSERT_EQ(g_CommandCalls.size(), 1u);
    EXPECT_EQ(g_CommandCalls[0].World, reinterpret_cast<uint64>(&test.GetWorld()));
}
