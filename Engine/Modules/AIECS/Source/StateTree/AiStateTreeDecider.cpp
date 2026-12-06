#include "StateTree/AiStateTreeDecider.h"

#include "AI/StateTree/StateTreeHost.h"
#include "AI/StateTree/StateTreeInterpreter.h"
#include "AIECS/AiEvent.h"
#include "AIECS/AiRegistry.h"
#include "AIECS/AiStateTreeProgram.h"
#include "AIECS/AiTaskContext.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiCells/AiCellsLarge.h"
#include "AIECS/Components/AiClock.h"
#include "AIECS/Components/AiPathTrace.h"
#include "AIECS/Components/AiStateTree.h"
#include "ECS/Entity.h"
#include "JobSystem/ParallelAlgorithms.h"
#include "Logger/Logger.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <string>
#include <type_traits>

namespace GameEngine::AIECS
{

namespace
{

// The fewest agents one job steps; one step is short, so smaller batches cost more than they save.
constexpr size_t kAgentsPerJob = 64;

static_assert(Components::AiAgent::kMaxPathDepth == AI::StateTreeProgram::kMaxDepth);
static_assert(AiPathTraceRecord::kMaxDepth == AI::StateTreeProgram::kMaxDepth);
static_assert(Components::AiAgent::kNoState == AI::kStateTreeNone);

// What the host functions of one agent's step read: StateTreeHost::User points at it.
struct AgentBinding
{
    const AiRegistry& Registry;
    const AiStateTreeProgram& Program;
    AiTaskContext& Context;
    // Condition c of this agent is Conditions[c * Stride]; input column c is Columns[c * Stride].
    const uint8* Conditions = nullptr;
    const float32* Columns = nullptr;
    size_t Stride = 0;
    // During a reload: the old program, whose tasks run with OldContext.
    const AiStateTreeProgram* OldProgram = nullptr;
    AiTaskContext* OldContext = nullptr;
    // The rows of the tasks of script code, and the index of the agent's decision row in the AI tick's rows. Null when
    // the program has no task of script code.
    AiScriptTaskRows* ScriptRows = nullptr;
    uint32 DecisionRow = 0;
};

// The binding of an agent whose program has task memory. A program with no task memory binds only the base binding.
// StateTreeHost::User points at the AgentBinding base.
struct MemoryBinding : AgentBinding
{
    // The agent's task memory under Program and under OldProgram (AI::StateTreeProgram::GetTaskMemoryCellCount).
    std::span<uint32> Memory;
    std::span<uint32> OldMemory;
};

// The binding of a stop or a reload. A task whose registration keeps another count of memory cells than its program
// was compiled with gets zeroed cells of the registration's count in Spare, never the agent's cells.
struct ColdBinding : MemoryBinding
{
    std::array<uint32, Components::AiCellsLarge::kCount> Spare{};
};

// What the host functions bind of the task memory: none (a program with no task memory), the agent's ranges (a step),
// or the agent's ranges checked against the registration (a stop or a reload, ColdBinding).
enum class MemoryBind : uint8
{
    None,
    Step,
    Cold,
};

// The cells of an agent, in order: the game's cells, the task memory and the cooldowns. The cells must hold the
// memory and the cooldowns.
struct AgentCells
{
    std::span<uint32> Game;
    std::span<uint32> Memory;
    std::span<uint32> Cooldowns;
};

AgentCells SplitCells(std::span<uint32> cells, const AI::StateTreeProgram& program)
{
    const size_t cooldowns = program.GetCooldownSlotCount();
    const size_t game = cells.size() - cooldowns - program.GetTaskMemoryCellCount();
    return {cells.first(game), cells.subspan(game, program.GetTaskMemoryCellCount()), cells.last(cooldowns)};
}

// True when `cellCount` cells hold the program's task memory and cooldowns.
bool HoldsEngineCells(const AiStateTreeProgram& program, size_t cellCount)
{
    return size_t{program.Program.GetCooldownSlotCount()} + program.Program.GetTaskMemoryCellCount() <= cellCount;
}

// A task of the bound programs and the context it runs with. For a task of script code: its registry id and the row
// that names its instance, with the use's cells (the hidden cell first) in Use.
struct BoundTask
{
    const AiTaskDefinition& Definition;
    AiTaskContext& Context;
    const AiScriptTask* Script = nullptr;
    AiScriptTaskRow Row;
    std::span<uint32> Use;
};

AiArguments ArgumentsOf(const AiStateTreeProgram& program, AiStateTreeProgram::ArgumentRange range)
{
    return AiArguments(std::span(program.Arguments).subspan(range.First, range.Count));
}

// The task and its context, which holds the task's arguments and its memory (MemoryBind). A program compiled for other
// arguments than the task's registration gives the registration's defaults: its values are of the old arguments.
template <MemoryBind kMemory>
BoundTask TaskOf(AgentBinding& binding, const AI::StateTreeProgram& program, uint32 task)
{
    const bool old = binding.OldProgram != nullptr && &program == &binding.OldProgram->Program;
    const AiStateTreeProgram& owner = old ? *binding.OldProgram : binding.Program;
    AiTaskContext& context = old ? *binding.OldContext : binding.Context;
    const AI::StateTreeProgram::Task& use = program.GetTasks()[task];
    AiStateTreeDecider::SetTaskArguments(context, binding.Registry, owner, task, use.Kind);
    const uint16 id = owner.Tasks[use.Kind];
    BoundTask bound{binding.Registry.GetTask(id), context};
    if constexpr (kMemory != MemoryBind::None)
    {
        MemoryBinding& memory = static_cast<MemoryBinding&>(binding);
        std::span<uint32> range = (old ? memory.OldMemory : memory.Memory).subspan(use.MemoryOffset, use.MemoryCells);
        const uint16 firstCell = static_cast<uint16>(range.data() - context.GetCells().data());
        // A new build changed the task's count: its code reads the registration's count, which the cells do not hold.
        if constexpr (kMemory == MemoryBind::Cold)
        {
            const bool spare = bound.Definition.MemoryCells != use.MemoryCells;
            if (spare)
            {
                ColdBinding& cold = static_cast<ColdBinding&>(binding);
                range = std::span(cold.Spare).first(bound.Definition.MemoryCells);
                std::fill(range.begin(), range.end(), 0u);
            }
            AiStateTreeDecider::SetColdTaskMemory(context, range, !spare);
        }
        else
        {
            AiStateTreeDecider::SetTaskMemory(context, range);
        }
        // A task of script code has a hidden cell, so its use has one cell at least.
        const AiScriptTask* script = AiStateTreeDecider::FindScriptTask(binding.Registry, id);
        bound.Script = !range.empty() ? script : nullptr;
        if (bound.Script != nullptr)
        {
            bound.Use = range;
            bound.Row.Agent = context.GetAgent();
            bound.Row.DecisionRow = binding.DecisionRow;
            bound.Row.Task = id;
            bound.Row.FirstCell = firstCell;
            bound.Row.Cells = static_cast<uint16>(range.size());
        }
    }
    return bound;
}

// Copies the arguments struct of the use of `bound` for its row, and returns the rows of the batch: the binding of a
// program with a task of script code always has them.
AiScriptTaskRows& AddArgumentsAndGetRows(const AgentBinding& binding, BoundTask& bound)
{
    assert(binding.ScriptRows != nullptr && "AiStateTreeDecider: a program with a task of script code binds its rows");
    binding.ScriptRows->AddArguments(bound.Row, bound.Context.GetArguments(), bound.Context.GetWorld());
    return *binding.ScriptRows;
}

template <MemoryBind kMemory>
void EnterTask(void* user, const AI::StateTreeProgram& program, uint32 task)
{
    AgentBinding& binding = *static_cast<AgentBinding*>(user);
    BoundTask bound = TaskOf<kMemory>(binding, program, task);
    if constexpr (kMemory != MemoryBind::None)
    {
        const std::span<uint32> memory = bound.Context.GetMemory();
        std::fill(memory.begin(), memory.end(), 0u);
        // The zero of the memory sets the hidden cell to no result. A class with no Enter gets the row too: an exit of
        // the same decision removes it with the exit, so that Exit does not run for an instance that the batch did not
        // enter.
        if (bound.Script != nullptr)
        {
            bound.Row.Kind = AiScriptTaskRowKind::Enter;
            AiScriptTaskRows& rows = AddArgumentsAndGetRows(binding, bound);
            rows.Rows.push_back(bound.Row);
            return;
        }
    }
    if (bound.Definition.Enter != nullptr)
        bound.Definition.Enter(bound.Context);
}

template <MemoryBind kMemory>
AI::StateTreeTaskStatus TickTask(void* user, const AI::StateTreeProgram& program, uint32 task)
{
    AgentBinding& binding = *static_cast<AgentBinding*>(user);
    BoundTask bound = TaskOf<kMemory>(binding, program, task);
    if constexpr (kMemory != MemoryBind::None)
    {
        // The result of the instance's last tick, which the batch wrote; with no result, one more tick in this AI
        // tick's batch.
        if (bound.Script != nullptr)
        {
            switch (static_cast<AiScriptTaskResult>(ScriptTaskResultOf(bound.Use)))
            {
            case AiScriptTaskResult::Succeeded:
                return AI::StateTreeTaskStatus::Succeeded;
            case AiScriptTaskResult::Failed:
                return AI::StateTreeTaskStatus::Failed;
            case AiScriptTaskResult::None:
                break;
            }
            bound.Row.Kind = AiScriptTaskRowKind::Tick;
            AiScriptTaskRows& rows = AddArgumentsAndGetRows(binding, bound);
            rows.Rows.push_back(bound.Row);
            return AI::StateTreeTaskStatus::Running;
        }
    }
    switch (bound.Definition.Tick(bound.Context))
    {
    case AiTaskStatus::Running:
        return AI::StateTreeTaskStatus::Running;
    case AiTaskStatus::Succeeded:
        return AI::StateTreeTaskStatus::Succeeded;
    case AiTaskStatus::Failed:
        return AI::StateTreeTaskStatus::Failed;
    }
    return AI::StateTreeTaskStatus::Failed;
}

AiTaskExitReason ToExitReason(AI::StateTreeExitReason reason)
{
    switch (reason)
    {
    case AI::StateTreeExitReason::Completed:
        return AiTaskExitReason::Completed;
    case AI::StateTreeExitReason::Failed:
        return AiTaskExitReason::Failed;
    case AI::StateTreeExitReason::Preempted:
        return AiTaskExitReason::Preempted;
    case AI::StateTreeExitReason::Reloaded:
        return AiTaskExitReason::Reloaded;
    }
    return AiTaskExitReason::Preempted;
}

template <MemoryBind kMemory>
void ExitTask(void* user, const AI::StateTreeProgram& program, uint32 task, AI::StateTreeExitReason reason)
{
    AgentBinding& binding = *static_cast<AgentBinding*>(user);
    BoundTask bound = TaskOf<kMemory>(binding, program, task);
    if constexpr (kMemory != MemoryBind::None)
    {
        // The row keeps a copy of the memory struct: the next task of the step can take the same cells and zero them.
        // A class with no Exit gets the row too, which removes the rows of the instance that the exit ends.
        if (bound.Script != nullptr)
        {
            bound.Row.Reason = ToExitReason(reason);
            AiScriptTaskRows& rows = AddArgumentsAndGetRows(binding, bound);
            rows.AddExit(bound.Row, ScriptTaskMemoryOf(bound.Context.GetMemory()));
            return;
        }
    }
    if (bound.Definition.Exit != nullptr)
        bound.Definition.Exit(bound.Context, ToExitReason(reason));
}

bool TestCondition(void* user, uint16 condition)
{
    const AgentBinding& binding = *static_cast<const AgentBinding*>(user);
    return binding.Conditions[condition * binding.Stride] != 0;
}

void FillColumns(void* user, uint16, std::span<float32> columns)
{
    const AgentBinding& binding = *static_cast<const AgentBinding*>(user);
    for (size_t column = 0; column < columns.size(); ++column)
        columns[column] = binding.Columns[column * binding.Stride];
}

// The host functions of a step of a program with no task memory, of a step of a program with task memory, and of a
// stop or a reload (User is a ColdBinding there). User is set per agent.
constexpr AI::StateTreeHost kHost{nullptr,
                                  &EnterTask<MemoryBind::None>,
                                  &TickTask<MemoryBind::None>,
                                  &ExitTask<MemoryBind::None>,
                                  &TestCondition,
                                  &FillColumns};
constexpr AI::StateTreeHost kHostWithMemory{nullptr,
                                            &EnterTask<MemoryBind::Step>,
                                            &TickTask<MemoryBind::Step>,
                                            &ExitTask<MemoryBind::Step>,
                                            &TestCondition,
                                            &FillColumns};
constexpr AI::StateTreeHost kHostCold{nullptr,
                                      &EnterTask<MemoryBind::Cold>,
                                      &TickTask<MemoryBind::Cold>,
                                      &ExitTask<MemoryBind::Cold>,
                                      &TestCondition,
                                      &FillColumns};

void WritePathTrace(Components::AiPathTrace& trace, const Components::AiAgent& agent, uint16 program, uint32 tick,
                    AI::StateTreeTaskStatus result, const AI::StateTreeMove& move)
{
    AiPathTraceRecord record;
    record.Tick = tick;
    record.Program = program;
    record.Depth = agent.PathDepth;
    record.Result = result;
    record.States = agent.ActivePath;
    record.Move = move;
    trace.Records[trace.Count % Components::AiPathTrace::kCapacity] = record;
    ++trace.Count;
}

// The index of `type` in the program's events, or AI::kStateTreeNone when the program names no such event.
uint16 FindProgramEvent(const AiStateTreeProgram& program, uint16 type)
{
    const auto found = std::find(program.Events.begin(), program.Events.end(), type);
    return found != program.Events.end() ? static_cast<uint16>(found - program.Events.begin()) : AI::kStateTreeNone;
}

bool TargetsFirst(const std::pair<ECS::EntityHandle, uint32>& left, const std::pair<ECS::EntityHandle, uint32>& right)
{
    return left.first != right.first ? left.first < right.first : left.second < right.second;
}

// Entries of AiEventQueue::Delivery::ByTarget: a target and the index of its event in the delivery.
using TargetedEvents = std::span<const std::pair<ECS::EntityHandle, uint32>>;

// Past the index of every event of a delivery.
constexpr uint32 kNoDelivery = 0xFFFFFFFF;

// The delivery indices of the events addressed to `target`, from the list sorted by target.
TargetedEvents EventsOf(TargetedEvents byTarget, ECS::EntityHandle target)
{
    const auto first = std::lower_bound(byTarget.begin(), byTarget.end(), std::pair(target, 0u), &TargetsFirst);
    auto last = first;
    while (last != byTarget.end() && last->first == target)
        ++last;
    return {first, last};
}

// Logs that the first `depth` frames of `path` hold a state that the program does not have, so the interpreter
// exited no task of the path.
void ReportForeignPath(ECS::EntityHandle agent, uint16 programId, const AI::StateTreeState& path, uint8 depth,
                       size_t stateCount)
{
    uint16 foreign = AI::kStateTreeNone;
    for (uint8 frame = 0; frame < depth && foreign == AI::kStateTreeNone; ++frame)
    {
        if (path.Path[frame].State >= stateCount)
            foreign = path.Path[frame].State;
    }
    Logger::Log::Error("AiDecideSystem: the path of agent {} holds state {}, which state-tree program {:#x} does not "
                       "have ({} states), so no task of the path exits. Only the engine writes AiStateTree::State.",
                       agent.ToString(), foreign, programId, stateCount);
}

} // namespace

AiStateTreeDecider::AiStateTreeDecider(const AiRegistry& registry) : m_Registry(registry)
{
}

void AiStateTreeDecider::SetTaskArguments(AiTaskContext& context, const AiRegistry& registry,
                                          const AiStateTreeProgram& owner, uint32 task, uint16 kind)
{
    context.m_Arguments = registry.TaskArgumentsOf(owner, task, kind);
}

void AiStateTreeDecider::SetTaskMemory(AiTaskContext& context, std::span<uint32> memory)
{
    context.m_Memory = memory;
}

const AiScriptTask* AiStateTreeDecider::FindScriptTask(const AiRegistry& registry, uint16 task)
{
    return registry.FindScriptTask(task);
}

void AiStateTreeDecider::SetColdTaskMemory(AiTaskContext& context, std::span<uint32> memory, bool inAgentCells)
{
    context.m_Memory = memory;
    context.m_MemoryInCells = inAgentCells;
}

void AiStateTreeDecider::MirrorPath(const AI::StateTreeState& state, uint32 tick, Components::AiAgent& agent)
{
    agent.ActivePath.fill(Components::AiAgent::kNoState);
    for (uint8 depth = 0; depth < state.Depth; ++depth)
        agent.ActivePath[depth] = state.Path[depth].State;
    agent.PathDepth = state.Depth;
    agent.EnteredTick = state.Depth > 0 ? state.Path[state.Depth - 1].EnteredTick : tick;
    agent.ActiveScore = 0.0f;
}

bool AiStateTreeDecider::CanDecide(const AiStateTreeProgram& program, uint16 programId, size_t cellCount)
{
    const size_t slots = program.Program.GetCooldownSlotCount();
    const size_t memory = program.Program.GetTaskMemoryCellCount();
    const size_t entityEnd = program.GetEntityCellEnd();
    if (entityEnd + memory + slots <= cellCount)
        return true;
    const std::pair<uint16, size_t> key{programId, cellCount};
    if (std::find(m_ReportedCells.begin(), m_ReportedCells.end(), key) == m_ReportedCells.end())
    {
        m_ReportedCells.push_back(key);
        const std::string entities =
            entityEnd == 0 ? std::string()
                           : " and entity cells up to cell " + std::to_string(entityEnd - 1) +
                                 " in front of them ('entityCells' in the program file)";
        Logger::Log::Error("AiDecideSystem: state-tree program {} keeps {} cooldowns in the last cells of its agents, {} "
                           "cells of task memory in front of them{}, but an agent has {} cells, so its agents with {} "
                           "cells do not decide. Give them a larger cell class (AiCellsSmall, AiCellsMedium or "
                           "AiCellsLarge).",
                           programId, slots, memory, entities, cellCount, cellCount);
    }
    return false;
}

void AiStateTreeDecider::Decide(const ECS::World& world, const Batch& batch)
{
    const AiStateTreeProgram& program = *batch.Program;
    const size_t count = batch.Agents.size();
    m_Entities.resize(count);
    for (size_t index = 0; index < count; ++index)
        m_Entities[index] = batch.Agents[index].Entity;
    m_Conditions.resize(program.Conditions.size() * count);
    m_Columns.resize(program.Inputs.size() * count);
    for (size_t column = 0; column < program.Inputs.size(); ++column)
    {
        const uint16 input = program.Inputs[column];
        if (m_Registry.GetInputThreading(input) == AiCallThreading::CallingThread)
            m_Registry.ReadInput(input, world, m_Entities, std::span(m_Columns).subspan(column * count, count));
    }
    for (size_t condition = 0; condition < program.Conditions.size(); ++condition)
    {
        if (m_Registry.GetConditionThreading(program.Conditions[condition]) == AiCallThreading::CallingThread)
            m_Registry.TestCondition(program.Conditions[condition], world,
                                     ArgumentsOf(program, program.ConditionArguments[condition]), m_Entities,
                                     std::span(m_Conditions).subspan(condition * count, count));
    }
    CollectEvents(batch);
    // A program with no task of script code gives its jobs no rows to fill.
    Batch stepped = batch;
    if (!HasScriptTasks(program))
        stepped.ScriptRows = nullptr;
    const size_t chunkCount = (count + kAgentsPerJob - 1) / kAgentsPerJob;
    if (m_ChunkRows.size() < chunkCount)
        m_ChunkRows.resize(chunkCount);
    JobSystem::ParallelFor(world.GetJobSystem(), chunkCount,
                           [this, &world, &stepped](size_t chunk) { DecideChunk(world, stepped, chunk); });
    // After the join, in chunk order: the order of the rows does not depend on the jobs.
    if (stepped.ScriptRows == nullptr)
        return;
    for (FalseSharingPadded<AiScriptTaskRows>& rows : std::span(m_ChunkRows).first(chunkCount))
    {
        stepped.ScriptRows->Append(rows.Value);
        rows.Value.Clear();
    }
}

void AiStateTreeDecider::DecideChunk(const ECS::World& world, const Batch& batch, size_t chunk)
{
    const AiStateTreeProgram& program = *batch.Program;
    const size_t count = batch.Agents.size();
    const size_t chunkBegin = chunk * kAgentsPerJob;
    const size_t chunkEnd = std::min(chunkBegin + kAgentsPerJob, count);
    const size_t rowCount = chunkEnd - chunkBegin;
    const std::span<const ECS::EntityHandle> entities(m_Entities.data() + chunkBegin, rowCount);
    for (size_t condition = 0; condition < program.Conditions.size(); ++condition)
    {
        if (m_Registry.GetConditionThreading(program.Conditions[condition]) != AiCallThreading::JobThreads)
            continue;
        const std::span<uint8> out(m_Conditions.data() + condition * count + chunkBegin, rowCount);
        m_Registry.TestCondition(program.Conditions[condition], world,
                                 ArgumentsOf(program, program.ConditionArguments[condition]), entities, out);
    }
    for (size_t column = 0; column < program.Inputs.size(); ++column)
    {
        const uint16 input = program.Inputs[column];
        if (m_Registry.GetInputThreading(input) == AiCallThreading::JobThreads)
            m_Registry.ReadInput(input, world, entities, std::span(m_Columns).subspan(column * count + chunkBegin, rowCount));
    }

    AiScriptTaskRows* scriptRows = batch.ScriptRows != nullptr ? &m_ChunkRows[chunk].Value : nullptr;
    if (program.Program.GetTaskMemoryCellCount() > 0)
        StepAgents<true>(world, batch, chunkBegin, chunkEnd, scriptRows);
    else
        StepAgents<false>(world, batch, chunkBegin, chunkEnd, scriptRows);
}

template <bool kMemory>
void AiStateTreeDecider::StepAgents(const ECS::World& world, const Batch& batch, size_t chunkBegin, size_t chunkEnd,
                                    AiScriptTaskRows* scriptRows)
{
    using Binding = std::conditional_t<kMemory, MemoryBinding, AgentBinding>;
    const AiStateTreeProgram& program = *batch.Program;
    const size_t count = batch.Agents.size();
    const size_t memory = program.Program.GetTaskMemoryCellCount();
    const size_t slots = program.Program.GetCooldownSlotCount();
    const size_t engineCells = slots + memory;
    AI::StateTreeInterpreter interpreter;
    for (size_t index = chunkBegin; index < chunkEnd; ++index)
    {
        const AiDueAgent& due = batch.Agents[index];
        Components::AiAgent& agent = *due.Agent;
        Components::AiStateTree& tree = *due.Tree;
        AiDecisionRow& row = batch.Rows[index];
        row.Agent = due.Entity;
        // The game's cells come first, then the task memory; the program's cooldowns take the last cells.
        const std::span<uint32> taskCells = due.Cells.first(due.Cells.size() - engineCells);
        AiTaskContext context(world, due.Entity, batch.Tick, taskCells, row, m_Registry.GetCommandCount(), batch.Groups);
        context.m_Events = std::span(m_AgentEvents)
                               .subspan(m_EventOffsets[index], m_EventOffsets[index + 1] - m_EventOffsets[index]);
        const std::span<const uint16> events = std::span(m_AgentEventIndices)
                                                   .subspan(m_IndexOffsets[index],
                                                            m_IndexOffsets[index + 1] - m_IndexOffsets[index]);
        Binding binding{
            AgentBinding{m_Registry, program, context, m_Conditions.data() + index, m_Columns.data() + index, count}};
        if constexpr (kMemory)
        {
            binding.Memory = due.Cells.subspan(taskCells.size(), memory);
            if (scriptRows != nullptr)
            {
                binding.ScriptRows = scriptRows;
                binding.DecisionRow = batch.FirstRow + static_cast<uint32>(index);
            }
        }
        AI::StateTreeHost host = kMemory ? kHostWithMemory : kHost;
        host.User = static_cast<AgentBinding*>(&binding);

        interpreter.Bind(tree.State, due.Cells.last(slots), agent.DrawSeed, batch.Seed);
        if (agent.PathProgram != batch.ProgramId)
        {
            interpreter.Start(program.Program, host, batch.Tick);
            agent.PathProgram = batch.ProgramId;
        }
        interpreter.Step(program.Program, host, events, batch.Tick);

        MirrorPath(tree.State, batch.Tick, agent);
        agent.NextTick = NextDecisionTick(due, batch.Tick);
        tree.LastStepTick = batch.Tick;
        if (due.PathTrace != nullptr)
            WritePathTrace(*due.PathTrace, agent, batch.ProgramId, batch.Tick, tree.State.Result, interpreter.GetMove());
    }
}

bool AiStateTreeDecider::HasScriptTasks(const AiStateTreeProgram& program) const
{
    return std::any_of(program.Tasks.begin(), program.Tasks.end(),
                       [this](uint16 task) { return m_Registry.FindScriptTask(task) != nullptr; });
}

void AiStateTreeDecider::StopPath(const ECS::World& world, const AiDueAgent& due, uint16 programId, uint32 tick,
                                  const Output& output, const AiGroupStore* groups) const
{
    if (due.Tree == nullptr)
        return;
    if (const AiStateTreeProgram* program = m_Registry.FindStateTree(programId))
        StopWith(world, due, *program, programId, tick, output, groups);
    due.Tree->State.Depth = 0;
}

void AiStateTreeDecider::StopWith(const ECS::World& world, const AiDueAgent& due, const AiStateTreeProgram& program,
                                  uint16 programId, uint32 tick, const Output& output, const AiGroupStore* groups) const
{
    if (HoldsEngineCells(program, due.Cells.size()))
    {
        const AgentCells cells = SplitCells(due.Cells, program.Program);
        AiTaskContext context(world, due.Entity, tick, cells.Game, output.Row, m_Registry.GetCommandCount(), groups);
        ColdBinding binding{MemoryBinding{AgentBinding{m_Registry, program, context}}};
        binding.Memory = cells.Memory;
        binding.ScriptRows = &output.ScriptRows;
        binding.DecisionRow = output.RowIndex;
        AI::StateTreeHost host = kHostCold;
        host.User = static_cast<AgentBinding*>(&binding);
        // Stop draws no random value, so the draw keys are 0.
        AI::StateTreeInterpreter interpreter;
        interpreter.Bind(due.Tree->State, cells.Cooldowns, 0, 0);
        const uint8 depth = due.Tree->State.Depth;
        if (!interpreter.Stop(program.Program, host))
            ReportForeignPath(due.Entity, programId, due.Tree->State, depth, program.Program.GetStates().size());
    }
    due.Tree->State.Depth = 0;
}

void AiStateTreeDecider::RemapPath(const ECS::World& world, const AiDueAgent& due, const AiStateTreeProgram& oldProgram,
                                   const AiStateTreeProgram& newProgram, uint32 tick, const Output& output,
                                   const AiGroupStore* groups) const
{
    Components::AiAgent& agent = *due.Agent;
    const size_t oldSlots = oldProgram.Program.GetCooldownSlotCount();
    const size_t newSlots = newProgram.Program.GetCooldownSlotCount();
    if (!HoldsEngineCells(oldProgram, due.Cells.size()) || !HoldsEngineCells(newProgram, due.Cells.size()))
    {
        StopWith(world, due, oldProgram, due.Program, tick, output, groups);
        MirrorPath(due.Tree->State, tick, agent);
        agent.PathProgram = Components::AiAgent::kNoProgram;
        return;
    }
    // The reload is rare and runs on the main thread, so the conditions and inputs are read for one agent.
    const std::span<const ECS::EntityHandle> entity(&due.Entity, 1);
    std::vector<uint8> conditions(newProgram.Conditions.size());
    for (size_t condition = 0; condition < conditions.size(); ++condition)
    {
        if (m_Registry.HasCondition(newProgram.Conditions[condition]))
            m_Registry.TestCondition(newProgram.Conditions[condition], world,
                                     ArgumentsOf(newProgram, newProgram.ConditionArguments[condition]), entity,
                                     std::span(conditions).subspan(condition, 1));
    }
    std::vector<float32> columns(newProgram.Inputs.size());
    for (size_t column = 0; column < columns.size(); ++column)
    {
        if (m_Registry.HasInput(newProgram.Inputs[column]))
            m_Registry.ReadInput(newProgram.Inputs[column], world, entity, std::span(columns).subspan(column, 1));
    }

    const AgentCells oldCells = SplitCells(due.Cells, oldProgram.Program);
    const AgentCells newCells = SplitCells(due.Cells, newProgram.Program);
    AiTaskContext oldContext(world, due.Entity, tick, oldCells.Game, output.Row, m_Registry.GetCommandCount(), groups);
    AiTaskContext newContext(world, due.Entity, tick, newCells.Game, output.Row, m_Registry.GetCommandCount(), groups);
    ColdBinding binding{
        MemoryBinding{AgentBinding{m_Registry, newProgram, newContext, conditions.data(), columns.data(), 1}}};
    binding.OldProgram = &oldProgram;
    binding.OldContext = &oldContext;
    binding.ScriptRows = &output.ScriptRows;
    binding.DecisionRow = output.RowIndex;
    binding.Memory = newCells.Memory;
    binding.OldMemory = oldCells.Memory;
    AI::StateTreeHost host = kHostCold;
    host.User = static_cast<AgentBinding*>(&binding);
    // The exits write the old program's cooldown cells and Remap resets them, so both programs' cells are bound.
    const Components::AiClock* clock = world.GetSingleton<Components::AiClock>();
    AI::StateTreeInterpreter interpreter;
    interpreter.Bind(due.Tree->State, due.Cells.last(std::max(oldSlots, newSlots)), agent.DrawSeed,
                     clock != nullptr ? clock->Seed : 0);
    const uint8 depth = due.Tree->State.Depth;
    if (!interpreter.Remap(oldProgram.Program, newProgram.Program, host, tick))
        ReportForeignPath(due.Entity, due.Program, due.Tree->State, depth, oldProgram.Program.GetStates().size());
    MirrorPath(due.Tree->State, tick, agent);
}

void AiStateTreeDecider::PrepareEvents(std::span<const AiEventQueue::Delivery> deliveries)
{
    m_Deliveries = deliveries;
}

void AiStateTreeDecider::CollectSignals(const AiStateTreeProgram& program)
{
    m_SignalIndices.clear();
    m_SignalOffsets.assign(1, 0);
    const bool waitsForSignals = std::any_of(program.Events.begin(), program.Events.end(), &IsSignalType);
    for (const AiEventQueue::Delivery& delivery : m_Deliveries)
    {
        // A signal has no target, so the delivery's signals are its events of the empty handle.
        const TargetedEvents untargeted =
            waitsForSignals ? EventsOf(delivery.ByTarget, ECS::EntityHandle()) : TargetedEvents();
        for (const std::pair<ECS::EntityHandle, uint32>& entry : untargeted)
        {
            const uint16 type = delivery.Events[entry.second].Type;
            if (IsSignalType(type) && FindProgramEvent(program, type) != AI::kStateTreeNone)
                m_SignalIndices.push_back(entry.second);
        }
        m_SignalOffsets.push_back(static_cast<uint32>(m_SignalIndices.size()));
    }
}

void AiStateTreeDecider::CollectEvents(const Batch& batch)
{
    const AiStateTreeProgram& program = *batch.Program;
    m_AgentEvents.clear();
    m_AgentEventIndices.clear();
    m_EventOffsets.assign(1, 0);
    m_IndexOffsets.assign(1, 0);
    CollectSignals(program);
    for (const AiDueAgent& due : batch.Agents)
    {
        // The events posted at or after the agent's last step; an agent that has not stepped gets those of the
        // last cadence ticks.
        const uint32 cadence = std::max<uint32>(1, due.Agent->Cadence);
        const uint32 fromTick = due.Tree->LastStepTick != Components::AiStateTree::kNotStepped
                                    ? due.Tree->LastStepTick
                                    : batch.Tick - std::min(batch.Tick, cadence);
        for (size_t deliveryIndex = 0; deliveryIndex < m_Deliveries.size(); ++deliveryIndex)
        {
            const AiEventQueue::Delivery& delivery = m_Deliveries[deliveryIndex];
            if (delivery.Events.back().Tick < fromTick)
                continue;
            const auto own = EventsOf(delivery.ByTarget, due.Entity);
            const auto group = due.Agent->Group.IsValid() ? EventsOf(delivery.ByTarget, due.Agent->Group)
                                                         : TargetedEvents();
            const std::span<const uint32> signals(m_SignalIndices.data() + m_SignalOffsets[deliveryIndex],
                                                  m_SignalOffsets[deliveryIndex + 1] - m_SignalOffsets[deliveryIndex]);
            // The agent's events, its group's events and the signals that its program waits for, merged in delivery
            // order.
            auto left = own.begin();
            auto right = group.begin();
            auto signal = signals.begin();
            while (left != own.end() || right != group.end() || signal != signals.end())
            {
                const uint32 ownIndex = left != own.end() ? left->second : kNoDelivery;
                const uint32 groupIndex = right != group.end() ? right->second : kNoDelivery;
                const uint32 signalIndex = signal != signals.end() ? *signal : kNoDelivery;
                uint32 deliveryEvent = 0;
                if (signalIndex < ownIndex && signalIndex < groupIndex)
                    deliveryEvent = *signal++;
                else if (ownIndex < groupIndex)
                    deliveryEvent = (left++)->second;
                else
                    deliveryEvent = (right++)->second;
                const AiEvent& event = delivery.Events[deliveryEvent];
                if (event.Tick < fromTick)
                    continue;
                m_AgentEvents.push_back(event);
                const uint16 index = FindProgramEvent(program, event.Type);
                if (index != AI::kStateTreeNone)
                    m_AgentEventIndices.push_back(index);
            }
        }
        m_EventOffsets.push_back(static_cast<uint32>(m_AgentEvents.size()));
        m_IndexOffsets.push_back(static_cast<uint32>(m_AgentEventIndices.size()));
    }
}

} // namespace GameEngine::AIECS
