#pragma once

#include "AIECS/AiArguments.h"
#include "AIECS/AiCommand.h"
#include "AIECS/AiEvent.h"
#include "ECS/ECS.h"
#include "Types/Types.h"

#include <span>

namespace GameEngine::AI
{
class RecordStore;
}

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::AIECS
{

class AiGroupStore;
struct AiDecisionRow;

/// What a task sees when it runs: the world to read, its agent, the AI tick, and the place for
/// its orders. AiDecideSystem runs the tasks of many agents at once on job threads, so a task
/// only reads the world and changes nothing but its own agent; it acts through IssueCommand.
class AiTaskContext
{
public:
    /// GetFirstMemoryCell when the task has no memory in the agent's cells.
    static constexpr uint16 kNoCell = 0xFFFF;

    /// The world, read only: a task changes the world through IssueCommand.
    const ECS::World& GetWorld() const { return m_World; }
    /// The agent that runs the task.
    ECS::EntityHandle GetAgent() const { return m_Agent; }
    /// The current AI tick.
    uint32 GetTick() const { return m_Tick; }
    /// The game's cells of the agent (AiCellsSmall, AiCellsMedium or AiCellsLarge): the cells in front of the
    /// program's task memory and cooldowns; empty when it has none. The game's tasks share them.
    std::span<uint32> GetCells() const { return m_Cells; }
    /// The running task's own memory: AiTaskDefinition::MemoryCells cells, zero when the task enters, kept by a game
    /// save as numbers (an entity here is not remapped). Empty for a task with no memory and in an option set. After a
    /// build changes the count, Exit gets zeroed cells of the new count apart from the agent's; writes are dropped.
    std::span<uint32> GetMemory() const { return m_Memory; }
    /// The index of GetMemory's first cell in the agent's cells, for AiCommand::Argument: a command function on the main
    /// thread reads the memory with FindTaskMemory. kNoCell when GetMemory is empty or is not in the agent's cells (an
    /// Exit after a build changed the count).
    uint16 GetFirstMemoryCell() const;
    /// The values of the running task's arguments (AiTaskDefinition::Arguments), from the program file or the
    /// defaults. An option of an option set gives the defaults.
    AiArguments GetArguments() const { return m_Arguments; }
    /// The memory records of the group entity, or null when the entity has no AiGroup or the group
    /// had no AI tick yet. Takes no lock: the knowledge does not change while the tasks run.
    const AI::RecordStore* FindGroupRecords(ECS::EntityHandle group) const;

    /// Queues an order for AiApplySystem.
    /// @return false when this decision already holds 4 orders, or when AiCommand::Type is not a
    ///         registered command (an error names the type); the order is dropped.
    bool IssueCommand(const AiCommand& command);
    /// Posts an event from the agent: AiEvent::Source is the agent and AiEvent::Tick the current AI tick.
    /// AiApplySystem posts it in entity order; each addressed agent gets it at its next step.
    /// @return false when this decision already posted 4 events, or the type is a signal's number (a task does not
    ///         send a signal); the event is dropped.
    bool PostEvent(AiEvent event);
    /// The events posted since the agent's last step, in delivery order. Empty for a utility program.
    std::span<const AiEvent> GetEvents() const { return m_Events; }

private:
    friend class AiDecideSystem;
    friend class AiStateTreeDecider;

    // `commandCount` is the number of commands in the registry; `groups` is the world's group
    // knowledge, or null when the world has none.
    AiTaskContext(const ECS::World& world, ECS::EntityHandle agent, uint32 tick, std::span<uint32> cells,
                  AiDecisionRow& row, size_t commandCount, const AiGroupStore* groups);

    const ECS::World& m_World;
    const AiGroupStore* m_Groups = nullptr;
    AiDecisionRow& m_Row;
    // A prefix of the agent's cells: its first cell is the agent's cell 0.
    std::span<uint32> m_Cells;
    // The state-tree decider sets it before each call of a task function of a program with task memory.
    std::span<uint32> m_Memory;
    std::span<const AiEvent> m_Events;
    // The deciders set it before each call of a task function.
    AiArguments m_Arguments;
    ECS::EntityHandle m_Agent;
    size_t m_CommandCount = 0;
    uint32 m_Tick = 0;
    // False while m_Memory holds spare cells that are not the agent's (a stop or a reload after a build changed a
    // task's count); only that path writes it.
    bool m_MemoryInCells = true;
};

} // namespace GameEngine::AIECS
