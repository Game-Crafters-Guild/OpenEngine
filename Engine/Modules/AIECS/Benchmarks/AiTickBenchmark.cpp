// Release timings of the AI loop: Select's consideration rows, input and dependent reads, and the AI tick of 10,000
// agents for each path. Each row prints the median, minimum and spread of kSamples samples. "--arm
// utility|statetree|events|signals|memory" prints one path's tick rows; "--arm managed" prints only the cost per row of
// a C# AI input beside its native twin, and the cost per order of a C# task and command beside their native twins;
// "--workers N" sizes the job pool.

#include "AI/OptionSet.h"
#include "AI/RecordStore.h"
#include "AI/ResponseCurve.h"
#include "AIECS/AiGroupKnowledge.h"
#include "AIECS/AiProgram.h"
#include "AIECS/AiEvent.h"
#include "AIECS/AiRegistry.h"
#if __has_include("AIECS/AiSignal.h")
#include "AIECS/AiSignal.h"
#endif
#include "AIECS/AiStateTreeProgram.h"
#include "AIECS/AiTaskContext.h"
#include "AIECS/AiTestWorld.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiCells/AiCellsSmall.h"
#include "AIECS/Components/AiGroup.h"
#if __has_include("AIECS/Components/AiCells/AiCells.h")
#include "AIECS/Components/AiCells/AiCells.h"
#endif
#include "Core/ApplicationPaths.h"
#include "ECS/ECSTemplates.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Mathematics/WorldPosition.h"
#include "Scripting/CoreCLRHost.h"
#include "Scripting/PathResolver.h"
#include "Types/Fnv1a.h"
#include "Types/ParseNumber.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{

constexpr uint32 kAgentCount = 10000;
constexpr uint32 kSamples = 15;
constexpr uint32 kWarmUpTicks = 5;
constexpr uint32 kOptionCount = 4;
constexpr uint32 kConsiderationsPerOption = 2;
constexpr uint32 kColumnCount = 4;
constexpr uint32 kSelectRepeats = 50;
// 64 M floats (256 MB): far larger than the last-level cache, so a random read misses.
constexpr uint32 kMissTableSize = 64u * 1024u * 1024u;
// 4 K floats (16 KB): stays in the first-level cache, so the same read chain shows the hash cost.
constexpr uint32 kCachedTableSize = 4u * 1024u;
// About 475 of 10,000 agents due per tick: the stagger spreads them over the cadence (476 or 477).
constexpr uint16 kLoadCadence = 21;
constexpr uint16 kDueScanCadence = 64;
constexpr uint16 kAllDueCadence = 1;
// The seeds of every tick row: the AI world's seed and the draw of each agent's BenchValue.
constexpr uint64 kTickWorldSeed = 7;
constexpr uint64 kAgentValueSeed = 2;
// The seeds of the Select and input read rows: Select's draw, its column values and the read values.
constexpr uint64 kSelectSeed = 7;
constexpr uint64 kColumnValueSeed = 1;
constexpr uint64 kReadValueSeed = 3;
// The memory arm: kAgentCount agents in kMemoryGroupCount groups, each group with a full store of
// kRecordsPerGroup records. The agents are the subjects that the groups see.
constexpr uint32 kMemoryGroupCount = 1000;
constexpr uint32 kRecordsPerGroup = 64;
// Each AI tick a group sees kRenewedSightings subjects of its last tick again and kNewSightings new subjects.
constexpr uint32 kRenewedSightings = 4;
constexpr uint32 kNewSightings = 8;
// The first subject of group g is g * kSubjectStride, so that the windows of the groups differ.
constexpr uint32 kSubjectStride = kAgentCount / kMemoryGroupCount;
// The warm-up fills every store before the first sample.
constexpr uint32 kMemoryWarmUpTicks = kRecordsPerGroup / kNewSightings + kWarmUpTicks;
// Subject n stands at (n, 0, 0): a radius under 1 clears only the subject at the center.
constexpr float32 kSeenAreaRadius = 0.5f;
// The agent cells of the memory task: the target entity from kTargetCell, then two counts.
constexpr uint16 kTargetCell = 0;
constexpr uint16 kWrittenCountCell = 2;
constexpr uint16 kReadBackCountCell = 3;
// Work and Rest each run Count, which succeeds on its second tick; Rest also leaves on the High condition.
constexpr const char* kBenchStateTree = R"({
  "root": { "id": 1, "name": "Shift", "children": [
    { "id": 2, "name": "Work", "tasks": ["Count"], "transitions": [ { "to": 3, "on": "completion" } ] },
    { "id": 3, "name": "Rest", "tasks": ["Count"], "transitions": [
      { "to": 2, "on": "condition", "condition": "High" }, { "to": 2, "on": "completion" } ] }
  ] }
})";

// kBenchStateTree where Count also posts a Ping event to its own agent, and Work also leaves on Ping.
constexpr const char* kBenchEventTree = R"({
  "root": { "id": 1, "name": "Shift", "children": [
    { "id": 2, "name": "Work", "tasks": ["CountPing"], "transitions": [
      { "to": 3, "on": "completion" }, { "to": 3, "on": "event", "event": "Ping" } ] },
    { "id": 3, "name": "Rest", "tasks": ["CountPing"], "transitions": [
      { "to": 2, "on": "condition", "condition": "High" }, { "to": 2, "on": "completion" } ] }
  ] }
})";

