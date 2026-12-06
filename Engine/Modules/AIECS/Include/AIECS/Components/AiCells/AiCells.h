#pragma once

#include "ECS/ECS.h"
#include "Types/Types.h"

#include <cassert>
#include <span>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::AIECS
{

/// The `count` cells from `firstCell` in the agent's AiCellsSmall, AiCellsMedium or AiCellsLarge, on the main thread:
/// for a command function, the AiTaskContext::GetFirstMemoryCell of the function's own task; for the batch of the tasks
/// of script code, the first cell of a row's use. It checks the range only, not whose cells they are: empty for
/// kNoCell, an agent with no cells, or a range past its cells.
std::span<uint32> FindTaskMemory(ECS::World& world, ECS::EntityHandle agent, int32 firstCell, uint16 count);

/// Writes `entity` into two cells that follow each other: the handle's index into cell `first`, and its
/// version into cell `first + 1`. Works on the cells of each cell class (AiCellsSmall, AiCellsMedium,
/// AiCellsLarge). Both cells must be in `cells`.
inline void WriteEntityCells(std::span<uint32> cells, uint16 first, ECS::EntityHandle entity)
{
    assert(first + 1u < cells.size() && "WriteEntityCells: an entity takes two cells");
    cells[first] = entity.Index;
    cells[first + 1u] = entity.Version;
}

/// The entity that WriteEntityCells wrote into the two cells from `first`. An invalid handle when the
/// cells hold a pair that no handle can hold. Both cells must be in `cells`.
inline ECS::EntityHandle ReadEntityCells(std::span<const uint32> cells, uint16 first)
{
    assert(first + 1u < cells.size() && "ReadEntityCells: an entity takes two cells");
    const uint32 index = cells[first];
    const uint32 version = cells[first + 1u];
    if (version > ECS::kMaxEntityVersion)
        return {};
    return ECS::EntityHandle(index, version);
}

} // namespace GameEngine::AIECS
