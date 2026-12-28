#pragma once

// Grid agents that refuse each other's cells: which one makes way, which wait and which solve again.
// Private to PathfindingECS; NavigationMovementSystem calls both functions.

#include "Types/Types.h"

namespace GameEngine::ECS
{
class World;
struct EntityHandle;
} // namespace GameEngine::ECS

namespace GameEngine::Mathematics
{
struct WorldPosition;
} // namespace GameEngine::Mathematics

namespace GameEngine::Pathfinding
{
class NavigationWorld;
} // namespace GameEngine::Pathfinding

namespace GameEngine::Components
{
struct NavigationAgent;
struct NavigationAgentState;
} // namespace GameEngine::Components

namespace GameEngine::PathfindingECS
{

// Moves an agent that makes way (MakeWayFor set) or walks back (stage ToHome) one step toward the center of cell
// MakeWayLeg, or holds it there, and stamps its body. It stands while the next cell holds another body, and sets
// BlockedBy to it. It keeps its path, its destination and its Status. `entity` is the agent's entity.
void StepAside(ECS::EntityHandle entity, const Components::NavigationAgent& agent,
               Components::NavigationAgentState& state, Pathfinding::NavigationWorld& navWorld, float32 deltaTime,
               float32 currentTime);

// Turns an agent with no order that stands back on its home cell's center (stage AtHome) toward MakeWayHomeYaw;
// once it faces it, the agent has no home. False for any other agent, which turns toward its velocity.
bool TurnAtHome(const Components::NavigationAgent& agent, Components::NavigationAgentState& state, float32 deltaTime);

// One step at the agent's speed toward `center`, the center of the cell it stands in; true once it stands on it.
// The walk stays in that cell, so it tests no other body. The first leg of a make-way and a hold (WaitFor) share it.
bool StepToOwnCellCenter(const Components::NavigationAgent& agent, Components::NavigationAgentState& state,
                         const Mathematics::WorldPosition& center, float32 deltaTime);

// True when a blocked agent may solve its path again now: the first time at once, then at most once a
// kBlockedRetrySeconds (it sets BlockedRetryTime). A body on the route and a refusal share this period.
bool TakeBlockedRetry(Components::NavigationAgentState& state, float32 currentTime);

// True while an agent waits for `holder`, a body with a destination in the agent's destination cell, to
// leave: Pathfinding::kDestinationHolderWaitSeconds from the first refusal by that holder in this order, or until
// one period after the holder's make-way ends (ResolveRefusals). False after that: the agent stops one cell short.
bool WaitForDestinationHolder(Components::NavigationAgentState& state, uint32 holder, float32 currentTime);

// Runs after a step in which an agent was refused (BlockedBy, which it clears) or makes way, and decides from
// records sorted by agent id, independent of the movement's visit order, which agents make way, wait, hold
// (WaitFor) or solve again. A new hold takes its first step of `deltaTime` in this pass.
void ResolveRefusals(ECS::World& world, Pathfinding::NavigationWorld& navWorld, float32 deltaTime, float32 currentTime);

} // namespace GameEngine::PathfindingECS