#if __has_include("AIECS/AiSignal.h")
// kBenchStateTree where Work also leaves on the signal Shift end, which the signal rows send once before each timed
// AI tick, so each due agent's step gets the signals that were sent since its last step. An engine with no signals
// builds the other rows.
constexpr const char* kBenchSignalTree = R"({
  "root": { "id": 1, "name": "Shift", "children": [
    { "id": 2, "name": "Work", "tasks": ["Count"], "transitions": [
      { "to": 3, "on": "completion" }, { "to": 3, "on": "signal", "signal": "5d1c9e2a-7b3f-4a60-9c8d-0e1f2a3b4c5d" } ] },
    { "id": 3, "name": "Rest", "tasks": ["Count"], "transitions": [
      { "to": 2, "on": "condition", "condition": "High" }, { "to": 2, "on": "completion" } ] }
  ] }
})";
const AIECS::AiSignal kShiftEndSignal{GUID("5d1c9e2a-7b3f-4a60-9c8d-0e1f2a3b4c5d"), "Shift end"};
#endif

// The managed twin of the twin input rows (Benchmarks/ManagedTwin), built beside the executable, and its native twin.
constexpr const char* kManagedTwinAssembly = "AiBenchmarkTwin.dll";
constexpr const char* kManagedTwinType = "GameEngine.AiBenchmark.ManagedTwin, AiBenchmarkTwin";
constexpr const char* kNativeTwinName = "Bench.NativeTwin";
// A small batch, about the due agents of one program at one AI tick, called this many times per sample.
constexpr uint32 kSmallBatchCount = 32;
constexpr uint32 kSmallBatchCalls = 2000;
// One option for each twin; the program's input list holds the native twin first.
constexpr const char* kBenchTwinTree = R"({
  "root": { "id": 1, "name": "Twins", "policy": "utility", "children": [
    { "id": 2, "name": "Native", "tasks": ["Count"],
      "option": { "considerations": [ { "input": "Bench.NativeTwin", "curve": { "preset": "linear" } } ] } },
    { "id": 3, "name": "Managed", "tasks": ["Count"],
      "option": { "considerations": [ { "input": "Bench.ManagedTwin", "curve": { "preset": "linear" } } ] } }
  ] }
})";

// One state whose task gives one order at each tick: the native twins, then the managed twins of ManagedTwin.
constexpr const char* kNativeOrderTree = R"({ "root": { "id": 1, "name": "Order", "tasks": ["Bench.NativeOrder"] } })";
constexpr const char* kManagedOrderTree = R"({ "root": { "id": 1, "name": "Order", "tasks": ["Bench.ManagedOrder"] } })";
// One state whose C# task ticks: with no arguments, then with an arguments struct of 64 bytes (ManagedTwin).
constexpr const char* kManagedPlainTree =
    R"({ "root": { "id": 1, "name": "Plain", "tasks": ["Bench.ManagedPlain"] } })";
constexpr const char* kManagedArgumentsTree =
    R"({ "root": { "id": 1, "name": "Arguments", "tasks": ["Bench.ManagedArguments"] } })";

using Clock = std::chrono::steady_clock;

struct BenchValue
{
    float32 Value = 0.0f;
};

struct SampleStats
{
    float64 Median = 0.0;
    float64 Minimum = 0.0;
    /// The maximum minus the minimum.
    float64 Spread = 0.0;
};

SampleStats Summarize(std::vector<float64> samples)
{
    std::sort(samples.begin(), samples.end());
    return {samples[samples.size() / 2], samples.front(), samples.back() - samples.front()};
}

void PrintStats(const char* label, const SampleStats& stats, const char* unit)
{
    std::printf("%s: median %.3f %s, min %.3f, spread %.3f\n", label, stats.Median, unit, stats.Minimum,
                stats.Spread);
}

float64 ElapsedNanoseconds(Clock::time_point start)
{
    return std::chrono::duration<float64, std::nano>(Clock::now() - start).count();
}

float64 ElapsedMilliseconds(Clock::time_point start)
{
    return std::chrono::duration<float64, std::milli>(Clock::now() - start).count();
}

void ReadValue(const ECS::World& world, std::span<const ECS::EntityHandle> agents, std::span<float32> out)
{
    for (size_t index = 0; index < agents.size(); ++index)
        out[index] = world.GetComponent<BenchValue>(agents[index])->Value;
}

AIECS::AiTaskStatus TickRun(AIECS::AiTaskContext& context)
{
    ++context.GetCells()[0];
    return AIECS::AiTaskStatus::Running;
}

void EnterCount(AIECS::AiTaskContext& context)
{
    context.GetCells()[0] = 0;
}

AIECS::AiTaskStatus TickCount(AIECS::AiTaskContext& context)
{
    return ++context.GetCells()[0] >= 2 ? AIECS::AiTaskStatus::Succeeded : AIECS::AiTaskStatus::Running;
}

uint16 s_PingType = 0;

