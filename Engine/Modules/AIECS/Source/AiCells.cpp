#include "AIECS/Components/AiCells/AiCells.h"

#include "AIECS/Components/AiCells/AiCellsLarge.h"
#include "AIECS/Components/AiCells/AiCellsMedium.h"
#include "AIECS/Components/AiCells/AiCellsSmall.h"
#include "AiDueAgent.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"

namespace GameEngine::AIECS
{

std::span<uint32> FindTaskMemory(ECS::World& world, ECS::EntityHandle agent, int32 firstCell, uint16 count)
{
    const std::span<uint32> cells = SelectCells(world.GetComponentForWrite<Components::AiCellsSmall>(agent),
                                                world.GetComponentForWrite<Components::AiCellsMedium>(agent),
                                                world.GetComponentForWrite<Components::AiCellsLarge>(agent));
    if (firstCell < 0 || static_cast<size_t>(firstCell) + count > cells.size())
        return {};
    return cells.subspan(static_cast<size_t>(firstCell), count);
}

} // namespace GameEngine::AIECS
