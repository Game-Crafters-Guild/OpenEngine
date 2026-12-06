#pragma once

#include "ECS/ECS.h"
#include "Types/Types.h"

#include <cstddef>
#include <span>

namespace GameEngine::Components
{
struct AiAgent;
struct AiCellsLarge;
struct AiCellsMedium;
struct AiCellsSmall;
struct AiPathTrace;
struct AiStateTree;
struct AiTrace;
}

namespace GameEngine::AIECS
{

struct AiProgram;

/// An agent that decides in this AI tick, with the components AiDecideSystem writes for it. Tree and
/// PathTrace are set only for a state-tree program; the traces are null when the agent has none.
struct AiDueAgent
{
    Components::AiAgent* Agent = nullptr;
    Components::AiStateTree* Tree = nullptr;
    std::span<uint32> Cells;
    Components::AiTrace* Trace = nullptr;
    Components::AiPathTrace* PathTrace = nullptr;
    ECS::EntityHandle Entity;
    uint16 Program = 0;
    /// The AiGroup::TickKey of the agent's group when the agent decides with it, else 0.
    uint32 GroupTickKey = 0;
};

/// The AI tick of the agent's next decision after its decision on `tick`: `tick` plus the cadence, or, with a
/// GroupTickKey, the first later tick of the group.
uint32 NextDecisionTick(const AiDueAgent& due, uint32 tick);
/// The values of the agent's cells component; empty when it has none.
std::span<uint32> SelectCells(Components::AiCellsSmall* small, Components::AiCellsMedium* medium,
                              Components::AiCellsLarge* large);
/// True when the program has no cooldown or `cellCount` cells hold one cooldown cell per option.
bool CellsHoldCooldowns(const AiProgram& program, size_t cellCount);

} // namespace GameEngine::AIECS