// Count, and one Ping event to the agent itself at each step.
AIECS::AiTaskStatus TickCountPing(AIECS::AiTaskContext& context)
{
    context.PostEvent({.Type = s_PingType, .Target = context.GetAgent()});
    return TickCount(context);
}

void ReadHigh(const ECS::World& world, const AIECS::AiArguments&, std::span<const ECS::EntityHandle> agents,
              std::span<uint8> out)
{
    for (size_t index = 0; index < agents.size(); ++index)
        out[index] = world.GetComponent<BenchValue>(agents[index])->Value > 0.5f ? 1 : 0;
}

AI::OptionSet MakeOptionSet()
{
    AI::OptionSet set;
    set.Curves.push_back(AI::ResponseCurve::FromPreset(AI::CurvePreset::Logistic, 1.0f, 0.5f));
    for (uint16 option = 0; option < kOptionCount; ++option)
    {
        for (uint16 consideration = 0; consideration < kConsiderationsPerOption; ++consideration)
            set.Considerations.push_back({0.0f, 1.0f, static_cast<uint16>((option + consideration) % kColumnCount), 0});
        set.Options.push_back({1.0f, static_cast<uint16>(option * kConsiderationsPerOption),
                               static_cast<uint16>(kConsiderationsPerOption), option, 0});
    }
    set.NoiseMargin = 0.05f;
    return set;
}

// Nanoseconds per consideration and row of Select over kAgentCount rows.
SampleStats MeasureSelect()
{
    const AI::OptionSet set = MakeOptionSet();
    std::vector<float32> columns(kColumnCount * kAgentCount);
    for (uint32 index = 0; index < columns.size(); ++index)
        columns[index] = Hashing::UnitDraw(kColumnValueSeed, index, 0, 0);
    std::vector<AI::OptionSet::Row> rows(kAgentCount);
    for (uint32 index = 0; index < kAgentCount; ++index)
        rows[index].Agent = index;
    std::vector<uint16> chosen(kAgentCount);
    std::vector<float32> scores(kAgentCount);

    std::vector<float64> samples;
    for (uint32 sample = 0; sample < kSamples; ++sample)
    {
        const Clock::time_point start = Clock::now();
        for (uint32 repeat = 0; repeat < kSelectRepeats; ++repeat)
            set.Select(columns, rows, repeat, kSelectSeed, chosen, scores);
        samples.push_back(ElapsedNanoseconds(start) /
                          (float64(kSelectRepeats) * kAgentCount * kOptionCount * kConsiderationsPerOption));
    }
    return Summarize(std::move(samples));
}

// Nanoseconds per agent of the registered input, called for kAgentCount agents in entity order.
SampleStats MeasureInputInOrder(AIECS::AiRegistry& registry, uint16 input)
{
    ECS::World world;
    std::vector<ECS::EntityHandle> agents(kAgentCount);
    for (uint32 index = 0; index < kAgentCount; ++index)
        agents[index] = world.Create(BenchValue{Hashing::UnitDraw(kReadValueSeed, index, 0, 0)}).GetHandle();
    std::vector<float32> out(kAgentCount);
    std::vector<float64> samples;
    float32 sum = 0.0f;
    for (uint32 sample = 0; sample < kSamples; ++sample)
    {
        const Clock::time_point start = Clock::now();
        registry.ReadInput(input, world, agents, out);
        samples.push_back(ElapsedNanoseconds(start) / float64(kAgentCount));
        sum += out[sample];
    }
    std::printf("  (checksum %f)\n", sum);
    return Summarize(std::move(samples));
}

// Nanoseconds per read of a chain of kAgentCount dependent reads in `table`: the next index hashes
// the value just read, so a read starts when the one before it ends. A fresh seed per sample.
SampleStats MeasureDependentReads(const std::vector<float32>& table)
{
    std::vector<float64> samples;
    float32 sum = 0.0f;
    for (uint32 sample = 0; sample < kSamples; ++sample)
    {
        const uint64 seed = Hashing::SplitMix64(0x5EED0000ull + sample);
        uint64 index = seed % table.size();
        const Clock::time_point start = Clock::now();
        for (uint32 read = 0; read < kAgentCount; ++read)
        {
            const float32 value = table[index];
            sum += value;
            index = Hashing::SplitMix64(seed ^ read ^ std::bit_cast<uint32>(value)) % table.size();
        }
        samples.push_back(ElapsedNanoseconds(start) / float64(kAgentCount));
    }
    std::printf("  (checksum %f)\n", sum);
    return Summarize(std::move(samples));
}

// The value of the twin inputs: the entity's index times a quarter plus its version, as ManagedTwin.Read.
void ReadTwinValue(const ECS::World&, std::span<const ECS::EntityHandle> agents, std::span<float32> out)
{
    for (size_t index = 0; index < agents.size(); ++index)
        out[index] = static_cast<float32>(agents[index].Index) * 0.25f + static_cast<float32>(agents[index].Version);
}

