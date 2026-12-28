#pragma once

// The place of a mesh agent in the crowd of its map: it joins, steers toward its goal and leaves. Private to
// PathfindingECS; NavigationMovementSystem calls these.

#include "ECS/Entity.h"
#include "Mathematics/WorldPosition.h"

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
struct NavigationAgent;
struct NavigationAgentState;
} // namespace GameEngine::Components

namespace GameEngine::PathfindingECS
{

class NavigationPassiveMembers;

// The crowd that holds the agent's crowd agent, or null when the agent holds none, that crowd's map
// is gone or the crowd is shut down or started again. A stale handle names a slot that another agent
// may now hold.
Pathfinding::CrowdManager* HeldCrowd(Pathfinding::NavigationWorld& navWorld,
                                     const Components::NavigationAgentState& state);

// True when the agent's last path reached its destination, or the reachable point nearest it.
bool ReachedPathEnd(const Components::NavigationAgentState& state);

// True when one more agent can join `crowd`. A full crowd holds only agents: an agent outside it has no place in it.
bool CrowdTakesAgent(const Pathfinding::CrowdManager& crowd);

// Puts a mesh agent at `position` into the crowd of its own map: an agent on another map than its crowd agent's,
// or whose map is gone, leaves that crowd first. The crowd steers toward the agent's goal (CrowdGoalOf) once
// BindNavigationAgents has checked the destination (moved it onto the ground, or refused it).
void UpdateCrowdMembership(Pathfinding::NavigationWorld& navWorld, NavigationPassiveMembers& passiveMembers,
                           ECS::EntityHandle entity, const Components::NavigationAgent& agent,
                           Components::NavigationAgentState& state, const Mathematics::WorldPosition& position);

// Takes each agent that takes no part out of its crowd and off its grid cells: one that is off (itself, a parent or its
// NavigationAgent), and one whose NavigationAgent was removed. No query of a step finds it, so the crowd would walk it on,
// and the others would go around it. It stands still: it can still be drawn, and its Velocity can drive an animation. It
// keeps its order and walks on from its own place when it takes part again. The other agents are not visited. Call it
// before the crowds step.
void ReleaseAgentsThatTakeNoPart(ECS::World& world, Pathfinding::NavigationWorld& navWorld);

} // namespace GameEngine::PathfindingECS
