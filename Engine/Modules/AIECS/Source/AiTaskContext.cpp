#include "AIECS/AiTaskContext.h"

#include "AIECS/Components/AiGroup.h"
#include "AiDecisionRow.h"
#include "AiGroup/AiGroupStore.h"
#include "ECS/Entity.h"

namespace GameEngine::AIECS
{

AiTaskContext::AiTaskContext(const ECS::World& world, ECS::EntityHandle agent, uint32 tick, std::span<uint32> cells,
                             AiDecisionRow& row, size_t commandCount, const AiGroupStore* groups)
    : m_World(world), m_Groups(groups), m_Row(row), m_Cells(cells), m_Agent(agent), m_CommandCount(commandCount),
      m_Tick(tick)
{
}

uint16 AiTaskContext::GetFirstMemoryCell() const
{
    if (m_Memory.empty() || !m_MemoryInCells)
        return kNoCell;
    // Both spans view the agent's one array of cells, and m_Cells starts at its first cell.
    return static_cast<uint16>(m_Memory.data() - m_Cells.data());
}

const AI::RecordStore* AiTaskContext::FindGroupRecords(ECS::EntityHandle group) const
{
    if (m_Groups == nullptr)
        return nullptr;
    const Components::AiGroup* component = m_World.GetComponent<Components::AiGroup>(group);
    const AiGroupStore::Group* found = component != nullptr ? m_Groups->Find(group, component->Knowledge) : nullptr;
    return found != nullptr ? &found->Records : nullptr;
}

bool AiTaskContext::IssueCommand(const AiCommand& command)
{
    return m_Row.AddCommand(command, m_CommandCount);
}

bool AiTaskContext::PostEvent(AiEvent event)
{
    event.Source = m_Agent;
    event.Tick = m_Tick;
    return m_Row.AddEvent(event);
}

} // namespace GameEngine::AIECS