// Nanoseconds per agent of `input` for `count` agents in entity order, a batch called kSmallBatchCalls times per sample
// when it is smaller than kAgentCount, so that the fixed cost of a call shows with the cost of a row.
SampleStats MeasureTwinBatch(const AIECS::AiRegistry& registry, uint16 input, uint32 count)
{
    ECS::World world;
    std::vector<ECS::EntityHandle> agents(count);
    for (uint32 index = 0; index < count; ++index)
        agents[index] = world.CreateEntity();
    const uint32 calls = count < kAgentCount ? kSmallBatchCalls : 1;
    std::vector<float32> out(count);
    std::vector<float64> samples;
    float32 sum = 0.0f;
    for (uint32 sample = 0; sample < kSamples; ++sample)
    {
        const Clock::time_point start = Clock::now();
        for (uint32 call = 0; call < calls; ++call)
            registry.ReadInput(input, world, agents, out);
        samples.push_back(ElapsedNanoseconds(start) / (float64(count) * calls));
        sum += out[sample % count];
    }
    std::printf("  (checksum %f)\n", sum);
    return Summarize(std::move(samples));
}

void MeasureReads(AIECS::AiRegistry& registry, uint16 input)
{
    PrintStats("input read in order, through the input", MeasureInputInOrder(registry, input), "ns per agent");
    const std::vector<float32> missTable(kMissTableSize, 0.5f);
    PrintStats("dependent read, 256 MB table (misses)", MeasureDependentReads(missTable), "ns per read");
    const std::vector<float32> cachedTable(kCachedTableSize, 0.5f);
    PrintStats("dependent read, 16 KB table (cached)", MeasureDependentReads(cachedTable), "ns per read");
}

// Sends `signal` in `world` when it is not AiRegistry::kNoId.
void SendWhenSet([[maybe_unused]] AIECS::AiTestWorld& world, uint16 signal)
{
    if (signal == AIECS::AiRegistry::kNoId)
        return;
#if __has_include("AIECS/AiSignal.h")
    AIECS::SendAiSignal(world.GetWorld(), signal, ECS::EntityHandle());
#endif
}

// Milliseconds per AI tick of `world`: kSamples ticks, each timed alone, after `warmUpTicks` ticks. After each AI
// tick, out of the time, sends `signal` when it is not AiRegistry::kNoId.
SampleStats MeasureSteps(AIECS::AiTestWorld& world, uint32 warmUpTicks, uint16 signal)
{
    for (uint32 tick = 0; tick < warmUpTicks; ++tick)
    {
        world.Step(1);
        SendWhenSet(world, signal);
    }
    std::vector<float64> samples;
    for (uint32 sample = 0; sample < kSamples; ++sample)
    {
        const Clock::time_point start = Clock::now();
        world.Step(1);
        samples.push_back(ElapsedMilliseconds(start));
        SendWhenSet(world, signal);
    }
    return Summarize(std::move(samples));
}

// Milliseconds per AI tick of kAgentCount agents with `program` at `cadence`, decisions on `jobs`
// (null: one thread). `signal` as MeasureSteps.
SampleStats MeasureTick(AIECS::AiRegistry& registry, uint16 program, JobSystem::WorkStealingThreadPool* jobs,
                        uint16 cadence, uint16 signal = AIECS::AiRegistry::kNoId)
{
    AIECS::AiTestWorld world(registry, kTickWorldSeed, jobs);
    for (uint32 index = 0; index < kAgentCount; ++index)
    {
        Components::AiAgent agent;
        agent.Program = program;
        agent.Cadence = cadence;
        const BenchValue value{Hashing::UnitDraw(kAgentValueSeed, index, 0, 0)};
        world.GetWorld().Create(agent, Components::AiCellsSmall{}, value);
    }
    return MeasureSteps(world, kWarmUpTicks, signal);
}

// A program whose kColumnCount columns all read `input`, with the TickRun task on every option.
uint16 AddBenchProgram(AIECS::AiRegistry& registry, uint16 input, uint16 task)
{
    AIECS::AiProgram program;
    program.Options = MakeOptionSet();
    program.ColumnInputs.assign(kColumnCount, input);
    for (AI::OptionSet::Option& option : program.Options.Options)
        option.Action = task;
    return registry.AddProgram(std::move(program));
}

// The program of the state-tree file `text`; the registry has the Count and CountPing tasks, the High
// condition and the Ping event.
uint16 AddBenchStateTree(AIECS::AiRegistry& registry, const char* text)
{
    AIECS::AiStateTreeData data;
    std::string error;
    if (!AIECS::ParseAiStateTree(text, data, error))
        std::printf("state tree error: %s\n", error.c_str());
    return registry.CompileStateTree(data);
}

// The native twin of the managed order rows: a task that gives one order at each tick and a command that counts it, as
// the C# task and command of ManagedTwin do.
uint16 s_NativeOrderCommand = 0;
uint64 s_NativeOrders = 0;

void ApplyCountOrder(ECS::World&, ECS::EntityHandle, const AIECS::AiCommand&)
{
    ++s_NativeOrders;
}

AIECS::AiTaskStatus TickGiveOrder(AIECS::AiTaskContext& context)
{
    context.IssueCommand({context.GetAgent(), 0, s_NativeOrderCommand});
    return AIECS::AiTaskStatus::Running;
}

