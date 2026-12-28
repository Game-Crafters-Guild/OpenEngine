#pragma once

// The grid cells that an agent's body holds on its map, and the id it holds them under. Private to
// PathfindingECS.

#include "ECS/ECS.h"
#include "Types/Types.h"

namespace GameEngine::Components
{
struct NavigationAgent;
struct NavigationAgentState;
} // namespace GameEngine::Components

namespace GameEngine::Mathematics
{
struct WorldPosition;
} // namespace GameEngine::Mathematics

namespace GameEngine::PathfindingECS
{

// The id under which the agent stamps grid cells and that the make-way pass names it by: its entity's
// slot index plus 1. It is unique among the live entities of a world and never 0, which is a free cell.
// A destroyed agent's slot, and so its id, can go to a later entity of the same world.
constexpr uint32 NavigationAgentId(ECS::EntityHandle entity)
{
    return entity.Index + 1;
}
static_assert(NavigationAgentId(ECS::EntityHandle{0, 1}) == 1u, "the agent in slot 0 has an id other than 0");

// Drops every GridMap cell the agent holds on its map. No-op if it holds
// none, the nav service is gone, or its map is not a grid.
void ClearNavigationAgentReservations(Components::NavigationAgentState& state);

// Drops the cells that the agent of `entity` holds, as ClearNavigationAgentReservations does. When the state
// records cells under another id (the bytes of a copied agent), it forgets them and clears nothing: they are the
// source agent's cells.
void ClearOwnNavigationAgentReservations(ECS::EntityHandle entity, Components::NavigationAgentState& state);

// Clears every grid cell that the agent holds, then stamps the cells of its footprint around the cell
// it stands in, under the id of `entity`. An agent whose GridBody is NoCells stamps no cell.
void StampNavigationAgentOccupancy(ECS::EntityHandle entity, const Components::NavigationAgent& agent,
                                   Components::NavigationAgentState& state,
                                   const Mathematics::WorldPosition& position, float32 currentTime);

} // namespace GameEngine::PathfindingECS
