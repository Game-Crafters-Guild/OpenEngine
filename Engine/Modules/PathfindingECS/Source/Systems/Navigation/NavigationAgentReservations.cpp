#include "Systems/Navigation/NavigationAgentReservations.h"

#include "Components/Navigation/NavigationAgent.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "PathfindingECS/NavigationService.h"

#include "Pathfinding/GridMap.h"
#include "Pathfinding/NavigationWorld.h"

namespace GameEngine::PathfindingECS
{

void ClearNavigationAgentReservations(Components::NavigationAgentState& state)
{
    if (state.CellReservationOwner == 0)
        return;

    auto* navWorld = NavigationService::TryGet();
    if (!navWorld)
        return;

    if (auto* gridMap = navWorld->GetGridMap({state.CellMapIndex, state.CellMapGeneration}))
        gridMap->ClearReservationsForAgent(state.CellReservationOwner);
    state.CellReservationOwner = 0;
}

void ClearOwnNavigationAgentReservations(ECS::EntityHandle entity, Components::NavigationAgentState& state)
{
    if (state.CellReservationOwner == NavigationAgentId(entity))
        ClearNavigationAgentReservations(state);
    else
        state.CellReservationOwner = 0;
}

void StampNavigationAgentOccupancy(ECS::EntityHandle entity, const Components::NavigationAgent& agent,
                                   Components::NavigationAgentState& state,
                                   const Mathematics::WorldPosition& position, float32 currentTime)
{
    if (agent.GridBody == Components::NavigationGridBody::NoCells)
    {
        ClearOwnNavigationAgentReservations(entity, state);
        return;
    }
    auto* navWorld = NavigationService::TryGet();
    if (!navWorld)
        return;
    Pathfinding::NavMapHandle mapHandle{state.NavMapIndex, state.NavMapGeneration};
    auto* gridMap = navWorld->GetGridMap(mapHandle);
    if (!gridMap)
        return;

    const uint32 agentId = NavigationAgentId(entity);
    ClearOwnNavigationAgentReservations(entity, state);

    uint32 hereX = 0;
    uint32 hereZ = 0;
    const Mathematics::Vector3 here = gridMap->GetSettings().ToLocal(position);
    if (!gridMap->LocalToCell(here, hereX, hereZ))
        return;

    constexpr float32 kReservationLookaheadSeconds = 1.5f;
    const int32 footprintRadius = static_cast<int32>(gridMap->FootprintRadiusInCells(agent.Radius));
    const float32 expirationTime = currentTime + kReservationLookaheadSeconds;
    for (int32 offsetZ = -footprintRadius; offsetZ <= footprintRadius; ++offsetZ)
    {
        for (int32 offsetX = -footprintRadius; offsetX <= footprintRadius; ++offsetX)
        {
            const int32 cellX = static_cast<int32>(hereX) + offsetX;
            const int32 cellZ = static_cast<int32>(hereZ) + offsetZ;
            if (cellX >= 0 && cellZ >= 0)
                gridMap->ReserveCell(static_cast<uint32>(cellX), static_cast<uint32>(cellZ),
                                     agentId,
                                     state.HasDestination ? Pathfinding::CellStamp::MovingBody
                                                          : Pathfinding::CellStamp::StandingBody,
                                     currentTime, expirationTime);
        }
    }
    state.CellReservationOwner = agentId;
    state.CellMapIndex = mapHandle.Index;
    state.CellMapGeneration = mapHandle.Generation;
}

} // namespace GameEngine::PathfindingECS