// Nanoseconds per agent of the AI tick of kAgentCount agents that all decide and each give one order, on one thread:
// the decision, the task, the order and the command.
SampleStats MeasureOrderTick(AIECS::AiRegistry& registry, uint16 program)
{
    const SampleStats ticks = MeasureTick(registry, program, nullptr, kAllDueCadence);
    constexpr float64 kNanosecondsPerMillisecond = 1.0e6;
    const float64 scale = kNanosecondsPerMillisecond / kAgentCount;
    return {ticks.Median * scale, ticks.Minimum * scale, ticks.Spread * scale};
}

// The order rows of the managed arm: an order of a C# task for a C# command against a native task with a native command
// that does the same work. The command calls of the C# command and the batch of the C# task are in its rows.
void MeasureOrders(AIECS::AiRegistry& registry)
{
    s_NativeOrderCommand = registry.RegisterCommand(&ApplyCountOrder, "Bench.NativeCommand");
    registry.RegisterTask({.Tick = &TickGiveOrder, .Name = "Bench.NativeOrder"});
    const uint16 native = AddBenchStateTree(registry, kNativeOrderTree);
    const uint16 managed = AddBenchStateTree(registry, kManagedOrderTree);
    if (native == Components::AiAgent::kNoProgram || managed == Components::AiAgent::kNoProgram)
    {
        std::printf("managed order: not measured, an order program does not compile\n");
        return;
    }
    PrintStats("order, 10,000 agents all due, native task and command", MeasureOrderTick(registry, native),
               "ns per agent");
    PrintStats("order, 10,000 agents all due, C# task and command", MeasureOrderTick(registry, managed),
               "ns per agent");
    std::printf("  (native orders %llu)\n", static_cast<unsigned long long>(s_NativeOrders));
}

// The argument rows of the managed arm: a C# task whose rows carry an arguments struct of 64 bytes against the same
// task with no arguments. The difference is the cost of one struct for each row: its write, its copy and its read.
void MeasureArguments(AIECS::AiRegistry& registry)
{
    const uint16 plain = AddBenchStateTree(registry, kManagedPlainTree);
    const uint16 arguments = AddBenchStateTree(registry, kManagedArgumentsTree);
    if (plain == Components::AiAgent::kNoProgram || arguments == Components::AiAgent::kNoProgram)
    {
        std::printf("managed arguments: not measured, an arguments program does not compile\n");
        return;
    }
    PrintStats("C# task, 10,000 agents all due, no arguments", MeasureOrderTick(registry, plain), "ns per agent");
    PrintStats("C# task, 10,000 agents all due, 64 bytes of arguments", MeasureOrderTick(registry, arguments),
               "ns per agent");
}

// Registers ManagedTwin through AiScriptNames, as the generated code of a game's [AiInput] class does, in a runtime that
// this process hosts. Returns false, with the reason printed, when the runtime or AiBenchmarkTwin.dll is not beside the
// executable.
bool RegisterManagedTwin(CoreCLRHost& host)
{
    const std::filesystem::path runtimeConfig = ScriptingPaths::ResolveScriptsRuntimeConfig();
    const std::filesystem::path assembly = ApplicationPaths::GetExecutableDirectory() / kManagedTwinAssembly;
    if (runtimeConfig.empty() || !std::filesystem::exists(assembly) || !host.Initialize(runtimeConfig))
    {
        std::printf("managed twin input: not measured, the scripts runtime or %s is not beside the executable\n",
                    kManagedTwinAssembly);
        return false;
    }
    using RegisterFunction = int32 (*)();
    const auto registerTwin = reinterpret_cast<RegisterFunction>(
        host.GetManagedFunction(assembly, String(kManagedTwinType), String("Register")));
    if (registerTwin == nullptr || registerTwin() != 0)
    {
        std::printf("managed twin input: not measured, ManagedTwin.Register did not run\n");
        return false;
    }
    return true;
}

// The managed arm: nanoseconds per agent of a CallingThread input and of its managed twin, for a batch of kAgentCount
// agents and a batch of kSmallBatchCount, on the engine's registry where the scripting interface registers the twin.
// The checksums of the two twins are equal when their columns agree. The runtime starts in this arm only, so its
// threads do not run beside the tick rows.
void MeasureManagedTwin()
{
    CoreCLRHost host;
    if (!RegisterManagedTwin(host))
        return;
    AIECS::AiRegistry& registry = AIECS::AiRegistry::Get();
    registry.RegisterTask({&EnterCount, &TickCount, nullptr, "Count"});
    registry.RegisterInput(&ReadTwinValue, AIECS::AiCallThreading::CallingThread, kNativeTwinName);
    const uint16 program = AddBenchStateTree(registry, kBenchTwinTree);
    const AIECS::AiStateTreeProgram* twins = registry.FindStateTree(program);
    if (twins == nullptr || twins->Inputs.size() != 2)
    {
        std::printf("managed twin input: not measured, the twin program does not compile\n");
        return;
    }
    const uint16 nativeTwin = twins->Inputs[0];
    const uint16 managedTwin = twins->Inputs[1];
    PrintStats("twin input, 10,000 rows a call, native", MeasureTwinBatch(registry, nativeTwin, kAgentCount),
               "ns per agent");
    PrintStats("twin input, 10,000 rows a call, managed", MeasureTwinBatch(registry, managedTwin, kAgentCount),
               "ns per agent");
    PrintStats("twin input, 32 rows a call, native", MeasureTwinBatch(registry, nativeTwin, kSmallBatchCount),
               "ns per agent");
    PrintStats("twin input, 32 rows a call, managed", MeasureTwinBatch(registry, managedTwin, kSmallBatchCount),
               "ns per agent");
    MeasureOrders(registry);
    MeasureArguments(registry);
}

