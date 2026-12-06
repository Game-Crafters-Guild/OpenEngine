#pragma once

#include "AIECS/AiArguments.h"
#include "AiDecisionRow.h"
#include "AiDueAgent.h"
#include "AiScriptTask/AiScriptTaskRows.h"
#include "ECS/ECS.h"
#include "Events/AiEventQueue.h"
#include "Types/FalseSharing.h"
#include "Types/Types.h"

#include <span>
#include <utility>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::AI
{
struct StateTreeState;
}

namespace GameEngine::Components
{
struct AiAgent;
}

namespace GameEngine::AIECS
{

class AiGroupStore;
class AiRegistry;
class AiTaskContext;
struct AiScriptTask;
struct AiStateTreeProgram;

/// Steps the state trees of the due agents of one state-tree program, in jobs; each agent writes only its own
/// components and row. A task of script code gets a row for each call that it is owed, in place of the call
/// (AiScriptTaskBatch runs the rows).
class AiStateTreeDecider
{
public:
    /// One program's due agents and their rows, in the same order.
    struct Batch
    {
        const AiStateTreeProgram* Program = nullptr;
        uint16 ProgramId = 0;
        uint32 Tick = 0;
        uint64 Seed = 0;
        std::span<const AiDueAgent> Agents;
        std::span<AiDecisionRow> Rows;
        /// The world's group knowledge, or null when the world has none.
        const AiGroupStore* Groups = nullptr;
        /// The index of Rows[0] in the AI tick's decision rows.
        uint32 FirstRow = 0;
        /// The rows of the AI tick for the tasks of script code; Decide appends the rows of its chunks after the join.
        AiScriptTaskRows* ScriptRows = nullptr;
    };

    explicit AiStateTreeDecider(const AiRegistry& registry);

    /// Sets the arguments that the next call of task `task` of `owner` through `context` reads: the program's values,
    /// or the registration's defaults when `owner` was compiled for other arguments. The host functions call it.
    static void SetTaskArguments(AiTaskContext& context, const AiRegistry& registry, const AiStateTreeProgram& owner,
                                 uint32 task, uint16 kind);
    /// Sets the memory that the next task call through `context` reads: the task's own range of the agent's cells.
    /// The host functions call it.
    static void SetTaskMemory(AiTaskContext& context, std::span<uint32> memory);
    /// The functions of the task `task` of `registry` when loaded script code provides it, else null. The host
    /// functions call it.
    static const AiScriptTask* FindScriptTask(const AiRegistry& registry, uint16 task);
    /// SetTaskMemory for a stop or a reload, where `memory` can be spare cells that are not the agent's
    /// (`inAgentCells` false). The host functions of that path call it.
    static void SetColdTaskMemory(AiTaskContext& context, std::span<uint32> memory, bool inAgentCells);

    /// Copies the tree's path into the agent: AiAgent::ActivePath, PathDepth and the tick the deepest state was
    /// entered, or `tick` when the path is empty.
    static void MirrorPath(const AI::StateTreeState& state, uint32 tick, Components::AiAgent& agent);

    /// True when the `cellCount` cells of an agent of the program hold the program's entity cells in front of its task
    /// memory and its cooldown cells. Else logs one error for each program and cell count, with the fix.
    bool CanDecide(const AiStateTreeProgram& program, uint16 programId, size_t cellCount);
    /// Sets the event deliveries for the batches of Decide. Call once per AI tick, before the first Decide;
    /// `deliveries` must stay unchanged until the last Decide of the tick.
    void PrepareEvents(std::span<const AiEventQueue::Delivery> deliveries);
    /// Steps each agent of the batch once, with its own and its group's events and the signals its program waits for.
    /// First starts the tree of an agent whose AiAgent::PathProgram is not the batch's program; AiDecideSystem exits
    /// the path of that other program before.
    void Decide(const ECS::World& world, const Batch& batch);
    /// Where the tasks of one agent's step put what they give: its decision row, the index of that row in the AI tick's
    /// decision rows, and the rows for the tasks of script code.
    struct Output
    {
        AiDecisionRow& Row;
        uint32 RowIndex = 0;
        AiScriptTaskRows& ScriptRows;
    };

