#pragma once

// An agent's request between Navigation::SetDestination and the solve: which surface the agent walks,
// what holds its request back, the log line each reason gets once, and when a timed replan comes.

#include "ECS/ECS.h"
#include "Pathfinding/PathfindingTypes.h"
#include "PathfindingECS/NavigationScriptApi.h"
#include "Types/Fnv1a.h"

namespace GameEngine::ECS
{
class World;
} // namespace GameEngine::ECS

namespace GameEngine::Pathfinding
{
class INavigationMap;
} // namespace GameEngine::Pathfinding

namespace GameEngine::Components
{
struct NavigationAgent;
struct NavigationAgentState;
struct NavigationSurface;
} // namespace GameEngine::Components

namespace GameEngine::PathfindingECS
{

// Binds every agent to the map of its surface for this update (NavigationAgentState's map handle),
// resolving each surface entity once. Holds an order back,
// Pending with its reason, while its agent has no surface, has a dynamic physics body, or its
// surface's map holds no completed bake; an agent on a surface that bakes again keeps its path. Once
// the map holds a bake, a destination SetDestination left unchecked is moved onto the walkable
// ground, or refused with DestinationOffSurface. Main thread, while no path solve runs.
void BindNavigationAgents(ECS::World& world);

// True for the reasons BindNavigationAgents holds a request back for: the request is not solved
// while its Reason is one of them.
bool HoldsRequestBack(Navigation::StatusReason reason);

// The reason a solve that came back Failed failed: the agent or the destination is too far from the
// map's walkable ground, else nothing connects them.
Navigation::StatusReason ClassifyFailedSolve(const Pathfinding::INavigationMap& map,
                                              const Pathfinding::PathRequest& request);

// The path request of the agent on `entity` from `start` to `end`: its own cells cost nothing, and the
// stamps live at `currentTime` (navigation seconds) cost what they cost.
Pathfinding::PathRequest BuildPathRequest(ECS::EntityHandle entity, const Components::NavigationAgent& agent,
                                          const Mathematics::WorldPosition& start,
                                          const Mathematics::WorldPosition& end, float32 currentTime);

// Records `reason` on the request, and logs it when the request has not logged it yet.
void ReportRequestReason(ECS::EntityHandle agent, Components::NavigationAgentState& state,
                         Navigation::StatusReason reason);

// Gives the agent's path back to the store. No-op if it has none or the nav service is gone.
void ReleasePath(Components::NavigationAgentState& state);

// The replan offset, 0 to 255, of the entity in slot `entityIndex`: the top 8 bits of the index times the
// golden-ratio constant. Entities made one after the other get offsets spread evenly over the range.
// The value is the same on every platform.
constexpr uint32 NavigationReplanOffset(uint32 entityIndex)
{
    constexpr int kDiscardedBits = 56;
    return static_cast<uint32>((uint64{entityIndex} * Hashing::kGoldenRatio64) >> kDiscardedBits);
}

} // namespace GameEngine::PathfindingECS