using SubjectId = decltype(AI::RecordStore::Sighting::Subject);

#if __has_include("AIECS/Components/AiCells/AiCells.h")
// A subject is the handle's Bits(), and an entity takes a pair of agent cells.
SubjectId SubjectOf(ECS::EntityHandle entity)
{
    return entity.Bits();
}

void WriteTarget(std::span<uint32> cells, ECS::EntityHandle target)
{
    AIECS::WriteEntityCells(cells, kTargetCell, target);
}

ECS::EntityHandle ReadTarget(std::span<const uint32> cells)
{
    return AIECS::ReadEntityCells(cells, kTargetCell);
}
#else
// An engine with no AiCells.h: a subject is the handle's packed id, and an entity takes one agent cell.
SubjectId SubjectOf(ECS::EntityHandle entity)
{
    return entity.id;
}

void WriteTarget(std::span<uint32> cells, ECS::EntityHandle target)
{
    cells[kTargetCell] = target.id;
}

ECS::EntityHandle ReadTarget(std::span<const uint32> cells)
{
    return ECS::EntityHandle(cells[kTargetCell]);
}
#endif

// The memory arm's group: its window of subjects starts at subject FirstSubject.
struct MemoryGroup
{
    uint32 FirstSubject = 0;
};

// The subjects of the memory arm and the counts of its sensor. Only the knowledge system calls the
// sensor, on one thread.
struct MemoryPose
{
    std::vector<ECS::EntityHandle> Subjects;
    uint64 Observed = 0;
    uint64 ClearCalls = 0;
    uint64 Cleared = 0;
};

MemoryPose s_MemoryPose;

// The place of subject number `subject`; the numbers wrap at the subject count.
Mathematics::WorldPosition SubjectPosition(uint32 subject)
{
    return {static_cast<float64>(subject % s_MemoryPose.Subjects.size()), 0.0, 0.0};
}

AI::RecordStore::Sighting MakeSighting(ECS::EntityHandle group, uint32 subject)
{
    AI::RecordStore::Sighting sighting;
    sighting.Subject = SubjectOf(s_MemoryPose.Subjects[subject % s_MemoryPose.Subjects.size()]);
    sighting.Owner = SubjectOf(group);
    sighting.Position = SubjectPosition(subject);
    return sighting;
}

// Sees the kRenewedSightings first subjects of the group's last tick again, then kNewSightings new
// subjects, which replace the oldest records of a full store. Then clears the area of the last subject
// of the last tick, which no sighting of this tick renewed.
void SeeSubjectWindow(ECS::World& world, ECS::EntityHandle group, AI::RecordStore& records, uint32 tick)
{
    const uint32 first = world.GetComponent<MemoryGroup>(group)->FirstSubject + tick * kNewSightings;
    const uint32 previous = first - kNewSightings;
    for (uint32 index = 0; index < kRenewedSightings; ++index)
        records.Observe(MakeSighting(group, previous + index), tick);
    for (uint32 index = 0; index < kNewSightings; ++index)
        records.Observe(MakeSighting(group, first + index), tick);
    const uint32 countBefore = records.GetCount();
    records.ClearSeenArea(SubjectPosition(previous + kNewSightings - 1), kSeenAreaRadius, tick);
    s_MemoryPose.Observed += kRenewedSightings + kNewSightings;
    ++s_MemoryPose.ClearCalls;
    s_MemoryPose.Cleared += countBefore - records.GetCount();
}

// Reads the target that the agent's last decision wrote, counts a read that gives the agent back, and
// writes the agent as the target again.
AIECS::AiTaskStatus TickTarget(AIECS::AiTaskContext& context)
{
    const std::span<uint32> cells = context.GetCells();
    if (ReadTarget(cells) == context.GetAgent())
        ++cells[kReadBackCountCell];
    WriteTarget(cells, context.GetAgent());
    ++cells[kWrittenCountCell];
    return AIECS::AiTaskStatus::Running;
}