    /// Exits the agent's path with the tasks of `programId`, the state-tree program the path belongs to, and
    /// empties the path. The tasks get the game's cells and the task memory of that program. Writes no cooldown.
    /// Exits no task when a state of the path is not a state of that program, or when the cells cannot hold its task
    /// memory and cooldowns.
    void StopPath(const ECS::World& world, const AiDueAgent& due, uint16 programId, uint32 tick, const Output& output,
                  const AiGroupStore* groups) const;
    /// Moves the agent's path from `oldProgram` to `newProgram`, the reloaded program under the same id
    /// (StateTreeInterpreter::Remap); `due.Program` is the id. The tasks of each program get the game's cells and the
    /// task memory of that program. Runs on the main thread: the new program's conditions and inputs are read for
    /// this agent.
    /// When the cells cannot hold the task memory and cooldown cells of either program, exits the path and starts no
    /// tree.
    void RemapPath(const ECS::World& world, const AiDueAgent& due, const AiStateTreeProgram& oldProgram,
                   const AiStateTreeProgram& newProgram, uint32 tick, const Output& output,
                   const AiGroupStore* groups) const;

private:
    // Exits the path with the tasks of `program`, whose id is `programId`, and empties it. Writes no cooldown.
    void StopWith(const ECS::World& world, const AiDueAgent& due, const AiStateTreeProgram& program, uint16 programId,
                  uint32 tick, const Output& output, const AiGroupStore* groups) const;
    // True when a task of the program is a task of script code, so that its steps write rows.
    bool HasScriptTasks(const AiStateTreeProgram& program) const;
    // Fills the batch's event lists: for each agent, its events and their indices in the program's events.
    void CollectEvents(const Batch& batch);
    // Fills m_SignalIndices with the signals of each delivery that `program` waits for; empty lists when it waits for
    // none.
    void CollectSignals(const AiStateTreeProgram& program);
    // Runs on a job: fills the condition and input columns of chunk `chunk`, and steps its agents.
    void DecideChunk(const ECS::World& world, const Batch& batch, size_t chunk);
    // Steps the chunk's agents; the rows of their tasks of script code go to `scriptRows`, null for a program with
    // none. kMemory is true when the batch's program has task memory.
    template <bool kMemory>
    void StepAgents(const ECS::World& world, const Batch& batch, size_t chunkBegin, size_t chunkEnd,
                    AiScriptTaskRows* scriptRows);

    const AiRegistry& m_Registry;
    std::vector<ECS::EntityHandle> m_Entities;
    // Condition c of agent r is m_Conditions[c * count + r]; input column c is m_Columns[c * count + r].
    std::vector<uint8> m_Conditions;
    std::vector<float32> m_Columns;
    // Program id and cell count of each error for cells that cannot hold the entity and cooldown cells.
    std::vector<std::pair<uint16, size_t>> m_ReportedCells;
    std::span<const AiEventQueue::Delivery> m_Deliveries;
    // Agent r of the batch gets m_AgentEvents[m_EventOffsets[r] .. m_EventOffsets[r + 1]), and the program event
    // indices m_AgentEventIndices[m_IndexOffsets[r] .. m_IndexOffsets[r + 1]).
    std::vector<AiEvent> m_AgentEvents;
    std::vector<uint32> m_EventOffsets;
    std::vector<uint16> m_AgentEventIndices;
    std::vector<uint32> m_IndexOffsets;
    // The batch's signals: delivery d holds the events m_SignalIndices[m_SignalOffsets[d] .. m_SignalOffsets[d + 1]),
    // in delivery order.
    std::vector<uint32> m_SignalIndices;
    std::vector<uint32> m_SignalOffsets;
    // The rows of the tasks of script code of each chunk: only that chunk's job writes them, each on lines of its own.
    // Kept across AI ticks, so a warm list asks for no memory.
    std::vector<FalseSharingPadded<AiScriptTaskRows>> m_ChunkRows;
};

} // namespace GameEngine::AIECS
