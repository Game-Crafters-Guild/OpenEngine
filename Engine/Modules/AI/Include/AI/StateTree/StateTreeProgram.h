#pragma once

#include "AI/OptionSet.h"
#include "AI/StateTree/StateTreeTypes.h"
#include "Types/Types.h"

#include <span>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::AI
{

struct StateTreeCompileError;
struct StateTreeDefinition;

/// A compiled state tree: flat arrays that the interpreter reads by index. State 0 is the root, and
/// the children of a state are contiguous. Immutable after Compile; any number of agents and threads
/// may read one program at once.
/// Task memory: each agent keeps GetTaskMemoryCellCount() cells directly in front of its cooldown cells, which are
/// its last cells. Each use of a task with memory has its own range in them. Two states that are never active
/// together (neither is an ancestor of the other) share their ranges.
class StateTreeProgram
{
public:
    /// The deepest active path: the root and seven levels below it.
    static constexpr uint8 kMaxDepth = 8;
    /// The most tasks one state can have.
    static constexpr uint16 kMaxTasksPerState = 32;

    struct State
    {
        uint32 StableId = 0;
        uint16 Parent = kStateTreeNone;
        uint16 FirstChild = 0;
        uint16 ChildCount = 0;
        uint16 EnterCondition = kStateTreeNone;
        uint16 FirstTask = 0;
        uint16 TaskCount = 0;
        uint16 FirstTransition = 0;
        uint16 TransitionCount = 0;
        uint16 FirstModifier = 0;
        uint16 ModifierCount = 0;
        /// The index in GetUtilitySets of a Utility state.
        uint16 UtilitySet = kStateTreeNone;
        /// The interpreter's cooldown slot of a state with a Cooldown modifier.
        uint16 CooldownSlot = kStateTreeNone;
        uint8 Depth = 0;
        StateTreePolicy Policy = StateTreePolicy::First;
        StateTreeJoin Join = StateTreeJoin::Sequence;
        float32 Weight = 1.0f;
    };

    struct Task
    {
        uint16 Kind = 0;
        uint16 State = 0;
        /// The host's id of the task (StateTreeDefinition::TaskKind::Id).
        uint16 Id = 0;
        /// The first cell of the use's memory in the agent's task memory, and the cell count of its kind.
        uint16 MemoryOffset = 0;
        uint16 MemoryCells = 0;
    };

    struct Transition
    {
        StateTreeTrigger Trigger = StateTreeTrigger::Condition;
        StateTreeCompletion On = StateTreeCompletion::Any;
        uint16 Condition = kStateTreeNone;
        uint16 Target = 0;
        uint16 Event = kStateTreeNone;
        uint32 TimeoutTicks = 0;
    };

    /// The options that score the children of a Utility state, and the column count they read.
    struct UtilitySet
    {
        OptionSet Options;
        uint16 ColumnCount = 0;
    };

    /// Compiles `definition` into `out`. Refused, with the state, the item and the fix in `outError`: no states; more
    /// than 65534 states, tasks, transitions or modifiers in total; a repeated id; no root or two roots; a
    /// parent or transition target not in the list; a state not under the root; a path deeper than kMaxDepth;
    /// more than kMaxTasksPerState tasks; a Condition transition or AbortIf with no condition; an Event
    /// transition with no event; a negative weight; a Utility state whose option count is not its child count;
    /// task memory on one path of more than 65535 cells.
    static bool Compile(const StateTreeDefinition& definition, StateTreeProgram& out, StateTreeCompileError& outError);

    std::span<const State> GetStates() const { return m_States; }
    std::span<const Task> GetTasks() const { return m_Tasks; }
    std::span<const Transition> GetTransitions() const { return m_Transitions; }
    std::span<const StateTreeModifier> GetModifiers() const { return m_Modifiers; }
    std::span<const UtilitySet> GetUtilitySets() const { return m_UtilitySets; }
    uint16 GetCooldownSlotCount() const { return m_CooldownSlotCount; }
    /// The cells of task memory that each agent keeps: the most that the uses of one path from the root take.
    uint16 GetTaskMemoryCellCount() const { return m_TaskMemoryCellCount; }
    /// The first cell of the memory of task `task`, counted back from the end of the agent's cells. Two programs
    /// place a use's memory in the same cells when this and the cell count are equal.
    uint32 GetTaskMemoryFromEnd(uint32 task) const
    {
        return uint32{m_CooldownSlotCount} + m_TaskMemoryCellCount - m_Tasks[task].MemoryOffset;
    }

    /// The index of the state with the stable id `stableId`, or kStateTreeNone.
    uint16 FindState(uint32 stableId) const;
    /// The more runs of state `state` after it succeeds: the count of its first Repeat modifier, or 0.
    uint16 GetRepeatCount(uint16 state) const;
    /// Bit i is set for each task i of state `state`.
    uint32 GetAllTasksMask(uint16 state) const;

private:
    std::vector<State> m_States;
    std::vector<Task> m_Tasks;
    std::vector<Transition> m_Transitions;
    std::vector<StateTreeModifier> m_Modifiers;
    std::vector<UtilitySet> m_UtilitySets;
    // (stable id, state index), sorted by id.
    std::vector<std::pair<uint32, uint16>> m_StatesById;
    uint16 m_CooldownSlotCount = 0;
    uint16 m_TaskMemoryCellCount = 0;
};

} // namespace GameEngine::AI