// Prints the work of the memory arm over the whole run, so that a reader sees each path ran.
void PrintMemoryCounts(const ECS::World& world, std::span<const ECS::EntityHandle> groups)
{
    uint64 held = 0;
    for (ECS::EntityHandle group : groups)
    {
        if (const AI::RecordStore* records = AIECS::FindGroupRecords(world, group))
            held += records->GetCount();
    }
    uint64 written = 0;
    uint64 readBack = 0;
    for (ECS::EntityHandle agent : s_MemoryPose.Subjects)
    {
        const Components::AiCellsSmall& cells = *world.GetComponent<Components::AiCellsSmall>(agent);
        written += cells.Values[kWrittenCountCell];
        readBack += cells.Values[kReadBackCountCell];
    }
    std::printf("  (records observed %llu, seen areas cleared %llu, records cleared %llu, records held %llu of %u; "
                "target cells written %llu, read back %llu)\n",
                static_cast<unsigned long long>(s_MemoryPose.Observed),
                static_cast<unsigned long long>(s_MemoryPose.ClearCalls),
                static_cast<unsigned long long>(s_MemoryPose.Cleared), static_cast<unsigned long long>(held),
                kMemoryGroupCount * kRecordsPerGroup, static_cast<unsigned long long>(written),
                static_cast<unsigned long long>(readBack));
}

// Milliseconds per AI tick of kAgentCount agents with `program` at kLoadCadence, decisions on `jobs`, in
// kMemoryGroupCount groups whose subjects and owners are entities and whose sensor is SeeSubjectWindow.
// The sensor runs for each group on each AI tick at any cadence.
SampleStats MeasureMemoryTick(AIECS::AiRegistry& registry, uint16 program, JobSystem::WorkStealingThreadPool& jobs)
{
    AIECS::AiTestWorld world(registry, kTickWorldSeed, &jobs);
    std::vector<ECS::EntityHandle> groups(kMemoryGroupCount);
    for (uint32 index = 0; index < kMemoryGroupCount; ++index)
    {
        Components::AiGroup group;
        group.RecordCapacity = kRecordsPerGroup;
        group.IdsAreEntities = true;
        groups[index] = world.GetWorld().Create(group, MemoryGroup{index * kSubjectStride}).GetHandle();
    }
    s_MemoryPose = {};
    for (uint32 index = 0; index < kAgentCount; ++index)
    {
        Components::AiAgent agent;
        agent.Program = program;
        agent.Cadence = kLoadCadence;
        agent.Group = groups[index % kMemoryGroupCount];
        const BenchValue value{Hashing::UnitDraw(kAgentValueSeed, index, 0, 0)};
        s_MemoryPose.Subjects.push_back(
            world.GetWorld().Create(agent, Components::AiCellsSmall{}, value).GetHandle());
    }
    const SampleStats stats = MeasureSteps(world, kMemoryWarmUpTicks, AIECS::AiRegistry::kNoId);
    PrintMemoryCounts(world.GetWorld(), groups);
    return stats;
}

// Which tick rows main prints: all rows, or the tick rows of one path for an A B B A timing run.
enum class BenchArm : uint8
{
    All,
    Utility,
    StateTree,
    Events,
    Signals,
    Memory,
    Managed,
};

struct BenchOptions
{
    BenchArm Arm = BenchArm::All;
    // Empty: the job pool's default worker count.
    std::optional<size_t> Workers;
};

// Prints the arguments that main reads. Returns false, so that a parse failure can return it.
bool PrintUsage()
{
    std::printf("usage: AiTickBenchmark [--arm utility|statetree|events|signals|memory|managed] [--workers N]\n"
                "  --arm      prints only the tick rows of that path (default: all rows but managed); managed prints\n"
                "             the twin input rows of a C# input and its native twin, and the order rows of a C# task\n"
                "             and command and their native twins\n"
                "  --workers  the job pool's worker count, at least 1 (default: the processors this process may run on)\n");
    return false;
}

// Reads "--arm utility|statetree|events|signals|memory|managed" and "--workers N". Prints the usage and returns false for any
// other argument.
bool ParseOptions(std::span<char* const> args, BenchOptions& options)
{
    for (size_t index = 1; index + 1 < args.size(); index += 2)
    {
        const std::string_view flag = args[index];
        const std::string_view value = args[index + 1];
        const std::optional<uint64> workers = flag == "--workers" ? ParseUnsigned(value) : std::nullopt;
        if (flag == "--arm" && value == "utility")
            options.Arm = BenchArm::Utility;
        else if (flag == "--arm" && value == "statetree")
            options.Arm = BenchArm::StateTree;
        else if (flag == "--arm" && value == "events")
            options.Arm = BenchArm::Events;
        else if (flag == "--arm" && value == "signals")
            options.Arm = BenchArm::Signals;
        else if (flag == "--arm" && value == "memory")
            options.Arm = BenchArm::Memory;
        else if (flag == "--arm" && value == "managed")
            options.Arm = BenchArm::Managed;
        else if (workers.has_value() && *workers > 0)
            options.Workers = static_cast<size_t>(*workers);
        else
            return PrintUsage();
    }
    return args.size() % 2 == 1 || PrintUsage();
}

void MeasureUtilityTicks(AIECS::AiRegistry& registry, uint16 jobProgram, uint16 callingProgram,
                         JobSystem::WorkStealingThreadPool& jobs)
{
    PrintStats("  load, JobThreads input, one thread", MeasureTick(registry, jobProgram, nullptr, kLoadCadence), "ms");
    PrintStats("  load, JobThreads input, all workers", MeasureTick(registry, jobProgram, &jobs, kLoadCadence), "ms");
    PrintStats("  load, CallingThread input, all workers", MeasureTick(registry, callingProgram, &jobs, kLoadCadence),
               "ms");
    PrintStats("  stress, all due, JobThreads input, one thread",
               MeasureTick(registry, jobProgram, nullptr, kAllDueCadence), "ms");
    PrintStats("  stress, all due, JobThreads input, all workers",
               MeasureTick(registry, jobProgram, &jobs, kAllDueCadence), "ms");
    PrintStats("  due scan, all workers", MeasureTick(registry, jobProgram, &jobs, kDueScanCadence), "ms");
}

