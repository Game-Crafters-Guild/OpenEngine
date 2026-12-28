#pragma once

// An agent with no order (idle or arrived) on a mesh surface that makes way for an agent that stands at it in the
// crowd, and walks back to its place: the rule of NavigationMakeWayRule.h, with places off the walker's route in the
// place of cells. Private to PathfindingECS; NavigationMovementSystem calls these.

#include "Types/Types.h"

namespace GameEngine::ECS
{
class World;
} // namespace GameEngine::ECS

namespace GameEngine::Pathfinding
{
class CrowdManager;
class NavigationWorld;
} // namespace GameEngine::Pathfinding

namespace GameEngine::Components
{
struct NavigationAgentState;
} // namespace GameEngine::Components

namespace GameEngine::PathfindingECS
{

// The standing walkers that look for an agent in their way in one step, each with at most one search for a place
// aside, earliest retry time first; the others keep their turn. Each step serves one walker at least: 128 walkers
// that stand at different agents decide in 16 steps, and walkers that stand at one agent take a few steps more.
inline constexpr int32 kMeshDecisionsPerStep = 8;

// True when an agent with no order makes way, walks back or turns back at its place: on a mesh surface the crowd
// moves it then (MakeWayFor set, or stage ToHome or AtHome).
bool MakesWayInCrowd(const Components::NavigationAgentState& state);

// True when the agent's crowd agent stands: for kBlockedRetrySeconds it came no nearer its target, and its retry
// period (BlockedRetryTime) is over. ResolveMeshMakeWay then looks for an agent with no order in its way.
bool StandsInCrowd(const Pathfinding::CrowdManager& crowd, const Components::NavigationAgentState& state,
                   float32 currentTime);

// After a step in which a crowd agent stands or an agent makes way in a crowd: the agent with no order nearest in the
// way of a standing agent steps off its route and walks back once it has gone by; one that holds its place or finds
// no place makes it wait (WaitFor). Records are in agent id order; each agent decides once a retry period.
void ResolveMeshMakeWay(ECS::World& world, Pathfinding::NavigationWorld& navWorld, float32 currentTime);

} // namespace GameEngine::PathfindingECS
