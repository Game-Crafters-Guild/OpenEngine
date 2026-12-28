#include "PathfindingECS/Systems/NavigationWorldHooks.h"

#include "NavigationAgentRequests.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "Components/Navigation/NavigationSurface.h"
#include "PathfindingECS/NavigationService.h"
#include "PathfindingECS/NavigationSurfaceRuntime.h"
#include "Systems/Navigation/NavigationAgentReservations.h"

#include "ECS/Entity.h"
#include "Pathfinding/NavigationWorld.h"

namespace GameEngine::PathfindingECS
{

// The world a surface leaves releases its map only when that world owns it: a copy of the
// component's bytes in another world names the original's map.
void ReleaseNavigationSurfaceInWorld(const ECS::World& world, ECS::EntityHandle /*entity*/,
                                     Components::NavigationSurface& surface)
{
    ResetNavigationSurfaceMap(world, surface);
}

// The state names the agent's map, the id its cells are stamped under, and its path and its crowd agent,
// which an arrived agent keeps. A hook runs under the world's lock, so it reads only the component it is
// given.
void ReleaseNavigationAgentState(Components::NavigationAgentState& state)
{
    ClearNavigationAgentReservations(state);
    ReleasePath(state);
    // The crowd agent is in the crowd of CrowdMap, which may differ from the agent's current map.
    auto* navigation = NavigationService::TryGet();
    if (navigation && state.CrowdAgentHandle >= 0)
        navigation->RemoveCrowdAgent(state.CrowdMap, state.CrowdGeneration, state.CrowdAgentHandle);
    state.CrowdAgentHandle = -1;
}

void RegisterNavigationWorldHooks(ECS::World& world)
{
    world.RegisterOnRemove<Components::NavigationSurface>(&ReleaseNavigationSurfaceInWorld);
    world.RegisterOnRemove<Components::NavigationAgentState>(&ReleaseNavigationAgentState);
}

} // namespace GameEngine::PathfindingECS