// `label` names the program in the rows: "state tree", "events" or "signals". `signal` as MeasureSteps.
void MeasureStateTreeTicks(AIECS::AiRegistry& registry, uint16 program, JobSystem::WorkStealingThreadPool& jobs,
                           const std::string& label, uint16 signal)
{
    PrintStats(("  load, " + label + ", one thread").c_str(),
               MeasureTick(registry, program, nullptr, kLoadCadence, signal), "ms");
    PrintStats(("  load, " + label + ", all workers").c_str(),
               MeasureTick(registry, program, &jobs, kLoadCadence, signal), "ms");
    PrintStats(("  stress, all due, " + label + ", one thread").c_str(),
               MeasureTick(registry, program, nullptr, kAllDueCadence, signal), "ms");
    PrintStats(("  stress, all due, " + label + ", all workers").c_str(),
               MeasureTick(registry, program, &jobs, kAllDueCadence, signal), "ms");
}

} // namespace

int main(int argc, char** argv)
{
    BenchOptions options;
    if (!ParseOptions({argv, static_cast<size_t>(argc)}, options))
        return 1;
    if (options.Arm == BenchArm::Managed)
    {
        MeasureManagedTwin();
        return 0;
    }
    AIECS::AiRegistry registry;
    const uint16 jobInput = registry.RegisterInput(&ReadValue, AIECS::AiCallThreading::JobThreads);
    const uint16 callingInput = registry.RegisterInput(&ReadValue, AIECS::AiCallThreading::CallingThread);
    const uint16 task = registry.RegisterTask({nullptr, &TickRun, nullptr});
    const uint16 jobProgram = AddBenchProgram(registry, jobInput, task);
    const uint16 callingProgram = AddBenchProgram(registry, callingInput, task);
    registry.RegisterTask({&EnterCount, &TickCount, nullptr, "Count"});
    registry.RegisterTask({&EnterCount, &TickCountPing, nullptr, "CountPing"});
    registry.RegisterCondition(&ReadHigh, "High");
    s_PingType = registry.RegisterEventType("Ping");
    const uint16 stateTreeProgram = AddBenchStateTree(registry, kBenchStateTree);
    const uint16 eventProgram = AddBenchStateTree(registry, kBenchEventTree);
    uint16 shiftEnd = AIECS::AiRegistry::kNoId;
    uint16 signalProgram = Components::AiAgent::kNoProgram;
#if __has_include("AIECS/AiSignal.h")
    registry.SetSignals({&kShiftEndSignal, 1});
    shiftEnd = registry.FindSignal(kShiftEndSignal.Name);
    signalProgram = AddBenchStateTree(registry, kBenchSignalTree);
#endif
    registry.RegisterSensor(&SeeSubjectWindow);
    const uint16 targetTask = registry.RegisterTask({nullptr, &TickTarget, nullptr});
    const uint16 memoryProgram = AddBenchProgram(registry, jobInput, targetTask);

    if (options.Arm == BenchArm::All)
    {
        PrintStats("consideration row in Select", MeasureSelect(), "ns");
        MeasureReads(registry, jobInput);
    }

    std::optional<JobSystem::WorkStealingThreadPool> pool;
    if (options.Workers.has_value())
        pool.emplace(*options.Workers);
    else
        pool.emplace();
    JobSystem::WorkStealingThreadPool& jobs = *pool;
    std::printf("tick of %u agents; load at cadence %u (%u due per tick); due scan at cadence %u; %zu workers:\n",
                kAgentCount, kLoadCadence, kAgentCount / kLoadCadence, kDueScanCadence, jobs.GetWorkerCount());
    if (options.Arm == BenchArm::All || options.Arm == BenchArm::Utility)
        MeasureUtilityTicks(registry, jobProgram, callingProgram, jobs);
    if (options.Arm == BenchArm::All || options.Arm == BenchArm::StateTree)
        MeasureStateTreeTicks(registry, stateTreeProgram, jobs, "state tree", AIECS::AiRegistry::kNoId);
    if (options.Arm == BenchArm::All || options.Arm == BenchArm::Events)
        MeasureStateTreeTicks(registry, eventProgram, jobs, "events", AIECS::AiRegistry::kNoId);
    if ((options.Arm == BenchArm::All || options.Arm == BenchArm::Signals) &&
        signalProgram != Components::AiAgent::kNoProgram)
        MeasureStateTreeTicks(registry, signalProgram, jobs, "signals", shiftEnd);
    if (options.Arm == BenchArm::All || options.Arm == BenchArm::Memory)
        PrintStats("  memory, load, all workers", MeasureMemoryTick(registry, memoryProgram, jobs), "ms");
    return 0;
}
